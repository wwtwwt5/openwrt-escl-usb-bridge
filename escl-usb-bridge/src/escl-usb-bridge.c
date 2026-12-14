/*
 * escl-usb-bridge - share an HP printer's built-in eSCL scanner, reachable over
 * its "IPP over USB" interfaces, as an HTTP service on the LAN.
 *
 * Design rules:
 *  - The USB device is opened and one interface claimed only for the duration
 *    of a single HTTP exchange, then released. No scanner session is held while
 *    idle, so the printer firmware keeps arbitrating scan jobs between this
 *    bridge and clients on its own network (e.g. HP Smart).
 *  - Interfaces bound to a kernel driver (usblp on the printing interface) are
 *    never touched. Only vendor IPP channels (ff/09/01) or standard IPP-USB
 *    (07/01/04) interfaces without a driver are used.
 *  - The device is looked up through sysfs for every exchange, so a USB
 *    re-enumeration (printer sleep/wake) needs no restart.
 *  - Only /eSCL/... (and the printer icon) is forwarded; the printer's embedded
 *    admin web pages are not exposed.
 *
 * build: zig cc -target aarch64-linux-musl -static -O2 -o escl-usb-bridge escl-usb-bridge.c
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <linux/usbdevice_fs.h>

#define VERSION "1.0.0"

#define SYSFS_USB "/sys/bus/usb/devices"
#define MAX_CHANNELS 8
#define MAX_CONN 16
#define REQ_HDR_MAX 8192
#define REQ_BODY_MAX 65536
#define RESP_HDR_MAX 16384
#define USB_CHUNK 16384          /* multiple of the 512-byte bulk packet size */
#define CAPS_MAX (512 * 1024)
#define CAPS_TTL_MS (3600 * 1000LL)
#define CHANNEL_WAIT_MS 30000
#define FIRST_BYTE_MS 20000      /* ordinary eSCL requests */
#define FIRST_BYTE_DOC_MS 120000 /* NextDocument may wait for the scan head */
#define IDLE_MS 30000            /* max gap inside one response */

static struct {
    const char *listen_addr;
    int port;
    const char *webdir;
    unsigned vid, pid;
    int match_id;
    int debug;
    int log_stderr;
} cfg = {
    .listen_addr = "0.0.0.0",
    .port = 8090,
    .webdir = "/usr/share/escl-usb-bridge",
};

__attribute__((format(printf, 2, 3))) static void logmsg(int prio, const char *fmt, ...)
{
    if (prio == LOG_DEBUG && !cfg.debug) return;
    va_list ap;
    va_start(ap, fmt);
    vsyslog(prio, fmt, ap);
    va_end(ap);
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------------ sysfs */

static int read_attr(const char *dir, const char *name, char *buf, size_t len)
{
    char path[640];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    char *ok = fgets(buf, (int)len, f);
    fclose(f);
    if (!ok) return -1;
    buf[strcspn(buf, "\r\n")] = 0;
    return 0;
}

static int read_num(const char *dir, const char *name, int base, unsigned *out)
{
    char b[32], *end;
    if (read_attr(dir, name, b, sizeof b)) return -1;
    unsigned long v = strtoul(b, &end, base);
    if (end == b) return -1;
    *out = (unsigned)v;
    return 0;
}

struct channel {
    int ifnum;
    unsigned ep_in, ep_out, maxpkt;
};

struct usbdev {
    char devnode[64];
    unsigned vid, pid;
    int nch;
    struct channel ch[MAX_CHANNELS];
};

static int is_ipp_usb(unsigned cls, unsigned sub, unsigned proto)
{
    return (cls == 0xff && sub == 0x09 && proto == 0x01)   /* HP vendor IPP channel */
        || (cls == 0x07 && sub == 0x01 && proto == 0x04);  /* standard IPP over USB */
}

static int find_bulk_pair(const char *ifdir, struct channel *c)
{
    DIR *d = opendir(ifdir);
    if (!d) return -1;
    struct dirent *e;
    int have_in = 0, have_out = 0;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "ep_", 3)) continue;
        char epdir[640], type[32], dir[16];
        unsigned addr, mps;
        snprintf(epdir, sizeof epdir, "%s/%s", ifdir, e->d_name);
        if (read_attr(epdir, "type", type, sizeof type) || strcmp(type, "Bulk")) continue;
        if (read_attr(epdir, "direction", dir, sizeof dir) || read_num(epdir, "bEndpointAddress", 16, &addr))
            continue;
        if (read_num(epdir, "wMaxPacketSize", 16, &mps)) mps = 512;
        if (!strcmp(dir, "in") && !have_in) {
            c->ep_in = addr;
            have_in = 1;
        } else if (!strcmp(dir, "out") && !have_out) {
            c->ep_out = addr;
            c->maxpkt = mps & 0x7ff;
            have_out = 1;
        }
    }
    closedir(d);
    if (!c->maxpkt) c->maxpkt = 512;
    return have_in && have_out ? 0 : -1;
}

/* A claim through usbdevfs (ours or another program's) shows up as driver
 * "usbfs"; that is not a kernel driver and is arbitrated by the claim itself. */
static int is_kernel_driver(const char *name)
{
    return *name && strcmp(name, "usbfs") != 0;
}

static int iface_kernel_driver(const char *ifdir)
{
    char link[400], target[256];
    snprintf(link, sizeof link, "%s/driver", ifdir);
    ssize_t n = readlink(link, target, sizeof target - 1);
    if (n <= 0) return 0;
    target[n] = 0;
    const char *base = strrchr(target, '/');
    return is_kernel_driver(base ? base + 1 : target);
}

