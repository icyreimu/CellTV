/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* HTTP/1.1 client over sockets, with TLS from mbedTLS. The PS3's own HTTPS library is too old for
 * many of today's servers, which is why it is not used. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>
#ifdef __PPU__
#include <net/net.h>
#include <net/poll.h>
#include <net/socket.h>
#include <net/netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <netdb.h>
int closesocket(int socket);
#else
#include <poll.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#define closesocket close
#endif
#include "mbedtls/ssl.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"
#include "celltv.h"

#define USER_AGENT APP_NAME "/" APP_VERSION
#define TIMEOUT_US (15 * 1000000LL)
#define BUFSZ 32768

int net_insecure;
volatile int net_last_status;

struct Http {
    int strict;                       /* https only, certificate always checked */
    int fd, tls, status, seekable, chunked, chunk_done, first_chunk;
    int64_t size, remain, chunk;      /* remain: -1 = until the connection closes */
    volatile int *abort_flag;
    char *url;
    mbedtls_ssl_context ssl;
    unsigned char buf[BUFSZ];
    int bpos, blen;
};

static mbedtls_ctr_drbg_context g_rng;
static mbedtls_ssl_config g_conf_strict, g_conf_loose;
static mbedtls_x509_crt g_ca;
static Mutex *g_lock, *g_dns;
static int g_ca_ok, g_tls_ok;

static int entropy(void *c, unsigned char *b, size_t n) { return plat_random(b, n) ? -1 : 0; }
static int rng(void *c, unsigned char *b, size_t n)
{
    int r;
    mutex_lock(g_lock);
    r = mbedtls_ctr_drbg_random(&g_rng, b, n);
    mutex_unlock(g_lock);
    return r;
}

static int conf_init(mbedtls_ssl_config *c, int verify)
{
    mbedtls_ssl_config_init(c);
    if (mbedtls_ssl_config_defaults(c, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT))
        return -1;
    mbedtls_ssl_conf_rng(c, rng, NULL);
    mbedtls_ssl_conf_ca_chain(c, &g_ca, NULL);
    mbedtls_ssl_conf_authmode(c, verify ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_NONE);
    return 0;
}

int net_init(void)
{
    extern const unsigned char cacert_pem[]; extern const unsigned int cacert_pem_size;
    int r;
    unsigned char *pem;
    g_lock = mutex_new(); g_dns = mutex_new();
    mbedtls_ctr_drbg_init(&g_rng);
    if (mbedtls_ctr_drbg_seed(&g_rng, entropy, NULL, NULL, 0)) { LOG("net: no random numbers"); return -1; }
    mbedtls_x509_crt_init(&g_ca);
    pem = malloc(cacert_pem_size + 1);
    if (!pem) return -1;
    memcpy(pem, cacert_pem, cacert_pem_size); pem[cacert_pem_size] = 0;
    r = mbedtls_x509_crt_parse(&g_ca, pem, cacert_pem_size + 1);
    free(pem);
    g_ca_ok = r >= 0;
    LOG("net: certificates: %d", r);
    g_tls_ok = !conf_init(&g_conf_strict, 1) && !conf_init(&g_conf_loose, 0);
    return g_tls_ok ? 0 : -1;
}

static int aborted(Http *h) { return h->abort_flag && *h->abort_flag; }

/* waits for the socket in short steps so that Back always works */
static int wait_io(Http *h, int wr)
{
    int64_t end = now_us() + TIMEOUT_US;
    while (!aborted(h)) {
        struct pollfd p;
        int r;
        memset(&p, 0, sizeof p);
        p.fd = h->fd; p.events = wr ? POLLOUT : POLLIN;
        r = poll(&p, 1, 100);
        if (r > 0) return 0;
        if (r < 0 && errno != EINTR && errno != EAGAIN) return -1;
        if (now_us() > end) return -2;
    }
    return -3;
}

static int is_again(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == EINPROGRESS; }
static int bio_send(void *c, const unsigned char *b, size_t n)
{
    int r = send(((Http *)c)->fd, b, n, 0);
    return r < 0 ? (is_again() ? MBEDTLS_ERR_SSL_WANT_WRITE : -1) : r;
}
static int bio_recv(void *c, unsigned char *b, size_t n)
{
    int r = recv(((Http *)c)->fd, b, n, 0);
    return r < 0 ? (is_again() ? MBEDTLS_ERR_SSL_WANT_READ : -1) : r;
}

