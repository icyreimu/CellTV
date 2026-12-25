/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* Turns an icon of any size and format into a small tile. PNG, by far the most common, is read here and
 * shrunk row by row while it is being unpacked, so that even a huge one takes little memory; the other
 * formats go through FFmpeg. The files come from strangers: nothing in them is trusted. */
#include <stdlib.h>
#include <string.h>
#include "libavcodec/avcodec.h"
#include "libavutil/pixdesc.h"
#include "celltv.h"

/* ---- shrinking, first half: whole blocks of pixels are added up into a grid ---- */
#define GRID 192                       /* its size at most; enough for a good picture of 60x34 */
#define MAX_SIDE 10000
#define MAX_PIXELS 12000000
typedef struct {
    int w, h, k, gw, gh;               /* the picture; pixels per side of a block; the grid */
    uint32_t sum[GRID * GRID][4];      /* opacity, and red, green, blue times opacity */
} Grid;

static int grid_start(Grid *g, int w, int h)
{
    if (w < 1 || h < 1 || w > MAX_SIDE || h > MAX_SIDE || w * h > MAX_PIXELS) return -1;
    g->w = w; g->h = h; g->k = ((w > h ? w : h) + GRID - 1) / GRID;
    g->gw = (w + g->k - 1) / g->k; g->gh = (h + g->k - 1) / g->k;
    memset(g->sum, 0, (size_t)g->gw * g->gh * sizeof *g->sum);
    return 0;
}

/* Adds n pixels (red, green, blue, opacity) of line y, starting at x0, dx apart. */
static void grid_add(Grid *g, int y, int x0, int dx, int n, const uint8_t *p)
{
    uint32_t (*c)[4] = g->sum + y / g->k * g->gw;
    if (dx > 1) {                      /* interlaced */
        for (; n > 0; n--, x0 += dx, p += 4) if (p[3]) {
            uint32_t *q = c[x0 / g->k]; unsigned a = p[3];
            q[0] += a; q[1] += p[0] * a; q[2] += p[1] * a; q[3] += p[2] * a;
        }
        return;
    }
    while (n > 0) {
        /* added up in registers: on this processor, reading what was just written costs dearly */
        uint32_t a = 0, r = 0, gr = 0, b = 0; int m = n < g->k ? n : g->k;
        for (n -= m; m > 0; m--, p += 4) {
            unsigned o = p[3];
            if (!o) continue;
            a += o; r += p[0] * o; gr += p[1] * o; b += p[2] * o;
        }
        (*c)[0] += a; (*c)[1] += r; (*c)[2] += gr; (*c)[3] += b;
        c++;
    }
}

/* ---- second half: the tile ---- */
#define DARK_TILE  0x1C202C
#define LIGHT_TILE 0xE9EBF2
#define RADIUS 6

/* Block sums to averages, 0..255 in steps of 1/256. */
static void average(Grid *g)
{
    int x, y, i, k = g->k, lastw = g->w - (g->gw - 1) * k, lasth = g->h - (g->gh - 1) * k;
    uint64_t inva = 0, invc = 0; unsigned was = 0;
    uint32_t *c = g->sum[0];
    for (y = 0; y < g->gh; y++) for (x = 0; x < g->gw; x++, c += 4) {
        unsigned n = (x == g->gw - 1 ? lastw : k) * (y == g->gh - 1 ? lasth : k);
        if (n != was) { inva = ((uint64_t)256 << 32) / n; invc = ((uint64_t)256 << 32) / (255 * n); was = n; }
        c[0] = (uint32_t)(c[0] * inva >> 32);
        for (i = 1; i < 4; i++) c[i] = (uint32_t)(c[i] * invc >> 32);
    }
}

typedef struct { int x0, y0, x1, y1; } Box;
static void include(Box *b, int x, int y) { if (x < b->x0) b->x0 = x; if (y < b->y0) b->y0 = y; if (x >= b->x1) b->x1 = x + 1; if (y >= b->y1) b->y1 = y + 1; }
static unsigned apart(const uint32_t *a, const uint32_t *b) { return abs((int)(a[1] - b[1])) + abs((int)(a[2] - b[2])) + abs((int)(a[3] - b[3])); }
static uint32_t rgb(const uint32_t *c) { return (c[1] >> 8) << 16 | (c[2] >> 8) << 8 | c[3] >> 8; }

