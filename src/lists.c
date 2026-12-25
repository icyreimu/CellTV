/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* Playlists and the Xtream Codes API. Follows OpenTV's M3uParser.kt and XtreamApi.kt.
 * A provider can list a hundred thousand entries. Each is read in a single pass and only what is needed
 * later is kept: Xtream addresses, for example, are put together when something is played. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "celltv.h"

#define GH    4096
#define PIECE 65536                  /* lists are read in pieces of this size */

void cat_free(Catalog *c)
{
    Block *b = c->arena, *n;
    for (; b; b = n) { n = b->next; free(b); }
    free(c->items); free(c->groups); free(c->ghash);
    memset(c, 0, sizeof *c);
}

static char *room(Catalog *c, size_t n)
{
    char *p;
    if (!c->arena || c->arena->used + n > c->arena->cap) {
        size_t cap = n > 65536 ? n : 65536;
        Block *b = malloc(sizeof *b + cap);
        if (!b) return NULL;
        b->next = c->arena; b->used = 0; b->cap = cap; c->arena = b;
    }
    p = c->arena->data + c->arena->used;
    c->arena->used += n;
    return p;
}
static char *cat_str(Catalog *c, const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = room(c, n);
    if (p) memcpy(p, s, n);
    return p;
}

unsigned text_hash(const char *s) { unsigned h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }

