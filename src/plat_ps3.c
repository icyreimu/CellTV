/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* PlayStation 3: start-up, screen, controller, sound output, keyboard and threads. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <malloc.h>
#include <ppu-types.h>
#include <ppu-lv2.h>
#include <ppu-asm.h>
#include <sys/process.h>
#include <sys/thread.h>
#include <sys/mutex.h>
#include <sys/memory.h>
#include <sys/systime.h>
#include <sys/event_queue.h>
#include <sysmodule/sysmodule.h>
#include <lv2/system.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>
#include <sysutil/osk.h>
#include <rsx/rsx.h>
#include <io/pad.h>
#include <audio/audio.h>
#include <net/net.h>
#include "celltv.h"

SYS_PROCESS_PARAM(1001, 0x100000);

const char *plat_data_dir = "/dev_hdd0/game/" APPID_STR "/USRDIR/";
const char *plat_usb_path(int i)
{
    static char p[32];
    if (i > 8) return NULL;
    if (i == 8) return "/dev_hdd0/tmp";                 /* also reachable by FTP */
    snprintf(p, sizeof p, "/dev_usb%03d", i);
    return p;
}

/* ---- log: USRDIR/log.txt, a new one each start ---- */
static FILE *g_log; static Mutex *g_loglock;
void plat_log(const char *f, ...)
{
    va_list a; static int lines;
    if (!g_log || lines > 3000) return;
    mutex_lock(g_loglock);
    fprintf(g_log, "%6lld ", (long long)(now_us() / 1000 % 10000000));
    va_start(a, f); vfprintf(g_log, f, a); va_end(a);
    fputc('\n', g_log); fflush(g_log); lines++;
    mutex_unlock(g_loglock);
}

void plat_memory(int *used, int *heap) { struct mallinfo m = mallinfo(); *used = (int)((unsigned)m.uordblks >> 10); *heap = (int)((unsigned)m.arena >> 10); }

/* ---- threads ---- */
struct Mutex { sys_mutex_t m; };
struct Thread { sys_ppu_thread_t t; void (*fn)(void *); void *a; };
Mutex *mutex_new(void)
{
    Mutex *m = malloc(sizeof *m);
    sys_mutex_attr_t at;
    sysMutexAttrInitialize(at);
    if (!m || sysMutexCreate(&m->m, &at)) { free(m); return NULL; }
    return m;
}
void mutex_free(Mutex *m) { sysMutexDestroy(m->m); free(m); }
void mutex_lock(Mutex *m) { sysMutexLock(m->m, 0); }
void mutex_unlock(Mutex *m) { sysMutexUnlock(m->m); }
int netFreethreadContext(s64 thread, int self);       /* exists, but PSL1GHT's headers do not mention it */
static void tramp(void *a)
{
    Thread *t = a;
    t->fn(t->a);
    /* The network library keeps some of its 128 kB for each thread that used it, until told otherwise. */
    netFreethreadContext(0, 1);
    sysThreadExit(0);
}
Thread *thread_start(void (*fn)(void *), void *a, int prio, const char *name)
{
    static const int pr[3] = { 1500, 1002, 200 };       /* lower number = more urgent */
    Thread *t = malloc(sizeof *t);
    if (!t) return NULL;
    t->fn = fn; t->a = a;
    if (sysThreadCreate(&t->t, tramp, t, pr[prio], 512 * 1024, THREAD_JOINABLE, (char *)name)) { LOG("cannot start thread %s", name); free(t); return NULL; }
    return t;
}
void thread_join(Thread *t) { u64 r; if (!t) return; sysThreadJoin(t->t, &r); free(t); }
int64_t now_us(void)
{
    static u64 f;
    if (!f) f = sysGetTimebaseFrequency();
    { u64 t = __gettime(); return (int64_t)(t / f * 1000000 + t % f * 1000000 / f); }
}
void sleep_us(int u) { sysUsleep(u); }
int plat_random(unsigned char *b, size_t n)
{
    while (n) {
        /* volatile: the kernel writes here, which the compiler cannot see */
        volatile u8 t[16] __attribute__((aligned(16))); size_t k = n < 16 ? n : 16, i; int any = 0;
        for (i = 0; i < 16; i++) t[i] = 0;
        if (!sysGetRandomNumber((void *)&t[0], 16)) for (i = 0; i < 16; i++) any |= t[i];
        if (!any) {              /* second source, as used by Movian */
            { lv2syscall2(984, (u64)&t[0], 16); }
            for (i = 0; i < 16; i++) any |= t[i];
        }
        if (!any) return -1;
        for (i = 0; i < k; i++) b[i] = t[i];
        b += k; n -= k;
    }
    return 0;
}

