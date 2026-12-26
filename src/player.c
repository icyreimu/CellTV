/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* One session thread opens and reads the stream, one thread decodes audio and one feeds the video
 * decoder. The audio output pulls sound; its position is the clock that pictures follow. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "libavformat/avformat.h"
#include "libavcodec/avcodec.h"
#include "libavcodec/bsf.h"
#include "libavutil/channel_layout.h"
#include "libavutil/mem.h"
#include "celltv.h"

#define RATE      48000
#define RING      (RATE * 2)              /* two seconds of sound */
#define QMAX      (10 * 1024 * 1024)
#define QHARD     (20 * 1024 * 1024)
#define JUMP      5000000LL
#define NOPTS     AV_NOPTS_VALUE

typedef struct Pkt { struct Pkt *next; AVPacket *p; int64_t pts, dts; int serial; } Pkt;
typedef struct { Pkt *head, *tail; int bytes, count; int64_t last; } Queue;

static struct {
    Mutex *m;
    Thread *session;
    /* request */
    char spec[4096]; int live, pending; int64_t start;
    volatile int abort;                   /* ends the current session */
    volatile int quit, gone;              /* the program ends; the session thread has ended */
    /* session */
    int active, state; char msg[256];
    int has_a, has_v, eof, serial, seekable;
    volatile int threads_stop;
    int adone, vdone;
    Queue a, v;
    int64_t t0, dur;                      /* start time and length of the stream */
    int64_t seek; int seek_req;
    char headers[1024]; int pieces;
    Http *ready; char ready_url[4096];    /* already connected, for the first who asks for this address */
    Dash *dash;                           /* the channel is DASH; FFmpeg gets playlists made here */
    AVCodecContext *actx; VDec *vd; AVBSFContext *bsf; int mpeg2;
    char vinfo[96], ainfo[96];
    /* sound */
    float ring[RING * 2]; int rd, fill; int64_t endpts;
    int playing, paused, aserial;
    /* clock without sound */
    int64_t wpts, wtime;
    /* pictures */
    Frame f[NFRAMES]; Frame *cur, *prev;
    int64_t last_shown; int shown, dropped; int64_t fps_t; int fps_n; float fps;
} P;

/* ---- FFmpeg's network, see libavformat/celltvproto.c ---- */
int celltv_net_aborted(void) { return P.abort; }
static char g_neterr[256];
typedef struct { Http *h; char *text; int n, at; char *url; } Net;         /* a connection, or a playlist made here */
#define MADE_HERE "http://celltv.invalid/"
static const char *const dash_url[2] = { MADE_HERE "picture.m3u8", MADE_HERE "sound.m3u8" };

static void *net_new(Http *h, char *text, const char *url)
{
    Net *n = calloc(1, sizeof *n);
    if (!n) { if (h) http_close(h); free(text); return NULL; }
    n->h = h; n->text = text; n->n = text ? strlen(text) : 0; n->url = text ? strdup(url) : NULL;
    return n;
}
void *celltv_net_open(const char *url, int64_t off, int64_t end, int64_t *size, int *seekable, int *status)
{
    if (P.dash && !strncmp(url, MADE_HERE, sizeof MADE_HERE - 1)) {
        char *t = dash_list(P.dash, !strcmp(url, dash_url[1]));
        *size = 0; *seekable = 0; *status = 0;
        return t ? net_new(NULL, t, url) : NULL;
    }
    /* a channel sent in short pieces (HLS) asks the same server again every few seconds */
    size_t n = strcspn(url, "?#"); Http *h;
    if (n > 5 && !strncasecmp(url + n - 5, ".m3u8", 5)) P.pieces = 1;
    if (P.ready && !off && !end && !strcmp(url, P.ready_url)) { h = P.ready; P.ready = NULL; *status = 200; g_neterr[0] = 0; }
    else h = http_open(url, P.headers, off, end, P.pieces ? HTTP_KEEP : 0, &P.abort, status, g_neterr, sizeof g_neterr);
    if (h) { *size = http_size(h); *seekable = http_seekable(h); }
    else if (!P.abort) LOG("open failed: %s", g_neterr);
    return h ? net_new(h, NULL, NULL) : NULL;
}
int celltv_net_read(void *x, unsigned char *b, int n)
{
    Net *f = x;
    if (f->h) return http_read(f->h, b, n);
    if (n > f->n - f->at) n = f->n - f->at;
    memcpy(b, f->text + f->at, n); f->at += n;
    return n;
}
void celltv_net_close(void *x) { Net *f = x; if (f->h) http_close(f->h); free(f->text); free(f->url); free(f); }
const char *celltv_net_url(void *x) { Net *f = x; return f->h ? http_url(f->h) : f->url ? f->url : ""; }

/* ---- queues ---- */
static void q_clear(Queue *q)
{
    Pkt *k, *n;
    for (k = q->head; k; k = n) { n = k->next; av_packet_free(&k->p); free(k); }
    memset(q, 0, sizeof *q);
}
static void q_put(Queue *q, AVPacket *p, int64_t pts, int64_t dts, int serial)
{
    Pkt *k = malloc(sizeof *k);
    if (!k) { av_packet_free(&p); return; }
    k->next = NULL; k->p = p; k->pts = pts; k->dts = dts; k->serial = serial;
    if (q->tail) q->tail->next = k; else q->head = k;
    q->tail = k; q->bytes += p->size + 200; q->count++;
    if (pts != NOPTS) q->last = pts;
}
static Pkt *q_get(Queue *q)
{
    Pkt *k;
    mutex_lock(P.m);
    k = q->head;
    if (k) { q->head = k->next; if (!q->head) q->tail = NULL; q->bytes -= k->p->size + 200; q->count--; }
    mutex_unlock(P.m);
    return k;
}
static void pkt_free(Pkt *k) { av_packet_free(&k->p); free(k); }

static void set_state(int st, const char *fmt, const char *arg)
{
    mutex_lock(P.m);
    if (P.abort) { mutex_unlock(P.m); return; }     /* already being replaced */
    P.state = st;
    snprintf(P.msg, sizeof P.msg, fmt ? fmt : "", arg ? arg : "");
    mutex_unlock(P.m);
}

