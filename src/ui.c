/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* Drawing into a 1280x720 canvas, with text from TrueType fonts. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "celltv.h"
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"

extern const unsigned char font_ttf[]; extern const unsigned int font_ttf_size;
/* The console's own fonts cover scripts that the built-in one lacks. */
static const char *extra[] = { "/dev_flash/data/font/SCE-PS3-NR-R-JPN.TTF", "/dev_flash/data/font/SCE-PS3-YG-R-KOR.TTF",
                               "/dev_flash/data/font/SCE-PS3-DH-R-CGB.TTF" };
#define NF 4
static struct { stbtt_fontinfo i; int ok, tried; } fonts[NF];
static uint32_t *T;

typedef struct { int cp, size, w, h, ox, oy; float adv; unsigned char *px; } Glyph;      /* icons: see icon() */
#define GC 4096
static Glyph *cache;

void ui_target(uint32_t *p) { T = p; }

void ui_init(void)
{
    cache = calloc(GC, sizeof *cache);
    fonts[0].tried = 1;
    fonts[0].ok = stbtt_InitFont(&fonts[0].i, font_ttf, 0);
}

/* Reading one of the console's fonts takes a moment and some megabytes, so it must be worth it: symbols
 * and emoji, which many channel names contain, are not in there. */
static int cjk(int cp)
{ return (cp >= 0x1100 && cp < 0x1200) || (cp >= 0x2E80 && cp < 0xD800) || (cp >= 0xF900 && cp < 0xFB00) || (cp >= 0xFE30 && cp < 0xFE50) || (cp >= 0xFF00 && cp < 0xFFF0) || (cp >= 0x20000 && cp < 0x32000); }
static int hangul(int cp) { return (cp >= 0x1100 && cp < 0x1200) || (cp >= 0x3130 && cp < 0x3190) || (cp >= 0xA960 && cp < 0xA980) || (cp >= 0xAC00 && cp < 0xD800); }

static int font_for(int cp)
{
    int i;
    for (i = 0; i < NF; i++) {
        if (i && (!cjk(cp) || (i == 2) != hangul(cp))) continue;       /* number 2 is the Korean one */
        if (!fonts[i].tried) {
            FILE *f = fopen(extra[i - 1], "rb");
            fonts[i].tried = 1;
            if (f) {
                long n; unsigned char *b;
                fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
                b = n > 0 && n < 12000000 ? malloc(n) : NULL;
                if (b && fread(b, 1, n, f) == (size_t)n) fonts[i].ok = stbtt_InitFont(&fonts[i].i, b, stbtt_GetFontOffsetForIndex(b, 0));
                if (b && !fonts[i].ok) free(b);
                fclose(f);
            }
        }
        if (fonts[i].ok && stbtt_FindGlyphIndex(&fonts[i].i, cp)) return i;
    }
    return -1;
}

static Glyph *glyph(int cp, int size)
{
    Glyph *g = &cache[((unsigned)cp * 31 + size * 977) % GC];
    int fi; float sc; stbtt_fontinfo *f; int adv, lsb;
    if (g->adv && g->cp == cp && g->size == size) return g;
    free(g->px); memset(g, 0, sizeof *g);
    g->cp = cp; g->size = size;
    fi = cp < 32 ? 0 : font_for(cp);
    if (fi < 0) { g->adv = 0.0001f; return g; }          /* nothing to draw, e.g. emoji */
    f = &fonts[fi].i; sc = stbtt_ScaleForPixelHeight(f, size);
    stbtt_GetCodepointHMetrics(f, cp, &adv, &lsb);
    g->adv = adv * sc + 0.0001f;
    g->px = stbtt_GetCodepointBitmap(f, sc, sc, cp, &g->w, &g->h, &g->ox, &g->oy);
    return g;
}