static int cmp_channel(const void *a, const void *b)
{
    return ((const struct channel *)a)->ifnum - ((const struct channel *)b)->ifnum;
}

/* Find the printer and its usable IPP-over-USB channels. 0 on success. */
static int discover(struct usbdev *out)
{
    DIR *top = opendir(SYSFS_USB);
    if (!top) return -1;
    struct dirent *e;
    int found = -1;
    while (found < 0 && (e = readdir(top))) {
        const char *name = e->d_name;
        if (name[0] == '.' || strchr(name, ':') || !strncmp(name, "usb", 3)) continue;
        char devdir[320];
        snprintf(devdir, sizeof devdir, SYSFS_USB "/%s", name);
        unsigned vid, pid;
        if (read_num(devdir, "idVendor", 16, &vid) || read_num(devdir, "idProduct", 16, &pid)) continue;
        if (cfg.match_id && (vid != cfg.vid || pid != cfg.pid)) continue;

        struct usbdev d;
        memset(&d, 0, sizeof d);
        d.vid = vid;
        d.pid = pid;
        DIR *ifs = opendir(SYSFS_USB);
        if (!ifs) continue;
        size_t nl = strlen(name);
        struct dirent *f;
        while ((f = readdir(ifs)) && d.nch < MAX_CHANNELS) {
            if (strncmp(f->d_name, name, nl) || f->d_name[nl] != ':') continue;
            char ifdir[320];
            unsigned cls, sub, proto, num;
            snprintf(ifdir, sizeof ifdir, SYSFS_USB "/%s", f->d_name);
            if (read_num(ifdir, "bInterfaceClass", 16, &cls) || read_num(ifdir, "bInterfaceSubClass", 16, &sub) ||
                read_num(ifdir, "bInterfaceProtocol", 16, &proto) || read_num(ifdir, "bInterfaceNumber", 16, &num))
                continue;
            if (!is_ipp_usb(cls, sub, proto)) continue;
            if (iface_kernel_driver(ifdir)) continue; /* bound to a kernel driver: never touch */
            struct channel c = { .ifnum = (int)num };
            if (find_bulk_pair(ifdir, &c)) continue;
            d.ch[d.nch++] = c;
        }
        closedir(ifs);
        if (!d.nch) continue;
        unsigned bus, dev;
        if (read_num(devdir, "busnum", 10, &bus) || read_num(devdir, "devnum", 10, &dev)) continue;
        snprintf(d.devnode, sizeof d.devnode, "/dev/bus/usb/%03u/%03u", bus, dev);
        qsort(d.ch, (size_t)d.nch, sizeof d.ch[0], cmp_channel);
        *out = d;
        found = 0;
    }
    closedir(top);
    return found;
}

/* --------------------------------------------------------- channel leases */

static pthread_mutex_t pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_cv = PTHREAD_COND_INITIALIZER;
static unsigned busy_mask;        /* bit n: interface n is in use by this process */
static unsigned dirty_mask = ~0u; /* bit n: interface n may hold leftovers; drain first */

struct lease {
    struct usbdev dev;
    struct channel ch;
    int fd;
    int dirty;  /* drain stale data before the next request */
    int failed; /* an exchange did not end cleanly */
};

/* Claim a free IPP channel. 0, -ENODEV (no printer) or -EBUSY (timeout). */
static int lease_acquire(struct lease *l, int wait_ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += wait_ms / 1000;
    deadline.tv_nsec += (wait_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&pool_mu);
    for (;;) {
        if (discover(&l->dev)) {
            pthread_mutex_unlock(&pool_mu);
            return -ENODEV;
        }
        for (int i = 0; i < l->dev.nch; i++) {
            const struct channel *c = &l->dev.ch[i];
            unsigned bit = 1u << (c->ifnum & 31);
            if (busy_mask & bit) continue;
            int fd = open(l->dev.devnode, O_RDWR | O_CLOEXEC);
            if (fd < 0) {
                int err = errno;
                pthread_mutex_unlock(&pool_mu);
                return err == ENOENT ? -ENODEV : -err;
            }
            struct usbdevfs_getdriver gd = { .interface = (unsigned)c->ifnum };
            unsigned ifn = (unsigned)c->ifnum;
            if ((ioctl(fd, USBDEVFS_GETDRIVER, &gd) == 0 && is_kernel_driver(gd.driver)) ||
                ioctl(fd, USBDEVFS_CLAIMINTERFACE, &ifn) < 0) {
                logmsg(LOG_DEBUG, "if%d not available: %s", c->ifnum, strerror(errno));
                close(fd);
                continue;
            }
            busy_mask |= bit;
            l->ch = *c;
            l->fd = fd;
            l->dirty = (dirty_mask & bit) != 0;
            l->failed = 0;
            pthread_mutex_unlock(&pool_mu);
            return 0;
        }
        if (pthread_cond_timedwait(&pool_cv, &pool_mu, &deadline) == ETIMEDOUT) {
            pthread_mutex_unlock(&pool_mu);
            return -EBUSY;
        }
    }
}