/* ---- sound ---- */
static void ring_write(const float *s, int n, int64_t endpts, int serial)
{
    while (n > 0 && !P.threads_stop && serial == P.serial) {
        int k;
        mutex_lock(P.m);
        k = RING - P.fill;
        if (k > n) k = n;
        if (k > 0) {
            int w = (P.rd + P.fill) % RING, a = RING - w;
            if (a > k) a = k;
            memcpy(P.ring + w * 2, s, a * 8);
            memcpy(P.ring, s + a * 2, (k - a) * 8);
            P.fill += k; s += k * 2; n -= k;
            P.endpts = endpts - (int64_t)n * 1000000 / RATE;
        }
        mutex_unlock(P.m);
        if (n > 0) sleep_us(5000);
    }
}

void player_audio_pull(float *o, int n)
{
    int k = 0;
    mutex_lock(P.m);
    if (P.active && P.playing && !P.paused && P.has_a) {
        k = n < P.fill ? n : P.fill;
        if (k) {
            int a = RING - P.rd;
            if (a > k) a = k;
            memcpy(o, P.ring + P.rd * 2, a * 8);
            memcpy(o + a * 2, P.ring, (k - a) * 8);
            P.rd = (P.rd + k) % RING; P.fill -= k;
        }
        if (k < n && !P.adone) P.playing = 0;            /* ran dry: buffer again */
    }
    mutex_unlock(P.m);
    if (k < n) memset(o + k * 2, 0, (n - k) * 8);
}

static float sample(const AVFrame *f, int ch, int i)
{
    int c = f->channels;
    switch (f->format) {
    case AV_SAMPLE_FMT_FLTP: return ((float *)f->extended_data[ch])[i];
    case AV_SAMPLE_FMT_FLT:  return ((float *)f->data[0])[i * c + ch];
    case AV_SAMPLE_FMT_S16P: return ((int16_t *)f->extended_data[ch])[i] * (1.f / 32768);
    case AV_SAMPLE_FMT_S16:  return ((int16_t *)f->data[0])[i * c + ch] * (1.f / 32768);
    case AV_SAMPLE_FMT_S32P: return ((int32_t *)f->extended_data[ch])[i] * (1.f / 2147483648.f);
    case AV_SAMPLE_FMT_S32:  return ((int32_t *)f->data[0])[i * c + ch] * (1.f / 2147483648.f);
    }
    return 0;
}

typedef struct { float l, r; double pos; float *out; int cap; } Resamp;

/* Any layout to stereo at 48 kHz, linear interpolation. Returns frames in r->out. */
static int convert(Resamp *r, const AVFrame *f)
{
    int c = f->channels, i, n = 0, need = (int)((int64_t)f->nb_samples * RATE / f->sample_rate) + 8, ch;
    float gl[8] = {0}, gr[8] = {0}, sum = 0;
    double step = (double)f->sample_rate / RATE;
    uint64_t lay = f->channel_layout && av_get_channel_layout_nb_channels(f->channel_layout) == c ? f->channel_layout : av_get_default_channel_layout(c);
    float pl = r->l, pr = r->r;
    if (c > 8) c = 8;
    if (need > r->cap) { free(r->out); r->out = malloc(need * 8); r->cap = r->out ? need : 0; if (!r->out) return 0; }
    if (c == 1) gl[0] = gr[0] = 1;
    else for (ch = 0; ch < c; ch++) {
        uint64_t b = av_channel_layout_extract_channel(lay, ch);
        if (b == AV_CH_FRONT_LEFT) gl[ch] = 1;
        else if (b == AV_CH_FRONT_RIGHT) gr[ch] = 1;
        else if (b == AV_CH_FRONT_CENTER || b == AV_CH_BACK_CENTER) gl[ch] = gr[ch] = .707f;
        else if (b == AV_CH_LOW_FREQUENCY) ;
        else if (b & (AV_CH_SIDE_LEFT | AV_CH_BACK_LEFT)) gl[ch] = .707f;
        else if (b & (AV_CH_SIDE_RIGHT | AV_CH_BACK_RIGHT)) gr[ch] = .707f;
    }
    for (ch = 0; ch < c; ch++) sum += gl[ch];
    if (sum > 1) { sum = 1 / sqrtf(sum); for (ch = 0; ch < c; ch++) { gl[ch] *= sum; gr[ch] *= sum; } }
    for (i = 0; i < f->nb_samples; i++) {
        float L = 0, R = 0;
        for (ch = 0; ch < c; ch++) {
            float s;
            if (gl[ch] == 0 && gr[ch] == 0) continue;
            s = sample(f, ch, i); L += s * gl[ch]; R += s * gr[ch];
        }
        while (r->pos < 1 && n < r->cap) {
            float t = r->pos, a = pl + (L - pl) * t, b = pr + (R - pr) * t;
            r->out[n * 2] = a > 1 ? 1 : a < -1 ? -1 : a;
            r->out[n * 2 + 1] = b > 1 ? 1 : b < -1 ? -1 : b;
            n++; r->pos += step;
        }
        r->pos -= 1; pl = L; pr = R;
    }
    r->l = pl; r->r = pr;
    return n;
}

static void audio_thread(void *arg)
{
    AVFrame *f = av_frame_alloc();
    Resamp rs; int serial = -1; int64_t next = NOPTS;
    memset(&rs, 0, sizeof rs);
    while (!P.threads_stop) {
        Pkt *k = q_get(&P.a);
        int r;
        if (!k) { if (P.eof) P.adone = 1; sleep_us(4000); continue; }
        P.adone = 0;
        if (k->serial != serial) {
            avcodec_flush_buffers(P.actx); serial = k->serial; next = NOPTS;
            mutex_lock(P.m);
            if (serial == P.serial) { P.rd = P.fill = 0; P.aserial = serial; }
            mutex_unlock(P.m);
        }
        if (k->pts != NOPTS) k->p->pts = k->pts; else k->p->pts = NOPTS;
        r = avcodec_send_packet(P.actx, k->p);
        pkt_free(k);
        if (r < 0 && r != AVERROR(EAGAIN)) continue;
        while (avcodec_receive_frame(P.actx, f) >= 0) {
            int n;
            int64_t pts = f->pts;
            if (f->sample_rate <= 0 || f->channels <= 0) { av_frame_unref(f); continue; }
            n = convert(&rs, f);
            if (pts == NOPTS) pts = next;
            if (pts == NOPTS) { av_frame_unref(f); continue; }
            next = pts + (int64_t)f->nb_samples * 1000000 / f->sample_rate;
            av_frame_unref(f);
            ring_write(rs.out, n, next, serial);
        }
    }
    av_frame_free(&f); free(rs.out);
}

