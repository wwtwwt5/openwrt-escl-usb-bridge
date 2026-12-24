/*
 * escl-usb-bridge - share an HP printer's built-in eSCL scanner and IPP print
 * service, reachable over its "IPP over USB" interfaces, as an HTTP service on
 * the LAN.
 *
 * Design rules:
 *  - The USB device is opened and one interface claimed only for the duration
 *    of a single HTTP exchange, then released. No session is held while idle,
 *    so the printer firmware keeps arbitrating scan/print jobs between this
 *    bridge, USB usblp (p910nd :9100), and clients on its own network.
 *  - Interfaces bound to a kernel driver (usblp on the printing interface) are
 *    never touched. Only vendor IPP channels (ff/09/01) or standard IPP-USB
 *    (07/01/04) interfaces without a driver are used.
 *  - The device is looked up through sysfs for every exchange, so a USB
 *    re-enumeration (printer sleep/wake) needs no restart.
 *  - Only /eSCL/..., whitelisted IPP operations on /ipp/print, and printer
 *    icons are forwarded; the printer's embedded admin web pages and admin IPP
 *    operations are not exposed.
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
#include <poll.h>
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

#define VERSION "1.1.0"

#define SYSFS_USB "/sys/bus/usb/devices"
#define MAX_CHANNELS 8
#define MAX_CONN 16
#define REQ_HDR_MAX 8192
#define REQ_BODY_MAX 65536
#define PRINT_BODY_MAX (512LL * 1024 * 1024) /* streaming O(1)-RAM cap; multi-page AirPrint URF can exceed 75 MB */
#define PRINT_CHUNK_COAL 65536               /* coalesce chunked IPP uploads into 64 KB HTTP chunks */
#define IPP_LARGE_THRESH 65536
#define RESP_HDR_MAX 16384
#define USB_CHUNK 16384          /* multiple of the 512-byte bulk packet size */
#define CAPS_MAX (512 * 1024)
#define CAPS_TTL_MS (3600 * 1000LL)
#define CHANNEL_WAIT_MS 30000
#define FIRST_BYTE_MS 20000      /* ordinary eSCL/IPP requests */
#define FIRST_BYTE_PRINT_MS 60000 /* Print-Job / Send-Document spool reply */
#define FIRST_BYTE_DOC_MS 120000 /* NextDocument may wait for the scan head */
#define IDLE_MS 30000            /* max gap inside one response */
#define USB_OUT_MS 5000
#define USB_OUT_PRINT_MS 30000

static struct {
    const char *listen_addr;
    const char *ipv6_dev;
    int port;
    int ipp_port;
    const char *webdir;
    const char *mdns_name;
    const char *mdns_model;
    const char *mdns_uuid;
    unsigned vid, pid;
    int match_id;
    int ipp_enabled;
    int debug;
    int log_stderr;
} cfg = {
    .listen_addr = "0.0.0.0",
    .port = 8090,
    .ipp_port = 631,
    .webdir = "/usr/share/escl-usb-bridge",
    .mdns_model = "HP LaserJet MFP M427fdw",
    .ipp_enabled = 1,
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

static int usb_write_all(struct lease *l, const char *p, size_t n, unsigned timeout_ms, size_t *usb_sent)
{
    for (size_t off = 0; off < n;) {
        size_t part = n - off;
        if (part > USB_CHUNK) part = USB_CHUNK;
        int w = usb_bulk(l->fd, l->ch.ep_out, (void *)(p + off), (unsigned)part, timeout_ms);
        if (w <= 0) return -EIO;
        off += (size_t)w;
        if (usb_sent) *usb_sent += (size_t)w;
    }
    return 0;
}

static int usb_read_resp(struct lease *l, struct resp *r, unsigned first_ms, unsigned idle_ms, char *buf)
{
    /* timeouts are measured from the last real data, zero-length packets don't count */
    long long deadline = now_ms() + first_ms;
    int zrun = 0;
    for (;;) {
        long long left = deadline - now_ms();
        if (left <= 0) return -ETIMEDOUT;
        int k = usb_bulk(l->fd, l->ch.ep_in, buf, USB_CHUNK, (unsigned)left);
        if (k < 0) return errno == ETIMEDOUT ? -ETIMEDOUT : -EIO;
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
            return -EPROTO;
        }
        if (f > 0) break;
        deadline = now_ms() + idle_ms;
    }
    if (r->stray) {
        logmsg(LOG_WARNING, "if%d: %zu unexpected bytes after response", l->ch.ifnum, r->stray);
        l->failed = 1;
    }
    return 0;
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

    size_t usb_sent = 0;
    rc = usb_write_all(l, req, reqlen, USB_OUT_MS, &usb_sent);
    if (rc) goto out;
    if (usb_sent % l->ch.maxpkt == 0) usb_bulk(l->fd, l->ch.ep_out, buf, 0, 1000); /* zero-length packet */

    rc = usb_read_resp(l, r, first_ms, idle_ms, buf);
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
    char peer[INET6_ADDRSTRLEN];
};

static int active_conns;

static pthread_mutex_t caps_mu = PTHREAD_MUTEX_INITIALIZER;
static char *caps_xml;
static size_t caps_len;
static long long caps_time;

/* Serialize large IPP document uploads so at least one USB channel stays free
 * for status polling and eSCL scanning. Always lock before pool_mu. */
static pthread_mutex_t print_upload_mu = PTHREAD_MUTEX_INITIALIZER;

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

/* ----------------------------------------------------------- IPP proxy */

static int ipp_op_allowed(unsigned op)
{
    switch (op) {
    case 0x0002: /* Print-Job */
    case 0x0004: /* Validate-Job */
    case 0x0005: /* Create-Job */
    case 0x0006: /* Send-Document */
    case 0x0008: /* Cancel-Job */
    case 0x0009: /* Get-Job-Attributes */
    case 0x000a: /* Get-Jobs */
    case 0x000b: /* Get-Printer-Attributes */
        return 1;
    default:
        return 0;
    }
}

static const char *ipp_op_name(unsigned op)
{
    switch (op) {
    case 0x0002: return "Print-Job";
    case 0x0004: return "Validate-Job";
    case 0x0005: return "Create-Job";
    case 0x0006: return "Send-Document";
    case 0x0008: return "Cancel-Job";
    case 0x0009: return "Get-Job-Attributes";
    case 0x000a: return "Get-Jobs";
    case 0x000b: return "Get-Printer-Attributes";
    default: return "Unknown";
    }
}

struct sbuf {
    char *p;
    size_t len, cap;
    int oom;
};

