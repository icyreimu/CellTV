/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* Playlists and the Xtream Codes API. Follows OpenTV's M3uParser.kt and XtreamApi.kt. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "celltv.h"

#define GH 4096

void cat_free(Catalog *c)
{
    Block *b = c->arena, *n;
    for (; b; b = n) { n = b->next; free(b); }
    free(c->items); free(c->groups); free(c->ghash);
    memset(c, 0, sizeof *c);
}

char *cat_str(Catalog *c, const char *s)
{
    size_t n = strlen(s) + 1;
    char *p;
    if (!c->arena || c->arena->used + n > c->arena->cap) {
        size_t cap = n > 65536 ? n : 65536;
        Block *b = malloc(sizeof *b + cap);
        if (!b) return NULL;
        b->next = c->arena; b->used = 0; b->cap = cap; c->arena = b;
    }
    p = c->arena->data + c->arena->used;
    memcpy(p, s, n); c->arena->used += n;
    return p;
}

static unsigned hash(const char *s) { unsigned h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }

/* Finds or adds. Looks up by id when there is one, else by name. */
int cat_group(Catalog *c, const char *name, const char *id)
{
    const char *key = id && *id ? id : name;
    unsigned i;
    if (!c->ghash) { c->ghash = malloc(GH * sizeof(int)); if (!c->ghash) return -1; for (i = 0; i < GH; i++) c->ghash[i] = -1; }
    for (i = hash(key) % GH; c->ghash[i] >= 0; i = (i + 1) % GH) {
        Group *g = &c->groups[c->ghash[i]];
        if (!strcmp(*g->id ? g->id : g->name, key)) return c->ghash[i];
    }
    if (c->ngroups >= GH - 1) return 0;
    if (c->ngroups == c->cgroups) {
        int n = c->cgroups ? c->cgroups * 2 : 64;
        Group *g = realloc(c->groups, n * sizeof *g);
        if (!g) return -1;
        c->groups = g; c->cgroups = n;
    }
    c->groups[c->ngroups].name = cat_str(c, name);
    c->groups[c->ngroups].id = cat_str(c, id ? id : "");
    c->groups[c->ngroups].count = 0;
    if (!c->groups[c->ngroups].name || !c->groups[c->ngroups].id) return -1;
    c->ghash[i] = c->ngroups;
    return c->ngroups++;
}

Item *cat_add(Catalog *c, const char *name, const char *id, const char *url, int group, int number)
{
    Item *it;
    if (group < 0) return NULL;
    if (c->nitems == c->citems) {
        int n = c->citems ? c->citems * 2 : 1024;
        Item *p = realloc(c->items, n * sizeof *p);
        if (!p) return NULL;
        c->items = p; c->citems = n;
    }
    it = &c->items[c->nitems];
    it->name = cat_str(c, name); it->id = cat_str(c, id ? id : "");
    it->url = url ? cat_str(c, url) : NULL;
    if (!it->name || !it->id || (url && !it->url)) return NULL;
    it->group = group; it->number = number;
    c->groups[group].count++;
    c->nitems++;
    return it;
}

/* ---- M3U ---- */

static void copy(char *d, size_t dsz, const char *s, size_t n)
{
    if (n >= dsz) { n = dsz - 1; while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--; }
    memcpy(d, s, n); d[n] = 0;
}

/* attribute="value", name matched without case; the longest names never contain the shorter ones
 * because the character before must not belong to a name. */
static int attr(const char *l, const char *name, char *out, size_t osz)
{
    size_t n = strlen(name);
    const char *p = l;
    out[0] = 0;
    while ((p = strcasestr(p, name))) {
        if ((p == l || !(isalnum((unsigned char)p[-1]) || p[-1] == '-' || p[-1] == '_')) && p[n] == '=' && p[n + 1] == '"') {
            const char *v = p + n + 2, *e = strchr(v, '"');
            if (!e) return 0;
            copy(out, osz, v, e - v);
            return *out != 0;
        }
        p += n;
    }
    return 0;
}

/* The name follows the first comma outside quotes, so names may contain commas themselves. */
static const char *title(const char *l)
{
    const char *last = NULL; int q = 0;
    const char *all = l;
    for (; *l && !last; l++) { if (*l == '"') q = !q; else if (*l == ',' && !q) last = l; }
    if (!last) last = strrchr(all, ',');
    if (!last) return "";
    for (last++; *last == ' ' || *last == '\t'; last++) ;
    return last;
}