/* cuts the corners of a tile round */
static void round_off(uint32_t *out)
{
    int x, y, i, sx, sy;
    for (y = 0; y < RADIUS; y++) for (x = 0; x < RADIUS; x++) {
        uint32_t cover = 0;
        for (sy = 1; sy < 8; sy += 2) for (sx = 1; sx < 8; sx += 2) { int dx = (RADIUS - x) * 8 - sx, dy = (RADIUS - y) * 8 - sy; cover += dx * dx + dy * dy <= RADIUS * RADIUS * 64; }
        cover = cover >= 16 ? 255 : cover * 16;
        for (i = 0; i < 4; i++) { uint32_t *q = out + (i & 1 ? ICON_H - 1 - y : y) * ICON_W + (i & 2 ? ICON_W - 1 - x : x); *q = (*q & 0xFFFFFF) | cover << 24; }
    }
}

void blank_icon(uint32_t *out)
{
    int x, y;
    for (y = 0; y < ICON_H; y++) for (x = 0; x < ICON_W; x++) {
        /* a small television */
        int set = x >= 20 && x < 40 && y >= 8 && y < 22 && !(x >= 22 && x < 38 && y >= 10 && y < 20), foot = x >= 25 && x < 35 && (y == 24 || y == 25);
        out[y * ICON_W + x] = 0xFF000000 | (set || foot ? 0x3A4154 : DARK_TILE);
    }
    round_off(out);
}

/* Chooses a background on which the icon can be seen, cuts off empty margins, and fits the rest into the
 * middle. Returns 0 if there is nothing to see. */