static int raw_read(Http *h, unsigned char *b, int n)
{
    for (;;) {
        int r;
        if (aborted(h)) return -1;
        if (h->tls) {
            r = mbedtls_ssl_read(&h->ssl, b, n);
            if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
            if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) return r;
        } else {
            r = recv(h->fd, b, n, 0);
            if (r >= 0) return r;
            if (!is_again()) return -1;
        }
        if (wait_io(h, h->tls && r == MBEDTLS_ERR_SSL_WANT_WRITE)) return -1;
    }
}

static int raw_write(Http *h, const char *b, int n)
{
    int at = 0;
    while (at < n) {
        int r;
        if (h->tls) {
            r = mbedtls_ssl_write(&h->ssl, (const unsigned char *)b + at, n - at);
            if (r > 0) { at += r; continue; }
            if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) return -1;
        } else {
            r = send(h->fd, b + at, n - at, 0);
            if (r > 0) { at += r; continue; }
            if (r < 0 && !is_again()) return -1;
        }
        if (wait_io(h, !h->tls || r == MBEDTLS_ERR_SSL_WANT_WRITE)) return -1;
    }
    return 0;
}

static int fill(Http *h)
{
    int r = raw_read(h, h->buf, BUFSZ);
    h->bpos = 0; h->blen = r > 0 ? r : 0;
    return r;
}

static int read_line(Http *h, char *out, int osz)
{
    int n = 0;
    for (;;) {
        char c;
        if (h->bpos >= h->blen && fill(h) <= 0) return -1;
        c = h->buf[h->bpos++];
        if (c == '\n') break;
        if (n < osz - 1) out[n++] = c;
    }
    if (n && out[n - 1] == '\r') n--;
    out[n] = 0;
    return n;
}

static int tcp_connect(Http *h, const char *host, int port, char *err, size_t esz)
{
    struct sockaddr_in sa;
    struct hostent *he;
    int on = 1, e = 0, r, buf = 256 * 1024;
    socklen_t el = sizeof e;

    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    mutex_lock(g_dns);
    he = gethostbyname(host);
    if (he && he->h_addr_list[0]) memcpy(&sa.sin_addr, he->h_addr_list[0], 4);
    else he = NULL;
    mutex_unlock(g_dns);
    if (!he) { snprintf(err, esz, "Server \"%.80s\" not found. Check the address and your connection.", host); return -1; }

    h->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (h->fd < 0) { snprintf(err, esz, "The PS3 is not connected to a network."); h->fd = -1; return -1; }
#ifdef __PPU__
    setsockopt(h->fd, SOL_SOCKET, SO_NBIO, &on, sizeof on);
#else
    (void)on; fcntl(h->fd, F_SETFL, O_NONBLOCK);
#endif
    setsockopt(h->fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    r = connect(h->fd, (struct sockaddr *)&sa, sizeof sa);
    if (r < 0 && !is_again()) goto refused;
    if (r < 0) {
        r = wait_io(h, 1);
        if (r == -2) { snprintf(err, esz, "\"%.80s\" did not answer in time.", host); return -1; }
        if (r) goto refused;
        getsockopt(h->fd, SOL_SOCKET, SO_ERROR, &e, &el);
        if (e) goto refused;
    }
    return 0;
refused:
    snprintf(err, esz, "Could not connect to \"%.80s\".", host);
    return -1;
}

static int tls_start(Http *h, const char *host, char *err, size_t esz)
{
    int r;
    if (!g_tls_ok) { snprintf(err, esz, "Secure connections (https) are not available on this console."); return -1; }
    mbedtls_ssl_init(&h->ssl);
    h->tls = 1;
    if (mbedtls_ssl_setup(&h->ssl, net_insecure && !h->strict ? &g_conf_loose : &g_conf_strict) ||
        mbedtls_ssl_set_hostname(&h->ssl, host)) { snprintf(err, esz, "Out of memory."); return -1; }
    mbedtls_ssl_set_bio(&h->ssl, h, bio_send, bio_recv, NULL);
    while ((r = mbedtls_ssl_handshake(&h->ssl)) != 0) {
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            uint32_t f = mbedtls_ssl_get_verify_result(&h->ssl);
            LOG("tls: %s: -0x%x flags 0x%x", host, -r, (unsigned)f);
            if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED && (f & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE)))
                snprintf(err, esz, "The certificate of \"%.80s\" looks out of date. Check the date and time on your PS3.", host);
            else if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED)
                snprintf(err, esz, "The certificate of \"%.80s\" is not trusted.", host);
            else snprintf(err, esz, "Secure connection to \"%.80s\" failed (-0x%x).", host, -r);
            return -1;
        }
        if (wait_io(h, r == MBEDTLS_ERR_SSL_WANT_WRITE)) { snprintf(err, esz, "\"%.80s\" did not answer in time.", host); return -1; }
    }
    return 0;
}