static void lease_release(struct lease *l)
{
    unsigned ifn = (unsigned)l->ch.ifnum;
    ioctl(l->fd, USBDEVFS_RELEASEINTERFACE, &ifn);
    close(l->fd);
    l->fd = -1;
    pthread_mutex_lock(&pool_mu);
    unsigned bit = 1u << (l->ch.ifnum & 31);
    busy_mask &= ~bit;
    if (l->failed || l->dirty)
        dirty_mask |= bit;
    else
        dirty_mask &= ~bit;
    pthread_cond_broadcast(&pool_cv);
    pthread_mutex_unlock(&pool_mu);
}

static int usb_bulk(int fd, unsigned ep, void *data, unsigned len, unsigned timeout_ms)
{
    struct usbdevfs_bulktransfer bt = { .ep = ep, .len = len, .timeout = timeout_ms, .data = data };
    int r;
    do r = ioctl(fd, USBDEVFS_BULK, &bt);
    while (r < 0 && errno == EINTR);
    return r;
}

/* ------------------------------------------------- HTTP response parsing */

enum { RS_HEADERS, RS_BODY, RS_CHUNK_SIZE, RS_CHUNK_DATA, RS_CHUNK_CRLF, RS_TRAILER, RS_DONE };

struct resp {
    int state;
    char hdr[RESP_HDR_MAX];
    size_t hlen;
    int status;
    int chunked;
    long long remaining;
    char line[128];
    size_t linelen;
    size_t stray;
    void (*on_headers)(void *ctx, struct resp *r);
    /* raw body bytes in wire order; payload=0 marks chunked framing */
    void (*on_body)(void *ctx, const char *p, size_t n, int payload);
    void *ctx;
};

/* Value of header `name` in a header block (stops at the blank line). */
static int hdr_value(const char *block, const char *name, char *out, size_t len)
{
    size_t nl = strlen(name);
    const char *line = strstr(block, "\r\n");
    while (line) {
        line += 2;
        if (line[0] == '\r' || line[0] == '\0') break;
        const char *eol = strstr(line, "\r\n");
        if (!eol) break;
        if (!strncasecmp(line, name, nl) && line[nl] == ':') {
            const char *v = line + nl + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            size_t vl = (size_t)(eol - v);
            while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
            if (vl >= len) vl = len - 1;
            memcpy(out, v, vl);
            out[vl] = 0;
            return 0;
        }
        line = eol;
    }
    return -1;
}

static void resp_parse_headers(struct resp *r)
{
    char v[64];
    r->status = !strncmp(r->hdr, "HTTP/1.", 7) && r->hlen > 12 ? atoi(r->hdr + 9) : 0;
    r->chunked = !hdr_value(r->hdr, "Transfer-Encoding", v, sizeof v) && strcasestr(v, "chunked");
    r->remaining = 0;
    if (!r->chunked && !hdr_value(r->hdr, "Content-Length", v, sizeof v)) r->remaining = strtoll(v, NULL, 10);
}

/* Feed bytes from the printer. 1 = response complete, 0 = need more, -1 = bad. */
static int resp_feed(struct resp *r, const char *p, size_t n)
{
    size_t i = 0;
    while (i < n && r->state != RS_DONE) {
        if (r->state == RS_HEADERS) {
            int complete = 0;
            while (i < n) {
                if (r->hlen >= sizeof r->hdr - 1) return -1;
                r->hdr[r->hlen++] = p[i++];
                if (r->hlen >= 4 && !memcmp(r->hdr + r->hlen - 4, "\r\n\r\n", 4)) {
                    complete = 1;
                    break;
                }
            }
            if (!complete) return 0;
            r->hdr[r->hlen] = 0;
            resp_parse_headers(r);
            if (r->on_headers) r->on_headers(r->ctx, r);
            if (r->status < 200 || r->status == 204 || r->status == 304)
                r->state = RS_DONE;
            else if (r->chunked)
                r->state = RS_CHUNK_SIZE;
            else
                r->state = r->remaining > 0 ? RS_BODY : RS_DONE;
            continue;
        }
        size_t start = i;
        int payload = 0;
        switch (r->state) {
        case RS_BODY:
        case RS_CHUNK_DATA:
        case RS_CHUNK_CRLF: {
            size_t take = n - i;
            if ((long long)take > r->remaining) take = (size_t)r->remaining;
            i += take;
            r->remaining -= (long long)take;
            payload = r->state != RS_CHUNK_CRLF;
            if (!r->remaining) {
                if (r->state == RS_BODY) {
                    r->state = RS_DONE;
                } else if (r->state == RS_CHUNK_DATA) {
                    r->state = RS_CHUNK_CRLF;
                    r->remaining = 2;
                } else {
                    r->state = RS_CHUNK_SIZE;
                }
            }
            break;
        }
        case RS_CHUNK_SIZE:
        case RS_TRAILER:
            while (i < n) {
                char ch = p[i++];
                if (ch != '\n') {
                    if (r->linelen < sizeof r->line - 1) r->line[r->linelen++] = ch;
                    continue;
                }
                r->line[r->linelen] = 0;
                int empty = r->linelen == 0 || (r->linelen == 1 && r->line[0] == '\r');
                r->linelen = 0;
                if (r->state == RS_CHUNK_SIZE) {
                    if (empty) continue;
                    char *end;
                    unsigned long long sz = strtoull(r->line, &end, 16);
                    if (end == r->line) return -1;
                    if (sz == 0) {
                        r->state = RS_TRAILER;
                    } else {
                        r->state = RS_CHUNK_DATA;
                        r->remaining = (long long)sz;
                    }
                    break;
                }
                if (empty) {
                    r->state = RS_DONE;
                    break;
                }
            }
            break;
        }
        if (i > start && r->on_body) r->on_body(r->ctx, p + start, i - start, payload);
    }
    if (r->state == RS_DONE && i < n) r->stray += n - i;
    return r->state == RS_DONE;
}