/* ---- pictures ---- */
static Frame *frame_get(void *ctx)
{
    int i; Frame *f = NULL;
    mutex_lock(P.m);
    for (i = 0; i < NFRAMES && !f; i++) if (P.f[i].state == 0) { f = &P.f[i]; f->state = 1; }
    mutex_unlock(P.m);
    return f;
}
static void frame_put(void *ctx, Frame *f, int ok)
{
    static int64_t last;
    mutex_lock(P.m);
    if (!ok) { f->state = 0; mutex_unlock(P.m); return; }
    if (f->pts == VD_NOPTS) f->pts = last + 40000;
    last = f->pts;
    f->state = ok && f->serial == P.serial ? 2 : 0;
    mutex_unlock(P.m);
}

/* ---- checking the video before the decoder sees it ----
 * Joining a live channel, or losing data, can leave pieces that hold no complete picture or refer to
 * settings that never arrived. The decoder must not get those. */
static struct {
    int started;                        /* a full picture went in since the last start */
    unsigned pps[8];                    /* picture settings (PPS) seen, one bit each */
    uint8_t set[2048]; int nset;        /* the latest SPS and PPS, to repeat at a start */
    int skipped;
} H;

typedef struct { const uint8_t *p, *e; int bit; } Bits;
static unsigned bit1(Bits *b) { unsigned v; if (b->p >= b->e) return 1; v = *b->p >> (7 - b->bit) & 1; if (++b->bit == 8) { b->bit = 0; b->p++; } return v; }
static unsigned ue(Bits *b) { int z = 0, i; unsigned v = 0; while (!bit1(b) && z < 31) z++; for (i = 0; i < z; i++) v = v << 1 | bit1(b); return (1u << z) - 1 + v; }

/* Next start code at or after p: returns the byte after 00 00 01, or NULL. */
static const uint8_t *nal(const uint8_t *p, const uint8_t *e)
{
    for (; p + 3 < e; p++) if (p[2] > 1) p += 2; else if (!p[0] && !p[1] && p[2] == 1) return p + 3;
    return NULL;
}

/* Returns 1 if this piece may go to the decoder. *need: put the saved settings in front of it. */
static int au_ok(const uint8_t *d, int n, int key, int *need)
{
    const uint8_t *e = d + n, *p, *q;
    int sps = 0, pps = 0, slices = 0, first = 0, bad = 0;
    *need = 0;
    if (P.mpeg2) {
        int pic = 0, seq = 0;
        for (p = nal(d, e); p; p = nal(p, e)) { if (*p == 0x00) pic = 1; else if (*p == 0xB3) seq = 1; else if (*p >= 1 && *p <= 0xAF) slices++; }
        if (!pic || !slices || (!H.started && !seq)) return 0;
        H.started = 1;
        return 1;
    }
    for (p = nal(d, e); p; p = q) {
        int t = *p & 31;
        q = nal(p, e);
        if (t == 7 || t == 8) {
            const uint8_t *z = q ? q - 3 : e; int len = (int)(z - p);
            Bits b = { p + 1, z, 0 };
            if (t == 7) { if (!sps) { H.nset = 0; memset(H.pps, 0, sizeof H.pps); } sps = 1; }
            else { unsigned id = ue(&b); if (id < 256) H.pps[id >> 5] |= 1u << (id & 31); pps = 1; }
            if (H.nset + len + 4 <= (int)sizeof H.set) { memcpy(H.set + H.nset, "\0\0\0\1", 4); memcpy(H.set + H.nset + 4, p, len); H.nset += len + 4; }
        } else if (t == 1 || t == 5) {
            Bits b = { p + 1, q ? q - 3 : e, 0 };
            unsigned mb = ue(&b), type = ue(&b), id = ue(&b);
            if (!slices && !mb) first = 1;
            slices++;
            if (type > 9 || id > 255 || !(H.pps[id >> 5] >> (id & 31) & 1)) bad = 1;
        }
    }
    if (!slices || bad) return 0;
    if (!H.started) {
        if (!first || !key || (!sps && !H.nset)) return 0;
        *need = !(sps && pps);
        H.started = 1;
    }
    return 1;
}

static void video_one(uint8_t *d, int n, int64_t pts, int64_t dts, int serial, int key)
{
    int need;
    if (!au_ok(d, n, key, &need)) { H.skipped++; return; }
    if (H.skipped) { LOG("left out %d unusable pieces of video", H.skipped); H.skipped = 0; }
    if (need) {
        uint8_t *b = malloc(H.nset + n);
        if (!b) return;
        memcpy(b, H.set, H.nset); memcpy(b + H.nset, d, n);
        vdec_decode(P.vd, b, H.nset + n, pts == NOPTS ? VD_NOPTS : pts, dts == NOPTS ? VD_NOPTS : dts, serial, &P.threads_stop);
        free(b);
    } else vdec_decode(P.vd, d, n, pts == NOPTS ? VD_NOPTS : pts, dts == NOPTS ? VD_NOPTS : dts, serial, &P.threads_stop);
}

