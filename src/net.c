/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* HTTP/1.1 client over sockets, with TLS from mbedTLS. The PS3's own HTTPS library is too old for
 * many of today's servers, which is why it is not used.
 * Setting up a connection is the expensive part on this console, most of all with https, so addresses,
 * connections and TLS sessions are remembered for a while and used again. */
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
#define TCP_NODELAY 1                 /* not in PSL1GHT's headers */
int closesocket(int socket);
#else
#include <poll.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#define closesocket close
#endif
#include "mbedtls/ssl.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "celltv.h"

#define USER_AGENT APP_NAME "/" APP_VERSION
/* how long to wait for a connection, and later for a server that says nothing, in microseconds */
#define PATIENCE        15000000
#define QUICK_CONNECT   3000000
#define QUICK_ANSWER    10000000
#define BUFSZ 32768

int net_insecure;

struct Http {
    /* the connection, which can outlive a request */
    int fd, tls, verified, port, patience;       /* verified: the certificate was checked */
    char host[256];
    mbedtls_ssl_context ssl;
    /* the current request */
    int flags, status, seekable, chunked, chunk_done, first_chunk, keep;
    int64_t size, remain, chunk;      /* remain: -1 = until the connection closes */
    int64_t date, dated;              /* the server's clock, and when it said so */
    volatile int *abort_flag;
    char *url;
    int bpos, blen;
    unsigned char buf[BUFSZ];
};

static mbedtls_ctr_drbg_context g_rng;
static mbedtls_ssl_config g_conf_strict, g_conf_loose;
static mbedtls_x509_crt g_ca;
static Mutex *g_lock, *g_start;
static int g_tls;                     /* 0 not started, 1 ready, -1 failed */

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
    /* the quickest first: P-256 takes the console a third of the time of P-521, mbedTLS's own favourite */
    static const mbedtls_ecp_group_id curves[] = { MBEDTLS_ECP_DP_SECP256R1, MBEDTLS_ECP_DP_CURVE25519, MBEDTLS_ECP_DP_SECP384R1, MBEDTLS_ECP_DP_SECP521R1, MBEDTLS_ECP_DP_NONE };
    mbedtls_ssl_config_init(c);
    if (mbedtls_ssl_config_defaults(c, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT))
        return -1;
    mbedtls_ssl_conf_rng(c, rng, NULL);
    mbedtls_ssl_conf_curves(c, curves);
    mbedtls_ssl_conf_ca_chain(c, &g_ca, NULL);
    mbedtls_ssl_conf_authmode(c, verify ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_NONE);
    return 0;
}

int net_init(void)
{
    g_lock = mutex_new(); g_start = mutex_new();
    mbedtls_ctr_drbg_init(&g_rng);
    if (!g_lock || !g_start || mbedtls_ctr_drbg_seed(&g_rng, entropy, NULL, NULL, 0)) { LOG("net: no random numbers"); return -1; }
    return 0;
}

/* Reading the certificates takes a moment, so it waits until something needs https. */
static int tls_ready(void)
{
    extern const unsigned char cacert_pem[]; extern const unsigned int cacert_pem_size;
    mutex_lock(g_start);
    if (!g_tls) {
        unsigned char *pem = malloc(cacert_pem_size + 1);
        int r = -1;
        mbedtls_x509_crt_init(&g_ca);
        if (pem) { memcpy(pem, cacert_pem, cacert_pem_size); pem[cacert_pem_size] = 0; r = mbedtls_x509_crt_parse(&g_ca, pem, cacert_pem_size + 1); free(pem); }
        if (r) LOG("net: certificates: %d", r);
        g_tls = !conf_init(&g_conf_strict, 1) && !conf_init(&g_conf_loose, 0) ? 1 : -1;
    }
    mutex_unlock(g_start);
    return g_tls > 0;
}

static int aborted(Http *h) { return h->abort_flag && *h->abort_flag; }