static void sb_append(struct sbuf *b, const void *data, size_t n)
{
    if (b->oom || !n) return;
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 16384;
        while (nc < b->len + n) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) {
            b->oom = 1;
            return;
        }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->len, data, n);
    b->len += n;
}

static void sb_be16(struct sbuf *b, unsigned v)
{
    unsigned char x[2] = { (unsigned char)(v >> 8), (unsigned char)(v & 0xff) };
    sb_append(b, x, 2);
}

/* Rewrite IPP uri (tag 0x45) values pointing at localhost to the LAN host while
 * updating the 2-byte big-endian length prefix. Returns NULL on malformed IPP. */
static char *ipp_rewrite_uris(const char *src, size_t len, const char *host, size_t *outlen)
{
    if (len < 8) return NULL;
    struct sbuf out = { .cap = len + 512 };
    out.p = malloc(out.cap);
    if (!out.p) return NULL;
    sb_append(&out, src, 8);
    size_t i = 8;
    while (i < len) {
        unsigned char tag = (unsigned char)src[i++];
        if (tag == 0x03) {
            sb_append(&out, &tag, 1);
            if (i < len) sb_append(&out, src + i, len - i);
            break;
        }
        if (tag < 0x10) {
            sb_append(&out, &tag, 1);
            continue;
        }
        if (i + 2 > len) goto bad;
        unsigned nlen = ((unsigned char)src[i] << 8) | (unsigned char)src[i + 1];
        i += 2;
        if (i + nlen + 2 > len) goto bad;
        const char *name = src + i;
        i += nlen;
        unsigned vlen = ((unsigned char)src[i] << 8) | (unsigned char)src[i + 1];
        i += 2;
        if (i + vlen > len) goto bad;
        const char *val = src + i;
        i += vlen;

        const char *scheme = NULL;
        size_t skip = 0;
        if (tag == 0x45) {
            if (vlen >= 15 && !memcmp(val, "ipp://localhost", 15) && (vlen == 15 || val[15] == '/')) {
                scheme = "ipp://";
                skip = 15;
            } else if (vlen >= 21 && !memcmp(val, "http://localhost/ipp/", 21)) {
                scheme = "http://";
                skip = 16;
            }
        }
        sb_append(&out, &tag, 1);
        sb_be16(&out, nlen);
        sb_append(&out, name, nlen);
        if (scheme) {
            size_t sl = strlen(scheme), hl = strlen(host), rl = vlen - skip;
            size_t nv = sl + hl + rl;
            if (nv > 65535) goto bad;
            sb_be16(&out, (unsigned)nv);
            sb_append(&out, scheme, sl);
            sb_append(&out, host, hl);
            sb_append(&out, val + skip, rl);
        } else {
            sb_be16(&out, vlen);
            sb_append(&out, val, vlen);
        }
    }
    if (out.oom) goto bad;
    *outlen = out.len;
    return out.p;
bad:
    free(out.p);
    return NULL;
}

enum { CR_SIZE, CR_DATA, CR_CRLF, CR_TRAILERS, CR_EOF };

struct chunk_reader {
    int fd;
    char buf[USB_CHUNK];
    size_t pos, len;
    int state;
    size_t rem;
    size_t total;
    size_t max_bytes;
};