static void add_hdr(M3u *m, const char *k, const char *v)
{
    size_t n = strlen(m->hdrs);
    char enc[512];
    if (!*v) return;
    url_encode(enc, sizeof enc, v);
    snprintf(m->hdrs + n, sizeof m->hdrs - n, "%s%s=%s", n ? "&" : "", k, enc);
}

static void m3u_line(M3u *m, char *l)
{
    size_t n;
    while (isspace((unsigned char)*l)) l++;
    if (!strncmp(l, "\xEF\xBB\xBF", 3)) l += 3;
    n = strlen(l);
    while (n && isspace((unsigned char)l[n - 1])) l[--n] = 0;
    if (!n) return;
    if (!strncasecmp(l, "#EXTINF", 7)) {
        char num[16];
        const char *t = title(l);
        copy(m->name, sizeof m->name, t, strlen(t));
        if (!m->name[0]) attr(l, "tvg-name", m->name, sizeof m->name);
        attr(l, "tvg-id", m->tvgid, sizeof m->tvgid);
        attr(l, "group-title", m->group, sizeof m->group);
        m->number = attr(l, "tvg-chno", num, sizeof num) ? atoi(num) : 0;
        m->have = 1;
    } else if (!strncasecmp(l, "#EXTGRP:", 8)) {
        if (!m->group[0]) copy(m->group, sizeof m->group, l + 8, strlen(l + 8));
    } else if (!strncasecmp(l, "#EXTVLCOPT:", 11)) {
        char *k = l + 11, *v = strchr(k, '=');
        if (v) {
            size_t vl;
            *v++ = 0; vl = strlen(v);
            if (vl > 1 && (*v == '"' || *v == '\'') && v[vl - 1] == *v) { v[vl - 1] = 0; v++; }
            if (!strcasecmp(k, "http-user-agent")) add_hdr(m, "User-Agent", v);
            else if (!strcasecmp(k, "http-referrer") || !strcasecmp(k, "http-referer")) add_hdr(m, "Referer", v);
            else if (!strcasecmp(k, "http-origin")) add_hdr(m, "Origin", v);
            else if (!strcasecmp(k, "http-cookie")) add_hdr(m, "Cookie", v);
        }
    } else if (*l != '#') {
        if (!m->have || !m->name[0]) m->cat->skipped++;
        else {
            char *url = l, *tmp = NULL;
            if (m->hdrs[0]) {
                size_t sz = n + strlen(m->hdrs) + 2;
                tmp = malloc(sz);
                if (tmp) { snprintf(tmp, sz, "%s%c%s", l, strchr(l, '|') ? '&' : '|', m->hdrs); url = tmp; }
            }
            cat_add(m->cat, m->name, m->tvgid, url, cat_group(m->cat, m->group[0] ? m->group : "Other", NULL), m->number);
            free(tmp);
        }
        m->have = 0; m->name[0] = m->group[0] = m->tvgid[0] = m->hdrs[0] = 0; m->number = 0;
    }
}

void m3u_begin(M3u *m, Catalog *c) { memset(m, 0, sizeof *m); m->cat = c; m->cap = 16384; m->line = malloc(m->cap); }
void m3u_feed(M3u *m, const char *p, size_t n)
{
    size_t i;
    if (!m->line) return;
    for (i = 0; i < n; i++) {
        if (p[i] == '\n' || p[i] == '\r') { m->line[m->len] = 0; m3u_line(m, m->line); m->len = 0; }
        else if (m->len < m->cap - 1) m->line[m->len++] = p[i];
    }
}
void m3u_end(M3u *m) { if (m->line) { m->line[m->len] = 0; m3u_line(m, m->line); free(m->line); m->line = NULL; } }