static int compose(Grid *g, uint32_t *out)
{
    const uint32_t (*c)[4] = (const uint32_t (*)[4])g->sum;
    int x, y, i, n = g->gw * g->gh, solid = 0, bw, bh, tw, th, tx, ty;
    int maxw = ICON_W - 6, maxh = ICON_H - 6;
    uint32_t back = DARK_TILE; Box b = { GRID, GRID, 0, 0 };

    average(g);
    for (i = 0; i < n; i++) solid += c[i][0] >= 250 * 256;
    if (solid >= n - n / 100) {
        /* no transparency: if the edge has one colour, that is the background, and the tile gets it too */
        uint32_t edge[4] = { 0 }; int m = 0, plain = 1;
        for (y = 0; y < g->gh; y++) for (x = 0; x < g->gw; x += y && y < g->gh - 1 && g->gw > 1 ? g->gw - 1 : 1) { for (i = 1; i < 4; i++) edge[i] += c[y * g->gw + x][i]; m++; }
        for (i = 1; i < 4; i++) edge[i] /= m;
        for (y = 0; y < g->gh; y++) for (x = 0; x < g->gw; x += y && y < g->gh - 1 && g->gw > 1 ? g->gw - 1 : 1) if (apart(c[y * g->gw + x], edge) > 40 * 256) plain = 0;
        if (plain) {
            back = rgb(edge);
            for (y = 0; y < g->gh; y++) for (x = 0; x < g->gw; x++) if (apart(c[y * g->gw + x], edge) > 40 * 256) include(&b, x, y);
        } else { b.x0 = b.y0 = 0; b.x1 = g->gw; b.y1 = g->gh; maxw = ICON_W; maxh = ICON_H; }
    } else {
        uint64_t all = 0, light = 0, bright = 0;
        for (y = 0; y < g->gh; y++) for (x = 0; x < g->gw; x++) {
            const uint32_t *q = c[y * g->gw + x]; uint32_t l;
            if (q[0] < 12 * 256) continue;
            include(&b, x, y);
            l = (77 * q[1] + 150 * q[2] + 29 * q[3]) >> 8;       /* brightness, times opacity */
            all += q[0]; light += l; if (l * 255 > q[0] * 110) bright += q[0];
        }
        /* a dark logo would vanish on a dark tile */
        if (light * 255 < all * 72 && bright * 9 < all * 2) back = LIGHT_TILE;
    }
    bw = b.x1 - b.x0; bh = b.y1 - b.y0;
    if (bw <= 0 || bh <= 0) return 0;

    /* fit; never larger than it is */
    tw = bw; th = bh;
    if (tw > maxw) { th = (th * maxw + tw / 2) / tw; tw = maxw; }
    if (th > maxh) { tw = (bw * maxh + bh / 2) / bh; if (tw > maxw) tw = maxw; th = maxh; }
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    for (i = 0; i < ICON_W * ICON_H; i++) out[i] = 0xFF000000 | back;
    for (ty = 0; ty < th; ty++) {
        unsigned v0 = b.y0 * 256 + ty * bh * 256 / th, v1 = b.y0 * 256 + (ty + 1) * bh * 256 / th;
        uint32_t *o = out + ((ICON_H - th) / 2 + ty) * ICON_W + (ICON_W - tw) / 2;
        for (tx = 0; tx < tw; tx++) {
            /* average of the area this pixel covers */
            unsigned u0 = b.x0 * 256 + tx * bw * 256 / tw, u1 = b.x0 * 256 + (tx + 1) * bw * 256 / tw, a, px = 0;
            uint64_t s[4] = { 0 }, area = (uint64_t)(u1 - u0) * (v1 - v0) * 256;
            for (y = v0 >> 8; y * 256u < v1; y++) {
                unsigned wy = (y * 256u + 256 < v1 ? y * 256u + 256 : v1) - (y * 256u > v0 ? y * 256u : v0);
                for (x = u0 >> 8; x * 256u < u1; x++) {
                    unsigned w = wy * ((x * 256u + 256 < u1 ? x * 256u + 256 : u1) - (x * 256u > u0 ? x * 256u : u0));
                    const uint32_t *q = c[y * g->gw + x];
                    s[0] += (uint64_t)q[0] * w; s[1] += (uint64_t)q[1] * w; s[2] += (uint64_t)q[2] * w; s[3] += (uint64_t)q[3] * w;
                }
            }
            a = (unsigned)(s[0] / area);
            for (i = 0; i < 3; i++) {
                unsigned v = (unsigned)(s[i + 1] / area) + ((back >> (16 - 8 * i) & 255) * (255 - a) + 127) / 255;
                px = px << 8 | (v > 255 ? 255 : v);
            }
            o[tx] = 0xFF000000 | px;
        }
    }
    round_off(out);
    return 1;
}

/* ---- unpacking (RFC 1950 and 1951) ---- */
#define FAST 10                        /* codes up to this length are looked up directly */
typedef struct { uint16_t fast[1 << FAST], count[16], sym[288]; } Codes;
typedef struct {
    const uint8_t *in, *end;           /* what is left of the current piece of data */
    const uint8_t *next, *eof;         /* the file behind it */
    uint64_t bits; int nbits, over;    /* bits waiting; bytes made up after the end */
    int pos, sent;
    Codes lit, dist;
    uint8_t out[65536];                /* the last 32 kB have to stay in reach */
} Zip;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* PNG splits the data into IDAT chunks anywhere. */
static int next_piece(Zip *z)
{
    while (z->eof - z->next >= 12 && !memcmp(z->next + 4, "IDAT", 4)) {
        uint32_t n = be32(z->next), left = (uint32_t)(z->eof - z->next - 8);
        if (n > left) n = left;
        z->in = z->next + 8; z->end = z->in + n;
        z->next = left - n >= 4 ? z->end + 4 : z->eof;
        if (n) return 1;
    }
    return 0;
}

/* At least 56 bits afterwards, enough for the longest code with everything that belongs to it. */
static inline void refill(Zip *z)
{
    if (z->end - z->in >= 8) {
        uint64_t v;
        memcpy(&v, z->in, 8);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        v = __builtin_bswap64(v);
#endif
        z->bits |= v << z->nbits; z->in += (63 - z->nbits) >> 3; z->nbits |= 56;
        return;
    }
    while (z->nbits < 56) {
        if (z->in == z->end && !next_piece(z)) z->over++;
        else z->bits |= (uint64_t)*z->in++ << z->nbits;
        z->nbits += 8;
    }
}
static inline unsigned take(Zip *z, int n) { unsigned v = (unsigned)(z->bits & ((1u << n) - 1)); z->bits >>= n; z->nbits -= n; return v; }