/* Finds or adds. Looks up by id when there is one, else by name. */
static int cat_group(Catalog *c, const char *name, const char *id)
{
    const char *key = *id ? id : name;
    unsigned i;
    if (!c->ghash) { c->ghash = malloc(GH * sizeof(int)); if (!c->ghash) return -1; for (i = 0; i < GH; i++) c->ghash[i] = -1; }
    for (i = text_hash(key) % GH; c->ghash[i] >= 0; i = (i + 1) % GH) {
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
    c->groups[c->ngroups].id = cat_str(c, id);
    c->groups[c->ngroups].count = 0;
    if (!c->groups[c->ngroups].name || !c->groups[c->ngroups].id) return -1;
    c->ghash[i] = c->ngroups;
    return c->ngroups++;
}

const char *item_id(const Item *it) { return it->name + strlen(it->name) + 1; }
static const char *item_addr(const Item *it) { const char *id = item_id(it); return id + strlen(id) + 1; }

static void cat_add(Catalog *c, const char *name, const char *id, const char *addr, const char *icon, int group, int number)
{
    size_t a = strlen(name) + 1, b = strlen(id) + 1, d = strlen(addr) + 1;
    Item *it; char *p;
    if (group < 0) return;
    if (c->nitems == c->citems) {
        int n = c->citems ? c->citems * 2 : 1024;
        Item *q = realloc(c->items, n * sizeof *q);
        if (!q) return;
        c->items = q; c->citems = n;
    }
    p = room(c, a + b + d);
    if (!p) return;
    memcpy(p, name, a); memcpy(p + a, id, b); memcpy(p + a + b, addr, d);
    it = &c->items[c->nitems];
    it->name = p; it->icon = NULL; it->key = text_hash(*id ? id : name);
    it->group = group; it->number = number;
    if (icon && *icon) {
        /* versions of a channel come one after the other and share their icon */
        const char *last = c->nitems ? it[-1].icon : NULL;
        it->icon = last && !strcmp(last, icon) ? last : cat_str(c, icon);
        c->icons++;
    }
    c->groups[group].count++;
    c->nitems++;
}

/* The list is complete: returns the room that was not needed. */
static void cat_done(Catalog *c, int icons)
{
    Item *q = c->nitems ? realloc(c->items, c->nitems * sizeof *q) : NULL;
    if (q) { c->items = q; c->citems = c->nitems; }
    c->loaded = 1; c->with_icons = icons;
}

/* ---- M3U ---- */
typedef struct {
    Catalog *cat; int icons;
    char name[512], group[256], icon[ICON_URL], hdrs[1024]; int number;       /* of the entry being read */
    char line[16384]; size_t len;
} M3u;

static void copy(char *d, size_t dsz, const char *s, size_t n)
{
    if (n >= dsz) { n = dsz - 1; while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--; }
    memcpy(d, s, n); d[n] = 0;
}

static int is(const char *k, size_t n, const char *name) { return n == strlen(name) && !strncasecmp(k, name, n); }

/* #EXTINF:-1 tvg-chno="7" tvg-logo="http://.." group-title="News",Name
 * The name follows the first comma outside quotes, so it may contain commas itself. */
static void extinf(M3u *m, const char *l)
{
    const char *p = l, *name = NULL, *k, *e;
    char alt[512] = "", num[16] = "";
    m->group[0] = m->icon[0] = 0;
    for (;;) {
        size_t n;
        while (*p && *p != '"' && *p != ',') p++;
        if (!*p) break;
        if (*p == ',') { if (!name) name = p + 1; p++; continue; }
        e = strchr(p + 1, '"');
        if (!e) break;
        if (p > l && p[-1] == '=') {
            char *to = NULL; size_t max = 0;
            for (k = p - 1; k > l && (isalnum((unsigned char)k[-1]) || k[-1] == '-' || k[-1] == '_'); k--) ;
            n = p - 1 - k;
            if (is(k, n, "group-title")) { to = m->group; max = sizeof m->group; }
            else if (is(k, n, "tvg-name")) { to = alt; max = sizeof alt; }
            else if (is(k, n, "tvg-chno")) { to = num; max = sizeof num; }
            else if (m->icons && is(k, n, "tvg-logo") && (size_t)(e - p) < sizeof m->icon) { to = m->icon; max = sizeof m->icon; }
            if (to && !*to) copy(to, max, p + 1, e - p - 1);
        }
        p = e + 1;
    }
    if (!name) { name = strrchr(l, ','); name = name ? name + 1 : ""; }
    while (*name == ' ' || *name == '\t') name++;
    if (!*name) name = alt;
    copy(m->name, sizeof m->name, name, strlen(name));
    m->number = atoi(num);
}

/* An icon's address as a provider writes it, made complete. root: for those without a server, or NULL */
static const char *icon_address(const char *root, const char *v, char *out, size_t osz)
{
    size_t n = strlen(v);
    out[0] = 0;
    if (n < 5 || n >= ICON_URL) return out;
    if (!strncasecmp(v, "http://", 7) || !strncasecmp(v, "https://", 8)) snprintf(out, osz, "%s", v);
    else if (v[0] == '/' && v[1] == '/') snprintf(out, osz, "http:%s", v);
    else if (v[0] == '/' && root) snprintf(out, osz, "%s%s", root, v);
    if (strlen(out) >= ICON_URL) out[0] = 0;
    return out;
}

static void add_hdr(M3u *m, const char *k, const char *v)
{
    size_t n = strlen(m->hdrs);
    char enc[512];
    if (!*v) return;
    url_encode(enc, sizeof enc, v);
    snprintf(m->hdrs + n, sizeof m->hdrs - n, "%s%s=%s", n ? "&" : "", k, enc);
}

static void m3u_line(M3u *m, char *l, size_t n)
{
    char *e = l + n;
    while (l < e && isspace((unsigned char)*l)) l++;
    if (e - l >= 3 && !memcmp(l, "\xEF\xBB\xBF", 3)) l += 3;
    while (e > l && isspace((unsigned char)e[-1])) e--;
    *e = 0;
    if (e == l) return;
    if (*l != '#') {
        if (m->name[0]) {
            char *url = l, *tmp = NULL, icon[1024];
            if (m->hdrs[0]) {
                size_t sz = (e - l) + strlen(m->hdrs) + 2;
                tmp = malloc(sz);
                if (tmp) { snprintf(tmp, sz, "%s%c%s", l, strchr(l, '|') ? '&' : '|', m->hdrs); url = tmp; }
            }
            cat_add(m->cat, m->name, "", url, icon_address(NULL, m->icon, icon, sizeof icon), cat_group(m->cat, m->group[0] ? m->group : "Other", ""), m->number);
            free(tmp);
        }
        m->name[0] = m->group[0] = m->icon[0] = m->hdrs[0] = 0; m->number = 0;
    } else if (!strncasecmp(l, "#EXTINF", 7)) extinf(m, l);
    else if (!strncasecmp(l, "#EXTGRP:", 8)) {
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
    }
}

/* Takes the file in pieces of any size. Lines are read, and changed, where they are; only one that lies
 * across two pieces is put together in m->line. */
static void m3u_feed(M3u *m, char *p, size_t n)
{
    char *e = p + n, *q;
    for (; p < e; p = q + 1) {
        for (q = p; q < e && *q != '\n' && *q != '\r'; q++) ;
        if (q < e && !m->len) { m3u_line(m, p, q - p); continue; }
        n = q - p;
        if (n > sizeof m->line - 1 - m->len) n = sizeof m->line - 1 - m->len;
        memcpy(m->line + m->len, p, n); m->len += n;
        if (q < e) { m3u_line(m, m->line, m->len); m->len = 0; }
    }
}

int load_m3u(Catalog *c, const Source *s, int icons, volatile int *ab, volatile int *prog, int *status, char *err, size_t esz)
{
    char *buf = malloc(PIECE), url[1024], hdr[1024];
    M3u *m = calloc(1, sizeof *m);
    int r = -1, first = 1;
    Http *h = NULL; FILE *f = NULL;
    *status = 0;
    if (!buf || !m) { snprintf(err, esz, "Out of memory."); goto out; }
    if (s->url[0] == '/') {
        f = fopen(s->url, "rb");
        if (!f) { snprintf(err, esz, "Cannot open %.150s", s->url); goto out; }
    } else {
        url_split_headers(s->url, url, sizeof url, hdr, sizeof hdr);
        h = http_open(url, hdr, 0, 0, 0, ab, status, err, esz);
        if (!h) goto out;
    }
    m->cat = c; m->icons = icons;
    while ((r = f ? (int)fread(buf, 1, PIECE, f) : http_read(h, buf, PIECE)) > 0 && !*ab) {
        if (first && (unsigned char)buf[0] == 0x1f && r > 1 && (unsigned char)buf[1] == 0x8b) { snprintf(err, esz, "This playlist is a .gz file. Unpack it first."); r = -1; goto out; }
        first = 0;
        m3u_feed(m, buf, r);
        *prog = c->nitems;
    }
    m3u_line(m, m->line, m->len);
    if (*ab) { snprintf(err, esz, "Cancelled."); r = -1; }
    else if (r < 0 && !c->nitems) snprintf(err, esz, "The connection was lost while loading.");
    else if (!c->nitems) { snprintf(err, esz, "No channels found. Is this address an M3U playlist?"); r = -1; }
    else { r = 0; cat_done(c, icons); }
out:
    if (f) fclose(f);
    http_close(h);
    free(buf); free(m);
    return r;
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

/* server, user and password, ready to be part of an address */
typedef struct { char root[1024], user[800], pass[800]; } Login;
static void login(const Source *s, Login *l) { root(s, l->root, sizeof l->root); url_encode(l->user, sizeof l->user, s->user); url_encode(l->pass, sizeof l->pass, s->pass); }

static Http *api(const Source *s, const char *extra, volatile int *ab, char *err, size_t esz)
{
    char *url = malloc(4096); Login l;
    Http *h;
    if (!url) { snprintf(err, esz, "Out of memory."); return NULL; }
    login(s, &l);
    snprintf(url, 4096, "%s/player_api.php?username=%s&password=%s%s", l.root, l.user, l.pass, extra);
    h = http_open(url, NULL, 0, 0, HTTP_KEEP, ab, NULL, err, esz);
    free(url);
    return h;
}

void item_address(const Source *s, int kind, const Item *it, char *out, size_t osz)
{
    static const char *dir[] = { "live", "movie", "series" };
    Login l;
    if (s->type != SRC_XTREAM) { snprintf(out, osz, "%s", item_addr(it)); return; }
    login(s, &l);
    snprintf(out, osz, "%s/%s/%s/%s/%s.%s", l.root, dir[kind], l.user, l.pass, item_id(it), item_addr(it));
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
    char *buf = malloc(PIECE);
    JsonSplit js;
    int r;
    Http *h;
    if (!buf) { snprintf(err, esz, "Out of memory."); return -1; }
    h = api(s, extra, ab, err, esz);
    if (!h) { free(buf); return -1; }
    json_split_init(&js, cb, ctx);
    while ((r = http_read(h, buf, PIECE)) > 0) json_split_feed(&js, buf, r);
    json_split_free(&js);
    http_close(h); free(buf);
    if (r < 0) { snprintf(err, esz, ab && *ab ? "Cancelled." : "The connection was lost while loading."); return -1; }
    return 0;
}

int xtream_login(const Source *s, char *info, size_t isz, volatile int *ab, char *err, size_t esz)
{
    static const JsonKey key[] = { JSON_KEY("auth"), JSON_KEY("status"), JSON_KEY("exp_date") };
    size_t n; char *b, st[64]; JsonVal u, v[3];
    Http *h = api(s, "", ab, err, esz);
    int r = -1;
    if (!h) return -1;
    b = slurp(h, &n, 4 * 1024 * 1024); http_close(h);
    if (!b) { snprintf(err, esz, "Out of memory."); return -1; }
    u = json_get(b, n, "user_info");
    json_pick(u.p, u.n, key, v, 3);
    if (!u.p) snprintf(err, esz, "This server did not return account information. Check the address.");
    else if (json_num(v[0], 1) == 0) snprintf(err, esz, "Username or password rejected by the server.");
    else if (json_text(v[1], st, sizeof st) && st[0] && strcasecmp(st, "Active")) snprintf(err, esz, "This account is %s.", st);
    else { json_text(v[2], info, isz); r = 0; }
    free(b);
    return r;
}

typedef struct { Catalog *c; int kind, icons; char root[1024]; volatile int *prog; char cat[64]; int group; } X;

static void on_cat(void *ctx, const char *o, size_t n)
{
    static const JsonKey key[] = { JSON_KEY("category_id"), JSON_KEY("category_name") };
    X *x = ctx; char id[64], nm[256]; JsonVal v[2];
    json_pick(o, n, key, v, 2);
    if (!json_text(v[0], id, sizeof id)) return;
    if (!json_text(v[1], nm, sizeof nm) || !nm[0]) snprintf(nm, sizeof nm, "%s", id);
    cat_group(x->c, nm, id);
}

static void on_item(void *ctx, const char *o, size_t n)
{
    enum { ID, SERIES, ANYID, NAME, TITLE, CAT, EXT, NUM, ICON, N };
    static const JsonKey key[N] = { JSON_KEY("stream_id"), JSON_KEY("series_id"), JSON_KEY("id"), JSON_KEY("name"), JSON_KEY("title"), JSON_KEY("category_id"),
                                    JSON_KEY("container_extension"), JSON_KEY("num"), JSON_KEY("stream_icon") };
    X *x = ctx; char id[64], nm[512], cat[64], ext[16] = "", raw[ICON_URL], icon[1024] = ""; JsonVal v[N];
    json_pick(o, n, key, v, N);
    if (!json_text(v[x->kind == KIND_SERIES ? SERIES : ID], id, sizeof id) && !json_text(v[ANYID], id, sizeof id)) return;
    if ((!json_text(v[NAME], nm, sizeof nm) || !nm[0]) && !json_text(v[TITLE], nm, sizeof nm)) return;
    json_text(v[CAT], cat, sizeof cat);
    if (strcmp(cat, x->cat) || x->group < 0) { x->group = cat_group(x->c, "Other", cat); snprintf(x->cat, sizeof x->cat, "%s", cat); }      /* mostly the same as before */
    if (x->kind == KIND_LIVE) strcpy(ext, "ts"); else if (x->kind == KIND_MOVIE && (!json_text(v[EXT], ext, sizeof ext) || !ext[0])) strcpy(ext, "mp4");
    if (x->icons && v[ICON].n < sizeof raw - 8 && json_text(v[ICON], raw, sizeof raw)) icon_address(x->root, raw, icon, sizeof icon);
    cat_add(x->c, nm, id, ext, icon, x->group, json_num(v[NUM], 0));
    *x->prog = x->c->nitems;
}

int xtream_load(Catalog *c, const Source *s, int kind, int icons, volatile int *ab, volatile int *prog, char *err, size_t esz)
{
    static const char *cats[] = { "get_live_categories", "get_vod_categories", "get_series_categories" };
    static const char *lists[] = { "get_live_streams", "get_vod_streams", "get_series" };
    X x; char q[64];
    memset(&x, 0, sizeof x);
    x.c = c; x.kind = kind; x.icons = icons; x.prog = prog; x.group = -1;
    root(s, x.root, sizeof x.root);
    snprintf(q, sizeof q, "&action=%s", cats[kind]);
    if (stream(s, q, on_cat, &x, ab, err, esz)) return -1;
    snprintf(q, sizeof q, "&action=%s", lists[kind]);
    if (stream(s, q, on_item, &x, ab, err, esz)) { if (!c->nitems) return -1; err[0] = 0; }
    cat_done(c, icons);
    return 0;
}

static void on_ep(void *ctx, const char *o, size_t n)
{
    enum { ID, TITLE, EXT, SEASON, NUM, N };
    static const JsonKey key[N] = { JSON_KEY("id"), JSON_KEY("title"), JSON_KEY("container_extension"), JSON_KEY("season"), JSON_KEY("episode_num") };
    Catalog *c = ctx; char id[64], t[400], ext[16], nm[512], sn[32]; int ep; JsonVal v[N];
    json_pick(o, n, key, v, N);
    if (!json_text(v[ID], id, sizeof id)) return;
    json_text(v[TITLE], t, sizeof t);
    if (!json_text(v[EXT], ext, sizeof ext) || !ext[0]) strcpy(ext, "mp4");
    ep = json_num(v[NUM], 0);
    snprintf(nm, sizeof nm, "%d. %s", ep, t[0] ? t : "Episode");
    snprintf(sn, sizeof sn, "Season %d", (int)json_num(v[SEASON], 1));
    cat_add(c, nm, id, ext, NULL, cat_group(c, sn, ""), ep);
}
static void on_season(void *ctx, const char *o, size_t n)
{
    if (n && *o == '[') json_each(o, n, on_ep, ctx); else on_ep(ctx, o, n);
}

int xtream_episodes(Catalog *c, const Source *s, const char *sid, volatile int *ab, char *err, size_t esz)
{
    char q[160]; size_t n; char *b; JsonVal v; Http *h;
    snprintf(q, sizeof q, "&action=get_series_info&series_id=%s", sid);
    h = api(s, q, ab, err, esz);
    if (!h) return -1;
    b = slurp(h, &n, 16 * 1024 * 1024); http_close(h);
    if (!b) { snprintf(err, esz, "Out of memory."); return -1; }
    v = json_get(b, n, "episodes");
    if (v.p) json_each(v.p, v.n, on_season, c);     /* {"1":[...]} or [[...]] */
    free(b);
    if (!c->nitems) { snprintf(err, esz, "The server lists no episodes for this series."); return -1; }
    cat_done(c, 0);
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
    if (x->k >= 2 || !json_text(json_get(o, n, "title"), b, sizeof b)) return;
    unb64(b, t, sizeof t);
    l = strlen(x->out);
    snprintf(x->out + l, x->osz - l, "%s%s%s", l ? "   |   " : "", x->k ? "Next: " : "Now: ", t[0] ? t : "No title");
    x->k++;
}
int xtream_now_next(const Source *s, const char *id, char *out, size_t osz, volatile int *ab)
{
    char q[160], err[256]; size_t n; char *b; JsonVal v; NN x = { out, osz, 0 };
    Http *h;
    out[0] = 0;
    snprintf(q, sizeof q, "&action=get_short_epg&stream_id=%s&limit=2", id);
    h = api(s, q, ab, err, sizeof err);
    if (!h) return -1;
    b = slurp(h, &n, 1024 * 1024); http_close(h);
    if (!b) return -1;
    v = json_get(b, n, "epg_listings");
    if (v.p) json_each(v.p, v.n, on_epg, &x);
    free(b);
    return 0;
}
