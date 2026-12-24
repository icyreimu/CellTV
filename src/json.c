/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* IPTV panels disagree about JSON types ("12" or 12 or null), so this reader is tolerant by
 * design, like OpenTV's XtreamApi.kt. It works on text and never builds a tree. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "celltv.h"

void json_split_init(JsonSplit *s, JsonObjCb cb, void *ctx) { memset(s, 0, sizeof *s); s->cb = cb; s->ctx = ctx; }
void json_split_free(JsonSplit *s) { free(s->buf); s->buf = NULL; }

static void push(JsonSplit *s, char c)
{
    if (s->len + 1 >= s->cap) {
        size_t n = s->cap ? s->cap * 2 : 4096;
        char *b = n > 24 * 1024 * 1024 ? NULL : realloc(s->buf, n);
        if (!b) return;
        s->buf = b; s->cap = n;
    }
    s->buf[s->len++] = c;
}

void json_split_feed(JsonSplit *s, const char *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        char c = p[i];
        int cap = s->cap_depth;          /* depth at which the captured object lives, 0 = none */
        if (s->instr) {
            if (cap) push(s, c);
            if (s->esc) s->esc = 0; else if (c == '\\') s->esc = 1; else if (c == '"') s->instr = 0;
            continue;
        }
        if (c == '"') { s->instr = 1; if (cap) push(s, c); continue; }
        if (c == '[' || c == '{') {
            s->depth++;
            if (s->depth == 1 && c == '[') { s->arr = 1; continue; }
            if (!cap && c == '{' && s->depth == (s->arr ? 2 : 1)) { s->cap_depth = s->depth; s->len = 0; }
            if (s->cap_depth) push(s, c);
        } else if (c == ']' || c == '}') {
            if (cap) push(s, c);
            if (cap && s->depth == cap) { s->cap_depth = 0; s->cb(s->ctx, s->buf, s->len); }
            if (s->depth) s->depth--;
        } else if (cap) push(s, c);
    }
}

static const char *ws(const char *p, const char *e) { while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',')) p++; return p; }
static const char *skip(const char *p, const char *e)
{
    int d = 0;
    if (p < e && *p != '"' && *p != '{' && *p != '[') { while (p < e && *p != ',' && *p != '}' && *p != ']') p++; return p; }
    for (; p < e; p++) {
        if (*p == '"') { for (p++; p < e && *p != '"'; p++) if (*p == '\\') p++; if (!d) return p < e ? p + 1 : e; }
        else if (*p == '{' || *p == '[') d++;
        else if (*p == '}' || *p == ']') { if (--d == 0) return p + 1; }
    }
    return e;
}

const char *json_find(const char *o, size_t len, const char *key, size_t *vlen)
{
    const char *p = o, *e = o + len;
    size_t kl = strlen(key);
    p = ws(p, e);
    if (p >= e || *p != '{') return NULL;
    p++;
    while ((p = ws(p, e)) < e && *p == '"') {
        const char *k = p + 1, *ke = skip(p, e), *v, *ve;
        p = ws(ke, e);
        if (p >= e || *p != ':') return NULL;
        v = ws(p + 1, e); ve = skip(v, e);
        if ((size_t)(ke - 1 - k) == kl && !memcmp(k, key, kl)) {
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\n' || ve[-1] == '\r' || ve[-1] == '\t')) ve--;
            *vlen = ve - v;
            return v;
        }
        p = ve;
    }
    return NULL;
}

static unsigned h4(const char *p) { unsigned v = 0; int i; for (i = 0; i < 4; i++) { char c = p[i]; v = v * 16 + (c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'); } return v & 0xffff; }

void json_decode(const char *v, size_t n, char *o, size_t osz)
{
    size_t i, k = 0;
    if (n >= 2 && *v == '"') { v++; n -= 2; }
    for (i = 0; i < n && k + 5 < osz; i++) {
        unsigned c = (unsigned char)v[i];
        if (c != '\\' || i + 1 >= n) { o[k++] = c; continue; }
        c = v[++i];
        if (c == 'n' || c == 'r' || c == 't') o[k++] = ' ';
        else if (c == 'u' && i + 4 < n) {
            c = h4(v + i + 1); i += 4;
            if (c >= 0xD800 && c < 0xDC00 && i + 6 < n && v[i + 1] == '\\' && v[i + 2] == 'u') { c = 0x10000 + ((c - 0xD800) << 10) + (h4(v + i + 3) - 0xDC00); i += 6; }
            if (c < 0x80) o[k++] = c;
            else if (c < 0x800) { o[k++] = 0xC0 | c >> 6; o[k++] = 0x80 | (c & 63); }
            else if (c < 0x10000) { o[k++] = 0xE0 | c >> 12; o[k++] = 0x80 | (c >> 6 & 63); o[k++] = 0x80 | (c & 63); }
            else { o[k++] = 0xF0 | (c >> 18 & 7); o[k++] = 0x80 | (c >> 12 & 63); o[k++] = 0x80 | (c >> 6 & 63); o[k++] = 0x80 | (c & 63); }
        } else o[k++] = c;
    }
    o[k] = 0;
}

int json_str(const char *obj, size_t len, const char *key, char *out, size_t osz)
{
    size_t n; const char *v = json_find(obj, len, key, &n);
    out[0] = 0;
    if (!v || (n == 4 && !memcmp(v, "null", 4))) return 0;
    json_decode(v, n, out, osz);
    return 1;
}

long json_int(const char *obj, size_t len, const char *key, long def)
{
    char t[64], *e; long v;
    if (!json_str(obj, len, key, t, sizeof t)) return def;
    v = strtol(t, &e, 10);
    return e == t ? def : v;
}

void json_each(const char *v, size_t n, JsonObjCb cb, void *ctx)
{
    const char *p = v, *e = v + n;
    int isobj;
    p = ws(p, e);
    if (p >= e || (*p != '[' && *p != '{')) return;
    isobj = *p++ == '{';
    while ((p = ws(p, e)) < e && *p != ']' && *p != '}') {
        const char *q;
        if (isobj) { p = ws(skip(p, e), e); if (p >= e || *p != ':') return; p = ws(p + 1, e); }
        q = skip(p, e);
        if (q <= p) return;
        if (*p == '{' || *p == '[') cb(ctx, p, q - p);
        p = q;
    }
}