static int make_codes(Codes *h, const uint8_t *len, int n)
{
    int i, j, k = 0, left = 1, code = 0, at[16];
    memset(h->count, 0, sizeof h->count); memset(h->fast, 0, sizeof h->fast);
    for (i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    for (at[1] = 0, i = 1; i < 16; i++) { left = left * 2 - h->count[i]; if (left < 0) return -1; if (i < 15) at[i + 1] = at[i] + h->count[i]; }
    for (i = 0; i < n; i++) if (len[i]) h->sym[at[len[i]]++] = i;
    for (i = 1; i <= FAST; i++, code <<= 1) for (j = 0; j < h->count[i]; j++, k++, code++) {
        int turned = 0, b;
        for (b = 0; b < i; b++) if (code >> b & 1) turned |= 1 << (i - 1 - b);       /* codes arrive highest bit first */
        for (; turned < 1 << FAST; turned += 1 << i) h->fast[turned] = h->sym[k] << 4 | i;
    }
    return 0;
}

static inline int symbol(Zip *z, const Codes *h)
{
    int e = h->fast[z->bits & ((1 << FAST) - 1)], len, code = 0, first = 0, index = 0;
    if (e) { z->bits >>= e & 15; z->nbits -= e & 15; return e >> 4; }
    for (len = 1; len < 16; len++) {
        code |= z->bits >> (len - 1) & 1;
        if (code - h->count[len] < first) { z->bits >>= len; z->nbits -= len; return h->sym[index + code - first]; }
        index += h->count[len]; first = (first + h->count[len]) << 1; code <<= 1;
    }
    return -1;
}

static int read_codes(Zip *z)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t len[320]; int nl, nd, nc, i = 0;
    nl = take(z, 5) + 257; nd = take(z, 5) + 1; nc = take(z, 4) + 4;
    if (nl > 286 || nd > 30) return -1;
    memset(len, 0, 19);
    for (i = 0; i < nc; i++) { if (z->nbits < 3) refill(z); len[order[i]] = take(z, 3); }
    if (make_codes(&z->lit, len, 19)) return -1;
    for (i = 0; i < nl + nd; ) {
        int s, n, v = 0;
        refill(z);
        s = symbol(z, &z->lit);
        if (s < 0) return -1;
        if (s < 16) { len[i++] = s; continue; }
        if (s == 16) { if (!i) return -1; v = len[i - 1]; n = 3 + take(z, 2); }
        else n = s == 17 ? 3 + take(z, 3) : 11 + take(z, 7);
        if (i + n > nl + nd) return -1;
        while (n--) len[i++] = v;
    }
    /* the first table is overwritten last: it was used to read both */
    return make_codes(&z->dist, len + nl, nd) || make_codes(&z->lit, len, nl) ? -1 : 0;
}

typedef int (*Sink)(void *ctx, const uint8_t *p, int n);
static int flush(Zip *z, Sink sink, void *ctx)
{
    if (sink(ctx, z->out + z->sent, z->pos - z->sent)) return -1;
    if (z->pos > 32768) { memmove(z->out, z->out + z->pos - 32768, 32768); z->pos = 32768; }
    z->sent = z->pos;
    return z->over > 8 ? -1 : 0;       /* long past the end of the data */
}