static int hex(int c) { return isdigit(c) ? c - '0' : isxdigit(c) ? (tolower(c) - 'a' + 10) : -1; }

static void b64(char *o, const char *s)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = strlen(s), i;
    for (i = 0; i < n; i += 3) {
        unsigned v = (unsigned char)s[i] << 16 | (i + 1 < n ? (unsigned char)s[i + 1] << 8 : 0) | (i + 2 < n ? (unsigned char)s[i + 2] : 0);
        *o++ = t[v >> 18]; *o++ = t[v >> 12 & 63];
        *o++ = i + 1 < n ? t[v >> 6 & 63] : '='; *o++ = i + 2 < n ? t[v & 63] : '=';
    }
    *o = 0;
}

typedef struct { int tls, port; char host[256], auth[512]; const char *path; } Url;
static int parse_url(const char *u, Url *o)
{
    const char *p, *e, *at, *c;
    size_t n;
    memset(o, 0, sizeof *o);
    if (!strncasecmp(u, "http://", 7)) { p = u + 7; o->port = 80; }
    else if (!strncasecmp(u, "https://", 8)) { p = u + 8; o->port = 443; o->tls = 1; }
    else return -1;
    e = p + strcspn(p, "/?#");
    for (at = NULL, c = p; c < e; c++) if (*c == '@') at = c;
    if (at) {
        char tmp[256]; size_t i = 0;
        for (c = p; c < at && i < sizeof tmp - 1; c++) {
            if (*c == '%' && c + 2 < at && hex(c[1]) >= 0 && hex(c[2]) >= 0) { tmp[i++] = hex(c[1]) * 16 + hex(c[2]); c += 2; }
            else tmp[i++] = *c;
        }
        tmp[i] = 0; b64(o->auth, tmp); p = at + 1;
    }
    for (c = p; c < e && *c != ':'; c++) ;
    n = c - p;
    if (!n || n >= sizeof o->host) return -1;
    memcpy(o->host, p, n);
    if (c < e) o->port = atoi(c + 1);
    if (o->port <= 0 || o->port > 65535) return -1;
    o->path = e;
    return 0;
}

static int has_header(const char *hd, const char *name)
{
    size_t n = strlen(name);
    while (hd && *hd) {
        if (!strncasecmp(hd, name, n) && hd[n] == ':') return 1;
        hd = strchr(hd, '\n'); if (hd) hd++;
    }
    return 0;
}

/* Appends the path, escaping spaces and non-ASCII that playlists often leave raw. */
static size_t put_path(char *o, size_t osz, const char *p)
{
    size_t n = 0;
    if (*p != '/') o[n++] = '/';
    for (; *p && *p != '#' && n + 4 < osz; p++) {
        unsigned char c = *p;
        if (c <= 32 || c >= 127) n += sprintf(o + n, "%%%02X", c);
        else o[n++] = c;
    }
    o[n] = 0;
    return n;
}

void url_resolve(char *out, size_t osz, const char *base, const char *loc)
{
    const char *hostp, *pathp;
    if (strstr(loc, "://") && strcspn(loc, "/?#") > 3) { snprintf(out, osz, "%s", loc); return; }
    hostp = strstr(base, "://") + 3;
    pathp = hostp + strcspn(hostp, "/?#");
    if (loc[0] == '/' && loc[1] == '/') snprintf(out, osz, "%.*s%s", (int)(hostp - 2 - base), base, loc);
    else if (loc[0] == '/') snprintf(out, osz, "%.*s%s", (int)(pathp - base), base, loc);
    else {
        const char *q = pathp + strcspn(pathp, "?#");
        while (q > pathp && q[-1] != '/') q--;
        snprintf(out, osz, "%.*s%s%s", (int)(q - base), base, q == pathp ? "/" : "", loc);
    }
}