static void video_thread(void *arg)
{
    int serial = -1, waited = 0;
    AVPacket *o = av_packet_alloc();
    memset(&H, 0, sizeof H);
    while (!P.threads_stop) {
        Pkt *k = q_get(&P.v);
        if (!k) {
            if (P.eof && !P.vdone) { vdec_drain(P.vd); P.vdone = 1; }
            sleep_us(3000); continue;
        }
        P.vdone = 0;
        if (k->serial != serial) { if (serial >= 0) vdec_flush(P.vd); if (P.bsf) av_bsf_flush(P.bsf); serial = k->serial; H.started = 0; waited = 0; }
        /* the decoder needs a key picture to start; some channels never mark one, so do not wait forever */
        /* and leave out damaged pictures, unless they are key pictures, which are worth a try */
        int key = (k->p->flags & AV_PKT_FLAG_KEY) || (!H.started && ++waited > 250);
        if ((k->p->flags & AV_PKT_FLAG_CORRUPT) && !(k->p->flags & AV_PKT_FLAG_KEY)) { H.skipped++; pkt_free(k); continue; }
        if (serial == P.serial) {
            if (P.bsf) {
                if (av_bsf_send_packet(P.bsf, k->p) >= 0)
                    while (av_bsf_receive_packet(P.bsf, o) >= 0) { video_one(o->data, o->size, k->pts, k->dts, serial, key); av_packet_unref(o); }
            } else video_one(k->p->data, k->p->size, k->pts, k->dts, serial, key);
        }
        pkt_free(k);
    }
    av_packet_free(&o);
}

/* with the lock held */
static int64_t clock_now(void)
{
    if (P.has_a && !(P.adone && P.fill == 0))
        return P.endpts - (int64_t)P.fill * 1000000 / RATE - audio_out_latency_us;
    return P.paused || !P.playing ? P.wpts : P.wpts + now_us() - P.wtime;
}

static void set_wall(int64_t pts) { P.wpts = pts; P.wtime = now_us(); }

static Frame *lowest(int *n)
{
    int i; Frame *b = NULL; *n = 0;
    for (i = 0; i < NFRAMES; i++) if (P.f[i].state == 2) { ++*n; if (!b || P.f[i].pts < b->pts) b = &P.f[i]; }
    return b;
}

static void show(Frame *f)
{
    int64_t t = now_us();
    if (P.prev) P.prev->state = 0;
    P.prev = P.cur; P.cur = f; f->state = 3;
    P.last_shown = t; P.shown++;
    if (++P.fps_n >= 50) { P.fps = P.fps_n * 1e6f / (t - P.fps_t + 1); P.fps_n = 0; P.fps_t = t; }
}

/* Decides when enough is loaded to start or go on after running dry. */
static void check_start(int nframes)
{
    int64_t ahead, want = P.live ? 1200000 : 400000;
    int full = P.a.bytes + P.v.bytes > QMAX * 9 / 10 || P.eof;
    if (P.playing || P.paused || (P.state != PL_BUFFERING && P.state != PL_PLAYING)) return;
    if (P.has_a && (P.aserial != P.serial || (P.fill < RATE / 5 && !P.adone))) return;
    if (P.has_v && !nframes && !P.vdone && !P.cur) return;
    if (P.has_a) ahead = (int64_t)P.fill * 1000000 / RATE + (P.a.count && P.a.last > P.endpts ? P.a.last - P.endpts : 0);
    else ahead = P.v.head && P.v.head->pts != NOPTS && P.v.last > P.v.head->pts ? P.v.last - P.v.head->pts : 0;
    if (ahead < want && !full) return;
    P.playing = 1; P.state = PL_PLAYING;
    P.wtime = now_us();
}

Frame *player_frame(void)
{
    Frame *f, *ret;
    int n, i;
    mutex_lock(P.m);
    if (!P.active) {
        /* let the screen finish with the old pictures: one is released per refresh */
        if (P.prev) { P.prev->state = 0; P.prev = NULL; }
        else if (P.cur) { P.cur->state = 0; P.cur = NULL; }
        mutex_unlock(P.m);
        return NULL;
    }
    for (i = 0; i < NFRAMES; i++) if (P.f[i].state == 2 && P.f[i].serial != P.serial) P.f[i].state = 0;
    f = lowest(&n);
    check_start(n);
    if (P.state == PL_PLAYING && !P.playing && !P.eof) P.state = PL_BUFFERING;
    if (f && (!P.cur || P.cur->serial != P.serial)) {
        if (!P.has_a) set_wall(f->pts);
        show(f);                                   /* first picture right away */
    } else if (f && P.playing && !P.paused) {
        int64_t c = clock_now(), d = f->pts - c;
        if (d > JUMP || d < -JUMP) {               /* timestamps jumped: keep a steady pace */
            if (now_us() - P.last_shown > 38000) { show(f); if (!P.has_a) set_wall(f->pts); }
        } else if (d <= 8000) {
            for (;;) {                             /* late: skip to the newest one that is due */
                Frame *g; int s = f->state;
                f->state = 1; g = lowest(&n); f->state = s;
                if (!g || g->pts > c) break;
                f->state = 0; P.dropped++; f = g;
            }
            show(f);
        }
    }
    if (P.eof && P.state == PL_PLAYING && (!P.has_a || (P.adone && !P.fill)) && (!P.has_v || (P.vdone && !lowest(&n)))) P.state = PL_ENDED;
    ret = P.cur;
    mutex_unlock(P.m);
    return ret;
}

/* ---- opening ---- */

/* The value of a name in a line of a playlist, such as BANDWIDTH=1200000 or AUDIO="main". */
static int attr(const char *l, const char *name, char *out, size_t osz)
{
    size_t n = strlen(name), k = 0; const char *p = l; int quoted;
    while ((p = strstr(p, name)) && !(p > l && strchr(":, ", p[-1]) && p[n] == '=')) p++;
    out[0] = 0;
    if (!p) return 0;
    p += n + 1; quoted = *p == '"'; p += quoted;
    for (; *p && *p != '"' && (quoted || *p != ',') && k < osz - 1; p++) out[k++] = *p;
    out[k] = 0;
    return 1;
}

#define ADDR 4096                      /* room for an address */
/* a playlist with one picture and its sound: address of the sound, data rate, address of the picture */
#define TWO_STREAMS "#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"a\",DEFAULT=YES,URI=\"%s\"\n#EXT-X-STREAM-INF:BANDWIDTH=%ld,AUDIO=\"a\"\n%s\n"