/* ---- large memory blocks, in 1 MB pages ---- */
void *big_alloc(size_t n)
{
    volatile u32 at = 0; s32 r;
    n = (n + 0xFFFFF) & ~(size_t)0xFFFFF;
    { lv2syscall3(348, n, 0x400, (u64)&at); r = (s32)p1; }
    if (r) { LOG("no memory for %u bytes: 0x%x", (unsigned)n, (unsigned)r); return NULL; }
    return (void *)(u64)at;
}
void big_free(void *p) { if (p) { lv2syscall1(349, (u64)p); } }

/* ---- screen ---- */
#define CB_SIZE   0x100000
#define LABEL     255
#define BLACK_H   80            /* black lines kept below the first canvas */
static gcmContextData *ctx;
static u32 dw, dh, dpitch, doff[2], fb, first = 1, label = 1;
static float daspect = 16.f / 9;
static uint32_t *canvas[2]; static u32 canvas_off[2]; static int cv;

static void wait_label(void)
{
    rsxSetWriteBackendLabel(ctx, LABEL, label);
    rsxFlushBuffer(ctx);
    while (*(vu32 *)gcmGetLabelAddress(LABEL) != label) sysUsleep(30);
    label++;
}
static void wait_idle(void)
{
    rsxSetWriteBackendLabel(ctx, LABEL, label);
    rsxSetWaitLabel(ctx, LABEL, label);
    label++;
    wait_label();
}

static int screen_init(void)
{
    void *host = memalign(1024 * 1024, CB_SIZE * 2);
    videoState st; videoResolution r; videoConfiguration c;
    int i;
    if (!host || rsxInit(&ctx, CB_SIZE, CB_SIZE * 2, host)) return -1;
    if (videoGetState(0, 0, &st) || videoGetResolution(st.displayMode.resolution, &r)) return -1;
    memset(&c, 0, sizeof c);
    c.resolution = st.displayMode.resolution; c.format = VIDEO_BUFFER_FORMAT_XRGB; c.pitch = r.width * 4; c.aspect = st.displayMode.aspect;
    wait_idle();
    if (videoConfigure(0, &c, NULL, 0)) return -1;
    videoGetState(0, 0, &st);
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    dw = r.width; dh = r.height; dpitch = dw * 4;
    daspect = st.displayMode.aspect == VIDEO_ASPECT_4_3 ? 4.f / 3 : 16.f / 9;
    for (i = 0; i < 2; i++) {
        void *b = rsxMemalign(64, dh * dpitch);
        if (!b) return -1;
        rsxAddressToOffset(b, &doff[i]);
        gcmSetDisplayBuffer(i, doff[i], dpitch, dw, dh);
    }
    LOG("screen %ux%u", (unsigned)dw, (unsigned)dh);
    canvas[0] = big_alloc(8 * 1024 * 1024);
    if (!canvas[0] || gcmMapMainMemory(canvas[0], 8 * 1024 * 1024, &canvas_off[0])) return -1;
    memset(canvas[0] + UI_W * UI_H, 0, UI_W * 4 * BLACK_H);
    canvas[1] = canvas[0] + 1024 * 1024; canvas_off[1] = canvas_off[0] + 4 * 1024 * 1024;
    return 0;
}

int frames_alloc(Frame *f, int n)
{
    size_t one = (FRAME_W * FRAME_H * 4 + 0xFFFF) & ~0xFFFF, all = (one * n + 0xFFFFF) & ~(size_t)0xFFFFF;
    u32 off; int i;
    u8 *m = big_alloc(all);
    if (!m) return -1;
    if (gcmMapMainMemory(m, all, &off)) { LOG("cannot map picture memory"); return -1; }
    for (i = 0; i < n; i++) { f[i].pix = (uint32_t *)(m + one * i); f[i].gpu = off + one * i; }
    return 0;
}