/* waits for the socket in short steps so that Back always works */
static int wait_io(Http *h, int wr)
{
    int64_t end = now_us() + h->patience;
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

/* Addresses that were looked up, so that changing channels does not ask again every time. */
#define NAMES 8
static struct { char host[256]; uint32_t ip; int64_t until; } g_names[NAMES];

static int look_up(const char *host, uint32_t *ip)
{
    int i, old = 0, bad = 1; int64_t now = now_us();
    mutex_lock(g_lock);
    for (i = 0; i < NAMES && bad; i++) if (g_names[i].until > now && !strcasecmp(g_names[i].host, host)) { *ip = g_names[i].ip; bad = 0; }
    mutex_unlock(g_lock);
    if (!bad) return 0;
    /* No lock during the question itself: a server that does not exist can take many seconds, and other
     * threads must not have to wait for that. */
#ifdef __PPU__
    {   /* asked directly, as Movian does: the system keeps the answer per thread, PSL1GHT's gethostbyname does not */
        const struct net_hostent *he = netGetHostByName(host);
        const u32 *list = he ? (const u32 *)(u64)he->h_addr_list : NULL;
        if (list && list[0]) { memcpy(ip, (const void *)(u64)list[0], 4); bad = 0; }
    }
#else
    {
        struct addrinfo want, *a = NULL;
        memset(&want, 0, sizeof want); want.ai_family = AF_INET; want.ai_socktype = SOCK_STREAM;
        if (!getaddrinfo(host, NULL, &want, &a) && a) { *ip = ((struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr; bad = 0; }
        if (a) freeaddrinfo(a);
    }
#endif
    if (bad) return -1;
    mutex_lock(g_lock);
    for (i = 1; i < NAMES; i++) if (g_names[i].until < g_names[old].until) old = i;
    snprintf(g_names[old].host, sizeof g_names[old].host, "%s", host);
    g_names[old].ip = *ip; g_names[old].until = now_us() + 300000000LL;
    mutex_unlock(g_lock);
    return 0;
}

static void look_up_again(const char *host)
{
    int i;
    mutex_lock(g_lock);
    for (i = 0; i < NAMES; i++) if (!strcasecmp(g_names[i].host, host)) g_names[i].until = 0;
    mutex_unlock(g_lock);
}

static int tcp_connect(Http *h, char *err, size_t esz)
{
    struct sockaddr_in sa;
    int on = 1, e = 0, r, buf = 256 * 1024;
    uint32_t ip;
    socklen_t el = sizeof e;

    if (look_up(h->host, &ip)) { snprintf(err, esz, "Server \"%.80s\" not found. Check the address and your connection.", h->host); return -1; }
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(h->port);
    memcpy(&sa.sin_addr, &ip, 4);

    h->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (h->fd < 0) { snprintf(err, esz, "The PS3 is not connected to a network."); h->fd = -1; return -1; }
#ifdef __PPU__
    setsockopt(h->fd, SOL_SOCKET, SO_NBIO, &on, sizeof on);
#else
    fcntl(h->fd, F_SETFL, O_NONBLOCK);
#endif
    setsockopt(h->fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    /* https starts with several small messages in a row; without this each waits for the one before */
    setsockopt(h->fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    r = connect(h->fd, (struct sockaddr *)&sa, sizeof sa);
    if (r < 0 && !is_again()) goto refused;
    if (r < 0) {
        h->patience = h->flags & HTTP_QUICK ? QUICK_CONNECT : PATIENCE;
        r = wait_io(h, 1);
        h->patience = h->flags & HTTP_QUICK ? QUICK_ANSWER : PATIENCE;
        if (r == -2) { look_up_again(h->host); snprintf(err, esz, "\"%.80s\" did not answer in time.", h->host); return -1; }
        if (r) goto refused;
        getsockopt(h->fd, SOL_SOCKET, SO_ERROR, &e, &el);
        if (e) goto refused;
    }
    return 0;
refused:
    look_up_again(h->host);
    snprintf(err, esz, "Could not connect to \"%.80s\".", h->host);
    return -1;
}

/* TLS sessions, so that the next connection to the same server skips the slow part of the greeting. */
#define SESSIONS 6
static struct { char host[256]; int port, verified, used; mbedtls_ssl_session s; } g_sess[SESSIONS];
static int g_sess_n;

static void session_use(Http *h)
{
    int i;
    mutex_lock(g_lock);
    for (i = 0; i < SESSIONS; i++) if (g_sess[i].used && g_sess[i].port == h->port && g_sess[i].verified == h->verified && !strcasecmp(g_sess[i].host, h->host)) {
        g_sess[i].used = ++g_sess_n;
        mbedtls_ssl_set_session(&h->ssl, &g_sess[i].s);
        break;
    }
    mutex_unlock(g_lock);
}
static void session_keep(Http *h)
{
    int i, at = 0;
    mutex_lock(g_lock);
    for (i = 0; i < SESSIONS; i++) {
        if (g_sess[i].used && g_sess[i].port == h->port && g_sess[i].verified == h->verified && !strcasecmp(g_sess[i].host, h->host)) { at = i; break; }
        if (g_sess[i].used < g_sess[at].used) at = i;
    }
    mbedtls_ssl_session_free(&g_sess[at].s); mbedtls_ssl_session_init(&g_sess[at].s);
    g_sess[at].used = 0;
    if (!mbedtls_ssl_get_session(&h->ssl, &g_sess[at].s)) {
        snprintf(g_sess[at].host, sizeof g_sess[at].host, "%s", h->host);
        g_sess[at].port = h->port; g_sess[at].verified = h->verified; g_sess[at].used = ++g_sess_n;
    }
    mutex_unlock(g_lock);
}

/* Returns -2 if the server broke off and a second try makes sense. That one does not offer to go on with an
 * earlier session (plain), in case the server did not like that. */
static int tls_connect(Http *h, int plain, char *err, size_t esz)
{
    int r;
    if (!tls_ready()) { snprintf(err, esz, "Secure connections (https) are not available on this console."); return -1; }
    mbedtls_ssl_init(&h->ssl);
    h->tls = 1; h->verified = (h->flags & HTTP_STRICT) || !net_insecure;
    if (mbedtls_ssl_setup(&h->ssl, h->verified ? &g_conf_strict : &g_conf_loose) ||
        mbedtls_ssl_set_hostname(&h->ssl, h->host)) { snprintf(err, esz, "Out of memory."); return -1; }
    if (!plain) session_use(h);
    mbedtls_ssl_set_bio(&h->ssl, h, bio_send, bio_recv, NULL);
    while ((r = mbedtls_ssl_handshake(&h->ssl)) != 0) {
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            uint32_t f = mbedtls_ssl_get_verify_result(&h->ssl);
            LOG("tls: %s: -0x%x flags 0x%x", h->host, -r, (unsigned)f);
            if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED && (f & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE)))
                snprintf(err, esz, "The certificate of \"%.80s\" looks out of date. Check the date and time on your PS3.", h->host);
            else if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED)
                snprintf(err, esz, "The certificate of \"%.80s\" is not trusted.", h->host);
            else { snprintf(err, esz, "Secure connection to \"%.80s\" failed (-0x%x).", h->host, -r); return -2; }
            return -1;
        }
        if (wait_io(h, r == MBEDTLS_ERR_SSL_WANT_WRITE)) { snprintf(err, esz, "\"%.80s\" did not answer in time.", h->host); return -1; }
    }
    session_keep(h);
    return 0;
}

/* ---- connections that wait for the next request to the same server ---- */
#define IDLE 4
#define IDLE_US 20000000LL
static struct { Http *h; int64_t since; } g_idle[IDLE];

static void hang_up(Http *h)
{
    if (h->tls) mbedtls_ssl_free(&h->ssl);
    if (h->fd >= 0) { shutdown(h->fd, 2); closesocket(h->fd); }
    free(h->url);
    free(h);
}

/* A server that has nothing to say on an idle connection is still there; anything else is a goodbye. */
static int gone(Http *h)
{
    struct pollfd p;
    memset(&p, 0, sizeof p);
    p.fd = h->fd; p.events = POLLIN;
    return poll(&p, 1, 0) != 0;
}

static Http *idle_take(const char *host, int port, int tls, int verify)
{
    Http *h; int i;
    do {
        h = NULL;
        mutex_lock(g_lock);
        for (i = 0; i < IDLE && !h; i++) {
            Http *q = g_idle[i].h;
            if (q && q->port == port && q->tls == tls && (q->verified || !verify || !tls) && !strcasecmp(q->host, host)) { h = q; g_idle[i].h = NULL; }
        }
        mutex_unlock(g_lock);
        if (h && !gone(h)) return h;
        if (h) hang_up(h);
    } while (h);
    return NULL;
}

void http_tidy(int all)
{
    Http *old[IDLE]; int i, n = 0; int64_t now = now_us();
    mutex_lock(g_lock);
    for (i = 0; i < IDLE; i++) if (g_idle[i].h && (all || now - g_idle[i].since > IDLE_US)) { old[n++] = g_idle[i].h; g_idle[i].h = NULL; }
    mutex_unlock(g_lock);
    while (n) hang_up(old[--n]);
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

/* Takes /./ and /../ out of an address. Servers refuse them. */
static void tidy_path(char *url)
{
    char *path = strstr(url, "://"), *r, *w, *end;
    if (!path) return;
    path += 3; path += strcspn(path, "/?#"); end = path + strcspn(path, "?#");
    for (r = w = path; r < end; ) {                         /* r and w are at a slash, or at the end */
        size_t n = strcspn(r + 1, "/?#");
        int up = n == 2 && r[1] == '.' && r[2] == '.', stay = n == 1 && r[1] == '.', last = r + 1 + n >= end;
        if (up) while (w > path && *--w != '/') ;
        if (up || stay) { if (last) *w++ = '/'; }
        else { memmove(w, r, n + 1); w += n + 1; }
        r += n + 1;
    }
    memmove(w, end, strlen(end) + 1);
}

/* The address that loc means on the page base */
void url_resolve(char *out, size_t osz, const char *base, const char *loc)
{
    const char *hostp, *pathp;
    if (strstr(loc, "://") && strcspn(loc, "/?#") > 3) { snprintf(out, osz, "%s", loc); tidy_path(out); return; }
    hostp = strstr(base, "://") + 3;
    pathp = hostp + strcspn(hostp, "/?#");
    if (loc[0] == '/' && loc[1] == '/') snprintf(out, osz, "%.*s%s", (int)(hostp - 2 - base), base, loc);
    else if (loc[0] == '/') snprintf(out, osz, "%.*s%s", (int)(pathp - base), base, loc);
    else if (loc[0] == '?') snprintf(out, osz, "%.*s%s", (int)(pathp + strcspn(pathp, "?#") - base), base, loc);
    else {
        const char *q = pathp + strcspn(pathp, "?#");
        while (q > pathp && q[-1] != '/') q--;
        snprintf(out, osz, "%.*s%s%s", (int)(q - base), base, q == pathp ? "/" : "", loc);
    }
    tidy_path(out);
}

/* Reads the rest of a short answer nobody wants, so that the connection can be used again. */
int64_t days_of(int y, int m, int d)
{
    if (m < 1 || m > 12 || y < 1970 || y > 9999) return 0;
    y -= m < 3; m += m < 3 ? 9 : -3;                       /* years that begin in March */
    return y * 365LL + y / 4 - y / 100 + y / 400 + (m * 153 + 2) / 5 + d - 1 - 719468;
}
/* Fri, 25 Dec 2026 23:19:31 GMT */
static int64_t parse_date(const char *s)
{
    static const char names[] = "JanFebMarAprMayJunJulAugSepOctNovDec"; char m[4]; const char *k; int d, y, h, mi, se;
    if (sscanf(s, "%*[^,], %d %3s %d %d:%d:%d", &d, m, &y, &h, &mi, &se) != 6 || !(k = strstr(names, m))) return 0;
    return (days_of(y, (int)(k - names) / 3 + 1, d) * 86400 + h * 3600 + mi * 60 + se) * 1000000LL;
}
int64_t http_time(Http *h) { return h->date ? h->date + now_us() - h->dated : 0; }

static void finish(Http *h)
{
    char skip[2048]; int left = 65536, r;
    if (h->keep) while (left > 0 && (r = http_read(h, skip, sizeof skip)) > 0) left -= r;
}

Http *http_open(const char *url0, const char *headers, int64_t off, int64_t end, int flags,
                volatile int *abort_flag, int *status, char *err, size_t esz)
{
    char *url = malloc(4096), *req = malloc(16384), *line = malloc(8192), *next = malloc(4096);
    Http *h = NULL;
    int hop;
    if (status) *status = 0;
    if (!url || !req || !line || !next) { snprintf(err, esz, "Out of memory."); goto fail; }
    snprintf(url, 4096, "%s", url0);
    err[0] = 0;
    for (hop = 0; hop < 10; hop++) {
        Url u;
        size_t n;
        int64_t clen;
        int code, ranges, gz, close_after, reused, fresh, second, age; int64_t asked;
        if (parse_url(url, &u)) { snprintf(err, esz, "This is not a valid web address."); goto fail; }
        if ((flags & HTTP_STRICT) && !u.tls) { snprintf(err, esz, "The server tried to switch to an insecure connection."); goto fail; }

        n = sprintf(req, "GET ");
        n += put_path(req + n, 8000, u.path);
        n += snprintf(req + n, 16384 - n, " HTTP/1.1\r\nHost: %s", u.host);
        if (u.port != (u.tls ? 443 : 80)) n += snprintf(req + n, 16384 - n, ":%d", u.port);
        n += snprintf(req + n, 16384 - n, "\r\nConnection: %s\r\nAccept-Encoding: identity\r\n", flags & HTTP_KEEP ? "keep-alive" : "close");
        if (!has_header(headers, "Accept")) n += snprintf(req + n, 16384 - n, "Accept: */*\r\n");
        if (!has_header(headers, "User-Agent")) n += snprintf(req + n, 16384 - n, "User-Agent: " USER_AGENT "\r\n");
        if (u.auth[0]) n += snprintf(req + n, 16384 - n, "Authorization: Basic %s\r\n", u.auth);
        if (off > 0 || end > 0) {
            n += snprintf(req + n, 16384 - n, "Range: bytes=%lld-", (long long)off);
            if (end > 0) n += snprintf(req + n, 16384 - n, "%lld", (long long)end - 1);
            n += snprintf(req + n, 16384 - n, "\r\n");
        }
        if (headers && strlen(headers) < 4000) n += snprintf(req + n, 16384 - n, "%s", headers);
        n += snprintf(req + n, 16384 - n, "\r\n");

        fresh = second = 0;
again:
        asked = now_us();
        h = fresh ? NULL : idle_take(u.host, u.port, u.tls, (flags & HTTP_STRICT) || !net_insecure);
        reused = h != NULL;
        if (!h) {
            h = calloc(1, sizeof *h);
            if (!h) { snprintf(err, esz, "Out of memory."); goto fail; }
            h->fd = -1; h->port = u.port; snprintf(h->host, sizeof h->host, "%s", u.host);
        }
        h->flags = flags; h->abort_flag = abort_flag; h->patience = flags & HTTP_QUICK ? QUICK_ANSWER : PATIENCE;
        h->status = h->seekable = h->chunked = h->chunk_done = h->keep = h->bpos = h->blen = 0;
        h->size = h->chunk = h->date = age = 0; h->first_chunk = 1;
        if (!reused) {
            int c = tcp_connect(h, err, esz) ? -1 : u.tls ? tls_connect(h, second, err, esz) : 0;
            if (c == -2 && !second && !aborted(h)) { hang_up(h); h = NULL; second = fresh = 1; goto again; }
            if (c) { if (status) *status = -1; goto fail; }
        }

        if (raw_write(h, req, n) || read_line(h, line, 8192) < 0) {
            /* a waiting connection can be closed by the server at the very moment it is used again;
             * but if there was a long silence, for an icon, that is an answer too */
            if (reused && !aborted(h) && !((flags & HTTP_QUICK) && now_us() - asked >= QUICK_ANSWER)) { hang_up(h); h = NULL; fresh = 1; goto again; }
            snprintf(err, esz, "\"%.80s\" did not answer.", u.host);
            goto fail;
        }
        for (;;) {
            char *sp = strchr(line, ' ');
            code = sp ? atoi(sp + 1) : 0;
            close_after = strncmp(line, "HTTP/1.1", 8) != 0;
            clen = -1; ranges = gz = 0; next[0] = 0; h->chunked = 0; h->size = 0;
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
                else if (!strcasecmp(line, "Date")) { h->date = parse_date(v); h->dated = now_us(); }
                else if (!strcasecmp(line, "Age")) age = atoi(v);
                else if (!strcasecmp(line, "Content-Encoding")) gz = strcasestr(v, "gzip") != NULL;
                else if (!strcasecmp(line, "Connection")) { if (strcasestr(v, "close")) close_after = 1; else if (strcasestr(v, "keep-alive")) close_after = 0; }
                else if (!strcasecmp(line, "Content-Range")) { char *sl = strchr(v, '/'); ranges = 1; if (sl && isdigit((unsigned char)sl[1])) h->size = strtoll(sl + 1, NULL, 10); }
            }
            if (code < 100 || code >= 200) break;                /* otherwise the real answer follows */
            if (read_line(h, line, 8192) < 0) { snprintf(err, esz, "\"%.80s\" did not answer.", u.host); goto fail; }
        }
        h->status = code; if (h->date) h->date += age * 1000000LL;
        h->remain = h->chunked ? -1 : code == 204 || code == 304 ? 0 : clen;
        h->keep = (flags & HTTP_KEEP) && !close_after && (h->chunked || h->remain >= 0);
        if (code >= 300 && code < 400 && next[0]) {
            finish(h); http_close(h); h = NULL;
            snprintf(url, 4096, "%s", next);
            continue;
        }
        if (code < 200 || code >= 300) {
            if (status) *status = code;
            if (code == 401 || code == 403) snprintf(err, esz, "The server refused access (error %d). Check your login and how many devices are connected. Some channels only work in their own country.", code);
            else if (code == 404) snprintf(err, esz, "The server has nothing at this address (error 404).");
            else if (code == 884) snprintf(err, esz, "Your provider does not allow this download (error 884). Try \"Log in with Xtream Codes\" instead.");
            else if (code >= 500 && code < 600) snprintf(err, esz, "The server has a problem (error %d). Try again later.", code);
            else snprintf(err, esz, "The server refused (error %d).", code);
            finish(h);
            goto fail;
        }
        if (status) *status = code;
        if (off > 0 && code != 206) { snprintf(err, esz, "This server cannot skip within a file."); goto fail; }
        if (gz) { snprintf(err, esz, "The server sent compressed data, which is not supported."); goto fail; }
        if (!h->size && clen > 0 && code == 200) h->size = clen;
        h->seekable = ranges && h->size > 0;
        h->url = url;
        free(req); free(line); free(next);
        err[0] = 0;                                    /* from a first try */
        return h;
    }
    snprintf(err, esz, "The server keeps redirecting.");
fail:
    http_close(h);
    free(url); free(req); free(line); free(next);
    return NULL;
}

/* Goes to the start of the next chunk, if that is due. Returns 0 at the end of the answer, 1 if there is more. */
static int next_chunk(Http *h)
{
    int r;
    if (h->chunk_done) return 0;
    if (h->chunk == 0) {
        char l[128];
        if (!h->first_chunk && read_line(h, l, sizeof l) < 0) return -1;
        h->first_chunk = 0;
        if (read_line(h, l, sizeof l) < 0) return -1;
        h->chunk = strtoll(l, NULL, 16);
        if (h->chunk <= 0) {
            /* an empty line ends the answer, sometimes after more headers */
            while ((r = read_line(h, l, sizeof l)) > 0) ;
            if (r < 0) h->keep = 0;
            h->chunk_done = 1;
            return 0;
        }
    }
    return 1;
}

/* Shows up to n bytes of what comes next, without taking them. */
int http_peek(Http *h, char *b, int n)
{
    int have, r;
    if (h->chunked && (r = next_chunk(h)) <= 0) return r;
    for (;;) {
        have = h->blen - h->bpos;
        if (h->chunked ? have >= h->chunk : h->remain >= 0 && have >= h->remain) { have = h->chunked ? h->chunk : h->remain; break; }
        if (have >= n) break;
        memmove(h->buf, h->buf + h->bpos, have); h->bpos = 0; h->blen = have;
        r = raw_read(h, h->buf + have, BUFSZ - have);
        if (r <= 0) break;
        h->blen += r;
    }
    if (have > n) have = n;
    memcpy(b, h->buf + h->bpos, have);
    return have;
}

int http_read(Http *h, void *out, int n)
{
    int avail, r;
    if (h->chunked) {
        if ((r = next_chunk(h)) <= 0) return r;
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

void http_close(Http *h)
{
    int i, at = 0;
    if (!h) return;
    /* only after a complete answer: otherwise the next one would begin in the middle of this one */
    if (h->keep && !aborted(h) && h->bpos == h->blen && (h->chunked ? h->chunk_done : !h->remain)) {
        Http *old;
        free(h->url); h->url = NULL; h->abort_flag = NULL;
        mutex_lock(g_lock);
        for (i = 0; i < IDLE; i++) { if (!g_idle[i].h) { at = i; break; } if (g_idle[i].since < g_idle[at].since) at = i; }
        old = g_idle[at].h; g_idle[at].h = h; g_idle[at].since = now_us();
        mutex_unlock(g_lock);
        h = old;
        if (!h) return;
    }
    hang_up(h);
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