/* A playlist (t, which is changed) often offers several versions of a channel, some with the sound as a stream
 * of its own. FFmpeg would open them all, which is slow and can exceed the account's connection limit. Puts the
 * address of the best one that the PS3 can play into url. If its sound is separate, returns a small playlist
 * with just these two instead. Without versions, url stays as it is. */
static char *best_version(char *t, const char *base, char *url)
{
    char *l, *save, *copy = strdup(t), *out = NULL, best[ADDR] = "", v[ADDR], g[128] = "", group[128] = ""; long bw = -1, most = -1;
    for (l = strtok_r(t, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(l, "#EXT-X-STREAM-INF", 17)) {
            char *x;
            bw = attr(l, "BANDWIDTH", v, sizeof v) ? atol(v) : 1;
            if (attr(l, "RESOLUTION", v, sizeof v) && (x = strchr(v, 'x')) && atoi(x + 1) > 1088) bw = 0;
            if (attr(l, "CODECS", v, sizeof v) && (strstr(v, "hvc1") || strstr(v, "hev1") || strstr(v, "dvh") || strstr(v, "av01") || strstr(v, "vp09"))) bw = 0;
            attr(l, "AUDIO", g, sizeof g);
        } else if (*l != '#' && bw >= 0) {
            if (bw > most) { most = bw; url_resolve(best, sizeof best, base, l); snprintf(group, sizeof group, "%s", g); }
            bw = -1;
        }
    }
    if (best[0]) {
        char *sound = NULL; int standard = -1;
        if (copy && group[0]) for (l = strtok_r(copy, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) {
            int n;
            if (strncmp(l, "#EXT-X-MEDIA:", 13) || !attr(l, "TYPE", v, sizeof v) || strcmp(v, "AUDIO") || !attr(l, "GROUP-ID", v, sizeof v) || strcmp(v, group)) continue;
            n = attr(l, "DEFAULT", v, sizeof v) && !strcmp(v, "YES");
            if (n > standard) { standard = n; sound = l; }
        }
        /* without an address of its own, the sound is in the same stream as the picture */
        if (sound && attr(sound, "URI", v, sizeof v) && (out = malloc(2 * ADDR + 256))) {
            char a[ADDR];
            url_resolve(a, sizeof a, base, v);
            snprintf(out, 2 * ADDR + 256, TWO_STREAMS, a, most + 1, best);
        } else snprintf(url, ADDR, "%s", best);
    }
    free(copy);
    return out;
}

/* If a playlist comes from h, reads it, closes h, and sets url and *text as look_ahead does. */
static int take_playlist(Http *h, char *url, char **text)
{
    enum { MOST = 512 * 1024 }; char first[8], *t; int n = 0, r;
    if (http_peek(h, first, 7) < 7 || memcmp(first, "#EXTM3U", 7) || !(t = malloc(MOST))) return 0;
    while (n < MOST - 1 && (r = http_read(h, t + n, MOST - 1 - n)) > 0) n += r;
    t[n] = 0;
    P.pieces = 1;                                  /* its server will be asked again every few seconds */
    snprintf(url, ADDR, "%s", http_url(h));
    if (strstr(t, "#EXT-X-STREAM-INF")) { char *base = strdup(url); if (base) *text = best_version(t, base, url); free(base); free(t); }
    else if (n < MOST - 1 && strstr(t, "#EXTINF")) *text = realloc(t, n + 1);
    else free(t);                                  /* FFmpeg reads it again, whole */
    http_close(h);
    return 1;
}

static const char *host_name(const char *url, char *o, size_t n)
{
    const char *a = strstr(url, "://"), *at; size_t k;
    a = a ? a + 3 : url; k = strcspn(a, "/?#");
    if ((at = memchr(a, '@', k))) { k -= at + 1 - a; a = at + 1; }      /* never a login */
    snprintf(o, n, "%.*s", (int)k, a);
    return o;
}

/* Finds out what an address leads to: many forward to another server, and what comes back can be the stream
 * itself or a playlist. Afterwards url is what FFmpeg should open; if *text is set, that is the playlist to
 * begin with. Returns -1 if there is nothing to play. */
static int look_ahead(char *url, char **text, char *err, size_t esz)
{
    char first[512], h1[100], h2[100]; Http *h; int n, dash; size_t pl = strcspn(url, "?#");
    *text = NULL;
    if (strncasecmp(url, "http://", 7) && strncasecmp(url, "https://", 8)) return 0;
    if (pl > 5 && !strncasecmp(url + pl - 5, ".m3u8", 5)) P.pieces = 1;
    host_name(url, h1, sizeof h1);
    h = http_open(url, P.headers, 0, 0, P.pieces ? HTTP_KEEP : 0, &P.abort, NULL, err, esz);
    if (!h) { if (!P.abort) LOG("%s: %s", h1, err); return -1; }
    host_name(http_url(h), h2, sizeof h2);
    if (strcmp(h1, h2)) LOG("%s forwards to %s", h1, h2);
    if (strcasestr(http_url(h), "video_no_available")) {
        http_close(h); snprintf(err, esz, "The broadcaster does not offer this channel in your country."); LOG("%s: not in this country", h1);
        return -1;
    }
    if (take_playlist(h, url, text)) { LOG("%s: a playlist", h2); return 0; }
    n = http_peek(h, first, sizeof first - 1); first[n > 0 ? n : 0] = 0;
    dash = strstr(first, "<MPD") || (strstr(first, "<?xml") && pl > 4 && !strncasecmp(url + pl - 4, ".mpd", 4));
    if (dash) {
        char try[ADDR], e[200]; const char *isml = strstr(url, ".isml/"), *dir = strstr(url, "/DASH/"); int i, base = (int)pl - 4;
        P.dash = dash_open(url, P.headers, h, &P.abort, err, esz);
        if (P.dash) {
            int v = dash_has(P.dash, 0), a = dash_has(P.dash, 1);
            P.pieces = 1;
            snprintf(url, ADDR, "%s", dash_url[!v]);
            if (v && a && (*text = malloc(512))) snprintf(*text, 512, TWO_STREAMS, dash_url[1], 1L, dash_url[0]);
            return 0;
        }
        /* some servers offer the same channel as HLS under a similar name */
        for (i = 0; i < 4 && !P.abort; i++) {
            if (i < 2 && (pl < 5 || strncasecmp(url + base, ".mpd", 4))) continue;
            if (i == 0) snprintf(try, sizeof try, "%.*s.m3u8%s", base, url, url + pl);
            else if (i == 1 && dir && dir < url + base) snprintf(try, sizeof try, "%.*s/HLS/%.*s.m3u8%s", (int)(dir - url), url, (int)(url + base - dir - 6), dir + 6, url + pl);
            else if (i > 1 && isml) snprintf(try, sizeof try, "%.*s/%s.m3u8%s", (int)(isml + 5 - url), url, i == 2 ? "index" : "", url + pl);
            else continue;
            h = http_open(try, P.headers, 0, 0, HTTP_KEEP, &P.abort, NULL, e, sizeof e);
            if (!h) continue;
            if (take_playlist(h, url, text)) { LOG("%s: DASH, but also HLS", h2); return 0; }
            http_close(h);
        }
    } else if (strcasestr(first, "<html") || strcasestr(first, "<!doctype")) {
        http_close(h); snprintf(err, esz, "This address leads to a web page, not to a channel.");
    } else {
        /* the stream itself: FFmpeg goes on with this connection, as many accounts allow only one */
        P.ready = h; snprintf(P.ready_url, sizeof P.ready_url, "%s", url);
        return 0;
    }
    LOG("%s: %s", h2, err);
    return -1;
}

static int interrupted(void *x) { return P.abort; }

/* A copy that may be freed on another thread. FFmpeg takes some packets from stores of buffers, and is built
 * without threads, so nothing protects those stores: such a buffer has to go back on the thread it came to. */
static AVPacket *own_copy(const AVPacket *p)
{
    AVPacket *o = av_packet_alloc();
    if (!o) return NULL;
    if (av_new_packet(o, p->size) < 0 || av_packet_copy_props(o, p) < 0) { av_packet_free(&o); return NULL; }
    memcpy(o->data, p->data, p->size);
    return o;
}

typedef struct { char *t; int n, at; } Text;
static int text_read(void *x, uint8_t *b, int n)
{
    Text *t = x;
    if (n > t->n - t->at) n = t->n - t->at;
    if (n <= 0) return AVERROR_EOF;
    memcpy(b, t->t + t->at, n); t->at += n;
    return n;
}

static AVFormatContext *open_input(const char *address, char *err, size_t esz)
{
    char *url = malloc(ADDR), *text = NULL; AVFormatContext *f = NULL; AVIOContext *pb = NULL; AVDictionary *o = NULL; Text t; int r;
    if (!url) { snprintf(err, esz, "Out of memory."); return NULL; }
    snprintf(url, ADDR, "%s", address); err[0] = 0;
    dash_close(P.dash); P.dash = NULL;                       /* of the connection before */
    if (look_ahead(url, &text, err, esz) || P.abort || !(f = avformat_alloc_context())) goto out;
    f->interrupt_callback.callback = interrupted;
    f->probesize = P.live ? 2000000 : 5000000;
    f->max_analyze_duration = P.live ? 2000000 : 5000000;
    av_dict_set(&o, "http_persistent", "0", 0);
    av_dict_set(&o, "http_multiple", "0", 0);
    if (text) {
        uint8_t *b = av_malloc(4096);
        t.t = text; t.n = strlen(text); t.at = 0;
        pb = b ? avio_alloc_context(b, 4096, 0, &t, text_read, NULL, NULL) : NULL;
        if (!pb) { av_free(b); avformat_free_context(f); f = NULL; goto out; }
        f->pb = pb;
    }
    g_neterr[0] = 0;
    r = avformat_open_input(&f, url, text ? av_find_input_format("hls") : NULL, &o);
    if (r < 0) {
        char e[64]; av_strerror(r, e, sizeof e);
        if (!P.abort) LOG("open_input: %s", e);
        snprintf(err, esz, "%s", g_neterr[0] ? g_neterr : "This stream has a format that CellTV cannot read.");
        f = NULL;
    } else if (avformat_find_stream_info(f, NULL) < 0) LOG("find_stream_info failed");
    /* the text was only needed to get started */
    if (f && text) f->pb = NULL;
out:
    if (pb) { av_freep(&pb->buffer); avio_context_free(&pb); }
    if (P.ready) { http_close(P.ready); P.ready = NULL; }
    if (!f && !err[0]) snprintf(err, esz, "This channel could not be opened.");
    av_dict_free(&o); free(text); free(url);
    return f;
}

static int choose(AVFormatContext *f, int *vi, int *ai, char *verr, size_t vsz)
{
    int i; long best = -1;
    *vi = *ai = -1; verr[0] = 0;
    for (i = 0; i < (int)f->nb_streams; i++) {
        AVCodecParameters *c = f->streams[i]->codecpar;
        if (c->codec_type == AVMEDIA_TYPE_VIDEO && !(f->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            if (c->codec_id != AV_CODEC_ID_H264 && c->codec_id != AV_CODEC_ID_MPEG2VIDEO)
                snprintf(verr, vsz, "This video is in %s format, which the PS3 cannot decode. Try another version of the channel.",
                         c->codec_id == AV_CODEC_ID_HEVC ? "HEVC (H.265)" : avcodec_get_name(c->codec_id));
            else if (c->width > 1920 || c->height > 1088) snprintf(verr, vsz, "This video is larger than 1080p, which the PS3 cannot decode.");
            else if (c->codec_id == AV_CODEC_ID_H264 && c->profile > 0 && (c->profile & 0xff) >= FF_PROFILE_H264_HIGH_10)
                snprintf(verr, vsz, "This video uses 10-bit colour, which the PS3 cannot decode.");
            else if ((long)c->width * c->height > best) { best = (long)c->width * c->height; *vi = i; }
        } else if (c->codec_type == AVMEDIA_TYPE_AUDIO && *ai < 0 && avcodec_find_decoder(c->codec_id)) *ai = i;
    }
    for (i = 0; i < (int)f->nb_streams; i++) if (i != *vi && i != *ai) f->streams[i]->discard = AVDISCARD_ALL;
    if (*vi < 0 && verr[0]) {
        for (i = 0; i < (int)f->nb_streams; i++) if (f->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) snprintf(P.vinfo, sizeof P.vinfo, "%s", avcodec_get_name(f->streams[i]->codecpar->codec_id));
        return -1;
    }
    if (*vi < 0 && *ai < 0) { snprintf(verr, vsz, "No picture or sound found in this stream."); return -1; }
    return 0;
}

static int setup(AVFormatContext *f, int vi, int ai, char *err, size_t esz)
{
    P.vinfo[0] = P.ainfo[0] = 0;
    if (ai >= 0) {
        AVCodecParameters *c = f->streams[ai]->codecpar;
        const AVCodec *d = avcodec_find_decoder(c->codec_id);
        P.actx = avcodec_alloc_context3(d);
        if (P.actx) avcodec_parameters_to_context(P.actx, c);
        if (P.actx) P.actx->pkt_timebase = AV_TIME_BASE_Q;
        if (!P.actx || avcodec_open2(P.actx, d, NULL) < 0) { avcodec_free_context(&P.actx); ai = -1; }
        else snprintf(P.ainfo, sizeof P.ainfo, "%s %d Hz, %d ch", avcodec_get_name(c->codec_id), c->sample_rate, c->channels);
    }
    if (vi >= 0) {
        AVCodecParameters *c = f->streams[vi]->codecpar;
        VDecOut o = { frame_get, frame_put, NULL };
        P.mpeg2 = c->codec_id == AV_CODEC_ID_MPEG2VIDEO;
        if (!P.mpeg2 && c->extradata_size > 4 && c->extradata[0] == 1) {
            const AVBitStreamFilter *b = av_bsf_get_by_name("h264_mp4toannexb");
            if (!b || av_bsf_alloc(b, &P.bsf) < 0) { snprintf(err, esz, "Out of memory."); return -1; }
            avcodec_parameters_copy(P.bsf->par_in, c);
            P.bsf->time_base_in = f->streams[vi]->time_base;
            if (av_bsf_init(P.bsf) < 0) { snprintf(err, esz, "This video's header is damaged."); return -1; }
        }
        P.vd = vdec_open(P.mpeg2, &o, err, esz);
        if (!P.vd) return -1;
        snprintf(P.vinfo, sizeof P.vinfo, "%s", avcodec_get_name(c->codec_id));
    }
    LOG("video: %s, audio: %s", P.vinfo, P.ainfo);
    mutex_lock(P.m);
    P.has_a = ai >= 0; P.has_v = vi >= 0;
    mutex_unlock(P.m);
    return 0;
}

static void run_session(char *url)
{
    AVFormatContext *f;
    Thread *ta = NULL, *tv = NULL;
    AVPacket *p = av_packet_alloc();
    char err[256] = "";
    int vi, ai, tries = 0, vi2, ai2, used, heap;
    int64_t good = now_us();

    plat_memory(&used, &heap);
    LOG("memory: %d kB used of %d kB", used, heap);
    f = P.abort ? NULL : open_input(url, err, sizeof err);
    if (!f || !p) { if (!P.abort) set_state(PL_ERROR, "%s", f ? "Out of memory." : err); goto out; }
    if (choose(f, &vi, &ai, err, sizeof err) || setup(f, vi, ai, err, sizeof err)) { if (!P.abort) { LOG("cannot play: %s", err); set_state(PL_ERROR, "%s", err); } goto out; }
    mutex_lock(P.m);
    P.t0 = f->start_time == NOPTS ? 0 : f->start_time;
    P.dur = f->duration == NOPTS || P.live ? 0 : f->duration;
    P.seekable = P.dur > 0 && (!f->pb || (f->pb->seekable & AVIO_SEEKABLE_NORMAL) || !strcmp(f->iformat->name, "hls"));
    if (P.start > 0 && P.seekable) { P.seek = P.start; P.seek_req = 1; }
    if (!P.abort) P.state = PL_BUFFERING;
    mutex_unlock(P.m);
    P.threads_stop = 0;
    if (P.has_a) ta = thread_start(audio_thread, NULL, 1, "audio");
    if (P.has_v) tv = thread_start(video_thread, NULL, 1, "video");

    while (!P.abort) {
        int r, total, stuck;
        if (P.seek_req) {
            int64_t to;
            mutex_lock(P.m); to = P.seek + P.t0; P.seek_req = 0; mutex_unlock(P.m);
            if (av_seek_frame(f, -1, to, AVSEEK_FLAG_BACKWARD) >= 0) {
                mutex_lock(P.m);
                q_clear(&P.a); q_clear(&P.v);
                P.serial++; P.eof = P.adone = P.vdone = 0; P.playing = 0; P.wpts = to;
                if (!P.abort) P.state = PL_BUFFERING;
                mutex_unlock(P.m);
            }
        }
        total = P.a.bytes + P.v.bytes;
        /* full, but with one of the two missing: they arrive too far apart */
        stuck = P.live && total > QHARD && ((P.has_a && !P.a.count) || (P.has_v && !P.v.count)) && now_us() - good > 3000000;
        if (P.eof || (total > QHARD && !stuck) || (total > QMAX && (!P.has_a || P.a.count) && (!P.has_v || P.v.count))) { sleep_us(10000); continue; }
        if (stuck) { LOG("sound and picture are too far apart"); mutex_lock(P.m); q_clear(&P.a); q_clear(&P.v); mutex_unlock(P.m); r = AVERROR_INVALIDDATA; }
        else r = av_read_frame(f, p);
        if (r >= 0) {
            AVStream *s = f->streams[p->stream_index]; int v = p->stream_index == vi && P.has_v, a = p->stream_index == ai && P.has_a;
            AVPacket *o = v || a ? own_copy(p) : NULL;
            int64_t pts = p->pts == NOPTS ? NOPTS : av_rescale_q(p->pts, s->time_base, AV_TIME_BASE_Q);
            int64_t dts = p->dts == NOPTS ? NOPTS : av_rescale_q(p->dts, s->time_base, AV_TIME_BASE_Q);
            good = now_us(); tries = 0;
            if (o) { mutex_lock(P.m); q_put(v ? &P.v : &P.a, o, pts, dts, P.serial); mutex_unlock(P.m); }
            av_packet_unref(p);
            continue;
        }
        if (r == AVERROR(EAGAIN)) { sleep_us(5000); continue; }
        if (P.abort) break;
        if (!P.live) { P.eof = 1; continue; }
        /* live channels should never end: connect again, a few times */
        LOG("live stream dropped (%d), reconnecting", r);
        avformat_close_input(&f);
        while (!P.abort && !f) {
            int w;
            if (++tries > 6 || now_us() - good > 60000000LL) { set_state(PL_ERROR, "The channel stopped sending. %s", err); goto out; }
            for (w = 0; w < tries * 5 && !P.abort; w++) sleep_us(100000);
            if (!P.abort) f = open_input(url, err, sizeof err);
        }
        if (!f) break;
        if (choose(f, &vi2, &ai2, err, sizeof err) || (vi2 < 0) != (vi < 0)) { set_state(PL_ERROR, "%s", err[0] ? err : "The channel changed its format."); goto out; }
        vi = vi2; ai = ai2;
        mutex_lock(P.m); P.serial++; P.playing = 0; mutex_unlock(P.m);
    }
out:
    P.threads_stop = 1;
    if (ta) thread_join(ta);
    if (tv) thread_join(tv);
    mutex_lock(P.m);
    P.has_a = P.has_v = P.playing = 0;
    q_clear(&P.a); q_clear(&P.v); P.rd = P.fill = 0;
    { int i; for (i = 0; i < NFRAMES; i++) if (P.f[i].state != 3) P.f[i].state = 0; }
    mutex_unlock(P.m);
    if (P.vd) { vdec_close(P.vd); P.vd = NULL; }
    if (P.bsf) av_bsf_free(&P.bsf);
    if (P.actx) avcodec_free_context(&P.actx);
    if (f) avformat_close_input(&f);
    dash_close(P.dash); P.dash = NULL;
    av_packet_free(&p);
}

static void session_thread(void *arg)
{
    static char spec[4096], url[4096];
    while (!P.quit) {
        int go = 0;
        mutex_lock(P.m);
        if (P.pending) {
            P.pending = 0; go = 1; P.abort = 0;
            snprintf(spec, sizeof spec, "%s", P.spec);
            P.eof = P.adone = P.vdone = P.seek_req = P.seekable = P.playing = 0;
            P.vinfo[0] = P.ainfo[0] = 0; P.pieces = 0;
            P.serial++; P.shown = P.dropped = P.fps_n = 0; P.fps = 0; P.fps_t = now_us();
            P.state = PL_OPENING; P.t0 = P.dur = 0; P.endpts = P.wpts = 0;
        }
        mutex_unlock(P.m);
        if (go) { url_split_headers(spec, url, sizeof url, P.headers, sizeof P.headers); run_session(url); }
        else sleep_us(5000);
    }
    P.gone = 1;
}

static void quiet(void *a, int level, const char *f, va_list v) { }

int player_init(void)
{
    P.m = mutex_new();
    if (frames_alloc(P.f, NFRAMES)) return -1;
    av_log_set_callback(quiet);         /* a damaged channel causes hundreds of messages a second that nobody sees */
    /* damaged data can ask for absurd amounts; the heap never gives memory back to the system */
    av_max_alloc(16 << 20);
    P.session = thread_start(session_thread, NULL, 1, "session");
    return P.session ? 0 : -1;
}

void player_play(const char *spec, int live, int64_t start)
{
    mutex_lock(P.m);
    snprintf(P.spec, sizeof P.spec, "%s", spec);
    P.live = live; P.start = start; P.pending = 1; P.active = 1; P.paused = 0;
    P.state = PL_OPENING; P.msg[0] = 0; P.abort = 1;
    mutex_unlock(P.m);
}

void player_stop(void)
{
    mutex_lock(P.m);
    P.pending = 0; P.active = 0; P.state = PL_IDLE; P.abort = 1;
    mutex_unlock(P.m);
}

/* Decoder and connection should be closed before the program ends, if that does not take too long. */
void player_exit(void)
{
    int i;
    player_stop(); P.quit = 1;
    for (i = 0; i < 300 && !P.gone; i++) sleep_us(10000);
    if (P.gone) thread_join(P.session);
}

void player_pause(int on)
{
    mutex_lock(P.m);
    if (!P.has_a) { if (on && !P.paused) P.wpts = clock_now(); if (!on) P.wtime = now_us(); }
    P.paused = on;
    mutex_unlock(P.m);
}

void player_seek(int64_t to)
{
    mutex_lock(P.m);
    if (P.seekable) { if (to < 0) to = 0; if (P.dur && to > P.dur - 2000000) to = P.dur - 2000000; P.seek = to < 0 ? 0 : to; P.seek_req = 1; }
    mutex_unlock(P.m);
}

void player_info(PlayerInfo *i)
{
    memset(i, 0, sizeof *i);
    mutex_lock(P.m);
    i->state = P.state; memcpy(i->msg, P.msg, sizeof i->msg);
    i->dur = P.dur; i->paused = P.paused; i->seekable = P.seekable;
    i->pos = P.seek_req ? P.seek : P.state == PL_PLAYING || P.state == PL_BUFFERING ? (P.has_a && P.aserial != P.serial ? P.wpts : clock_now()) - P.t0 : 0;
    if (P.state == PL_ENDED) i->pos = P.dur;
    if (i->pos < 0) i->pos = 0;
    if (P.cur && P.vinfo[0]) snprintf(i->video, sizeof i->video, "%.60s %dx%d%s", P.vinfo, P.cur->w, P.cur->h, P.cur->interlaced ? " interlaced" : "");
    else memcpy(i->video, P.vinfo, sizeof i->video);
    memcpy(i->audio, P.ainfo, sizeof i->audio);
    i->dropped = P.dropped; i->shown = P.shown; i->fps = P.fps;
    i->vq = P.v.bytes / 1024; i->aq = P.fill * 1000 / RATE;
    mutex_unlock(P.m);
}
