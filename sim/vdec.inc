/* the video decoder, played by FFmpeg */
#include "inc/ppu-types.h"
#include "vdec.h"
#include "libavcodec/avcodec.h"
static struct { AVCodecContext *c; int mpeg2, seq, pend, h, w, flushing, run; u64 cb, arg, stack; pthread_mutex_t m; pthread_t t; struct { u64 at, n, ud; vdecTS pts, dts; int end; } au[8]; } V;
#define NP 64   /* like RPCS3: at most 61 waiting pictures */
static struct { AVFrame *f; u64 ud; vdecTS pts; } pic[NP]; static volatile int pr, pw, pi; static u64 pmem; static int64_t cnt; static struct { u64 ud; vdecTS pts; } tag[4096];
static void vcb(int t) { Head *h = P(V.stack); enter_ps3(R32(V.cb), R32(V.cb + 4), h->r13, V.stack + STK - 0x1000, 1, t, 0, V.arg); }
static void pull(void)
{ AVFrame *f = av_frame_alloc(); while (avcodec_receive_frame(V.c, f) >= 0) { int k = pw % NP; { int w_ = 0; while (V.run && pw - pr > 60) { usleep(1000); if (++w_ == 1500) say("*** decoder is full: nobody collects the pictures"); } } pic[k].f = f; pic[k].ud = tag[f->pts & 4095].ud; pic[k].pts = tag[f->pts & 4095].pts; __sync_synchronize(); pw++; vcb(1); f = av_frame_alloc(); } av_frame_free(&f); }
static void *vrun(void *x)
{
    AVPacket *p = av_packet_alloc();
    V.stack = mkstack(63, "decoder"); ((Head *)P(V.stack))->tp = linux_tp();
    while (V.run) {
        int n; pthread_mutex_lock(&V.m); n = V.pend; pthread_mutex_unlock(&V.m);
        if (!n) { usleep(300); continue; }
        if (V.au[0].end) { avcodec_send_packet(V.c, 0); pull(); avcodec_flush_buffers(V.c); }
        else { av_new_packet(p, V.au[0].n); memcpy(p->data, P(V.au[0].at), V.au[0].n); cnt++; tag[cnt & 4095].ud = V.au[0].ud; tag[cnt & 4095].pts = V.au[0].pts; p->pts = cnt; { int e_ = avcodec_send_packet(V.c, p); if (e_ < 0) finish("the decoder got unreadable video (RPCS3 stops here)", 5); } av_packet_unref(p); }
        n = V.au[0].end; pthread_mutex_lock(&V.m); memmove(V.au, V.au + 1, 7 * sizeof V.au[0]); V.pend--; pthread_mutex_unlock(&V.m); vcb(n ? 2 : 0); if (!n) pull();
    }
    return 0;
}
static u64 i_vdecQueryAttr(u64 t, u64 a) { vdecAttr *x = P(a); x->mem_size = R32(t) ? 70 << 20 : 20 << 20; x->cmd_depth = 4; return 0; }
static u64 i_vdecOpen(u64 t, u64 cf, u64 cl, u64 h)
{ vdecConfig *c = P(cf); V.mpeg2 = !R32(t); say("mem %lu MB, heap %lu MB; decoder opened: %s level %u, %u MB, %u SPUs", memtotal >> 20, (memtotal >> 20) - 128, V.mpeg2 ? "MPEG-2" : "H.264", R32(t + 4), c->mem_size >> 20, c->num_spus); V.c = avcodec_alloc_context3(avcodec_find_decoder(V.mpeg2 ? AV_CODEC_ID_MPEG2VIDEO : AV_CODEC_ID_H264)); avcodec_open2(V.c, V.c->codec, 0); V.cb = R32(cl); V.arg = R32(cl + 4); V.run = 1; V.pend = V.seq = 0; pr = pw = pi = 0; pthread_mutex_init(&V.m, 0); pthread_create(&V.t, 0, vrun, 0); if (!pmem) pmem = lowalloc(65536); W32(h, 1); return 0; }
static u64 i_vdecClose(u64 h) { V.run = 0; pthread_join(V.t, 0); avcodec_free_context(&V.c); say("decoder closed"); return 0; }
static u64 i_vdecStartSequence(u64 h) { while (pr < pw) { av_frame_free(&pic[pr % NP].f); pr++; } pi = pr; V.seq = 1; return 0; }
static u64 i_vdecEndSequence(u64 h) { if (!V.seq) return VDEC_ERROR_SEQ; V.seq = 0; pthread_mutex_lock(&V.m); V.au[V.pend++].end = 1; pthread_mutex_unlock(&V.m); return 0; }
static u64 i_vdecDecodeAu(u64 h, u64 m, u64 a)
{ vdecAU *u = P(a); u64 r = 0; if (!V.seq) return VDEC_ERROR_SEQ; if (u->pts.low > 1 && u->pts.low != 0xffffffff) say("*** decoder: time out of range"); pthread_mutex_lock(&V.m); if (V.pend >= 4) r = VDEC_ERROR_BUSY; else { int k = V.pend++; V.au[k].at = u->packet_addr; V.au[k].n = u->packet_size; V.au[k].ud = u->userdata; V.au[k].pts = u->pts; V.au[k].end = 0; } pthread_mutex_unlock(&V.m); return r; }
static u64 i_vdecGetPicItem(u64 h, u64 out)
{
    vdecPicture *p; int k = pi % NP; AVFrame *f; u64 at = pmem + (pi % 32) * 1024; if (pi == pw) return VDEC_ERROR_EMPTY; pi++;   /* each call moves on to the next picture */
    f = pic[k].f; p = P(at); memset(p, 0, 1024); p->codec_type = !V.mpeg2; p->access_units = 1; p->pts[0] = pic[k].pts; p->userdata[0] = pic[k].ud; p->codec_specific_addr = at + 256; V.w = f->width; V.h = f->height;
    if (V.mpeg2) { vdecMPEG2Info *i = P(at + 256); i->width = f->width; i->height = f->height; i->progressive_frame = !f->interlaced_frame; i->aspect_ratio = f->sample_aspect_ratio.num * f->width * 9 == f->sample_aspect_ratio.den * f->height * 16 ? 3 : 2; }
    else { vdecH264Info *i = P(at + 256); i->width = f->width; i->height = (f->height + 15) & ~15; i->frame_mbs_only_flag = 1; i->aspect_ratio_idc = 1; }
    W32(out, at); return 0;
}
static int cl(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static u64 i_vdecGetPicture(u64 h, u64 fm, u64 buf)
{
    AVFrame *f; int x, y, W, H; if (pr == pw) return VDEC_ERROR_EMPTY; f = pic[pr % NP].f; W = f->width; H = (f->height + 15) & ~15;
    if (buf) for (y = 0; y < H; y++) { int yy = y < f->height ? y : f->height - 1; u32 *o = P(buf + (u64)y * W * 4); for (x = 0; x < W; x++) { int Y = 298 * (f->data[0][yy * f->linesize[0] + x] - 16), U = f->data[1][(yy / 2) * f->linesize[1] + x / 2] - 128, Z = f->data[2][(yy / 2) * f->linesize[2] + x / 2] - 128; o[x] = 0xFF000000 | cl((Y + 459 * Z) >> 8) << 16 | cl((Y - 55 * U - 136 * Z) >> 8) << 8 | cl((Y + 541 * U) >> 8); } }
    av_frame_free(&f); __sync_synchronize(); pr++; if (pi < pr) pi = pr; return 0;
}
#define VDEC_IMPL I(vdecQueryAttr), I(vdecOpen), I(vdecClose), I(vdecStartSequence), I(vdecEndSequence), I(vdecDecodeAu), I(vdecGetPicItem), I(vdecGetPicture),
