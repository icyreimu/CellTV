/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* IPTV panels disagree about JSON types ("12" or 12 or null), so this reader is tolerant by
 * design, like OpenTV's XtreamApi.kt. It works on text and never builds a tree. */
#include <stdlib.h>
#include <string.h>
#include "celltv.h"

void json_split_init(JsonSplit *s, JsonObjCb cb, void *ctx) { memset(s, 0, sizeof *s); s->cb = cb; s->ctx = ctx; }
void json_split_free(JsonSplit *s) { free(s->buf); s->buf = NULL; }

/* Keeps the beginning of an object whose end is not here yet. */
static void keep(JsonSplit *s, const char *p, size_t n)
{
    if (s->len + n > s->cap) {
        size_t c = s->cap ? s->cap : 4096;
        char *b;
        while (c < s->len + n) c *= 2;
        b = c > 24 * 1024 * 1024 ? NULL : realloc(s->buf, c);
        if (!b) { s->bad = 1; return; }
        s->buf = b; s->cap = c;
    }
    memcpy(s->buf + s->len, p, n); s->len += n;
}

/* Lists can be 20 MB, so this only looks at what matters and hands out objects where they are; the few
 * that lie across two pieces are copied together first. */
void json_split_feed(JsonSplit *s, const char *p, size_t n)
{
    static const char mark[256] = { ['"'] = 1, ['{'] = 1, ['['] = 1, ['}'] = 1, [']'] = 1 };
    const char *e = p + n, *from = p;         /* where the current object begins in this piece */
    while (p < e) {
        char c;
        if (s->instr) {
            if (s->esc) { s->esc = 0; p++; continue; }
            while (p < e && *p != '"' && *p != '\\') p++;
            if (p < e) { if (*p == '"') s->instr = 0; else s->esc = 1; p++; }
            continue;
        }
        while (p < e && !mark[(unsigned char)*p]) p++;
        if (p == e) break;
        c = *p++;
        if (c == '"') s->instr = 1;
        else if (c == '{' || c == '[') {
            s->depth++;
            if (s->depth == 1 && c == '[') s->arr = 1;
            else if (!s->open && c == '{' && s->depth == (s->arr ? 2 : 1)) { s->open = s->depth; s->len = 0; s->bad = 0; from = p - 1; }
        } else {
            if (s->open && s->depth == s->open) {
                s->open = 0;
                if (s->len || s->bad) { if (!s->bad) keep(s, from, p - from); if (!s->bad) s->cb(s->ctx, s->buf, s->len); }
                else s->cb(s->ctx, from, p - from);
            }
            if (s->depth) s->depth--;
        }
    }
    if (s->open && !s->bad) keep(s, from, e - from);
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

/* Finds all the wanted keys directly inside an object in a single pass. */
void json_pick(const char *o, size_t len, const JsonKey *key, JsonVal *val, int nk)
{
    const char *p, *e = o + len;
    int i;
    memset(val, 0, nk * sizeof *val);
    if (!o) return;
    p = ws(o, e);
    if (p >= e || *p != '{') return;
    p++;
    while ((p = ws(p, e)) < e && *p == '"') {
        const char *k = p + 1, *ke = skip(p, e), *v, *ve;
        size_t kl = ke - 1 - k;
        p = ws(ke, e);
        if (p >= e || *p != ':') return;
        v = ws(p + 1, e); ve = skip(v, e); p = ve;
        for (i = 0; i < nk; i++) if (kl == key[i].n && *k == *key[i].s && !memcmp(k, key[i].s, kl) && !val[i].p) {
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\n' || ve[-1] == '\r' || ve[-1] == '\t')) ve--;
            val[i].p = v; val[i].n = ve - v;
            break;
        }
    }
}

JsonVal json_get(const char *o, size_t len, const char *key)
{
    JsonKey k = { key, strlen(key) }; JsonVal v;
    json_pick(o, len, &k, &v, 1);
    return v;
}

static unsigned h4(const char *p) { unsigned v = 0; int i; for (i = 0; i < 4; i++) { char c = p[i]; v = v * 16 + (c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'); } return v & 0xffff; }

int json_text(JsonVal val, char *o, size_t osz)
{
    const char *v = val.p;
    size_t n = val.n, i, k = 0;
    o[0] = 0;
    if (!v || (n == 4 && !memcmp(v, "null", 4))) return 0;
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
    return 1;
}

long json_num(JsonVal val, long def)
{
    char t[64], *e; long v;
    if (!json_text(val, t, sizeof t)) return def;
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