int load_m3u(Catalog *c, const Source *s, volatile int *ab, volatile int *prog, char *err, size_t esz)
{
    char *buf = malloc(32768), url[1024], hdr[1024];
    M3u m;
    int r = -1, first = 1;
    Http *h = NULL; FILE *f = NULL;
    if (!buf) { snprintf(err, esz, "Out of memory."); return -1; }
    if (s->url[0] == '/') {
        f = fopen(s->url, "rb");
        if (!f) { snprintf(err, esz, "Cannot open %.150s", s->url); free(buf); return -1; }
    } else {
        url_split_headers(s->url, url, sizeof url, hdr, sizeof hdr);
        h = http_open(url, hdr, 0, 0, ab, err, esz);
        if (!h) { free(buf); return -1; }
    }
    m3u_begin(&m, c);
    for (;;) {
        r = f ? (int)fread(buf, 1, 32768, f) : http_read(h, buf, 32768);
        if (r <= 0) break;
        if (first && (unsigned char)buf[0] == 0x1f && r > 1 && (unsigned char)buf[1] == 0x8b) { snprintf(err, esz, "This playlist is a .gz file. Unpack it first."); r = -2; break; }
        first = 0;
        m3u_feed(&m, buf, r);
        if (prog) *prog = c->nitems;
        if (ab && *ab) { r = -1; break; }
    }
    m3u_end(&m);
    if (f) fclose(f); else http_close(h);
    free(buf);
    if (r == -2) return -1;
    if (ab && *ab) { snprintf(err, esz, "Cancelled."); return -1; }
    if (r < 0 && !c->nitems) { snprintf(err, esz, "The connection was lost while loading."); return -1; }
    if (!c->nitems) { snprintf(err, esz, "No channels found. Is this address an M3U playlist?"); return -1; }
    c->loaded = 1;
    return 0;
}

/* ---- Xtream ---- */

static void root(const Source *s, char *o, size_t osz)
{
    char *p;
    snprintf(o, osz, "%s%s", strstr(s->url, "://") ? "" : "http://", s->url);
    p = strstr(o, "/player_api.php"); if (!p) p = strstr(o, "/get.php"); if (p) *p = 0;
    p = o + strlen(o);
    while (p > o && p[-1] == '/') *--p = 0;
}

static int param(const char *q, const char *name, char *o, size_t osz)
{
    size_t nl = strlen(name), k = 0;
    while (*q) {
        size_t l;
        if (!strncmp(q, "amp;", 4)) q += 4;              /* links copied from a web page */
        l = strcspn(q, "&#|");
        if (l > nl && !strncasecmp(q, name, nl) && q[nl] == '=') {
            const char *p = q + nl + 1, *e = q + l;
            for (; p < e && k + 1 < osz; p++) {
                if (*p == '%' && p + 2 < e && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) { char h[3] = { p[1], p[2], 0 }; o[k++] = (char)strtol(h, NULL, 16); p += 2; }
                else o[k++] = *p == '+' ? ' ' : *p;
            }
            o[k] = 0;
            return k > 0;
        }
        q += l;
        if (*q != '&') break;
        q++;
    }
    return 0;
}

int m3u_to_xtream(const Source *s, Source *x)
{
    const char *g = strstr(s->url, "/get.php?");
    if (s->type != SRC_M3U || !g || strncasecmp(s->url, "http", 4)) return 0;
    memset(x, 0, sizeof *x);
    x->type = SRC_XTREAM;
    snprintf(x->url, sizeof x->url, "%.*s", (int)(g - s->url), s->url);
    return param(g + 9, "username", x->user, sizeof x->user) && param(g + 9, "password", x->pass, sizeof x->pass);
}

static Http *api(const Source *s, const char *extra, volatile int *ab, char *err, size_t esz)
{
    char r[1024], u[800], p[800], *url = malloc(4096);
    Http *h;
    if (!url) { snprintf(err, esz, "Out of memory."); return NULL; }
    root(s, r, sizeof r); url_encode(u, sizeof u, s->user); url_encode(p, sizeof p, s->pass);
    snprintf(url, 4096, "%s/player_api.php?username=%s&password=%s%s", r, u, p, extra);
    h = http_open(url, NULL, 0, 0, ab, err, esz);
    free(url);
    return h;
}

static char *slurp(Http *h, size_t *len, size_t max)
{
    size_t cap = 16384, n = 0; char *b = malloc(cap); int r;
    while (b && (r = http_read(h, b + n, cap - n - 1)) > 0) {
        n += r;
        if (cap - n < 4096) { char *q = cap >= max ? NULL : realloc(b, cap * 2); if (!q) { free(b); return NULL; } b = q; cap *= 2; }
    }
    if (b) b[n] = 0;
    *len = n;
    return b;
}