/*
 * The printer completes IN transfers with zero-length packets while it has no
 * data ready (e.g. between two parts of one response), sometimes thousands in
 * a row. They mean "nothing yet", never "end of response"; back off a little
 * so the poll loop does not burn the CPU.
 */
static void zlp_backoff(int run)
{
    if (run >= 64)
        usleep(2000);
    else if (run >= 8)
        usleep(500);
}

static void escape_bytes(const char *p, size_t n, char *out, size_t len)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 5 < len; i++) {
        unsigned char ch = (unsigned char)p[i];
        if (ch >= 32 && ch < 127)
            out[o++] = (char)ch;
        else
            o += (size_t)snprintf(out + o, len - o, "\\x%02x", ch);
    }
    out[o] = 0;
}

/* Drop leftovers of an exchange that did not finish: read until 300 ms pass
 * without real data (zero-length packets do not count), at most 3 s. */
static void drain_channel(struct lease *l, char *buf)
{
    long long start = now_ms(), quiet_until = start + 300;
    size_t drained = 0;
    int zrun = 0;
    for (long long t = start; t < quiet_until && t - start < 3000; t = now_ms()) {
        int k = usb_bulk(l->fd, l->ch.ep_in, buf, USB_CHUNK, (unsigned)(quiet_until - t));
        if (k > 0) {
            drained += (size_t)k;
            quiet_until = now_ms() + 300;
            zrun = 0;
        } else if (k == 0) {
            zlp_backoff(++zrun);
        } else if (errno != ETIMEDOUT) {
            break;
        }
    }
    if (drained) logmsg(LOG_WARNING, "if%d: discarded %zu stale bytes", l->ch.ifnum, drained);
}

/* One request/response over the leased channel. 0 or -errno. */
static int usb_exchange(struct lease *l, const char *req, size_t reqlen, struct resp *r, unsigned first_ms,
                        unsigned idle_ms)
{
    char *buf = malloc(USB_CHUNK);
    if (!buf) return -ENOMEM;
    int rc = 0;

    if (l->dirty) {
        drain_channel(l, buf);
        l->dirty = 0;
    }

    for (size_t off = 0; off < reqlen;) {
        size_t part = reqlen - off;
        if (part > USB_CHUNK) part = USB_CHUNK;
        int w = usb_bulk(l->fd, l->ch.ep_out, (void *)(req + off), (unsigned)part, 5000);
        if (w <= 0) {
            rc = -EIO;
            goto out;
        }
        off += (size_t)w;
    }
    if (reqlen % l->ch.maxpkt == 0) usb_bulk(l->fd, l->ch.ep_out, buf, 0, 1000); /* zero-length packet */

    /* timeouts are measured from the last real data, zero-length packets don't count */
    long long deadline = now_ms() + first_ms;
    int zrun = 0;
    for (;;) {
        long long left = deadline - now_ms();
        if (left <= 0) {
            rc = -ETIMEDOUT;
            goto out;
        }
        int k = usb_bulk(l->fd, l->ch.ep_in, buf, USB_CHUNK, (unsigned)left);
        if (k < 0) {
            rc = errno == ETIMEDOUT ? -ETIMEDOUT : -EIO;
            goto out;
        }
        if (k == 0) {
            zlp_backoff(++zrun);
            continue;
        }
        zrun = 0;
        int f = resp_feed(r, buf, (size_t)k);
        if (f < 0) {
            char dump[200], line[100];
            escape_bytes(buf, (size_t)k < 48 ? (size_t)k : 48, dump, sizeof dump);
            escape_bytes(r->line, strlen(r->line), line, sizeof line);
            logmsg(LOG_ERR, "if%d: bad response framing: state=%d status=%d hlen=%zu remaining=%lld line=\"%s\" "
                   "read=%d first bytes \"%s\"",
                   l->ch.ifnum, r->state, r->status, r->hlen, r->remaining, line, k, dump);
            rc = -EPROTO;
            goto out;
        }
        if (f > 0) break;
        deadline = now_ms() + idle_ms;
    }
    if (r->stray) {
        logmsg(LOG_WARNING, "if%d: %zu unexpected bytes after response", l->ch.ifnum, r->stray);
        l->failed = 1;
    }
out:
    if (rc) l->failed = 1;
    free(buf);
    return rc;
}

static char *build_request(const char *method, const char *path, const char *ctype, const char *body, size_t blen,
                           size_t *outlen)
{
    size_t cap = 512 + strlen(path) + (ctype ? strlen(ctype) : 0) + blen;
    char *req = malloc(cap);
    if (!req) return NULL;
    int n;
    if (blen || !strcmp(method, "POST") || !strcmp(method, "PUT"))
        n = snprintf(req, cap,
                     "%s %s HTTP/1.1\r\nHost: localhost\r\nUser-Agent: escl-usb-bridge/" VERSION
                     "\r\nAccept: */*\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n",
                     method, path, ctype && *ctype ? ctype : "text/xml", blen);
    else
        n = snprintf(req, cap,
                     "%s %s HTTP/1.1\r\nHost: localhost\r\nUser-Agent: escl-usb-bridge/" VERSION
                     "\r\nAccept: */*\r\n\r\n",
                     method, path);
    if (blen) memcpy(req + n, body, blen);
    *outlen = (size_t)n + blen;
    return req;
}