static int utf8(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    int c = *p++, n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (n) { c &= 0x3F >> n; while (n-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 63); }
    else if (c >= 0x80) c = '?';
    *s = (const char *)p;
    return c;
}

static inline uint32_t mix(uint32_t d, uint32_t s, unsigned a)
{
    uint32_t rb = d & 0xFF00FF, g = d & 0xFF00;
    rb += (((s & 0xFF00FF) - rb) * a) >> 8; g += (((s & 0xFF00) - g) * a) >> 8;
    return 0xFF000000 | (rb & 0xFF00FF) | (g & 0xFF00);
}
uint32_t ui_mix(uint32_t from, uint32_t to, float t) { return mix(from, to, t <= 0 ? 0 : t >= 1 ? 256 : (unsigned)(t * 256)) & 0xFFFFFF; }

/* What is drawn can be moved, faded and limited to a rectangle. */
static int CX0, CY0, CX1 = UI_W, CY1 = UI_H, OX, OY;
static unsigned A = 256;
void ui_clip(int x, int y, int w, int h)
{
    CX0 = x + OX; CY0 = y + OY; CX1 = CX0 + w; CY1 = CY0 + h;
    if (CX0 < 0) CX0 = 0;
    if (CY0 < 0) CY0 = 0;
    if (CX1 > UI_W) CX1 = UI_W;
    if (CY1 > UI_H) CY1 = UI_H;
}
void ui_noclip(void) { CX0 = CY0 = 0; CX1 = UI_W; CY1 = UI_H; }
void ui_offset(int x, int y) { OX = x; OY = y; }
void ui_alpha(float a) { A = a <= 0 ? 0 : a >= 1 ? 256 : (unsigned)(a * 256); }

/* The PS3's processor reads memory into its cache before it writes there, 128 bytes at a time. All of them
 * will be overwritten here, so it is told not to bother; that halves the traffic. */
#ifdef __PPU__
#define CLAIM(p) asm volatile("dcbz 0,%0" : : "r"(p) : "memory")
#else
#define CLAIM(p)
#endif
static void fill_row(uint32_t *p, int n, uint32_t c)
{
    uint64_t cc = (uint64_t)c << 32 | c;
    for (; n > 0 && (uintptr_t)p & 127; n--) *p++ = c;
    for (; n >= 32; n -= 32) {
        uint64_t *q = (uint64_t *)p, *e = q + 16;
        CLAIM(q);
        for (; q < e; q += 4) { q[0] = cc; q[1] = cc; q[2] = cc; q[3] = cc; }
        p = (uint32_t *)e;
    }
    while (n-- > 0) *p++ = c;
}

void ui_fill(int x, int y, int w, int h, uint32_t c)
{
    int i, j;
    x += OX; y += OY;
    if (x < CX0) { w += x - CX0; x = CX0; }
    if (y < CY0) { h += y - CY0; y = CY0; }
    if (x + w > CX1) w = CX1 - x;
    if (y + h > CY1) h = CY1 - y;
    if (w <= 0 || h <= 0 || !A) return;
    c |= 0xFF000000;
    if (A < 256) {
        for (j = 0; j < h; j++) { uint32_t *p = T + (y + j) * UI_W + x; for (i = 0; i < w; i++) p[i] = mix(p[i], c, A); }
        return;
    }
    for (j = 0; j < h; j++) fill_row(T + (y + j) * UI_W + x, w, c);
}

/* A finished picture; only its corners let anything shine through. */
void ui_image(int x, int y, int w, int h, const uint32_t *pix, float alpha)
{
    int i, j, i0, i1, j0, j1; unsigned a = alpha <= 0 ? 0 : alpha >= 1 ? A : (unsigned)(alpha * A);
    x += OX; y += OY;
    i0 = x < CX0 ? CX0 - x : 0; i1 = x + w > CX1 ? CX1 - x : w;
    j0 = y < CY0 ? CY0 - y : 0; j1 = y + h > CY1 ? CY1 - y : h;
    if (i1 <= i0 || !a) return;
    for (j = j0; j < j1; j++) {
        const uint32_t *s = pix + j * w; uint32_t *d = T + (y + j) * UI_W + x;
        if (a == 256 && (s[0] & s[w - 1]) >= 0xFF000000) { memcpy(d + i0, s + i0, (i1 - i0) * 4); continue; }
        for (i = i0; i < i1; i++) { unsigned c = s[i] >> 24; d[i] = mix(d[i], s[i], (c + (c >> 7)) * a >> 8); }
    }
}