static int cr_fill(struct chunk_reader *cr)
{
    if (cr->pos < cr->len) return 0;
    cr->pos = 0;
    for (;;) {
        ssize_t k = recv(cr->fd, cr->buf, sizeof cr->buf, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -EIO;
        cr->len = (size_t)k;
        return 0;
    }
}

static int cr_getc(struct chunk_reader *cr)
{
    if (cr->pos >= cr->len && cr_fill(cr) < 0) return -1;
    return (unsigned char)cr->buf[cr->pos++];
}

static int cr_readline(struct chunk_reader *cr, char *line, size_t cap)
{
    size_t n = 0;
    for (;;) {
        int ch = cr_getc(cr);
        if (ch < 0) return -EIO;
        if (ch == '\n') {
            if (n && line[n - 1] == '\r') n--;
            line[n] = 0;
            return 0;
        }
        if (n + 1 >= cap) return -EPROTO;
        line[n++] = (char)ch;
    }
}

/* Read decoded chunked payload bytes. >0 bytes, 0 clean EOF, <0 error (-EIO/-EPROTO/-E2BIG). */
static ssize_t cr_read(struct chunk_reader *cr, char *out, size_t want)
{
    char line[128];
    while (cr->state != CR_EOF) {
        if (cr->state == CR_SIZE) {
            int rc = cr_readline(cr, line, sizeof line);
            if (rc) return rc;
            char *end;
            errno = 0;
            unsigned long long sz = strtoull(line, &end, 16);
            if (errno || end == line || (*end && *end != ';' && *end != ' ' && *end != '\t')) return -EPROTO;
            if (sz == 0) {
                cr->state = CR_TRAILERS;
            } else {
                if (sz > cr->max_bytes || cr->total + (size_t)sz > cr->max_bytes) return -E2BIG;
                cr->rem = (size_t)sz;
                cr->state = CR_DATA;
            }
        } else if (cr->state == CR_DATA) {
            if (cr->pos >= cr->len) {
                int rc = cr_fill(cr);
                if (rc) return rc;
            }
            size_t avail = cr->len - cr->pos;
            size_t take = avail < want ? avail : want;
            if (take > cr->rem) take = cr->rem;
            memcpy(out, cr->buf + cr->pos, take);
            cr->pos += take;
            cr->rem -= take;
            cr->total += take;
            if (cr->rem == 0) cr->state = CR_CRLF;
            return (ssize_t)take;
        } else if (cr->state == CR_CRLF) {
            int ch = cr_getc(cr);
            if (ch < 0) return -EIO;
            if (ch == '\r') ch = cr_getc(cr);
            if (ch != '\n') return -EPROTO;
            cr->state = CR_SIZE;
        } else if (cr->state == CR_TRAILERS) {
            int rc = cr_readline(cr, line, sizeof line);
            if (rc) return rc;
            if (line[0] == 0) cr->state = CR_EOF;
        }
    }
    return 0;
}

static void ipp_find_doc_format(const char *src, size_t len, char *out, size_t cap)
{
    out[0] = 0;
    if (len < 9 || cap < 2) return;
    size_t i = 8;
    while (i < len) {
        unsigned char tag = (unsigned char)src[i++];
        if (tag == 0x03) break;
        if (tag < 0x10) continue;
        if (i + 2 > len) break;
        unsigned nlen = ((unsigned char)src[i] << 8) | (unsigned char)src[i + 1];
        i += 2;
        if (i + nlen + 2 > len) break;
        const char *name = src + i;
        i += nlen;
        unsigned vlen = ((unsigned char)src[i] << 8) | (unsigned char)src[i + 1];
        i += 2;
        if (i + vlen > len) break;
        const char *val = src + i;
        i += vlen;
        if (tag == 0x49 && nlen == 15 && !memcmp(name, "document-format", 15)) {
            size_t cpy = vlen < cap - 1 ? vlen : cap - 1;
            memcpy(out, val, cpy);
            out[cpy] = 0;
            return;
        }
    }
}

/* Buffered USB bulk writer: packs HTTP headers, chunk framing, and payload into
 * full 16 KB (512-byte-aligned) bulk transfers so HP firmware never stalls on
 * tiny 2-6 byte chunk header/CRLF short packets. */
struct usb_writer {
    struct lease *l;
    unsigned timeout_ms;
    char *buf;
    size_t len;
    size_t usb_sent;
};

static int uw_flush_buf(struct usb_writer *u)
{
    if (!u->len) return 0;
    int rc = usb_write_all(u->l, u->buf, u->len, u->timeout_ms, &u->usb_sent);
    u->len = 0;
    return rc;
}

static int uw_write(struct usb_writer *u, const void *data, size_t n)
{
    const char *p = data;
    while (n) {
        if (u->len == 0 && n >= USB_CHUNK) {
            size_t bulk = (n / USB_CHUNK) * USB_CHUNK;
            int rc = usb_write_all(u->l, p, bulk, u->timeout_ms, &u->usb_sent);
            if (rc) return rc;
            p += bulk;
            n -= bulk;
            continue;
        }
        size_t space = USB_CHUNK - u->len;
        size_t take = n < space ? n : space;
        memcpy(u->buf + u->len, p, take);
        u->len += take;
        p += take;
        n -= take;
        if (u->len == USB_CHUNK) {
            int rc = uw_flush_buf(u);
            if (rc) return rc;
        }
    }
    return 0;
}

static int uw_finish(struct usb_writer *u)
{
    int rc = uw_flush_buf(u);
    if (!rc && u->usb_sent % u->l->ch.maxpkt == 0)
        usb_bulk(u->l->fd, u->l->ch.ep_out, u->buf, 0, 1000);
    return rc;
}

static int uw_write_chunk(struct usb_writer *u, const char *p, size_t n)
{
    char ch[32];
    int cl = snprintf(ch, sizeof ch, "%zx\r\n", n);
    if (uw_write(u, ch, (size_t)cl)) return -EIO;
    if (uw_write(u, p, n)) return -EIO;
    if (uw_write(u, "\r\n", 2)) return -EIO;
    return 0;
}

static int handle_ipp(struct conn *c, const char *hbuf, size_t hl, size_t hdr_len, const char *host,
                      const char *ctype, int chunked, long long clen, size_t *sent, int *ifnum,
                      unsigned *out_op, char *doc_fmt, size_t doc_fmt_cap, size_t *in_bytes)
{
    if (!cfg.ipp_enabled) {
        *sent = send_text(c->fd, 404, "Not Found", "IPP printing is disabled\n", NULL);
        return 404;
    }
    if (strncasecmp(ctype, "application/ipp", 15) != 0) {
        *sent = send_text(c->fd, 415, "Unsupported Media Type", "expected Content-Type: application/ipp\n", NULL);
        return 415;
    }
    if (!chunked) {
        if (clen > PRINT_BODY_MAX) {
            *sent = send_text(c->fd, 413, "Payload Too Large", "print job exceeds size limit\n", NULL);
            return 413;
        }
        if (clen < 8) {
            *sent = send_text(c->fd, 400, "Bad Request", "IPP request body too short\n", NULL);
            return 400;
        }
    }

    struct timeval rt = { .tv_sec = 60 };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);

    size_t pre_len = hl - hdr_len;
    if (!chunked && (long long)pre_len > clen) pre_len = (size_t)clen;

    char v[128];
    if ((!pre_len || (!chunked && (long long)pre_len < clen)) &&
        !hdr_value(hbuf, "Expect", v, sizeof v) && !strcasecmp(v, "100-continue")) {
        if (send_all(c->fd, "HTTP/1.1 100 Continue\r\n\r\n", 25) < 0) return 0;
    }

    char *head = malloc(USB_CHUNK);
    char *io = malloc(USB_CHUNK);
    char *uwbuf = malloc(USB_CHUNK);
    char *coal = chunked ? malloc(PRINT_CHUNK_COAL) : NULL;
    struct chunk_reader *cr = chunked ? calloc(1, sizeof *cr) : NULL;
    if (!head || !io || !uwbuf || (chunked && (!cr || !coal))) {
        free(head);
        free(io);
        free(uwbuf);
        free(coal);
        free(cr);
        *sent = send_text(c->fd, 500, "Internal Server Error", "out of memory\n", NULL);
        return 500;
    }

    size_t head_len = 0;
    if (chunked) {
        cr->fd = c->fd;
        cr->max_bytes = (size_t)PRINT_BODY_MAX;
        if (pre_len > sizeof cr->buf) pre_len = sizeof cr->buf;
        if (pre_len) {
            memcpy(cr->buf, hbuf + hdr_len, pre_len);
            cr->len = pre_len;
        }
        /* Buffer up to USB_CHUNK (16 KB) so the entire IPP attribute header
         * is coalesced into the first chunk (HP firmware rejects an IPP header
         * split across HTTP chunks), and small chunked requests become exact
         * Content-Length exchanges. */
        while (head_len < USB_CHUNK && cr->state != CR_EOF) {
            ssize_t k = cr_read(cr, head + head_len, USB_CHUNK - head_len);
            if (k < 0) {
                int st = k == -E2BIG ? 413 : k == -EPROTO ? 400 : 0;
                if (st == 413) *sent = send_text(c->fd, 413, "Payload Too Large", "print job exceeds size limit\n", NULL);
                else if (st == 400) *sent = send_text(c->fd, 400, "Bad Request", "malformed chunked IPP body\n", NULL);
                free(head);
                free(io);
                free(uwbuf);
                free(coal);
                free(cr);
                return st;
            }
            if (k == 0) break;
            head_len += (size_t)k;
        }
    } else {
        if (pre_len > USB_CHUNK) pre_len = USB_CHUNK;
        if (pre_len) {
            memcpy(head, hbuf + hdr_len, pre_len);
            head_len = pre_len;
        }
        while (head_len < 8) {
            size_t want = (size_t)clen - head_len;
            if (want > USB_CHUNK - head_len) want = USB_CHUNK - head_len;
            ssize_t k = recv(c->fd, head + head_len, want, 0);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) {
                free(head);
                free(io);
                free(uwbuf);
                free(coal);
                return 0;
            }
            head_len += (size_t)k;
        }
    }

    if (head_len < 8 || ((unsigned char)head[0] != 1 && (unsigned char)head[0] != 2)) {
        free(head);
        free(io);
        free(uwbuf);
        free(coal);
        free(cr);
        *sent = send_text(c->fd, 400, "Bad Request", "invalid IPP header\n", NULL);
        return 400;
    }
    unsigned op = ((unsigned char)head[2] << 8) | (unsigned char)head[3];
    *out_op = op;
    if (!ipp_op_allowed(op)) {
        logmsg(LOG_WARNING, "%s blocked IPP operation 0x%04x", c->peer, op);
        free(head);
        free(io);
        free(uwbuf);
        free(coal);
        free(cr);
        *sent = send_text(c->fd, 403, "Forbidden", "IPP operation not allowed\n", NULL);
        return 403;
    }

    int is_doc = (op == 0x0002 || op == 0x0006);
    if (is_doc && doc_fmt && doc_fmt_cap) ipp_find_doc_format(head, head_len, doc_fmt, doc_fmt_cap);
    int send_chunked = (chunked && cr->state != CR_EOF);
    int need_serial = is_doc || (!chunked && clen > IPP_LARGE_THRESH);
    unsigned out_ms = (is_doc || send_chunked) ? USB_OUT_PRINT_MS : USB_OUT_MS;

    if (need_serial) pthread_mutex_lock(&print_upload_mu);

    struct lease l;
    int rc = lease_acquire(&l, CHANNEL_WAIT_MS);
    if (rc) {
        if (need_serial) pthread_mutex_unlock(&print_upload_mu);
        free(head);
        free(io);
        free(uwbuf);
        free(coal);
        free(cr);
        return send_lease_error(c->fd, rc, sent);
    }
    *ifnum = l.ch.ifnum;

    if (l.dirty) {
        drain_channel(&l, io);
        l.dirty = 0;
    }

    char reqhdr[512];
    int reqhl;
    if (send_chunked) {
        reqhl = snprintf(reqhdr, sizeof reqhdr,
                         "POST /ipp/print HTTP/1.1\r\nHost: localhost\r\nUser-Agent: escl-usb-bridge/" VERSION
                         "\r\nAccept: */*\r\nContent-Type: application/ipp\r\nTransfer-Encoding: chunked\r\n\r\n");
    } else {
        size_t total_len = chunked ? head_len : (size_t)clen;
        reqhl = snprintf(reqhdr, sizeof reqhdr,
                         "POST /ipp/print HTTP/1.1\r\nHost: localhost\r\nUser-Agent: escl-usb-bridge/" VERSION
                         "\r\nAccept: */*\r\nContent-Type: application/ipp\r\nContent-Length: %zu\r\n\r\n",
                         total_len);
    }

    struct usb_writer uw = { .l = &l, .timeout_ms = out_ms, .buf = uwbuf };
    size_t body_sent = 0;
    int client_err = 0;
    rc = uw_write(&uw, reqhdr, (size_t)reqhl);
    if (!rc) {
        if (send_chunked) {
            rc = uw_write_chunk(&uw, head, head_len);
            body_sent += head_len;
            while (!rc) {
                size_t got = 0;
                while (got < PRINT_CHUNK_COAL && cr->state != CR_EOF) {
                    ssize_t k = cr_read(cr, coal + got, PRINT_CHUNK_COAL - got);
                    if (k < 0) {
                        client_err = (int)k;
                        rc = client_err;
                        break;
                    }
                    if (k == 0) break;
                    got += (size_t)k;
                }
                if (rc) break;
                if (got > 0) {
                    rc = uw_write_chunk(&uw, coal, got);
                    body_sent += got;
                }
                if (!rc && cr->state == CR_EOF) {
                    rc = uw_write(&uw, "0\r\n\r\n", 5);
                    break;
                }
            }
        } else {
            rc = uw_write(&uw, head, head_len);
            body_sent += head_len;
            if (!chunked) {
                while (!rc && (long long)body_sent < clen) {
                    size_t want = (size_t)((long long)clen - (long long)body_sent);
                    if (want > USB_CHUNK) want = USB_CHUNK;
                    ssize_t k = recv(c->fd, io, want, 0);
                    if (k < 0 && errno == EINTR) continue;
                    if (k <= 0) {
                        client_err = -EIO;
                        rc = -EIO;
                        break;
                    }
                    rc = uw_write(&uw, io, (size_t)k);
                    body_sent += (size_t)k;
                }
            }
        }
    }
    if (!rc) rc = uw_finish(&uw);
    *in_bytes = body_sent;

    struct resp *r = calloc(1, sizeof *r);
    struct fwd f = { .cfd = -1, .buffer_body = 1 };
    if (!rc) {
        if (!r) {
            rc = -ENOMEM;
        } else {
            r->on_body = fwd_on_body;
            r->ctx = &f;
            rc = usb_read_resp(&l, r, is_doc ? FIRST_BYTE_PRINT_MS : FIRST_BYTE_MS, IDLE_MS, io);
        }
    }
    if (rc) l.failed = 1;
    lease_release(&l);
    if (need_serial) pthread_mutex_unlock(&print_upload_mu);

    int status = 0;
    if (client_err == -E2BIG) {
        status = 413;
        *sent = send_text(c->fd, 413, "Payload Too Large", "print job exceeds size limit\n", NULL);
    } else if (client_err == -EPROTO) {
        status = 400;
        *sent = send_text(c->fd, 400, "Bad Request", "malformed chunked IPP body\n", NULL);
    } else if (client_err) {
        logmsg(LOG_WARNING, "%s disconnected mid-IPP %s after %zu B on if%d", c->peer, ipp_op_name(op), body_sent, *ifnum);
        status = 0;
    } else if (rc) {
        logmsg(LOG_ERR, "IPP %s via if%d failed: %s", ipp_op_name(op), *ifnum, strerror(-rc));
        status = rc == -ETIMEDOUT ? 504 : 502;
        *sent = send_text(c->fd, status, status == 504 ? "Gateway Timeout" : "Bad Gateway",
                          "no valid IPP answer from the printer over USB\n", NULL);
    } else if (f.overflow) {
        status = 502;
        *sent = send_text(c->fd, 502, "Bad Gateway", "IPP response too large\n", NULL);
    } else {
        status = r->status ? r->status : 200;
        char rctype[128] = "application/ipp";
        hdr_value(r->hdr, "Content-Type", rctype, sizeof rctype);
        char *rewritten = NULL;
        size_t rlen = 0;
        if (status == 200 && f.blen >= 8 && !strncasecmp(rctype, "application/ipp", 15))
            rewritten = ipp_rewrite_uris(f.body, f.blen, host, &rlen);
        const char *outp = rewritten ? rewritten : (f.body ? f.body : "");
        size_t outl = rewritten ? rlen : f.blen;
        *sent = send_simple(c->fd, status, status == 200 ? "OK" : "Printer Response", rctype, outp, outl, NULL);
        free(rewritten);
    }

    free(f.body);
    free(r);
    free(head);
    free(io);
    free(uwbuf);
    free(coal);
    free(cr);
    return status;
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
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    if (getsockname(cfd, (struct sockaddr *)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET) {
            struct sockaddr_in *sa = (struct sockaddr_in *)&ss;
            char ip[INET_ADDRSTRLEN] = "127.0.0.1";
            inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof ip);
            snprintf(out, len, "%s:%u", ip, (unsigned)ntohs(sa->sin_port));
            return;
        }
        if (ss.ss_family == AF_INET6) {
            struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)&ss;
            char ip[INET6_ADDRSTRLEN] = "::1";
            inet_ntop(AF_INET6, &sa6->sin6_addr, ip, sizeof ip);
            snprintf(out, len, "[%s]:%u", ip, (unsigned)ntohs(sa6->sin6_port));
            return;
        }
    }
    snprintf(out, len, "127.0.0.1:%d", cfg.port);
}