static Http *open_url(const char *url0, const char *headers, int64_t off, int64_t end,
                      volatile int *abort_flag, char *err, size_t esz, int strict)
{
    char *url = malloc(4096), *req = malloc(16384), *line = malloc(8192), *next = malloc(4096);
    Http *h = NULL;
    int hop;
    if (!url || !req || !line || !next) { snprintf(err, esz, "Out of memory."); goto fail; }
    snprintf(url, 4096, "%s", url0);
    err[0] = 0;
    for (hop = 0; hop < 10; hop++) {
        Url u;
        size_t n;
        int64_t clen = -1;
        int code = 0, ranges = 0, gz = 0;
        if (parse_url(url, &u)) { snprintf(err, esz, "This is not a valid web address."); goto fail; }
        if (strict && !u.tls) { snprintf(err, esz, "The server tried to switch to an insecure connection."); goto fail; }
        h = calloc(1, sizeof *h);
        if (!h) { snprintf(err, esz, "Out of memory."); goto fail; }
        h->fd = -1; h->abort_flag = abort_flag; h->strict = strict;
        if (tcp_connect(h, u.host, u.port, err, esz)) goto fail;
        if (u.tls && tls_start(h, u.host, err, esz)) goto fail;

        n = sprintf(req, "GET ");
        n += put_path(req + n, 8000, u.path);
        n += snprintf(req + n, 16384 - n, " HTTP/1.1\r\nHost: %s", u.host);
        if (u.port != (u.tls ? 443 : 80)) n += snprintf(req + n, 16384 - n, ":%d", u.port);
        n += snprintf(req + n, 16384 - n, "\r\nConnection: close\r\nAccept: */*\r\nAccept-Encoding: identity\r\n");
        if (!has_header(headers, "User-Agent")) n += snprintf(req + n, 16384 - n, "User-Agent: " USER_AGENT "\r\n");
        if (u.auth[0]) n += snprintf(req + n, 16384 - n, "Authorization: Basic %s\r\n", u.auth);
        if (off > 0 || end > 0) {
            n += snprintf(req + n, 16384 - n, "Range: bytes=%lld-", (long long)off);
            if (end > 0) n += snprintf(req + n, 16384 - n, "%lld", (long long)end - 1);
            n += snprintf(req + n, 16384 - n, "\r\n");
        }
        if (headers && strlen(headers) < 4000) n += snprintf(req + n, 16384 - n, "%s", headers);
        n += snprintf(req + n, 16384 - n, "\r\n");
        if (raw_write(h, req, n)) { snprintf(err, esz, "\"%.80s\" closed the connection.", u.host); goto fail; }

        do {   /* skip 1xx replies */
            char *sp;
            if (read_line(h, line, 8192) < 0) { snprintf(err, esz, "\"%.80s\" did not answer.", u.host); goto fail; }
            sp = strchr(line, ' ');
            code = sp ? atoi(sp + 1) : 0;
            clen = -1; ranges = 0; next[0] = 0; h->chunked = 0; h->size = 0;
            for (;;) {
                char *v;
                int l = read_line(h, line, 8192);
                if (l < 0) { snprintf(err, esz, "\"%.80s\" sent an incomplete answer.", u.host); goto fail; }
                if (!l) break;
                v = strchr(line, ':'); if (!v) continue;
                *v++ = 0; while (*v == ' ') v++;
                if (!strcasecmp(line, "Content-Length")) clen = strtoll(v, NULL, 10);
                else if (!strcasecmp(line, "Transfer-Encoding")) h->chunked = strcasestr(v, "chunked") != NULL;
                else if (!strcasecmp(line, "Location")) url_resolve(next, 4096, url, v);
                else if (!strcasecmp(line, "Accept-Ranges")) ranges = strcasestr(v, "bytes") != NULL;
                else if (!strcasecmp(line, "Content-Encoding")) gz = strcasestr(v, "gzip") != NULL;
                else if (!strcasecmp(line, "Content-Range")) { char *sl = strchr(v, '/'); ranges = 1; if (sl && isdigit((unsigned char)sl[1])) h->size = strtoll(sl + 1, NULL, 10); }
            }
        } while (code >= 100 && code < 200);
        h->status = code;
        if (code >= 300 && code < 400 && next[0]) {
            http_close(h); h = NULL;
            snprintf(url, 4096, "%s", next);
            continue;
        }
        if (code < 200 || code >= 300) {
            if (!strict) net_last_status = code;
            if (code == 401 || code == 403) snprintf(err, esz, "The server refused access (error %d). Check your login, or how many devices are connected.", code);
            else if (code == 404) snprintf(err, esz, "The server has nothing at this address (error 404).");
            else if (code == 884) snprintf(err, esz, "Your provider does not allow this download (error 884). Try \"Log in with Xtream Codes\" instead.");
            else if (code >= 500 && code < 600) snprintf(err, esz, "The server has a problem (error %d). Try again later.", code);
            else snprintf(err, esz, "The server refused (error %d).", code);
            goto fail;
        }
        if (off > 0 && code != 206) { snprintf(err, esz, "This server cannot skip within a file."); goto fail; }
        if (gz) { snprintf(err, esz, "The server sent compressed data, which is not supported."); goto fail; }
        if (!h->size && clen > 0 && code == 200) h->size = clen;
        h->seekable = ranges && h->size > 0;
        h->remain = h->chunked ? -1 : clen;
        h->first_chunk = 1;
        h->url = url;
        free(req); free(line); free(next);
        return h;
    }
    snprintf(err, esz, "The server keeps redirecting.");
fail:
    if (h) http_close(h);
    free(url); free(req); free(line); free(next);
    return NULL;
}

