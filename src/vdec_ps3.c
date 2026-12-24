/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 *
 * Decoder settings (level 4.2, SPU count, aspect ratio table) follow
 * Movian's ps3_vdec.c, Copyright (C) 2007-2015 Lonelycoder AB, GPL v3 or later.
 */
/* H.264 and MPEG-2 on the Cell's SPUs, through the system's libvdec. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ppu-asm.h>
#include <ppu-types.h>
#include <codec/vdec.h>
#include <sysmodule/sysmodule.h>
#include "celltv.h"

void *big_alloc(size_t n);
void  big_free(void *p);

typedef struct { int serial; int64_t pts; } Meta;
struct VDec {
    u32 h; int mpeg2; void *mem; VDecOut o;
    volatile u32 au_done, pic_out, seq_done, err;       /* written by the decoder's thread only */
    u32 au_sent, pic_taken, errs_seen;
    Meta meta[64]; int m; int serial; int logged;
};

static u32 cb(u32 h, u32 type, u32 data, u32 arg)
{
    VDec *d = (VDec *)(u64)arg;
    switch (type) {
    case VDEC_CALLBACK_AUDONE: d->au_done++; break;
    case VDEC_CALLBACK_PICOUT: d->pic_out++; break;
    case VDEC_CALLBACK_SEQDONE: d->seq_done = 1; break;
    case VDEC_CALLBACK_ERROR: d->err++; break;
    }
    return 0;
}

static float sar_of(const vdecH264Info *i)
{
    static const u8 t[17][2] = { {1,1},{1,1},{12,11},{10,11},{16,11},{40,33},{24,11},{20,11},{32,11},{80,33},{18,11},{15,11},{64,33},{160,99},{4,3},{3,2},{2,1} };
    if (i->aspect_ratio_idc == 255) return i->sar_width && i->sar_height ? (float)i->sar_width / i->sar_height : 1;
    return i->aspect_ratio_idc <= 16 ? (float)t[i->aspect_ratio_idc][0] / t[i->aspect_ratio_idc][1] : 1;
}

/* Fetches finished pictures. discard: throw them away. Returns 1 if one had to wait for a free frame. */
static int take(VDec *d, int discard)
{
    while (d->pic_taken != d->pic_out) {
        u32 at = 0; const vdecPicture *p; vdecPictureFormat fmt; Frame *f; Meta m; int w, h, il, hd = 0; float dar; s32 r;
        /* Room first: every vdecGetPicItem moves on to the next picture, and one that is asked for but
         * not collected stays in the decoder until it is full and stops. */
        f = NULL;
        if (!discard && !(f = d->o.get(d->o.ctx))) return 1;
        r = vdecGetPicItem(d->h, &at);
        if (r) { if (f) d->o.put(d->o.ctx, f, 0); return 0; }
        p = (const vdecPicture *)(u64)at;
        m = d->meta[p->userdata[0] & 63];
        memset(&fmt, 0, sizeof fmt);
        fmt.format_type = VDEC_PICFMT_ARGB32; fmt.alpha = 0xff;
        if (discard || p->attr != VDEC_PICTURE_NORMAL) { vdecGetPicture(d->h, &fmt, NULL); d->pic_taken++; if (f) d->o.put(d->o.ctx, f, 0); continue; }
        if (d->mpeg2) {
            const vdecMPEG2Info *i = (const vdecMPEG2Info *)(u64)p->codec_specific_addr;
            w = i->width; h = i->height; il = !i->progressive_frame;
            dar = i->aspect_ratio == VDEC_MPEG2_ARI_DAR_4_3 ? 4.f / 3 : i->aspect_ratio == VDEC_MPEG2_ARI_DAR_16_9 ? 16.f / 9 : i->aspect_ratio == VDEC_MPEG2_ARI_DAR_2P21_1 ? 2.21f : (float)w / h;
            hd = i->color_description ? i->matrix_coefficients == 1 : h > 576;
        } else {
            const vdecH264Info *i = (const vdecH264Info *)(u64)p->codec_specific_addr;
            w = i->width; h = i->height; il = i->pic_struct == 3 || i->pic_struct == 4 || (!i->frame_mbs_only_flag && i->pic_struct != 0);
            dar = (float)w / (h == 1088 ? 1080 : h) * sar_of(i);
            hd = i->color_description_present_flag && i->matrix_coefficients != 2 ? i->matrix_coefficients == 1 : h > 576;
        }
        if (w <= 0 || h <= 0 || w > FRAME_W || h > FRAME_H) { vdecGetPicture(d->h, &fmt, NULL); d->pic_taken++; d->o.put(d->o.ctx, f, 0); continue; }
        fmt.color_matrix = hd ? VDEC_COLOR_MATRIX_BT709 : VDEC_COLOR_MATRIX_BT601;
        f->w = w; f->h = h == 1088 ? 1080 : h; f->stride = w * 4; f->interlaced = il; f->dar = dar; f->serial = m.serial;
        f->pts = m.pts;       /* our own, not the decoder's rounded copy */
        if (!d->logged++) LOG("first picture %dx%d interlaced %d shape %.2f", w, h, il, dar);
        r = vdecGetPicture(d->h, &fmt, f->pix);
        if (r) LOG("vdecGetPicture 0x%x", (unsigned)r);
        d->pic_taken++;
        d->o.put(d->o.ctx, f, r == 0);
    }
    return 0;
}