static void handle(struct conn *c)
{
    long long t0 = now_ms();
    char *hbuf = malloc(REQ_HDR_MAX + 1), *body = NULL;
    char method[16] = "-", target[1024] = "-";
    const char *path = target;
    int status = 0, ifnum = -1, is_ipp_req = 0;
    unsigned ipp_op = 0;
    char doc_fmt[64] = "";
    size_t sent = 0, hl = 0, in_bytes = 0;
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
    if (!strncasecmp(target, "http://", 7) || !strncasecmp(target, "ipp://", 6)) {
        const char *s = strchr(target + (target[0] == 'i' || target[0] == 'I' ? 6 : 7), '/');
        path = s ? s : "/";
    }

    char v[256], host[256] = "", ctype[128] = "";
    int chunked = 0;
    long long clen = 0;
    if (!hdr_value(hbuf, "Transfer-Encoding", v, sizeof v)) {
        if (strcasestr(v, "chunked")) {
            chunked = 1;
        } else {
            status = 501;
            sent = send_text(c->fd, 501, "Not Implemented", "unsupported transfer encoding\n", NULL);
            goto done;
        }
    }
    if (!chunked && !hdr_value(hbuf, "Content-Length", v, sizeof v)) {
        char *end;
        clen = strtoll(v, &end, 10);
        if (end == v || clen < 0) {
            status = 400;
            sent = send_text(c->fd, 400, "Bad Request", "bad content-length\n", NULL);
            goto done;
        }
    }
    if (!hdr_value(hbuf, "Host", v, sizeof v)) sanitize(v, host, sizeof host, ".-:[]");
    if (!*host) local_host(c->fd, host, sizeof host);
    if (!hdr_value(hbuf, "Content-Type", v, sizeof v)) sanitize(v, ctype, sizeof ctype, "/+.;=- ");

    int is_get = !strcmp(method, "GET");
    int is_post = !strcmp(method, "POST");
    if (is_post && (!strcmp(path, "/ipp/print") || (!strcmp(path, "/") && !strncasecmp(ctype, "application/ipp", 15)))) {
        is_ipp_req = 1;
        status = handle_ipp(c, hbuf, hl, hdr_len, host, ctype, chunked, clen, &sent, &ifnum, &ipp_op,
                            doc_fmt, sizeof doc_fmt, &in_bytes);
        goto done;
    }

    if (chunked) {
        status = 501;
        sent = send_text(c->fd, 501, "Not Implemented", "chunked request bodies are only supported on /ipp/print\n", NULL);
        goto done;
    }
    if (clen > REQ_BODY_MAX) {
        status = 413;
        sent = send_text(c->fd, 413, "Payload Too Large", "request body too large\n", NULL);
        goto done;
    }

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

    if (is_get && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        status = serve_file(c->fd, "index.html", "text/html; charset=utf-8", &sent);
    } else if (!strncmp(path, "/eSCL/", 6) ||
               (is_get && (!strcmp(path, "/ipp/images/printer.png") || !strcmp(path, "/ipp/images/printer-large.png")))) {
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
        int routine;
        if (is_ipp_req) {
            routine = (ipp_op == 0x000b || ipp_op == 0x0009 || ipp_op == 0x000a) && status < 500;
        } else {
            routine = !strcmp(method, "GET") &&
                      (!strcmp(path, "/eSCL/ScannerStatus") || !strcmp(path, "/eSCL/ScannerCapabilities") ||
                       !strcmp(path, "/") || !strcmp(path, "/ipp/images/printer.png") ||
                       !strcmp(path, "/ipp/images/printer-large.png")) &&
                      status < 500;
        }
        int prio = status >= 500 && status != 503 ? LOG_WARNING : routine ? LOG_DEBUG : LOG_INFO;
        char via[16] = "";
        if (ifnum >= 0) snprintf(via, sizeof via, ", if%d", ifnum);
        if (is_ipp_req && ipp_op) {
            logmsg(prio, "%s POST /ipp/print [%s%s%s] -> %d (in %zu B, out %zu B, %lld ms%s)", c->peer,
                   ipp_op_name(ipp_op), *doc_fmt ? " " : "", doc_fmt, status, in_bytes, sent, dt, via);
        } else {
            logmsg(prio, "%s %s %s -> %d (%zu B, %lld ms%s)", c->peer, method, path, status, sent, dt, via);
        }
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

/* ------------------------------------------- unicast mDNS AirPrint helper */

/* Avahi 0.8 replies via multicast even when iOS sets the RFC 6762 QU (0x8001)
 * unicast-response bit, and many Wi-Fi routers drop downlink multicast frames
 * to sleeping iOS clients. This lightweight listener joins 224.0.0.251:5353
 * alongside Avahi (SO_REUSEADDR) and sends a compact pure-IPv4 AirPrint reply
 * via direct unicast UDP to the querying peer (never multicast, so it never
 * conflicts with Avahi). */

static int dns_put_u16(unsigned char *b, size_t cap, size_t *o, unsigned v)
{
    if (*o + 2 > cap) return -1;
    b[(*o)++] = (unsigned char)(v >> 8);
    b[(*o)++] = (unsigned char)(v & 0xff);
    return 0;
}

static int dns_put_u32(unsigned char *b, size_t cap, size_t *o, uint32_t v)
{
    if (*o + 4 > cap) return -1;
    b[(*o)++] = (unsigned char)(v >> 24);
    b[(*o)++] = (unsigned char)((v >> 16) & 0xff);
    b[(*o)++] = (unsigned char)((v >> 8) & 0xff);
    b[(*o)++] = (unsigned char)(v & 0xff);
    return 0;
}

static int dns_put_name(unsigned char *b, size_t cap, size_t *o, const char *const *labels, int n)
{
    for (int i = 0; i < n; i++) {
        size_t l = strlen(labels[i]);
        if (l == 0 || l > 63 || *o + 1 + l >= cap) return -1;
        b[(*o)++] = (unsigned char)l;
        memcpy(b + *o, labels[i], l);
        *o += l;
    }
    if (*o + 1 > cap) return -1;
    b[(*o)++] = 0;
    return 0;
}

static int dns_put_rr(unsigned char *b, size_t cap, size_t *o, const char *const *labels, int n,
                      unsigned rtype, unsigned rclass, uint32_t ttl, const void *rdata, size_t rdlen)
{
    if (dns_put_name(b, cap, o, labels, n) < 0) return -1;
    if (dns_put_u16(b, cap, o, rtype) < 0 || dns_put_u16(b, cap, o, rclass) < 0 ||
        dns_put_u32(b, cap, o, ttl) < 0 || dns_put_u16(b, cap, o, (unsigned)rdlen) < 0)
        return -1;
    if (*o + rdlen > cap) return -1;
    memcpy(b + *o, rdata, rdlen);
    *o += rdlen;
    return 0;
}

static int dns_decode_name(const unsigned char *buf, size_t len, size_t *off, char *out, size_t cap)
{
    size_t pos = *off, orig = 0, o = 0;
    int jumped = 0, jumps = 0;
    while (pos < len) {
        unsigned char ln = buf[pos];
        if (ln == 0) {
            pos++;
            break;
        }
        if ((ln & 0xc0) == 0xc0) {
            if (pos + 1 >= len || ++jumps > 16) return -1;
            size_t ptr = ((size_t)(ln & 0x3f) << 8) | buf[pos + 1];
            if (ptr >= len) return -1;
            if (!jumped) {
                orig = pos + 2;
                jumped = 1;
            }
            pos = ptr;
            continue;
        }
        pos++;
        if (pos + ln > len) return -1;
        if (o && o + 1 < cap) out[o++] = '.';
        for (size_t i = 0; i < ln && o + 1 < cap; i++)
            out[o++] = (char)tolower((unsigned char)buf[pos + i]);
        pos += ln;
    }
    out[o] = 0;
    *off = jumped ? orig : pos;
    return 0;
}

static size_t dns_build_airprint_resp(unsigned char *b, size_t cap, unsigned tid, uint32_t ipv4_net)
{
    const char *svc_name = cfg.mdns_name;
    const char *model = cfg.mdns_model && *cfg.mdns_model ? cfg.mdns_model : "HP LaserJet MFP M427fdw";
    const char *host_lbls[] = { "escl-usb-airprint", "local" };
    const char *svc_lbls[] = { svc_name, "_ipp", "_tcp", "local" };
    const char *uni_lbls[] = { "_universal", "_sub", "_ipp", "_tcp", "local" };
    const char *ipp_lbls[] = { "_ipp", "_tcp", "local" };
    int port = (cfg.ipp_port > 0) ? cfg.ipp_port : cfg.port;

    unsigned char ptr_rd[256], srv_rd[256], txt_rd[512];
    size_t ptr_l = 0, srv_l = 0, txt_l = 0;
    if (dns_put_name(ptr_rd, sizeof ptr_rd, &ptr_l, svc_lbls, 4) < 0) return 0;

    if (dns_put_u16(srv_rd, sizeof srv_rd, &srv_l, 0) < 0 ||
        dns_put_u16(srv_rd, sizeof srv_rd, &srv_l, 0) < 0 ||
        dns_put_u16(srv_rd, sizeof srv_rd, &srv_l, (unsigned)port) < 0 ||
        dns_put_name(srv_rd, sizeof srv_rd, &srv_l, host_lbls, 2) < 0)
        return 0;

    char kv[18][160];
    int nkv = 0;
    snprintf(kv[nkv++], sizeof kv[0], "txtvers=1");
    snprintf(kv[nkv++], sizeof kv[0], "qtotal=1");
    snprintf(kv[nkv++], sizeof kv[0], "rp=ipp/print");
    snprintf(kv[nkv++], sizeof kv[0], "ty=%s", model);
    snprintf(kv[nkv++], sizeof kv[0], "product=(%s)", model);
    snprintf(kv[nkv++], sizeof kv[0], "priority=50");
    if (cfg.mdns_uuid && *cfg.mdns_uuid) snprintf(kv[nkv++], sizeof kv[0], "UUID=%s", cfg.mdns_uuid);
    snprintf(kv[nkv++], sizeof kv[0], "pdl=application/pdf,image/urf,application/PCLm,image/jpeg");
    snprintf(kv[nkv++], sizeof kv[0], "URF=V1.4,CP99,W8,OB10,PQ3-4-5,DM1,IS1,MT1-2-3-5,RS600");
    snprintf(kv[nkv++], sizeof kv[0], "Color=F");
    snprintf(kv[nkv++], sizeof kv[0], "Duplex=T");
    snprintf(kv[nkv++], sizeof kv[0], "Copies=T");
    snprintf(kv[nkv++], sizeof kv[0], "Transparent=T");
    snprintf(kv[nkv++], sizeof kv[0], "Binary=T");
    snprintf(kv[nkv++], sizeof kv[0], "air=none");
    snprintf(kv[nkv++], sizeof kv[0], "adminurl=http://%s:%d/", cfg.listen_addr, cfg.port);

    for (int i = 0; i < nkv; i++) {
        size_t l = strlen(kv[i]);
        if (l > 255 || txt_l + 1 + l > sizeof txt_rd) return 0;
        txt_rd[txt_l++] = (unsigned char)l;
        memcpy(txt_rd + txt_l, kv[i], l);
        txt_l += l;
    }

    size_t o = 0;
    if (dns_put_u16(b, cap, &o, tid) < 0 || dns_put_u16(b, cap, &o, 0x8400) < 0 ||
        dns_put_u16(b, cap, &o, 0) < 0 || dns_put_u16(b, cap, &o, 2) < 0 ||
        dns_put_u16(b, cap, &o, 0) < 0 || dns_put_u16(b, cap, &o, 3) < 0)
        return 0;
    if (dns_put_rr(b, cap, &o, uni_lbls, 5, 12, 0x0001, 120, ptr_rd, ptr_l) < 0 ||
        dns_put_rr(b, cap, &o, ipp_lbls, 3, 12, 0x0001, 120, ptr_rd, ptr_l) < 0 ||
        dns_put_rr(b, cap, &o, svc_lbls, 4, 33, 0x8001, 120, srv_rd, srv_l) < 0 ||
        dns_put_rr(b, cap, &o, svc_lbls, 4, 16, 0x8001, 120, txt_rd, txt_l) < 0 ||
        dns_put_rr(b, cap, &o, host_lbls, 2, 1, 0x8001, 120, &ipv4_net, 4) < 0)
        return 0;
    return o;
}

static int dns_should_reply(const unsigned char *pkt, size_t len, unsigned *out_tid)
{
    if (len < 12) return 0;
    unsigned tid = ((unsigned)pkt[0] << 8) | pkt[1];
    unsigned flags = ((unsigned)pkt[2] << 8) | pkt[3];
    unsigned qd = ((unsigned)pkt[4] << 8) | pkt[5];
    unsigned an = ((unsigned)pkt[6] << 8) | pkt[7];
    if ((flags & 0x8000) || qd == 0 || qd > 64) return 0; /* not a query */

    char want_svc[256];
    snprintf(want_svc, sizeof want_svc, "%s._ipp._tcp.local", cfg.mdns_name);
    for (char *p = want_svc; *p; p++) *p = (char)tolower((unsigned char)*p);

    size_t off = 12;
    int matched = 0, ptr_only = 1;
    for (unsigned i = 0; i < qd; i++) {
        char nm[256];
        if (dns_decode_name(pkt, len, &off, nm, sizeof nm) < 0 || off + 4 > len) return 0;
        unsigned qt = ((unsigned)pkt[off] << 8) | pkt[off + 1];
        off += 4;
        if (!strcmp(nm, "_universal._sub._ipp._tcp.local") ||
            !strcmp(nm, "_ipp._tcp.local") ||
            !strcmp(nm, "_print._sub._ipp._tcp.local")) {
            if (qt == 12 || qt == 255) matched = 1;
        } else if (!strcmp(nm, want_svc) || !strcmp(nm, "escl-usb-airprint.local")) {
            matched = 1;
            ptr_only = 0;
        }
    }
    if (!matched) return 0;

    /* RFC 6762 known-answer suppression: if the peer already cached our PTR with TTL >= 60s, skip. */
    if (ptr_only && an > 0 && an <= 64) {
        for (unsigned i = 0; i < an; i++) {
            char nm[256], tgt[256];
            if (dns_decode_name(pkt, len, &off, nm, sizeof nm) < 0 || off + 10 > len) break;
            unsigned rt = ((unsigned)pkt[off] << 8) | pkt[off + 1];
            uint32_t ttl = ((uint32_t)pkt[off + 4] << 24) | ((uint32_t)pkt[off + 5] << 16) |
                           ((uint32_t)pkt[off + 6] << 8) | pkt[off + 7];
            unsigned rl = ((unsigned)pkt[off + 8] << 8) | pkt[off + 9];
            off += 10;
            if (off + rl > len) break;
            size_t roff = off;
            if (rt == 12 && ttl >= 60 && dns_decode_name(pkt, len, &roff, tgt, sizeof tgt) == 0 &&
                !strcmp(tgt, want_svc))
                return 0;
            off += rl;
        }
    }
    *out_tid = tid;
    return 1;
}

static void *mdns_main(void *arg)
{
    (void)arg;
    struct in_addr self_ip;
    if (inet_pton(AF_INET, cfg.listen_addr, &self_ip) != 1 || self_ip.s_addr == htonl(INADDR_ANY)) {
        logmsg(LOG_WARNING, "mdns unicast helper skipped: listen_addr '%s' is not a specific IPv4", cfg.listen_addr);
        return NULL;
    }
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in bind_sa = { .sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&bind_sa, sizeof bind_sa) < 0) {
        logmsg(LOG_WARNING, "mdns unicast helper bind :5353 failed: %s", strerror(errno));
        close(fd);
        return NULL;
    }
    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
    mreq.imr_interface = self_ip;
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) < 0) {
        logmsg(LOG_WARNING, "mdns unicast helper join 224.0.0.251 failed: %s", strerror(errno));
        close(fd);
        return NULL;
    }
    logmsg(LOG_INFO, "mdns unicast AirPrint responder active for '%s' -> %s:%d", cfg.mdns_name, cfg.listen_addr,
           (cfg.ipp_port > 0) ? cfg.ipp_port : cfg.port);

    unsigned char inbuf[4096], outbuf[1200];
    uint32_t last_peer = 0;
    long long last_reply = 0;
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(fd, inbuf, sizeof inbuf, 0, (struct sockaddr *)&from, &fl);
        if (n <= 0) {
            if (n < 0 && errno != EINTR) usleep(100000);
            continue;
        }
        if (from.sin_addr.s_addr == self_ip.s_addr) continue;
        if ((ntohl(from.sin_addr.s_addr) >> 24) == 127) continue;
        unsigned tid = 0;
        if (!dns_should_reply(inbuf, (size_t)n, &tid)) continue;
        long long t = now_ms();
        if (from.sin_addr.s_addr == last_peer && t - last_reply < 200) continue;
        size_t rlen = dns_build_airprint_resp(outbuf, sizeof outbuf, tid, self_ip.s_addr);
        if (rlen > 0) {
            sendto(fd, outbuf, rlen, 0, (struct sockaddr *)&from, fl);
            last_peer = from.sin_addr.s_addr;
            last_reply = t;
            char peer[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &from.sin_addr, peer, sizeof peer);
            logmsg(LOG_DEBUG, "mdns unicast AirPrint reply -> %s:%u (%zu B)", peer, (unsigned)ntohs(from.sin_port), rlen);
        }
    }
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "escl-usb-bridge " VERSION "\n"
            "usage: %s [-l addr] [-p port] [-I ipp_port] [-6 dev] [-w webdir] [-u vid:pid] [-M name] [-m model] [-U uuid] [-N] [-d] [-s]\n"
            "  -l addr      IPv4 address to listen on (default 0.0.0.0)\n"
            "  -p port      primary TCP port for web/eSCL/IPP (default 8090)\n"
            "  -I ipp_port  extra TCP port for standard IPP/AirPrint (default 631, 0 = off)\n"
            "  -6 dev       also listen on IPv6 scoped to this interface (e.g. eth1)\n"
            "  -w webdir    directory holding index.html (default /usr/share/escl-usb-bridge)\n"
            "  -u vid:pid   only use this USB device (hex), e.g. 03f0:5a2a\n"
            "  -M name      enable unicast mDNS AirPrint responder with this printer name\n"
            "  -m model     printer model string for unicast mDNS TXT\n"
            "  -U uuid      printer UUID for unicast mDNS TXT\n"
            "  -N           disable /ipp/print forwarding (scanner only)\n"
            "  -d           debug logging\n"
            "  -s           also log to stderr\n",
            prog);
}