static int stream(const Source *s, const char *extra, JsonObjCb cb, void *ctx, volatile int *ab, char *err, size_t esz)
{
    char *buf = malloc(32768);
    JsonSplit js;
    int r;
    Http *h;
    if (!buf) { snprintf(err, esz, "Out of memory."); return -1; }
    h = api(s, extra, ab, err, esz);
    if (!h) { free(buf); return -1; }
    json_split_init(&js, cb, ctx);
    while ((r = http_read(h, buf, 32768)) > 0) json_split_feed(&js, buf, r);
    json_split_free(&js);
    http_close(h); free(buf);
    if (r < 0) { snprintf(err, esz, ab && *ab ? "Cancelled." : "The connection was lost while loading."); return -1; }
    return 0;
}

int xtream_login(const Source *s, char *info, size_t isz, volatile int *ab, char *err, size_t esz)
{
    size_t n, un; char *b, st[64], ex[64]; const char *u;
    Http *h = api(s, "", ab, err, esz);
    int r = -1;
    if (!h) return -1;
    b = slurp(h, &n, 4 * 1024 * 1024); http_close(h);
    if (!b) { snprintf(err, esz, "Out of memory."); return -1; }
    u = json_find(b, n, "user_info", &un);
    if (!u) snprintf(err, esz, "This server did not return account information. Check the address.");
    else if (json_int(u, un, "auth", 1) == 0) snprintf(err, esz, "Username or password rejected by the server.");
    else if (json_str(u, un, "status", st, sizeof st) && st[0] && strcasecmp(st, "Active")) snprintf(err, esz, "This account is %s.", st);
    else {
        json_str(u, un, "exp_date", ex, sizeof ex);
        snprintf(info, isz, "%s", ex);
        r = 0;
    }
    free(b);
    return r;
}

typedef struct { Catalog *c; const Source *s; int kind; char root[1024], user[800], pass[800]; volatile int *prog; char title[256]; } X;

static void on_cat(void *ctx, const char *o, size_t n)
{
    X *x = ctx; char id[64], nm[256];
    if (!json_str(o, n, "category_id", id, sizeof id)) return;
    if (!json_str(o, n, "category_name", nm, sizeof nm) || !nm[0]) snprintf(nm, sizeof nm, "%s", id);
    cat_group(x->c, nm, id);
}

static void on_item(void *ctx, const char *o, size_t n)
{
    X *x = ctx; char id[64], nm[512], cat[64], ext[16], *url;
    if (!json_str(o, n, x->kind == KIND_SERIES ? "series_id" : "stream_id", id, sizeof id) && !json_str(o, n, "id", id, sizeof id)) { x->c->skipped++; return; }
    if ((!json_str(o, n, "name", nm, sizeof nm) || !nm[0]) && !json_str(o, n, "title", nm, sizeof nm)) { x->c->skipped++; return; }
    json_str(o, n, "category_id", cat, sizeof cat);
    json_str(o, n, "container_extension", ext, sizeof ext);
    url = malloc(4096);
    if (!url) return;
    if (x->kind == KIND_LIVE) snprintf(url, 4096, "%s/live/%s/%s/%s.ts", x->root, x->user, x->pass, id);
    else snprintf(url, 4096, "%s/movie/%s/%s/%s.%s", x->root, x->user, x->pass, id, ext[0] ? ext : "mp4");
    cat_add(x->c, nm, id, x->kind == KIND_SERIES ? NULL : url, cat[0] ? cat_group(x->c, "Other", cat) : cat_group(x->c, "Other", ""), json_int(o, n, "num", 0));
    free(url);
    if (x->prog) *x->prog = x->c->nitems;
}

static void xinit(X *x, Catalog *c, const Source *s, int kind, volatile int *prog)
{
    memset(x, 0, sizeof *x);
    x->c = c; x->s = s; x->kind = kind; x->prog = prog;
    root(s, x->root, sizeof x->root); url_encode(x->user, sizeof x->user, s->user); url_encode(x->pass, sizeof x->pass, s->pass);
}