/* Scales a rectangle from main memory to the screen with the RSX. */
static void blit(u32 off, u32 pitch, int sx, int sy, int sw, int sh, int dx, int dy, int w, int h)
{
    gcmTransferScale s; gcmTransferSurface d;
    if (w < 2 || h < 2 || sw < 2 || sh < 2) return;
    memset(&s, 0, sizeof s); memset(&d, 0, sizeof d);
    s.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
    s.format = GCM_TRANSFER_SCALE_FORMAT_X8R8G8B8;
    s.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
    s.origin = GCM_TRANSFER_ORIGIN_CORNER;
    s.interp = sw == w && sh == h ? GCM_TRANSFER_INTERPOLATOR_NEAREST : GCM_TRANSFER_INTERPOLATOR_LINEAR;
    s.clipX = s.outX = dx; s.clipY = s.outY = dy; s.clipW = s.outW = w; s.clipH = s.outH = h;
    s.ratioX = rsxGetFixedSint32((float)sw / w); s.ratioY = rsxGetFixedSint32((float)sh / h);
    s.inX = 0; s.inY = 0; s.inW = sw & ~1; s.inH = sh & ~1;
    s.pitch = pitch; s.offset = off + sy * pitch + sx * 4;
    d.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8; d.pitch = dpitch; d.offset = doff[fb];
    rsxSetTransferScaleMode(ctx, GCM_TRANSFER_MAIN_TO_LOCAL, GCM_TRANSFER_SURFACE);
    rsxSetTransferScaleSurface(ctx, &s, &d);
}

/* Black, copied from unused lines below the first canvas. Clearing the screen instead had no effect in
 * RPCS3, so old pieces of the bar stayed in the black strips beside wide films. */
static void black(int x, int y, int w, int h) { blit(canvas_off[0], UI_W * 4, 0, UI_H, UI_W, BLACK_H, x, y, w, h); }

static void present(Frame *f)
{
    int y0 = 0, dy = 0, o = app_overlay(&y0, &dy);
    if (!f && o != 2) black(0, 0, dw, dh);
    if (f && o != 2) {
        int w = dw, h = dh, bx, by;
        /* both shapes measured on the real screen, whose pixels are not always square */
        if (f->dar > daspect) h = (int)(dh * daspect / f->dar + .5f); else w = (int)(dw * f->dar / daspect + .5f);
        w &= ~3; h &= ~3; bx = (dw - w) / 2; by = (dh - h) / 2;
        if (f->interlaced && f->h > 400) blit(f->gpu, f->stride * 2, 0, 0, f->w, f->h / 2, bx, by, w, h);  /* one field: no combing */
        else blit(f->gpu, f->stride, 0, 0, f->w, f->h, bx, by, w, h);
        black(0, 0, dw, by); black(0, by + h, dw, dh - by - h);
        black(0, by, bx, h); black(bx + w, by, dw - bx - w, h);
    }
    if (o == 2) blit(canvas_off[cv], UI_W * 4, 0, 0, UI_W, UI_H, 0, 0, dw, dh);
    else if (o == 1) { int a = (y0 + dy) * (int)dh / UI_H & ~1; blit(canvas_off[cv], UI_W * 4, 0, y0, UI_W, UI_H - y0 - dy, 0, a, dw, dh - a); }

    if (!first) while (gcmGetFlipStatus()) sysUsleep(200);
    gcmResetFlipStatus();
    first = 0;
    gcmSetFlip(ctx, fb);
    rsxFlushBuffer(ctx);
    gcmSetWaitFlip(ctx);
    fb ^= 1;
}

/* ---- sound ---- */
int audio_out_latency_us = 2 * 1000000 / 187;
static u32 aport; static audioPortConfig acfg;
static sys_event_queue_t aq; static sys_ipc_key_t akey;
static volatile int aquit; static Thread *athread;
static void audio_loop(void *x)
{
    /* float is what the audio port takes; the block being played must not be touched */
    u32 w = 1;
    while (!aquit) {
        sys_event_t e; u32 rd; int guard = 8;
        sysEventQueueReceive(aq, &e, 20 * 1000);
        rd = (u32)*(volatile u64 *)(u64)acfg.readIndex;
        /* keep two blocks (about 11 ms) queued ahead of the hardware */
        while (((w - rd) & 7) != 3 && guard--) {
            player_audio_pull((float *)(u64)acfg.audioDataStart + 2 * AUDIO_BLOCK_SAMPLES * w, AUDIO_BLOCK_SAMPLES);
            w = (w + 1) & 7;
        }
    }
}
int audio_out_start(void)
{
    audioPortParam p;
    if (audioInit()) return -1;
    memset(&p, 0, sizeof p);
    p.numChannels = AUDIO_PORT_2CH; p.numBlocks = AUDIO_BLOCK_8; p.attrib = 0; p.level = 1.0f;
    if (audioPortOpen(&p, &aport) || audioGetPortConfig(aport, &acfg)) return -1;
    if (audioCreateNotifyEventQueue(&aq, &akey) || audioSetNotifyEventQueue(akey)) return -1;
    sysEventQueueDrain(aq);
    memset((void *)(u64)acfg.audioDataStart, 0, acfg.portSize);
    if (audioPortStart(aport)) return -1;
    athread = thread_start(audio_loop, NULL, 2, "sound");
    return athread ? 0 : -1;
}

