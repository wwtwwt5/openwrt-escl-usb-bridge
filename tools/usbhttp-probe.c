/*
 * usbhttp-probe: send one HTTP GET over an HP vendor HTTP-over-USB interface
 * (LEDM / IPP) and print the raw reply. Read-only probe.
 *
 * - Finds the device by VID:PID through sysfs (device number may change).
 * - Refuses to touch an interface that has a kernel driver bound (never
 *   detaches usblp or anything else), so printing on interface 1 is untouched.
 * - Claims only the given interface, releases it before exit.
 *
 * usage: [PROBE_CTYPE=type] usbhttp-probe <iface> <ep_out_hex> <ep_in_hex> <path> [first_timeout_ms] [METHOD] [bodyfile|-] [outfile]
 *        with outfile: response headers go to stdout, the (de-chunked) body to outfile
 * build: zig cc -target aarch64-linux-musl -static -Os -o usbhttp-probe usbhttp-probe.c
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/usbdevice_fs.h>

#define VID 0x03f0
#define PID 0x5a2a
#define BUF_MAX (32 * 1024 * 1024)
#define CHUNK 16384

static int read_hex_file(const char *dir, const char *name, unsigned *out)
{
    char p[512];
    snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/%s", dir, name);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    int ok = fscanf(f, "%x", out) == 1;
    fclose(f);
    return ok ? 0 : -1;
}

static int read_dec_file(const char *dir, const char *name, unsigned *out)
{
    char p[512];
    snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/%s", dir, name);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    int ok = fscanf(f, "%u", out) == 1;
    fclose(f);
    return ok ? 0 : -1;
}

static int find_device(char *path, size_t len)
{
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return -1;
    struct dirent *e;
    int found = -1;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;
        unsigned v, p, bus, dev;
        if (read_hex_file(e->d_name, "idVendor", &v) || read_hex_file(e->d_name, "idProduct", &p))
            continue;
        if (v != VID || p != PID) continue;
        if (read_dec_file(e->d_name, "busnum", &bus) || read_dec_file(e->d_name, "devnum", &dev))
            continue;
        snprintf(path, len, "/dev/bus/usb/%03u/%03u", bus, dev);
        found = 0;
        break;
    }
    closedir(d);
    return found;
}

static int bulk(int fd, unsigned ep, void *data, unsigned len, unsigned timeout)
{
    struct usbdevfs_bulktransfer bt = { .ep = ep, .len = len, .timeout = timeout, .data = data };
    return ioctl(fd, USBDEVFS_BULK, &bt);
}

/* Returns 1 when buf holds a complete HTTP response. */
static int response_complete(const char *buf, size_t n)
{
    const char *hdr_end = NULL;
    for (size_t i = 0; i + 3 < n; i++)
        if (!memcmp(buf + i, "\r\n\r\n", 4)) { hdr_end = buf + i + 4; break; }
    if (!hdr_end) return 0;
    size_t hlen = (size_t)(hdr_end - buf);
    /* scan headers (case-insensitive) */
    long clen = -1;
    int chunked = 0;
    const char *line = buf;
    while (line < hdr_end) {
        const char *eol = memchr(line, '\n', (size_t)(hdr_end - line));
        if (!eol) break;
        if (!strncasecmp(line, "Content-Length:", 15)) clen = strtol(line + 15, NULL, 10);
        if (!strncasecmp(line, "Transfer-Encoding:", 18)) {
            for (const char *q = line + 18; q + 7 <= eol; q++)
                if (!strncasecmp(q, "chunked", 7)) chunked = 1;
        }
        line = eol + 1;
    }
    if (chunked) return n >= hlen + 5 && !memcmp(buf + n - 5, "0\r\n\r\n", 5);
    if (clen >= 0) return n >= hlen + (size_t)clen;
    /* 1xx/204/304 or no body indicator: treat headers-only as complete */
    return !strncmp(buf, "HTTP/1.1 204", 12) || !strncmp(buf, "HTTP/1.1 304", 12);
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s <iface> <ep_out_hex> <ep_in_hex> <path> [first_timeout_ms]\n", argv[0]);
        return 2;
    }
    unsigned iface = (unsigned)strtoul(argv[1], NULL, 0);
    unsigned ep_out = (unsigned)strtoul(argv[2], NULL, 16);
    unsigned ep_in = (unsigned)strtoul(argv[3], NULL, 16);
    const char *req_path = argv[4];
    unsigned first_to = argc > 5 ? (unsigned)strtoul(argv[5], NULL, 0) : 5000;
    const char *method = argc > 6 ? argv[6] : "GET";
    static char body[65536];
    size_t body_len = 0;
    if (argc > 7 && strcmp(argv[7], "-")) {
        FILE *bf = fopen(argv[7], "rb");
        if (!bf) { perror("body"); return 2; }
        body_len = fread(body, 1, sizeof body, bf);
        fclose(bf);
    }

    char dev[64];
    if (find_device(dev, sizeof dev)) { fprintf(stderr, "device %04x:%04x not found\n", VID, PID); return 1; }
    fprintf(stderr, "[probe] device %s iface %u out 0x%02x in 0x%02x %s %s\n", dev, iface, ep_out, ep_in, method, req_path);

    int fd = open(dev, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }

    struct usbdevfs_getdriver gd = { .interface = iface };
    if (ioctl(fd, USBDEVFS_GETDRIVER, &gd) == 0) {
        fprintf(stderr, "[probe] interface %u is bound to kernel driver '%s'; refusing to touch it\n", iface, gd.driver);
        close(fd);
        return 1;
    }

    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) { perror("claim"); close(fd); return 1; }

    static char buf[BUF_MAX];
    int rc = 1;

    /* drain stale data left by a previous client */
    size_t drained = 0;
    for (;;) {
        int r = bulk(fd, ep_in, buf, CHUNK, 200);
        if (r <= 0) break;
        drained += (size_t)r;
    }
    if (drained) fprintf(stderr, "[probe] drained %zu stale bytes\n", drained);

    static char req[65536 + 1024];
    int rl;
    const char *ctype = getenv("PROBE_CTYPE"); /* e.g. application/ipp for /ipp/print */
    if (body_len)
        rl = snprintf(req, 1024,
                      "%s %s HTTP/1.1\r\nHost: localhost\r\nUser-Agent: usbhttp-probe\r\nAccept: */*\r\n"
                      "Content-Type: %s\r\nContent-Length: %zu\r\n\r\n",
                      method, req_path, ctype && *ctype ? ctype : "text/xml", body_len);
    else
        rl = snprintf(req, 1024,
                      "%s %s HTTP/1.1\r\nHost: localhost\r\nUser-Agent: usbhttp-probe\r\nAccept: */*\r\n\r\n",
                      method, req_path);
    memcpy(req + rl, body, body_len);
    rl += (int)body_len;
    int w = bulk(fd, ep_out, req, (unsigned)rl, 3000);
    if (w != rl) { fprintf(stderr, "[probe] write failed: %d (%s)\n", w, strerror(errno)); goto out; }
    /* a transfer that is an exact multiple of the packet size needs a zero-length packet */
    if (rl % 512 == 0) bulk(fd, ep_out, req, 0, 1000);

    size_t n = 0;
    unsigned to = first_to;
    for (;;) {
        if (n + CHUNK > BUF_MAX) { fprintf(stderr, "[probe] buffer full\n"); break; }
        int r = bulk(fd, ep_in, buf + n, CHUNK, to);
        if (r < 0) {
            if (errno != ETIMEDOUT) fprintf(stderr, "[probe] read error: %s\n", strerror(errno));
            break;
        }
        n += (size_t)r;
        if (response_complete(buf, n)) break;
        to = 15000; /* page data is streamed while the ADF is still scanning */
    }
    fprintf(stderr, "[probe] received %zu bytes%s\n", n, response_complete(buf, n) ? " (complete)" : "");
    if (argc > 8 && n) {
        /* headers to stdout, decoded body to the given file */
        size_t hlen = 0;
        for (size_t i = 0; i + 3 < n; i++)
            if (!memcmp(buf + i, "\r\n\r\n", 4)) { hlen = i + 4; break; }
        fwrite(buf, 1, hlen ? hlen : n, stdout);
        FILE *of = fopen(argv[8], "wb");
        if (!of) { perror("outfile"); goto out; }
        int chunked = 0;
        for (size_t i = 0; hlen && i + 26 < hlen; i++)
            if (!strncasecmp(buf + i, "Transfer-Encoding: chunked", 26)) chunked = 1;
        size_t body = 0;
        if (!chunked) {
            if (hlen) body = fwrite(buf + hlen, 1, n - hlen, of);
        } else {
            size_t pos = hlen;
            while (pos < n) {
                char *end;
                unsigned long sz = strtoul(buf + pos, &end, 16);
                char *crlf = memchr(buf + pos, '\n', n - pos);
                if (!crlf || sz == 0) break;
                pos = (size_t)(crlf - buf) + 1;
                if (pos + sz > n) sz = n - pos;
                body += fwrite(buf + pos, 1, sz, of);
                pos += sz + 2; /* skip trailing CRLF */
            }
        }
        fclose(of);
        fprintf(stderr, "[probe] body %zu bytes -> %s%s\n", body, argv[8], chunked ? " (de-chunked)" : "");
    } else {
        fwrite(buf, 1, n, stdout);
    }
    rc = n ? 0 : 3;

out:
    ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    close(fd);
    return rc;
}