/* one pixel, x and y already moved; cov 0..256 */
static inline void dot(int x, int y, uint32_t c, unsigned cov)
{
    if (x >= CX0 && x < CX1 && y >= CY0 && y < CY1) { uint32_t *d = T + y * UI_W + x; *d = mix(*d, c, cov * A >> 8); }
}

void ui_round(int x, int y, int w, int h, int r, uint32_t c)
{
    static unsigned short corner[17][16 * 16]; static char made[17];
    int i, j;
    if (r > 16) r = 16;
    if (2 * r > h) r = h / 2;
    if (2 * r > w) r = w / 2;
    if (r <= 0) { ui_fill(x, y, w, h, c); return; }
    if (!made[r]) {
        for (j = 0; j < r; j++) for (i = 0; i < r; i++) {
            int sx, sy, n = 0;
            for (sy = 0; sy < 4; sy++) for (sx = 0; sx < 4; sx++) {
                float dx = r - i - (sx + .5f) / 4, dy = r - j - (sy + .5f) / 4;
                n += dx * dx + dy * dy <= r * r;
            }
            corner[r][j * 16 + i] = n * 16;
        }
        made[r] = 1;
    }
    ui_fill(x, y + r, w, h - 2 * r, c); ui_fill(x + r, y, w - 2 * r, r, c); ui_fill(x + r, y + h - r, w - 2 * r, r, c);
    x += OX; y += OY;
    for (j = 0; j < r; j++) for (i = 0; i < r; i++) {
        unsigned n = corner[r][j * 16 + i];
        if (!n) continue;
        dot(x + i, y + j, c, n);         dot(x + w - 1 - i, y + j, c, n);
        dot(x + i, y + h - 1 - j, c, n); dot(x + w - 1 - i, y + h - 1 - j, c, n);
    }
}

/* ---- controller buttons ----
 * They are written into texts as the private characters I_CROSS and so on, so that they take part in
 * measuring, wrapping and shortening like any letter. Drawn from formulas, once per size. */
#define ICON0 0xE000
enum { G_CROSS, G_CIRCLE, G_SQUARE, G_TRI, G_L1, G_R1, G_L2, G_R2, G_SEL, G_UD, G_LR, NICON };
typedef struct { int size, w, h; unsigned char *body, *mark; } Icon;      /* two layers, each with its colour */
static Icon icons[NICON][4];
static const uint32_t markcol[NICON] = { 0x8EAAF7, 0xF0707C, 0xE58FD0, 0x4FD0A8, C_TEXT, C_TEXT, C_TEXT, C_TEXT, C_TEXT, C_TEXT, C_TEXT };
#define BODYCOL 0x2C3243

static float seg(float x, float y, float ax, float ay, float bx, float by)
{
    float px = x - ax, py = y - ay, vx = bx - ax, vy = by - ay, t = (px * vx + py * vy) / (vx * vx + vy * vy);
    t = t < 0 ? 0 : t > 1 ? 1 : t; px -= vx * t; py -= vy * t;
    return sqrtf(px * px + py * py);
}
static float rbox(float x, float y, float hw, float hh, float r)
{
    float dx = fabsf(x) - hw + r, dy = fabsf(y) - hh + r, ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
    return sqrtf(ox * ox + oy * oy) + (dx > dy ? (dx < 0 ? dx : 0) : (dy < 0 ? dy : 0)) - r;
}
static unsigned char cover(float dist) { float a = .5f - dist; return a <= 0 ? 0 : a >= 1 ? 255 : (unsigned char)(a * 255); }
static float tri(float x, float y, float s, float dir)      /* small filled arrow, pointing up (dir -1) or down */
{ float yy = y * dir, a = (fabsf(x) * .866f + yy * .5f) - s * .5f, b = -yy - s * .5f; return a > b ? a : b; }