/* ---- keyboard ---- */
#define OSK_MAX 511            /* the system refuses to open for more than 512 characters */
static struct { int state; u16 title[128], init[OSK_MAX + 1], out[OSK_MAX + 1]; oskCallbackReturnParam ret; sys_mem_container_t mem; } K;
enum { OSK_OFF, OSK_RUNNING, OSK_FINISHED, OSK_UNLOADING, OSK_DONE };
static void to16(const char *s, u16 *d, int n)
{
    while (*s && n > 1) {
        unsigned c = (unsigned char)*s++;
        if (c >= 0xE0) { c = (c & 15) << 12 | (s[0] & 63) << 6; if (!s[0]) break; c |= s[1] & 63; if (!s[1]) break; s += 2; }
        else if (c >= 0xC0) { if (!s[0]) break; c = (c & 31) << 6 | (*s++ & 63); }
        *d++ = c; n--;
    }
    *d = 0;
}
static void to8(const u16 *s, char *d, size_t n)
{
    size_t k = 0;
    for (; *s && k + 4 < n; s++) {
        unsigned c = *s;
        if (c < 0x80) d[k++] = c; else if (c < 0x800) { d[k++] = 0xC0 | c >> 6; d[k++] = 0x80 | (c & 63); }
        else { d[k++] = 0xE0 | c >> 12; d[k++] = 0x80 | (c >> 6 & 63); d[k++] = 0x80 | (c & 63); }
    }
    d[k] = 0;
}
void plat_text_begin(const char *title, const char *initial, int password)
{
    oskParam p; oskInputFieldInfo f; s32 r;
    memset(&p, 0, sizeof p); memset(&f, 0, sizeof f); memset(K.out, 0, sizeof K.out);
    to16(title, K.title, 128); to16(initial && strlen(initial) <= OSK_MAX ? initial : "", K.init, OSK_MAX + 1);
    f.message = K.title; f.startText = K.init; f.maxLength = password ? 255 : OSK_MAX;
    p.allowedPanels = password ? OSK_PANEL_TYPE_PASSWORD : OSK_PANEL_TYPE_URL | OSK_PANEL_TYPE_ALPHABET;
    p.firstViewPanel = password ? OSK_PANEL_TYPE_PASSWORD : OSK_PANEL_TYPE_URL;
    p.prohibitFlags = OSK_PROHIBIT_RETURN;
    memset(&K.ret, 0, sizeof K.ret);
    K.ret.res = OSK_OK; K.ret.len = OSK_MAX; K.ret.str = K.out;
    if (sysMemContainerCreate(&K.mem, 4 * 1024 * 1024)) { LOG("keyboard: no memory"); app_text_done(NULL); app_say("Not enough memory to open the keyboard."); return; }
    oskSetInitialInputDevice(OSK_DEVICE_PAD);
    oskSetKeyLayoutOption(OSK_FULLKEY_PANEL);
    oskSetLayoutMode(OSK_LAYOUTMODE_HORIZONTAL_ALIGN_CENTER | OSK_LAYOUTMODE_VERTICAL_ALIGN_CENTER);
    r = oskLoadAsync(K.mem, &p, &f);
    if (r) { sysMemContainerDestroy(K.mem); LOG("keyboard failed to open: 0x%x", (unsigned)r); app_text_done(NULL); app_say("The keyboard could not be opened. Try importing from a USB drive."); return; }
    K.state = OSK_RUNNING;
}
static void osk_poll(void)
{
    if (K.state == OSK_FINISHED) { K.state = OSK_UNLOADING; oskUnloadAsync(&K.ret); }
    else if (K.state == OSK_DONE) {
        static char t[3072];
        K.state = OSK_OFF;
        sysMemContainerDestroy(K.mem);
        to8(K.out, t, sizeof t);
        app_text_done(K.ret.res == OSK_OK ? t : K.ret.res == OSK_NO_TEXT ? "" : NULL);   /* may open the next one */
    }
}