/* ------------------------------------------------------- client helpers */

static int send_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t k = send(fd, c, n, MSG_NOSIGNAL);
        if (k < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        c += k;
        n -= (size_t)k;
    }
    return 0;
}

static size_t send_simple(int fd, int status, const char *reason, const char *ctype, const char *body, size_t blen,
                          const char *extra)
{
    char h[640];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-cache, no-store\r\nConnection: close\r\n%s\r\n",
                     status, reason, ctype, blen, extra ? extra : "");
    if (send_all(fd, h, (size_t)n) == 0 && blen) send_all(fd, body, blen);
    return blen;
}

static size_t send_text(int fd, int status, const char *reason, const char *msg, const char *extra)
{
    return send_simple(fd, status, reason, "text/plain; charset=utf-8", msg, strlen(msg), extra);
}

/* forwarding context: stream the printer's response to the client */
struct fwd {
    int cfd;
    int client_gone;
    int headers_sent;
    int buffer_body; /* keep the decoded payload instead of streaming it */
    int overflow;
    char *body;
    size_t blen, bcap, sent;
};

static void fwd_send(struct fwd *f, const void *p, size_t n)
{
    if (f->client_gone) return;
    if (send_all(f->cfd, p, n) < 0)
        f->client_gone = 1;
    else
        f->sent += n;
}

static void fwd_on_headers(void *ctx, struct resp *r)
{
    struct fwd *f = ctx;
    if (f->buffer_body) return;
    char *out = malloc(r->hlen + 32);
    if (!out) {
        f->client_gone = 1;
        return;
    }
    size_t o = 0;
    const char *p = r->hdr, *end = r->hdr + r->hlen - 2; /* stop before the blank line */
    while (p < end) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol >= end) break;
        size_t len = (size_t)(eol - p) + 2;
        if (strncasecmp(p, "Connection:", 11) && strncasecmp(p, "Keep-Alive:", 11)) {
            memcpy(out + o, p, len);
            o += len;
        }
        p += len;
    }
    memcpy(out + o, "Connection: close\r\n\r\n", 21);
    o += 21;
    fwd_send(f, out, o);
    free(out);
    f->sent = 0; /* count body bytes only */
    f->headers_sent = 1;
}

static void fwd_on_body(void *ctx, const char *p, size_t n, int payload)
{
    struct fwd *f = ctx;
    if (!f->buffer_body) {
        fwd_send(f, p, n);
        return;
    }
    if (!payload || f->overflow) return;
    if (f->blen + n > CAPS_MAX) {
        f->overflow = 1;
        return;
    }
    if (f->blen + n > f->bcap) {
        size_t nc = f->bcap ? f->bcap * 2 : 16384;
        while (nc < f->blen + n) nc *= 2;
        char *nb = realloc(f->body, nc);
        if (!nb) {
            f->overflow = 1;
            return;
        }
        f->body = nb;
        f->bcap = nc;
    }
    memcpy(f->body + f->blen, p, n);
    f->blen += n;
}

/* ------------------------------------------------------- request routing */

struct conn {
    int fd;
    char peer[INET_ADDRSTRLEN];
};

static int active_conns;

static pthread_mutex_t caps_mu = PTHREAD_MUTEX_INITIALIZER;
static char *caps_xml;
static size_t caps_len;
static long long caps_time;

static int path_ok(const char *p)
{
    if (*p != '/' || strstr(p, "..")) return 0;
    for (; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("/._-?=&%", *p)) return 0;
    return 1;
}

/* "/eSCL/ScanJobs/<id>/NextDocument" -> "/eSCL/ScanJobs/<id>" */
static int next_document_job(const char *path, char *job, size_t len)
{
    static const char pre[] = "/eSCL/ScanJobs/";
    if (strncmp(path, pre, sizeof pre - 1)) return 0;
    const char *id = path + sizeof pre - 1, *slash = strchr(id, '/');
    if (!slash || slash == id || strcmp(slash, "/NextDocument")) return 0;
    snprintf(job, len, "%.*s", (int)(slash - path), path);
    return 1;
}

static void sanitize(const char *in, char *out, size_t len, const char *extra_ok)
{
    size_t o = 0;
    for (; *in && o + 1 < len; in++) {
        if (!isalnum((unsigned char)*in) && !strchr(extra_ok, *in)) break;
        out[o++] = *in;
    }
    out[o] = 0;
}

static int url_boundary(const char *s, size_t len, size_t pos)
{
    return pos >= len || s[pos] == '/' || s[pos] == '<' || s[pos] == '"';
}

/* the printer reports its own URLs as http://localhost...; point them at us */
static char *rewrite_localhost(const char *src, size_t len, const char *host, size_t *outlen)
{
    static const char pat[] = "http://localhost";
    const size_t pl = sizeof pat - 1;
    char repl[300];
    size_t rl = (size_t)snprintf(repl, sizeof repl, "http://%s", host);
    size_t cnt = 0;
    for (size_t i = 0; i + pl <= len; i++)
        if (!memcmp(src + i, pat, pl) && url_boundary(src, len, i + pl)) cnt++;
    char *out = malloc(len + cnt * rl + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len;) {
        if (i + pl <= len && !memcmp(src + i, pat, pl) && url_boundary(src, len, i + pl)) {
            memcpy(out + o, repl, rl);
            o += rl;
            i += pl;
        } else {
            out[o++] = src[i++];
        }
    }
    *outlen = o;
    return out;
}