static Icon *icon(int k, int text)
{
    static const char *const label[NICON] = { 0, 0, 0, 0, "L1", "R1", "L2", "R2", "SELECT" };
    int i, x, y, size = text * 4 / 3;
    Icon *c = NULL;
    for (i = 0; i < 4; i++) if (icons[k][i].size == size) return &icons[k][i];
    for (i = 0; i < 3 && icons[k][i].size; i++) ;
    c = &icons[k][i];
    free(c->body); free(c->mark);
    c->size = size; c->h = size | 1; c->w = size | 1;
    if (label[k]) c->w = ui_text_w(size * (k >= G_SEL ? 48 : 60) / 100, label[k]) + size / 2;
    c->body = calloc(1, c->w * c->h); c->mark = calloc(1, c->w * c->h);
    if (!c->body || !c->mark) { c->w = c->h = 0; return c; }
    for (y = 0; y < c->h; y++) for (x = 0; x < c->w; x++) {
        float px = x + .5f - c->w * .5f, py = y + .5f - c->h * .5f, r = size * .5f, q = size * .235f, lw = size * .05f, b, m = 9;
        if (k <= G_TRI) b = sqrtf(px * px + py * py) - r;
        else if (label[k]) b = rbox(px, py, c->w * .5f, r * (k >= G_SEL ? .72f : .8f), size * .22f);
        else { float v = rbox(px, py, size * .19f, r, size * .1f), h = rbox(px, py, r, size * .19f, size * .1f); b = v < h ? v : h; }
        if (k == G_CROSS) { float d1 = seg(px, py, -q, -q, q, q), d2 = seg(px, py, -q, q, q, -q); m = (d1 < d2 ? d1 : d2) - lw; }
        else if (k == G_CIRCLE) m = fabsf(sqrtf(px * px + py * py) - size * .27f) - lw;
        else if (k == G_SQUARE) m = fabsf(rbox(px, py, size * .235f, size * .235f, .6f)) - lw;
        else if (k == G_TRI) {
            float t = size * .29f, ty = py - size * .03f, d1 = seg(px, ty, 0, -t, t * .95f, t * .62f), d2 = seg(px, ty, 0, -t, -t * .95f, t * .62f), d3 = seg(px, ty, -t * .95f, t * .62f, t * .95f, t * .62f);
            m = (d1 < d2 ? d1 : d2); m = (m < d3 ? m : d3) - lw;
        } else if (k == G_UD || k == G_LR) {
            float ax = k == G_UD ? px : py, ay = k == G_UD ? py : px, d1 = tri(ax, ay + size * .33f, size * .19f, -1), d2 = tri(ax, ay - size * .33f, size * .19f, 1);
            m = d1 < d2 ? d1 : d2;
        }
        c->body[y * c->w + x] = cover(b); c->mark[y * c->w + x] = cover(m);
    }
    if (label[k]) {          /* the letters go into the mark layer */
        int ts = size * (k >= G_SEL ? 48 : 60) / 100; float at = (c->w - ui_text_w(ts, label[k])) * .5f; const char *s = label[k];
        while (*s) {
            Glyph *g = glyph(*s++, ts); int gx = (int)(at + .5f) + g->ox, gy = (int)(c->h * .5f + ts * .36f + .5f) + g->oy, u, v;
            for (v = 0; g->px && v < g->h; v++) for (u = 0; u < g->w; u++) if (gx + u >= 0 && gx + u < c->w && gy + v >= 0 && gy + v < c->h) { unsigned char *d = &c->mark[(gy + v) * c->w + gx + u]; if (g->px[v * g->w + u] > *d) *d = g->px[v * g->w + u]; }
            at += g->adv;
        }
    }
    return c;
}
static int is_icon(int cp) { return cp >= ICON0 && cp < ICON0 + NICON; }
static float icon_adv(int cp, int size) { return icon(cp - ICON0, size)->w + size * .32f; }