/* ---- system events ---- */
static void on_event(u64 st, u64 param, void *u)
{
    switch (st) {
    case SYSUTIL_EXIT_GAME: app_quit = 1; if (K.state == OSK_RUNNING) oskAbort(); break;
    case SYSUTIL_OSK_DONE: K.state = OSK_FINISHED; break;
    case SYSUTIL_OSK_UNLOADED: K.state = OSK_DONE; break;
    }
}

/* ---- controller, with repeat for the arrows and paging ---- */
static unsigned pad_read(void)
{
    static unsigned held; static int64_t next;
    static unsigned level[7];
    padInfo inf; unsigned now = 0, out; int i; int64_t t = now_us();
    ioPadGetInfo(&inf);
    for (i = 0; i < 7; i++) {
        padData d;
        if (!inf.status[i]) { level[i] = 0; continue; }
        memset(&d, 0, sizeof d);
        if (!ioPadGetData(i, &d) && d.len > 0) {
            unsigned k = 0;
            if (d.BTN_UP) k |= K_UP;
            if (d.BTN_DOWN) k |= K_DOWN;
            if (d.BTN_LEFT) k |= K_LEFT;
            if (d.BTN_RIGHT) k |= K_RIGHT;
            if (d.BTN_CROSS) k |= K_OK;
            if (d.BTN_CIRCLE) k |= K_BACK;
            if (d.BTN_SQUARE) k |= K_SQUARE;
            if (d.BTN_TRIANGLE) k |= K_TRI;
            if (d.BTN_L1) k |= K_L1;
            if (d.BTN_R1) k |= K_R1;
            if (d.BTN_L2) k |= K_L2;
            if (d.BTN_R2) k |= K_R2;
            if (d.BTN_START) k |= K_START;
            if (d.BTN_SELECT) k |= K_SELECT;
            if (d.ANA_L_V < 0x30) k |= K_UP;
            if (d.ANA_L_V > 0xD0) k |= K_DOWN;
            if (d.ANA_L_H < 0x30) k |= K_LEFT;
            if (d.ANA_L_H > 0xD0) k |= K_RIGHT;
            level[i] = k;                 /* no new data means nothing changed */
        }
        now |= level[i];
    }
    if (K.state != OSK_OFF) { held = now; return 0; }
    out = now & ~held;
    if (out) next = t + 400000;
    else if ((now & (K_UP | K_DOWN | K_LEFT | K_RIGHT | K_L1 | K_R1)) && t > next) { out = now & (K_UP | K_DOWN | K_LEFT | K_RIGHT | K_L1 | K_R1); next = t + 70000; }
    held = now;
    return out;
}

static void fatal_exit(const char *why) { LOG("cannot start: %s", why); if (g_log) fclose(g_log); exit(1); }

int main(void)
{
    char p[128];
    g_loglock = mutex_new();
    /* the log of the time before stays: after a crash, that is the one that matters */
    { char q[300]; snprintf(p, sizeof p, "%slog.txt", plat_data_dir); snprintf(q, sizeof q, "%slog-before.txt", plat_data_dir); remove(q); rename(p, q); }
    g_log = fopen(p, "w");
    LOG(APP_NAME " " APP_VERSION);
    if (screen_init()) fatal_exit("screen");
    ioPadInit(7);
    sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, on_event, NULL);
    sysModuleLoad(SYSMODULE_NET);
    if (netInitialize() < 0) LOG("network did not start");
    if (net_init()) LOG("HTTPS did not start");
    if (player_init()) fatal_exit("player");
    /* after player_init: the sound thread runs at once and uses the player's lock */
    if (audio_out_start()) LOG("sound did not start");
    LOG("sound ready");
    app_init();
    LOG("ready");
    while (!app_quit) {
        Frame *f;
        sysUtilCheckCallback();
        osk_poll();
        app_input(pad_read());
        f = player_frame();
        if (app_draw(canvas[cv ^ 1])) cv ^= 1;
        present(f);
    }
    LOG("leaving");
    app_shutdown();
    player_exit();
    aquit = 1; thread_join(athread);
    audioPortStop(aport); audioRemoveNotifyEventQueue(akey); audioPortClose(aport); sysEventQueueDestroy(aq, 0); audioQuit();
    gcmSetWaitFlip(ctx); rsxFinish(ctx, 1);
    sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
    LOG("done");
    if (g_log) fclose(g_log);
    /* Not exit(): that gives back the memory first, and a thread can still be busy looking up a name. */
    sysProcessExit(0);
}