static int listen_v4(const char *addr, int port)
{
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (inet_pton(AF_INET, addr, &sa.sin_addr) != 1) return -1;
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(s, 16) < 0) {
        close(s);
        return -1;
    }
    return s;
}

static int listen_v6(const char *dev, int port)
{
    struct sockaddr_in6 sa6 = { .sin6_family = AF_INET6, .sin6_port = htons((uint16_t)port), .sin6_addr = in6addr_any };
    int s = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
    if (dev && *dev && setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, dev, (socklen_t)(strlen(dev) + 1)) < 0) {
        close(s);
        return -1;
    }
    if (bind(s, (struct sockaddr *)&sa6, sizeof sa6) < 0 || listen(s, 16) < 0) {
        close(s);
        return -1;
    }
    return s;
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "l:p:I:6:w:u:M:m:U:NdsVh")) != -1) {
        switch (opt) {
        case 'l': cfg.listen_addr = optarg; break;
        case 'p': cfg.port = atoi(optarg); break;
        case 'I': cfg.ipp_port = atoi(optarg); break;
        case '6': cfg.ipv6_dev = optarg; break;
        case 'w': cfg.webdir = optarg; break;
        case 'u':
            if (sscanf(optarg, "%x:%x", &cfg.vid, &cfg.pid) != 2) {
                usage(argv[0]);
                return 2;
            }
            cfg.match_id = 1;
            break;
        case 'M': cfg.mdns_name = optarg; break;
        case 'm': cfg.mdns_model = optarg; break;
        case 'U': cfg.mdns_uuid = optarg; break;
        case 'N': cfg.ipp_enabled = 0; break;
        case 'd': cfg.debug = 1; break;
        case 's': cfg.log_stderr = 1; break;
        case 'V': puts(VERSION); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    openlog("escl-usb-bridge", LOG_PID | (cfg.log_stderr ? LOG_PERROR : 0), LOG_DAEMON);
    signal(SIGPIPE, SIG_IGN);

    if (cfg.port <= 0 || cfg.port > 65535 || cfg.ipp_port < 0 || cfg.ipp_port > 65535) {
        usage(argv[0]);
        return 2;
    }
    struct pollfd pfds[4];
    int nfds = 0;
    int s_main = listen_v4(cfg.listen_addr, cfg.port);
    if (s_main < 0) {
        logmsg(LOG_ERR, "cannot listen on %s:%d: %s", cfg.listen_addr, cfg.port, strerror(errno));
        return 1;
    }
    pfds[nfds++] = (struct pollfd){ .fd = s_main, .events = POLLIN };

    char extra_info[128] = "";
    size_t eo = 0;
    if (cfg.ipp_enabled && cfg.ipp_port > 0 && cfg.ipp_port != cfg.port) {
        int s_ipp = listen_v4(cfg.listen_addr, cfg.ipp_port);
        if (s_ipp >= 0) {
            pfds[nfds++] = (struct pollfd){ .fd = s_ipp, .events = POLLIN };
            eo += (size_t)snprintf(extra_info + eo, sizeof extra_info - eo, ", %s:%d", cfg.listen_addr, cfg.ipp_port);
        } else {
            logmsg(LOG_WARNING, "cannot listen on IPP port %s:%d: %s", cfg.listen_addr, cfg.ipp_port, strerror(errno));
        }
    }
    if (cfg.ipv6_dev && *cfg.ipv6_dev) {
        int ports[2] = { cfg.port, (cfg.ipp_enabled && cfg.ipp_port > 0 && cfg.ipp_port != cfg.port) ? cfg.ipp_port : 0 };
        for (int i = 0; i < 2; i++) {
            if (!ports[i]) continue;
            int s6 = listen_v6(cfg.ipv6_dev, ports[i]);
            if (s6 >= 0) {
                pfds[nfds++] = (struct pollfd){ .fd = s6, .events = POLLIN };
                eo += (size_t)snprintf(extra_info + eo, sizeof extra_info - eo, ", [::%%%s]:%d", cfg.ipv6_dev, ports[i]);
            } else {
                logmsg(LOG_WARNING, "cannot listen on IPv6 %s:%d: %s", cfg.ipv6_dev, ports[i], strerror(errno));
            }
        }
    }

    struct usbdev d;
    if (discover(&d) == 0) {
        char list[256] = "";
        size_t o = 0;
        for (int i = 0; i < d.nch && o < sizeof list - 32; i++)
            o += (size_t)snprintf(list + o, sizeof list - o, "%sif%d(0x%02x/0x%02x)", i ? " " : "", d.ch[i].ifnum,
                                  d.ch[i].ep_out, d.ch[i].ep_in);
        logmsg(LOG_INFO, "v" VERSION " listening on %s:%d%s; printer %04x:%04x at %s, channels %s", cfg.listen_addr,
               cfg.port, extra_info, d.vid, d.pid, d.devnode, list);
    } else {
        logmsg(LOG_WARNING, "v" VERSION " listening on %s:%d%s; printer not found yet (will look again per request)",
               cfg.listen_addr, cfg.port, extra_info);
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);

    if (cfg.ipp_enabled && cfg.mdns_name && *cfg.mdns_name) {
        pthread_t mth;
        pthread_create(&mth, &attr, mdns_main, NULL);
    }

    for (;;) {
        int pr = poll(pfds, (nfds_t)nfds, -1);
        if (pr < 0) {
            if (errno != EINTR) usleep(100000);
            continue;
        }
        for (int i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct sockaddr_storage peer;
            socklen_t pl = sizeof peer;
            int fd = accept4(pfds[i].fd, (struct sockaddr *)&peer, &pl, SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno != EINTR && errno != EAGAIN) logmsg(LOG_ERR, "accept: %s", strerror(errno));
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
            if (peer.ss_family == AF_INET)
                inet_ntop(AF_INET, &((struct sockaddr_in *)&peer)->sin_addr, c->peer, sizeof c->peer);
            else if (peer.ss_family == AF_INET6)
                inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&peer)->sin6_addr, c->peer, sizeof c->peer);
            else
                snprintf(c->peer, sizeof c->peer, "?");
            if (pthread_create(&th, &attr, conn_main, c)) {
                close(fd);
                free(c);
                __atomic_sub_fetch(&active_conns, 1, __ATOMIC_SEQ_CST);
            }
        }
    }
}