static int send_lease_error(int cfd, int rc, size_t *sent)
{
    if (rc == -ENODEV) {
        *sent = send_text(cfd, 503, "Service Unavailable", "printer not connected (USB device not found)\n",
                          "Retry-After: 10\r\n");
    } else {
        *sent = send_text(cfd, 503, "Service Unavailable", "USB channels busy, try again\n", "Retry-After: 2\r\n");
    }
    return 503;
}

static void cancel_job(struct lease *l, const char *job)
{
    size_t reqlen;
    char *req = build_request("DELETE", job, NULL, NULL, 0, &reqlen);
    struct resp *r = calloc(1, sizeof *r);
    if (!req || !r) {
        free(req);
        free(r);
        return;
    }
    int rc = usb_exchange(l, req, reqlen, r, 10000, 10000);
    if (rc)
        logmsg(LOG_WARNING, "client went away during %s; cancelling the job failed: %s", job, strerror(-rc));
    else
        logmsg(LOG_NOTICE, "client went away during %s; job cancelled (HTTP %d)", job, r->status);
    free(req);
    free(r);
}

/* Forward one eSCL request. Returns the HTTP status sent to the client. */
static int forward(int cfd, const char *method, const char *path, const char *ctype, const char *body, size_t blen,
                   size_t *sent, int *ifnum)
{
    struct lease l;
    int rc = lease_acquire(&l, CHANNEL_WAIT_MS);
    if (rc) return send_lease_error(cfd, rc, sent);
    *ifnum = l.ch.ifnum;

    size_t reqlen;
    char *req = build_request(method, path, ctype, body, blen, &reqlen);
    struct resp *r = calloc(1, sizeof *r);
    struct fwd f = { .cfd = cfd };
    int status;
    if (!req || !r) {
        *sent = send_text(cfd, 500, "Internal Server Error", "out of memory\n", NULL);
        status = 500;
        goto out;
    }
    r->on_headers = fwd_on_headers;
    r->on_body = fwd_on_body;
    r->ctx = &f;

    char job[256];
    int is_doc = !strcmp(method, "GET") && next_document_job(path, job, sizeof job);
    rc = usb_exchange(&l, req, reqlen, r, is_doc ? FIRST_BYTE_DOC_MS : FIRST_BYTE_MS, IDLE_MS);
    if (rc) {
        logmsg(LOG_ERR, "%s %s via if%d failed: %s", method, path, l.ch.ifnum, strerror(-rc));
        status = rc == -ETIMEDOUT ? 504 : 502;
        if (!f.headers_sent)
            f.sent = send_text(cfd, status, status == 504 ? "Gateway Timeout" : "Bad Gateway",
                               "no valid answer from the printer over USB\n", NULL);
    } else {
        status = r->status;
        if (is_doc && f.client_gone && r->status == 200) cancel_job(&l, job);
    }
    *sent = f.sent;
out:
    lease_release(&l);
    free(req);
    free(r);
    return status;
}

static int fetch_caps(char **out, size_t *outlen, int *status)
{
    struct lease l;
    int rc = lease_acquire(&l, CHANNEL_WAIT_MS);
    if (rc) return rc;
    size_t reqlen;
    char *req = build_request("GET", "/eSCL/ScannerCapabilities", NULL, NULL, 0, &reqlen);
    struct resp *r = calloc(1, sizeof *r);
    struct fwd f = { .cfd = -1, .buffer_body = 1 };
    if (!req || !r) {
        rc = -ENOMEM;
    } else {
        r->on_body = fwd_on_body;
        r->ctx = &f;
        rc = usb_exchange(&l, req, reqlen, r, FIRST_BYTE_MS, IDLE_MS);
        *status = r->status;
    }
    lease_release(&l);
    free(req);
    free(r);
    if (!rc && f.overflow) rc = -E2BIG;
    if (rc) {
        free(f.body);
        return rc;
    }
    *out = f.body;
    *outlen = f.blen;
    return 0;
}

static char *caps_copy(size_t *len, int fresh_only)
{
    char *copy = NULL;
    pthread_mutex_lock(&caps_mu);
    if (caps_xml && (!fresh_only || now_ms() - caps_time < CAPS_TTL_MS)) {
        copy = malloc(caps_len);
        if (copy) {
            memcpy(copy, caps_xml, caps_len);
            *len = caps_len;
        }
    }
    pthread_mutex_unlock(&caps_mu);
    return copy;
}