int xtream_load(Catalog *c, const Source *s, int kind, volatile int *ab, volatile int *prog, char *err, size_t esz)
{
    static const char *cats[] = { "get_live_categories", "get_vod_categories", "get_series_categories" };
    static const char *lists[] = { "get_live_streams", "get_vod_streams", "get_series" };
    X x; char q[64];
    xinit(&x, c, s, kind, prog);
    snprintf(q, sizeof q, "&action=%s", cats[kind]);
    if (stream(s, q, on_cat, &x, ab, err, esz)) return -1;
    snprintf(q, sizeof q, "&action=%s", lists[kind]);
    if (stream(s, q, on_item, &x, ab, err, esz)) { if (!c->nitems) return -1; err[0] = 0; }
    c->loaded = 1;
    return 0;
}

static void on_ep(void *ctx, const char *o, size_t n)
{
    X *x = ctx; char id[64], t[400], ext[16], nm[512], sn[32], *url;
    int se, ep;
    if (!json_str(o, n, "id", id, sizeof id)) return;
    json_str(o, n, "title", t, sizeof t);
    if (!json_str(o, n, "container_extension", ext, sizeof ext) || !ext[0]) strcpy(ext, "mp4");
    se = json_int(o, n, "season", 1); ep = json_int(o, n, "episode_num", 0);
    snprintf(nm, sizeof nm, "%d. %s", ep, t[0] ? t : "Episode");
    snprintf(sn, sizeof sn, "Season %d", se);
    url = malloc(4096); if (!url) return;
    snprintf(url, 4096, "%s/series/%s/%s/%s.%s", x->root, x->user, x->pass, id, ext);
    cat_add(x->c, nm, id, url, cat_group(x->c, sn, NULL), ep);
    free(url);
}
static void on_season(void *ctx, const char *o, size_t n)
{
    if (n && *o == '[') json_each(o, n, on_ep, ctx); else on_ep(ctx, o, n);
}

int xtream_episodes(Catalog *c, const Source *s, const char *sid, volatile int *ab, char *err, size_t esz)
{
    char q[160]; size_t n, vn; char *b; const char *v; X x; Http *h;
    snprintf(q, sizeof q, "&action=get_series_info&series_id=%s", sid);
    h = api(s, q, ab, err, esz);
    if (!h) return -1;
    b = slurp(h, &n, 16 * 1024 * 1024); http_close(h);
    if (!b) { snprintf(err, esz, "Out of memory."); return -1; }
    xinit(&x, c, s, KIND_SERIES, NULL);
    v = json_find(b, n, "episodes", &vn);
    if (v) json_each(v, vn, on_season, &x);     /* {"1":[...]} or [[...]] */
    free(b);
    if (!c->nitems) { snprintf(err, esz, "The server lists no episodes for this series."); return -1; }
    c->loaded = 1;
    return 0;
}

static void unb64(const char *s, char *o, size_t osz)
{
    unsigned v = 0; int bits = 0; size_t n = 0;
    for (; *s && n + 1 < osz; s++) {
        int c = *s, d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (d < 0) continue;
        v = v << 6 | d; bits += 6;
        if (bits >= 8) { bits -= 8; o[n++] = v >> bits; v &= (1u << bits) - 1; }
    }
    o[n] = 0;
}
typedef struct { char *out; size_t osz; int k; } NN;
static void on_epg(void *ctx, const char *o, size_t n)
{
    NN *x = ctx; char b[600], t[400]; size_t l;
    if (x->k >= 2 || !json_str(o, n, "title", b, sizeof b)) return;
    unb64(b, t, sizeof t);
    l = strlen(x->out);
    snprintf(x->out + l, x->osz - l, "%s%s%s", l ? "   |   " : "", x->k ? "Next: " : "Now: ", t[0] ? t : "No title");
    x->k++;
}
int xtream_now_next(const Source *s, const char *id, char *out, size_t osz, volatile int *ab)
{
    char q[160], err[256]; size_t n, vn; char *b; const char *v; NN x = { out, osz, 0 };
    Http *h;
    out[0] = 0;
    snprintf(q, sizeof q, "&action=get_short_epg&stream_id=%s&limit=2", id);
    h = api(s, q, ab, err, sizeof err);
    if (!h) return -1;
    b = slurp(h, &n, 1024 * 1024); http_close(h);
    if (!b) return -1;
    v = json_find(b, n, "epg_listings", &vn);
    if (v) json_each(v, vn, on_epg, &x);
    free(b);
    return 0;
}