static void icon_draw(int cp, int x, int y, int size)       /* y = top of the text line */
{
    Icon *c = icon(cp - ICON0, size); int i, j, k = cp - ICON0;
    x += OX; y += OY + (int)(size * .47f + .5f) - c->h / 2;
    for (j = 0; j < c->h; j++) for (i = 0; i < c->w; i++) {
        unsigned b = c->body[j * c->w + i], m = c->mark[j * c->w + i];
        if (b) dot(x + i, y + j, BODYCOL, b + (b >> 7));
        if (m) dot(x + i, y + j, markcol[k], m + (m >> 7));
    }
}

static float advance(int cp, int size) { return is_icon(cp) ? icon_adv(cp, size) : glyph(cp, size)->adv; }

int ui_text_w(int size, const char *s)
{
    float w = 0;
    while (*s) w += advance(utf8(&s), size);
    return (int)(w + .99f);
}

int ui_text(int x, int y, int size, uint32_t c, const char *s, int maxw)
{
    float px = x, end = maxw > 0 ? x + maxw : 1e9f, dots = 0;
    int base = y + OY + size * 4 / 5, cut = 0;
    if (maxw > 0 && ui_text_w(size, s) > maxw) { cut = 1; dots = glyph(0x2026, size)->adv; }
    if (!A) return 0;
    while (*s || cut == 2) {
        Glyph *g; int i, j, gx, gy, cp = 0x2026, i0, i1, j0, j1;
        if (cut != 2) {
            cp = utf8(&s);
            if (cut == 1 && px + advance(cp, size) + dots > end) { cp = 0x2026; cut = 2; }
        }
        if (is_icon(cp)) { icon_draw(cp, (int)(px + .5f), y, size); px += icon_adv(cp, size); continue; }
        g = glyph(cp, size);
        gx = (int)(px + .5f) + OX + g->ox; gy = base + g->oy;
        i0 = gx < CX0 ? CX0 - gx : 0; i1 = gx + g->w > CX1 ? CX1 - gx : g->w;
        j0 = gy < CY0 ? CY0 - gy : 0; j1 = gy + g->h > CY1 ? CY1 - gy : g->h;
        for (j = j0; g->px && j < j1; j++) {
            const unsigned char *q = g->px + j * g->w; uint32_t *d = T + (gy + j) * UI_W + gx;
            for (i = i0; i < i1; i++) { unsigned a = q[i]; if (a) d[i] = mix(d[i], c, (a + (a >> 7)) * A >> 8); }
        }
        px += g->adv;
        if (cut == 2) break;
    }
    return (int)(px - x + .99f);
}

/* Eight dots going round; phase in turns. */
void ui_spinner(int cx, int cy, int r, uint32_t c, float phase)
{
    unsigned a = A; int i;
    for (i = 0; i < 8; i++) {
        static const signed char p[8][2] = { {0,-100},{71,-71},{100,0},{71,71},{0,100},{-71,71},{-100,0},{-71,-71} };
        float t = i / 8.f - phase; t -= floorf(t);          /* 0 = the leading dot */
        A = (unsigned)(a * (.15f + .85f * t * t));
        ui_round(cx + p[i][0] * r / 100 - r / 7, cy + p[i][1] * r / 100 - r / 7, r * 2 / 7 | 1, r * 2 / 7 | 1, r / 7, c);
    }
    A = a;
}