/* capabilities never change, so they are cached and served without USB traffic */
static int handle_caps(int cfd, const char *host, size_t *sent)
{
    size_t len = 0;
    char *xml = caps_copy(&len, 1);
    if (!xml) {
        int status = 0;
        char *fresh = NULL;
        size_t flen = 0;
        int rc = fetch_caps(&fresh, &flen, &status);
        if (!rc && status == 200 && flen) {
            pthread_mutex_lock(&caps_mu);
            free(caps_xml);
            caps_xml = malloc(flen);
            if (caps_xml) {
                memcpy(caps_xml, fresh, flen);
                caps_len = flen;
                caps_time = now_ms();
            }
            pthread_mutex_unlock(&caps_mu);
            xml = fresh;
            len = flen;
        } else {
            free(fresh);
            xml = caps_copy(&len, 0); /* stale copy beats an error */
            if (!xml) {
                if (rc == -ENODEV || rc == -EBUSY) return send_lease_error(cfd, rc, sent);
                logmsg(LOG_ERR, "reading capabilities failed: %s (HTTP %d)", rc ? strerror(-rc) : "printer", status);
                *sent = send_text(cfd, 502, "Bad Gateway", "could not read scanner capabilities\n", NULL);
                return 502;
            }
        }
    }
    size_t olen = 0;
    char *out = rewrite_localhost(xml, len, host, &olen);
    free(xml);
    if (!out) {
        *sent = send_text(cfd, 500, "Internal Server Error", "out of memory\n", NULL);
        return 500;
    }
    *sent = send_simple(cfd, 200, "OK", "text/xml; charset=utf-8", out, olen, NULL);
    free(out);
    return 200;
}

static int serve_file(int cfd, const char *name, const char *ctype, size_t *sent)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", cfg.webdir, name);
    FILE *f = fopen(path, "rbe");
    if (!f) {
        *sent = send_text(cfd, 404, "Not Found", "web page not installed\n", NULL);
        return 404;
    }
    char *data = malloc(1 << 20);
    size_t n = data ? fread(data, 1, 1 << 20, f) : 0;
    fclose(f);
    if (!data) {
        *sent = send_text(cfd, 500, "Internal Server Error", "out of memory\n", NULL);
        return 500;
    }
    *sent = send_simple(cfd, 200, "OK", ctype, data, n, NULL);
    free(data);
    return 200;
}

static void local_host(int cfd, char *out, size_t len)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    char ip[INET_ADDRSTRLEN] = "127.0.0.1";
    if (getsockname(cfd, (struct sockaddr *)&sa, &sl) == 0) inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip);
    snprintf(out, len, "%s:%d", ip, cfg.port);
}