static int unpack(Zip *z, Sink sink, void *ctx)
{
    static const uint16_t lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
    static const uint8_t lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
    static const uint16_t dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
    static const uint8_t dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
    int last, i;
    z->bits = 0; z->nbits = z->over = z->pos = z->sent = 0;
    refill(z);
    if ((take(z, 8) & 15) != 8 || take(z, 8) & 32) return -1;
    do {
        refill(z);
        last = take(z, 1);
        switch (take(z, 2)) {
        case 0: {
            int n;
            take(z, z->nbits & 7);
            n = take(z, 16);
            if (n != (int)(~take(z, 16) & 0xffff)) return -1;
            while (n--) {
                if (z->nbits < 8) refill(z);
                z->out[z->pos++] = take(z, 8);
                if (z->pos == sizeof z->out && flush(z, sink, ctx)) return -1;
            }
            continue;
        }
        case 1: {
            uint8_t len[288 + 32];
            for (i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            for (; i < 288 + 32; i++) len[i] = 5;
            make_codes(&z->lit, len, 288); make_codes(&z->dist, len + 288, 32);
            break;
        }
        case 2: if (read_codes(z)) return -1; break;
        default: return -1;
        }
        for (;;) {
            int s, n, d; uint8_t *o; const uint8_t *from;
            if (z->pos > (int)sizeof z->out - 300 && flush(z, sink, ctx)) return -1;
            refill(z);
            s = symbol(z, &z->lit);
            if (s >= 0 && s < 256) {
                z->out[z->pos++] = s;
                s = symbol(z, &z->lit);          /* there are bits for two short ones */
                if (s >= 0 && s < 256) { z->out[z->pos++] = s; continue; }
                refill(z);
            }
            if (s == 256) break;
            if (s < 0 || (s -= 257) >= 29) return -1;
            n = lbase[s] + take(z, lext[s]);
            s = symbol(z, &z->dist);
            if (s < 0 || s >= 30) return -1;
            d = dbase[s] + take(z, dext[s]);
            if (d > z->pos) return -1;
            o = z->out + z->pos; from = o - d; z->pos += n;
            if (d == 1) memset(o, *from, n);
            else if (d >= n) memcpy(o, from, n);
            else for (i = s = 0; i < n; i++) { o[i] = from[s]; if (++s == d) s = 0; }      /* a repeating pattern; read from its first copy only */
        }
    } while (!last);
    return flush(z, sink, ctx);
}

/* ---- PNG ---- */
typedef struct {
    Grid *g; volatile int *stop;
    int w, h, depth, type, laced, step;          /* step: bytes from a pixel to the one before */
    uint8_t pal[256][4]; int key[3], haskey;     /* key: the one colour that is transparent */
    uint8_t *cur, *prev, *rgba;
    int pass, row, rows, cols, size, have;       /* the pass being read, its line length with the filter byte */
} Png;
static const struct { uint8_t x, y, dx, dy; } lace[7] = { {0,0,8,8}, {4,0,8,8}, {0,4,4,8}, {2,0,4,4}, {0,2,2,4}, {1,0,2,2}, {0,1,1,2} };

static int samples(int type) { return type == 2 ? 3 : type == 4 ? 2 : type == 6 ? 4 : 1; }
static int line_size(const Png *p, int cols) { return (cols * samples(p->type) * p->depth + 7) / 8 + 1; }

/* Prepares the next pass that has any pixels. rows = 0 when there is none left. */
static void next_pass(Png *p)
{
    p->rows = 0;
    while (!p->rows && ++p->pass < (p->laced ? 7 : 1)) {
        int x = p->laced ? lace[p->pass].x : 0, y = p->laced ? lace[p->pass].y : 0, dx = p->laced ? lace[p->pass].dx : 1, dy = p->laced ? lace[p->pass].dy : 1;
        p->cols = p->w > x ? (p->w - x + dx - 1) / dx : 0;
        p->rows = p->cols && p->h > y ? (p->h - y + dy - 1) / dy : 0;
    }
    p->row = p->have = 0;
    if (p->rows) { p->size = line_size(p, p->cols); memset(p->prev, 0, p->size); }
}

/* Lines are stored as differences to their neighbours. One colour after the other, so that the previous
 * value stays in a register. */
static int unfilter(uint8_t *cur, const uint8_t *prev, int n, int step)
{
    int f = *cur++, k, i;
    prev++; n--;
    if (f == 0) return 0;
    if (f == 2) { for (i = 0; i < n; i++) cur[i] += prev[i]; return 0; }
    if (f > 4) return -1;
    for (k = 0; k < step; k++) {
        unsigned a = 0, c = 0;
        if (f == 1) for (i = k; i < n; i += step) { a = (a + cur[i]) & 255; cur[i] = a; }
        else if (f == 3) for (i = k; i < n; i += step) { a = (cur[i] + ((a + prev[i]) >> 1)) & 255; cur[i] = a; }
        else for (i = k; i < n; i += step) {
            unsigned b = prev[i]; int pa = (int)b - (int)c, pb = (int)a - (int)c, pc = pa + pb;
            pa = abs(pa); pb = abs(pb); pc = abs(pc);
            a = (cur[i] + (pa <= pb && pa <= pc ? a : pb <= pc ? b : c)) & 255; cur[i] = a; c = b;
        }
    }
    return 0;
}

static const uint8_t *to_rgba(Png *p)
{
    const uint8_t *s = p->cur + 1; uint8_t *o = p->rgba;
    int i, n = p->cols, wide = p->depth == 16, one = wide ? 2 : 1;
    if (p->type == 6 && !wide) return s;                       /* already is */
    if (p->type == 3 || (p->type == 0 && p->depth < 8)) {
        int mask = (1 << p->depth) - 1, full = 255 / mask;
        for (i = 0; i < n; i++, o += 4) {
            int v = p->depth == 8 ? s[i] : s[i * p->depth >> 3] >> (8 - p->depth - (i * p->depth & 7)) & mask;
            if (p->type == 3) memcpy(o, p->pal[v], 4);
            else { o[0] = o[1] = o[2] = v * full; o[3] = p->haskey && v == p->key[0] ? 0 : 255; }
        }
        return p->rgba;
    }
    for (i = 0; i < n; i++, o += 4, s += samples(p->type) * one) {
        int colour = p->type & 2;
        o[0] = s[0]; o[1] = s[colour ? one : 0]; o[2] = s[colour ? 2 * one : 0];
        if (p->type & 4) o[3] = s[(colour ? 3 : 1) * one];
        else if (!p->haskey) o[3] = 255;
        else {
            int v[3], c; for (c = 0; c < 3; c++) { const uint8_t *q = s + (colour ? c * one : 0); v[c] = wide ? q[0] << 8 | q[1] : q[0]; }
            o[3] = v[0] == p->key[0] && v[1] == p->key[1] && v[2] == p->key[2] ? 0 : 255;
        }
    }
    return p->rgba;
}

static int png_lines(void *ctx, const uint8_t *d, int n)
{
    Png *p = ctx;
    if (*p->stop) return -1;
    while (n > 0 && p->rows) {
        int k = p->size - p->have; uint8_t *t;
        if (k > n) k = n;
        memcpy(p->cur + p->have, d, k); p->have += k; d += k; n -= k;
        if (p->have < p->size) break;
        if (unfilter(p->cur, p->prev, p->size, p->step)) return -1;
        grid_add(p->g, p->laced ? lace[p->pass].y + p->row * lace[p->pass].dy : p->row, p->laced ? lace[p->pass].x : 0, p->laced ? lace[p->pass].dx : 1, p->cols, to_rgba(p));
        t = p->cur; p->cur = p->prev; p->prev = t; p->have = 0;
        if (++p->row == p->rows) next_pass(p);
    }
    return 0;
}

static int png_read(Grid *g, Zip *z, const uint8_t *d, int n, volatile int *stop)
{
    Png p; const uint8_t *e = d + n, *c; uint8_t *mem; int i, big, r;
    memset(&p, 0, sizeof p);
    if (n < 45 || memcmp(d + 12, "IHDR", 4)) return -1;
    if (be32(d + 16) > MAX_SIDE || be32(d + 20) > MAX_SIDE) return -1;
    p.g = g; p.stop = stop; p.w = be32(d + 16); p.h = be32(d + 20); p.depth = d[24]; p.type = d[25]; p.laced = d[28];
    if (d[26] || d[27] || p.laced > 1 || grid_start(g, p.w, p.h)) return -1;
    if (!(p.type == 0 && (p.depth == 1 || p.depth == 2 || p.depth == 4 || p.depth == 8 || p.depth == 16)) && !(p.type == 3 && (p.depth == 1 || p.depth == 2 || p.depth == 4 || p.depth == 8)) &&
        !((p.type == 2 || p.type == 4 || p.type == 6) && (p.depth == 8 || p.depth == 16))) return -1;
    for (i = 0; i < 256; i++) p.pal[i][3] = 255;
    for (c = d + 33; e - c >= 12 && memcmp(c + 4, "IDAT", 4); c += be32(c) + 12) {
        uint32_t len = be32(c), k;
        if (len > (uint32_t)(e - c - 12)) return -1;
        if (!memcmp(c + 4, "PLTE", 4)) for (k = 0; k < len / 3 && k < 256; k++) memcpy(p.pal[k], c + 8 + k * 3, 3);
        else if (!memcmp(c + 4, "tRNS", 4)) {
            if (p.type == 3) for (k = 0; k < len && k < 256; k++) p.pal[k][3] = c[8 + k];
            else if ((p.type == 0 && len >= 2) || (p.type == 2 && len >= 6)) { p.haskey = 1; for (k = 0; k < 3; k++) p.key[k] = c[8 + (p.type ? k * 2 : 0)] << 8 | c[9 + (p.type ? k * 2 : 0)]; }
        }
    }
    z->in = z->end = NULL; z->next = c; z->eof = e;
    if (!next_piece(z)) return -1;
    p.step = samples(p.type) * p.depth / 8; if (!p.step) p.step = 1;
    big = line_size(&p, p.w);
    mem = calloc(1, 2 * (size_t)big + (size_t)p.w * 4);
    if (!mem) return -1;
    p.cur = mem; p.prev = mem + big; p.rgba = mem + 2 * big; p.pass = -1;
    next_pass(&p);
    r = unpack(z, png_lines, &p);
    free(mem);
    return r || p.rows ? -1 : 0;                 /* incomplete */
}

/* ---- JPEG, WebP and GIF ---- */
static int jpeg_size(const uint8_t *d, int n, int *w, int *h)      /* returns 0 if not found, 2 for a progressive one */
{
    int i = 2;
    while (i + 9 < n) {
        int m = d[i + 1];
        if (d[i] != 0xFF) return 0;
        if (m == 0xFF) { i++; continue; }
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) { *h = d[i + 5] << 8 | d[i + 6]; *w = d[i + 7] << 8 | d[i + 8]; return m == 0xC2 ? 2 : 1; }
        i += 2 + (d[i + 2] << 8 | d[i + 3]);
    }
    return 0;
}