Http *http_open(const char *url, const char *headers, int64_t off, int64_t end,
                volatile int *abort_flag, char *err, size_t esz)
{ return open_url(url, headers, off, end, abort_flag, err, esz, 0); }

Http *http_open_strict(const char *url, volatile int *abort_flag, char *err, size_t esz)
{ return open_url(url, NULL, 0, 0, abort_flag, err, esz, 1); }

int http_read(Http *h, void *out, int n)
{
    int avail, r;
    if (h->chunked) {
        if (h->chunk_done) return 0;
        if (h->chunk == 0) {
            char l[128];
            if (!h->first_chunk && read_line(h, l, sizeof l) < 0) return -1;
            h->first_chunk = 0;
            if (read_line(h, l, sizeof l) < 0) return -1;
            h->chunk = strtoll(l, NULL, 16);
            if (h->chunk <= 0) { h->chunk_done = 1; return 0; }
        }
        if (n > h->chunk) n = h->chunk;
    } else if (h->remain >= 0) {
        if (!h->remain) return 0;
        if (n > h->remain) n = h->remain;
    }
    avail = h->blen - h->bpos;
    if (avail > 0) {
        r = n < avail ? n : avail;
        memcpy(out, h->buf + h->bpos, r); h->bpos += r;
    } else if (n >= BUFSZ) {
        r = raw_read(h, out, n);
    } else {
        r = fill(h);
        if (r > 0) { r = n < h->blen ? n : h->blen; memcpy(out, h->buf, r); h->bpos = r; }
    }
    if (r <= 0) return (r == 0 && !h->chunked && h->remain < 0) ? 0 : -1;
    if (h->chunked) h->chunk -= r; else if (h->remain > 0) h->remain -= r;
    return r;
}

int64_t http_size(Http *h) { return h->size; }
int http_seekable(Http *h) { return h->seekable; }
int http_status(Http *h) { return h->status; }

void http_close(Http *h)
{
    if (!h) return;
    if (h->tls) mbedtls_ssl_free(&h->ssl);
    if (h->fd >= 0) { shutdown(h->fd, 2); closesocket(h->fd); }
    free(h->url);
    free(h);
}
const char *http_url(Http *h) { return h->url; }

void url_encode(char *d, size_t dsz, const char *s)
{
    size_t n = 0;
    for (; *s && n + 4 < dsz; s++) {
        unsigned char c = *s;
        if (isalnum(c) || strchr("-_.~", c)) d[n++] = c;
        else n += sprintf(d + n, "%%%02X", c);
    }
    d[n] = 0;
}

void url_split_headers(const char *spec, char *url, size_t usz, char *hdr, size_t hsz)
{
    const char *bar = strchr(spec, '|'), *p;
    size_t n = bar ? (size_t)(bar - spec) : strlen(spec), o = 0;
    if (n >= usz) n = usz - 1;
    memcpy(url, spec, n); url[n] = 0;
    hdr[0] = 0;
    for (p = bar ? bar + 1 : ""; *p; ) {
        size_t l = strcspn(p, "&"), k = strcspn(p, "=");
        if (k < l && o + l + 5 < hsz) {
            size_t i;
            memcpy(hdr + o, p, k); o += k; hdr[o++] = ':'; hdr[o++] = ' ';
            for (i = k + 1; i < l; i++) {
                int c = (unsigned char)p[i];
                if (c == '%' && i + 2 < l && hex(p[i + 1]) >= 0 && hex(p[i + 2]) >= 0) { c = hex(p[i + 1]) * 16 + hex(p[i + 2]); i += 2; }
                if (c >= 32) hdr[o++] = c;          /* never let a playlist inject new lines */
            }
            hdr[o++] = '\r'; hdr[o++] = '\n'; hdr[o] = 0;
        }
        p += l; if (*p == '&') p++;
    }
}