static void handle(struct conn *c)
{
    long long t0 = now_ms();
    char *hbuf = malloc(REQ_HDR_MAX + 1), *body = NULL;
    char method[16] = "-", target[1024] = "-";
    const char *path = target;
    int status = 0, ifnum = -1;
    size_t sent = 0, hl = 0;
    if (!hbuf) return;

    char *hend = NULL;
    while (!hend) {
        if (hl >= REQ_HDR_MAX) {
            status = 431;
            sent = send_text(c->fd, 431, "Request Header Fields Too Large", "request header too large\n", NULL);
            goto done;
        }
        ssize_t k = recv(c->fd, hbuf + hl, REQ_HDR_MAX - hl, 0);
        if (k <= 0) goto done;
        hl += (size_t)k;
        hbuf[hl] = 0;
        hend = strstr(hbuf, "\r\n\r\n");
    }
    size_t hdr_len = (size_t)(hend - hbuf) + 4;

    char version[16];
    if (sscanf(hbuf, "%15s %1023s %15s", method, target, version) != 3 || strncmp(version, "HTTP/1.", 7)) {
        status = 400;
        sent = send_text(c->fd, 400, "Bad Request", "bad request line\n", NULL);
        goto done;
    }
    if (!strncasecmp(target, "http://", 7)) {
        const char *s = strchr(target + 7, '/');
        path = s ? s : "/";
    }

    char v[256], host[256] = "", ctype[128] = "";
    long clen = 0;
    if (!hdr_value(hbuf, "Transfer-Encoding", v, sizeof v)) {
        status = 501;
        sent = send_text(c->fd, 501, "Not Implemented", "chunked request bodies are not supported\n", NULL);
        goto done;
    }
    if (!hdr_value(hbuf, "Content-Length", v, sizeof v)) clen = strtol(v, NULL, 10);
    if (clen < 0 || clen > REQ_BODY_MAX) {
        status = 413;
        sent = send_text(c->fd, 413, "Payload Too Large", "request body too large\n", NULL);
        goto done;
    }
    if (!hdr_value(hbuf, "Host", v, sizeof v)) sanitize(v, host, sizeof host, ".-:[]");
    if (!*host) local_host(c->fd, host, sizeof host);
    if (!hdr_value(hbuf, "Content-Type", v, sizeof v)) sanitize(v, ctype, sizeof ctype, "/+.;=- ");

    if (clen > 0) {
        body = malloc((size_t)clen);
        if (!body) goto done;
        size_t have = hl - hdr_len;
        if (have > (size_t)clen) have = (size_t)clen;
        memcpy(body, hbuf + hdr_len, have);
        if (have < (size_t)clen && !hdr_value(hbuf, "Expect", v, sizeof v) && !strcasecmp(v, "100-continue"))
            send_all(c->fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        while (have < (size_t)clen) {
            ssize_t k = recv(c->fd, body + have, (size_t)clen - have, 0);
            if (k <= 0) goto done;
            have += (size_t)k;
        }
    }

    int is_get = !strcmp(method, "GET");
    if (is_get && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        status = serve_file(c->fd, "index.html", "text/html; charset=utf-8", &sent);
    } else if (!strncmp(path, "/eSCL/", 6) || (is_get && !strcmp(path, "/ipp/images/printer.png"))) {
        if (strcmp(method, "GET") && strcmp(method, "POST") && strcmp(method, "PUT") && strcmp(method, "DELETE")) {
            status = 405;
            sent = send_text(c->fd, 405, "Method Not Allowed", "method not allowed\n",
                             "Allow: GET, POST, PUT, DELETE\r\n");
        } else if (!path_ok(path)) {
            status = 400;
            sent = send_text(c->fd, 400, "Bad Request", "bad path\n", NULL);
        } else if (is_get && !strcmp(path, "/eSCL/ScannerCapabilities")) {
            status = handle_caps(c->fd, host, &sent);
        } else {
            status = forward(c->fd, method, path, ctype, body, (size_t)clen, &sent, &ifnum);
        }
    } else {
        status = 404;
        sent = send_text(c->fd, 404, "Not Found", "not found\n", NULL);
    }

done:;
    long long dt = now_ms() - t0;
    if (status) {
        int routine = !strcmp(method, "GET") &&
                      (!strcmp(path, "/eSCL/ScannerStatus") || !strcmp(path, "/eSCL/ScannerCapabilities") ||
                       !strcmp(path, "/") || !strcmp(path, "/ipp/images/printer.png")) &&
                      status < 500;
        int prio = status >= 500 && status != 503 ? LOG_WARNING : routine ? LOG_DEBUG : LOG_INFO;
        char via[16] = "";
        if (ifnum >= 0) snprintf(via, sizeof via, ", if%d", ifnum);
        logmsg(prio, "%s %s %s -> %d (%zu B, %lld ms%s)", c->peer, method, path, status, sent, dt, via);
    }
    free(body);
    free(hbuf);
}

static void *conn_main(void *arg)
{
    struct conn *c = arg;
    handle(c);
    close(c->fd);
    free(c);
    __atomic_sub_fetch(&active_conns, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "escl-usb-bridge " VERSION "\n"
            "usage: %s [-l addr] [-p port] [-w webdir] [-u vid:pid] [-d] [-s]\n"
            "  -l addr     IPv4 address to listen on (default 0.0.0.0)\n"
            "  -p port     TCP port (default 8090)\n"
            "  -w webdir   directory holding index.html (default /usr/share/escl-usb-bridge)\n"
            "  -u vid:pid  only use this USB device (hex), e.g. 03f0:5a2a\n"
            "  -d          debug logging\n"
            "  -s          also log to stderr\n",
            prog);
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "l:p:w:u:dsVh")) != -1) {
        switch (opt) {
        case 'l': cfg.listen_addr = optarg; break;
        case 'p': cfg.port = atoi(optarg); break;
        case 'w': cfg.webdir = optarg; break;
        case 'u':
            if (sscanf(optarg, "%x:%x", &cfg.vid, &cfg.pid) != 2) {
                usage(argv[0]);
                return 2;
            }
            cfg.match_id = 1;
            break;
        case 'd': cfg.debug = 1; break;
        case 's': cfg.log_stderr = 1; break;
        case 'V': puts(VERSION); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    openlog("escl-usb-bridge", LOG_PID | (cfg.log_stderr ? LOG_PERROR : 0), LOG_DAEMON);
    signal(SIGPIPE, SIG_IGN);

    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)cfg.port) };
    if (cfg.port <= 0 || cfg.port > 65535 || inet_pton(AF_INET, cfg.listen_addr, &sa.sin_addr) != 1) {
        usage(argv[0]);
        return 2;
    }
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (s < 0 || bind(s, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(s, 16) < 0) {
        logmsg(LOG_ERR, "cannot listen on %s:%d: %s", cfg.listen_addr, cfg.port, strerror(errno));
        return 1;
    }

    struct usbdev d;
    if (discover(&d) == 0) {
        char list[256] = "";
        size_t o = 0;
        for (int i = 0; i < d.nch && o < sizeof list - 32; i++)
            o += (size_t)snprintf(list + o, sizeof list - o, "%sif%d(0x%02x/0x%02x)", i ? " " : "", d.ch[i].ifnum,
                                  d.ch[i].ep_out, d.ch[i].ep_in);
        logmsg(LOG_INFO, "v" VERSION " listening on %s:%d; printer %04x:%04x at %s, channels %s", cfg.listen_addr,
               cfg.port, d.vid, d.pid, d.devnode, list);
    } else {
        logmsg(LOG_WARNING, "v" VERSION " listening on %s:%d; printer not found yet (will look again per request)",
               cfg.listen_addr, cfg.port);
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        int fd = accept4(s, (struct sockaddr *)&peer, &pl, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno != EINTR) {
                logmsg(LOG_ERR, "accept: %s", strerror(errno));
                usleep(100000);
            }
            continue;
        }
        struct timeval rt = { .tv_sec = 15 }, st = { .tv_sec = 60 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &st, sizeof st);
        if (__atomic_add_fetch(&active_conns, 1, __ATOMIC_SEQ_CST) > MAX_CONN) {
            __atomic_sub_fetch(&active_conns, 1, __ATOMIC_SEQ_CST);
            send_text(fd, 503, "Service Unavailable", "too many connections\n", "Retry-After: 2\r\n");
            close(fd);
            continue;
        }
        struct conn *c = calloc(1, sizeof *c);
        pthread_t th;
        if (!c) {
            close(fd);
            __atomic_sub_fetch(&active_conns, 1, __ATOMIC_SEQ_CST);
            continue;
        }
        c->fd = fd;
        inet_ntop(AF_INET, &peer.sin_addr, c->peer, sizeof c->peer);
        if (pthread_create(&th, &attr, conn_main, c)) {
            close(fd);
            free(c);
            __atomic_sub_fetch(&active_conns, 1, __ATOMIC_SEQ_CST);
        }
    }
}