/* Part of a picture would be saved as if it were all of it. */
static int complete(const uint8_t *d, int n)
{
    int i;
    if (d[0] == 'R') return (int64_t)(d[4] | d[5] << 8 | d[6] << 16 | (uint32_t)d[7] << 24) + 8 <= n + 1;
    for (i = n - 2; i > 1; i--) if (d[i] == 0xFF) { if (d[i + 1] == 0xD9) return 1; if (d[i + 1] == 0xDA) return 0; }      /* the end, or the start of the last part */
    return 0;
}

static uint8_t clip(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static int frame_read(Grid *g, const AVFrame *f)
{
    const AVPixFmtDescriptor *q = av_pix_fmt_desc_get(f->format);
    uint8_t *row; int x, y, i, full, alpha;
    if (!q || q->flags & (AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_HWACCEL) || grid_start(g, f->width, f->height)) return -1;
    for (i = 0; i < q->nb_components; i++) if (q->comp[i].depth != 8 || q->comp[i].shift) return -1;
    row = malloc((size_t)f->width * 4);
    if (!row) return -1;
    alpha = q->flags & AV_PIX_FMT_FLAG_ALPHA ? q->nb_components - 1 : 0;
    full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUVJ422P || f->format == AV_PIX_FMT_YUVJ444P ||
           f->format == AV_PIX_FMT_YUVJ440P || f->format == AV_PIX_FMT_YUVJ411P || q->nb_components < 3;
    for (y = 0; y < f->height; y++) {
        const uint8_t *s[4] = { 0 }; int step[4] = { 0 }, sh[4] = { 0 }; uint8_t *o = row;
        for (i = 0; i < q->nb_components; i++) {
            int chroma = (i == 1 || i == 2) && q->nb_components > 2 && !(q->flags & AV_PIX_FMT_FLAG_RGB);
            s[i] = f->data[q->comp[i].plane] + (y >> (chroma ? q->log2_chroma_h : 0)) * f->linesize[q->comp[i].plane] + q->comp[i].offset;
            step[i] = q->comp[i].step; sh[i] = chroma ? q->log2_chroma_w : 0;
        }
        for (x = 0; x < f->width; x++, o += 4) {
            int a = s[0][x * step[0]], b, c;
            o[3] = alpha ? s[alpha][x * step[alpha]] : 255;
            if (q->nb_components < 3) { o[0] = o[1] = o[2] = a; continue; }
            b = s[1][(x >> sh[1]) * step[1]]; c = s[2][(x >> sh[2]) * step[2]];
            if (q->flags & AV_PIX_FMT_FLAG_RGB) { o[0] = a; o[1] = b; o[2] = c; continue; }
            b -= 128; c -= 128;
            if (full) { a = a * 65536 + 32768; o[0] = clip((a + 91881 * c) >> 16); o[1] = clip((a - 22554 * b - 46802 * c) >> 16); o[2] = clip((a + 116130 * b) >> 16); }
            else { a = (a - 16) * 76309 + 32768; o[0] = clip((a + 104597 * c) >> 16); o[1] = clip((a - 25675 * b - 53279 * c) >> 16); o[2] = clip((a + 132201 * b) >> 16); }
        }
        grid_add(g, y, 0, 1, f->width, row);
    }
    free(row);
    return 0;
}

static int other_read(Grid *g, const uint8_t *d, int n)
{
    int id, w = 0, h = 0, small = 0, r = -1, kind = 0;
    AVCodecContext *c; AVPacket *p; AVFrame *f; const AVCodec *dec;
    if (n > 20 && d[0] == 0xFF && d[1] == 0xD8) {
        id = AV_CODEC_ID_MJPEG;
        kind = jpeg_size(d, n, &w, &h);
        if (!kind || !complete(d, n) || w > MAX_SIDE || h > MAX_SIDE || w * h > (kind == 2 ? 2100000 : MAX_PIXELS)) return -1;       /* progressive ones need memory for all of it */
        while (small < 3 && w >> (small + 1) >= 2 * ICON_W && h >> (small + 1) >= 2 * ICON_H) small++;            /* lets the decoder skip the details */
    } else if (n > 20 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4) && complete(d, n)) id = AV_CODEC_ID_WEBP;
    else if (n > 20 && !memcmp(d, "GIF8", 4)) id = AV_CODEC_ID_GIF;
    else return -1;
    dec = avcodec_find_decoder(id);
    c = dec ? avcodec_alloc_context3(dec) : NULL; p = av_packet_alloc(); f = av_frame_alloc();
    if (c && p && f) {
        c->lowres = small; c->thread_count = 1;
        if (!kind) c->max_pixels = 2100000;
        p->data = (uint8_t *)d; p->size = n;
        if (avcodec_open2(c, dec, NULL) >= 0 && avcodec_send_packet(c, p) >= 0 && avcodec_receive_frame(c, f) >= 0) r = frame_read(g, f);
    }
    av_frame_free(&f); av_packet_free(&p); avcodec_free_context(&c);
    return r;
}

struct Shrinker { Grid g; Zip z; };
Shrinker *shrinker_new(void) { return malloc(sizeof(Shrinker)); }

int shrink_icon(Shrinker *s, const uint8_t *file, int n, uint32_t *tile, volatile int *stop)
{
    int r = n > 8 && !memcmp(file, "\x89PNG\r\n\x1a\n", 8) ? png_read(&s->g, &s->z, file, n, stop) : other_read(&s->g, file, n);
    return !r && compose(&s->g, tile);
}