/* The decoder's memory is kept for good, sized for H.264, so that later there is always enough. */
static void *g_mem; static size_t g_memsize;
static void *decoder_memory(size_t need)
{
    if (g_memsize < need) {
        vdecType t; vdecAttr a;
        size_t want = need;
        big_free(g_mem); g_mem = NULL; g_memsize = 0;
        memset(&t, 0, sizeof t); memset(&a, 0, sizeof a);
        t.codec_type = VDEC_CODEC_TYPE_H264; t.profile_level = 42;
        if (!sysModuleIsLoaded(SYSMODULE_VDEC_H264) || !sysModuleLoad(SYSMODULE_VDEC_H264))
            if (!vdecQueryAttr(&t, &a) && a.mem_size > want) want = a.mem_size;
        g_mem = big_alloc(want);
        if (!g_mem && want > need) { want = need; g_mem = big_alloc(want); }
        if (g_mem) g_memsize = want;
    }
    return g_mem;
}

VDec *vdec_open(int mpeg2, const VDecOut *o, char *err, size_t esz)
{
    static int loaded[2];
    vdecType t; vdecAttr a; vdecConfig c; vdecClosure cl; VDec *d; s32 r;
    int mod = mpeg2 ? SYSMODULE_VDEC_MPEG2 : SYSMODULE_VDEC_H264;
    if (!loaded[mpeg2]) {
        r = sysModuleLoad(mod);
        if (r) { snprintf(err, esz, "The PS3's video decoder is not available (0x%x).", (unsigned)r); return NULL; }
        loaded[mpeg2] = 1;
    }
    memset(&t, 0, sizeof t); memset(&a, 0, sizeof a); memset(&c, 0, sizeof c);
    t.codec_type = mpeg2 ? VDEC_CODEC_TYPE_MPEG2 : VDEC_CODEC_TYPE_H264;
    t.profile_level = mpeg2 ? VDEC_MPEG2_MP_HL : 42;
    r = vdecQueryAttr(&t, &a);
    if (r) { snprintf(err, esz, "The PS3's video decoder did not answer (0x%x).", (unsigned)r); return NULL; }
    d = calloc(1, sizeof *d);
    if (d) d->mem = decoder_memory(a.mem_size);
    if (!d || !d->mem) { free(d); snprintf(err, esz, "Not enough memory for the video decoder. Restart " APP_NAME " and try again."); return NULL; }
    d->mpeg2 = mpeg2; d->o = *o;
    c.mem_addr = (u32)(u64)d->mem; c.mem_size = a.mem_size;
    c.ppu_thread_prio = 900; c.ppu_thread_stack_size = 0x4000;
    c.spu_thread_prio = 100; c.num_spus = mpeg2 ? 1 : 4;
    cl.fn = (u32)__get_opd32(cb); cl.arg = (u32)(u64)d;
    r = vdecOpen(&t, &c, &cl, &d->h);
    if (!r) { r = vdecStartSequence(d->h); if (r) vdecClose(d->h); }
    if (r) { snprintf(err, esz, "The PS3's video decoder did not start (0x%x).", (unsigned)r); free(d); return NULL; }
    LOG("decoder open, %u kB", (unsigned)(a.mem_size / 1024));
    return d;
}

int vdec_decode(VDec *d, const uint8_t *data, int size, int64_t pts, int64_t dts, int serial, volatile int *ab)
{
    vdecAU au; s32 r; u32 want; int64_t t0 = now_us();
    Meta *m = &d->meta[d->m];
    memset(&au, 0, sizeof au);
    m->serial = serial; m->pts = pts;
    if (pts < 0) pts = 0;
    if (dts < 0) dts = 0;
    /* the decoder expects 33-bit times at 90 kHz */
    pts = pts / 100 * 9 & 0x1FFFFFFFFLL; dts = dts / 100 * 9 & 0x1FFFFFFFFLL;
    au.packet_addr = (u32)(u64)data; au.packet_size = size;
    /* the high word comes first in memory; PSL1GHT names the two the other way round */
    au.pts.low = (u32)((u64)pts >> 32); au.pts.hi = (u32)pts;
    au.dts.low = (u32)((u64)dts >> 32); au.dts.hi = (u32)dts;
    au.userdata = d->m;
    d->serial = serial;
    want = d->au_done + 1;
    while ((r = vdecDecodeAu(d->h, VDEC_DECODER_MODE_NORMAL, &au)) != 0) {
        if ((u32)r != VDEC_ERROR_BUSY || now_us() - t0 > 3000000) { LOG("vdecDecodeAu 0x%x", (unsigned)r); return -1; }
        take(d, *ab); sleep_us(1000);
    }
    d->m = (d->m + 1) & 63;
    /* data must stay in place until the decoder has read it, so no early return even when stopping */
    while (d->au_done != want) {
        take(d, *ab); sleep_us(500);
        if (now_us() - t0 > 5000000 && !*ab) { t0 = now_us(); LOG("decoder is slow or stuck"); }
        if (*ab && now_us() - t0 > 3000000) { LOG("decoder gave no answer"); break; }
    }
    while (take(d, *ab) && !*ab) sleep_us(2000);
    if (d->err != d->errs_seen) { d->errs_seen = d->err; LOG("decoder reported an error"); }
    return 0;
}

static void end_seq(VDec *d, int discard)
{
    int64_t t0 = now_us();
    d->seq_done = 0;
    if (vdecEndSequence(d->h)) return;
    while (!d->seq_done && now_us() - t0 < 3000000) { take(d, discard); sleep_us(1000); }
    while (take(d, discard) && now_us() - t0 < 3000000) sleep_us(2000);
}
/* a new sequence starts with no pictures waiting */
static void restart(VDec *d, int discard) { end_seq(d, discard); d->pic_taken = d->pic_out; vdecStartSequence(d->h); }
void vdec_flush(VDec *d) { restart(d, 1); }
void vdec_drain(VDec *d) { restart(d, 0); }
void vdec_close(VDec *d) { end_seq(d, 1); vdecClose(d->h); free(d); }
