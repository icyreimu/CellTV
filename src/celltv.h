/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
#ifndef CELLTV_H
#define CELLTV_H
#include <stdint.h>
#include <stddef.h>

#define APP_NAME    "CellTV"
#define APP_VERSION "0.2.1"

/* ---- platform (plat_ps3.c / plat_host.c) ---- */
typedef struct Mutex Mutex;
typedef struct Thread Thread;
Mutex  *mutex_new(void);
void    mutex_free(Mutex *m);
void    mutex_lock(Mutex *m);
void    mutex_unlock(Mutex *m);
/* prio: 0 = background, 1 = normal, 2 = real time (audio) */
Thread *thread_start(void (*fn)(void *), void *arg, int prio, const char *name);
void    thread_join(Thread *t);
int64_t now_us(void);
void    sleep_us(int us);
int     plat_random(unsigned char *buf, size_t n);
void    plat_memory(int *used_kb, int *heap_kb);
void    plat_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern const char *plat_data_dir;            /* ends with '/' */
const char *plat_usb_path(int i);            /* NULL when out of candidates */
#define LOG plat_log

/* ---- net.c ---- */
typedef struct Http Http;
extern int net_insecure;                     /* 1 = do not verify HTTPS certificates */
int   net_init(void);
/* headers: extra lines "Name: value\r\n". end: 0 = until the end, else exclusive end offset.
 * On failure returns NULL, writes a readable reason to err. */
Http *http_open(const char *url, const char *headers, int64_t off, int64_t end,
                volatile int *abort_flag, char *err, size_t errsz);
/* https with a valid certificate or nothing, whatever the settings say; also for redirects */
Http *http_open_strict(const char *url, volatile int *abort_flag, char *err, size_t errsz);
int   http_read(Http *h, void *buf, int n);   /* >0 bytes, 0 end, <0 error */
int64_t http_size(Http *h);                  /* total size or 0 */
int   http_seekable(Http *h);
int   http_status(Http *h);
const char *http_url(Http *h);                /* after redirects */
void  url_resolve(char *out, size_t osz, const char *base, const char *loc);
void  http_close(Http *h);
extern volatile int net_last_status;         /* HTTP status of the last failed open */
void  url_encode(char *dst, size_t dsz, const char *src);
/* "http://x/y|User-Agent=z&Referer=w" -> url + header block */
void  url_split_headers(const char *spec, char *url, size_t usz, char *hdr, size_t hsz);

/* ---- json.c: small tolerant reader ---- */
/* Calls cb for every object that is an element of the outermost array (or, for an outermost
 * object, once with the whole object). Feed arbitrary chunks. */
typedef void (*JsonObjCb)(void *ctx, const char *obj, size_t len);
typedef struct { JsonObjCb cb; void *ctx; char *buf; size_t len, cap; int depth, instr, esc, arr, cap_depth; } JsonSplit;
void  json_split_init(JsonSplit *s, JsonObjCb cb, void *ctx);
void  json_split_feed(JsonSplit *s, const char *p, size_t n);
void  json_split_free(JsonSplit *s);
/* Finds key directly inside object text; returns pointer to its value and length, or NULL. */
const char *json_find(const char *obj, size_t len, const char *key, size_t *vlen);
/* Value as string, whatever its JSON type. Returns 1 if present and not null. */
int   json_str(const char *obj, size_t len, const char *key, char *out, size_t osz);
long  json_int(const char *obj, size_t len, const char *key, long def);
void  json_decode(const char *v, size_t vlen, char *out, size_t osz);
/* Calls cb for each object directly inside the given array/object value. */
void  json_each(const char *v, size_t vlen, JsonObjCb cb, void *ctx);

/* ---- lists.c ---- */
enum { KIND_LIVE, KIND_MOVIE, KIND_SERIES, KIND_COUNT };
typedef struct {
    const char *name;
    const char *id;      /* stream id (Xtream) or guide id (M3U), "" if none */
    const char *url;     /* playable address, NULL for a series */
    int   group;         /* index into groups */
    int   number;
} Item;
typedef struct { const char *name; const char *id; int count; } Group;
typedef struct Block { struct Block *next; size_t used, cap; char data[]; } Block;
typedef struct {
    Item  *items;  int nitems, citems;
    Group *groups; int ngroups, cgroups;
    Block *arena;
    int    skipped, loaded;
    int   *ghash;
} Catalog;
void  cat_free(Catalog *c);
char *cat_str(Catalog *c, const char *s);
int   cat_group(Catalog *c, const char *name, const char *id);
Item *cat_add(Catalog *c, const char *name, const char *id, const char *url, int group, int number);

typedef struct { int type; /* 0 none, 1 xtream, 2 m3u */ char url[1024], user[256], pass[256]; } Source;
enum { SRC_NONE, SRC_XTREAM, SRC_M3U };

typedef struct {
    Catalog *cat; char *line; size_t len, cap;
    char name[512], group[256], tvgid[256], hdrs[1024]; int number, have;
} M3u;
void  m3u_begin(M3u *m, Catalog *c);
void  m3u_feed(M3u *m, const char *p, size_t n);
void  m3u_end(M3u *m);

/* All return 0 on success; otherwise err holds text for the user. progress may be NULL. */
int   load_m3u(Catalog *c, const Source *s, volatile int *abort_flag, volatile int *progress, char *err, size_t esz);
/* A playlist link of the form http://server/get.php?username=..&password=.. holds a complete
 * Xtream login. Returns 1 and fills x if s is one. */
int   m3u_to_xtream(const Source *s, Source *x);
int   xtream_login(const Source *s, char *info, size_t isz, volatile int *abort_flag, char *err, size_t esz);
int   xtream_load(Catalog *c, const Source *s, int kind, volatile int *abort_flag, volatile int *progress, char *err, size_t esz);
int   xtream_episodes(Catalog *c, const Source *s, const char *series_id, volatile int *abort_flag, char *err, size_t esz);
int   xtream_now_next(const Source *s, const char *stream_id, char *out, size_t osz, volatile int *abort_flag);

/* ---- update.c ---- */
enum { UP_NONE, UP_CHECKING, UP_CURRENT, UP_AVAILABLE, UP_LOADING, UP_DONE, UP_FAILED };
typedef struct { int state, percent; char version[24], notes[200], msg[256]; } UpdateInfo;
void  update_check(void);                    /* both run in the background */
void  update_install(void);
void  update_info(UpdateInfo *i);
void  update_stop(void);

/* ---- player.c ---- */
typedef struct {
    uint32_t *pix;         /* ARGB, main memory */
    uint32_t  gpu;         /* RSX offset (PS3) */
    int w, h, stride;      /* visible size, and bytes per line */
    int interlaced;
    int64_t pts;
    float dar;
    int state;             /* 0 free, 1 being filled, 2 queued, 3 on screen */
    int serial;
} Frame;
enum { PL_IDLE, PL_OPENING, PL_BUFFERING, PL_PLAYING, PL_ENDED, PL_ERROR };
typedef struct {
    int state; char msg[256]; int64_t pos, dur; int paused, live, seekable;
    char video[96], audio[96]; int dropped, shown, vq, aq; float fps;
} PlayerInfo;
int   player_init(void);
void  player_play(const char *spec, int live, int64_t start_us);
void  player_stop(void);
Frame *player_frame(void);         /* main thread, once per refresh: frame to show or NULL */
void  player_info(PlayerInfo *i);
void  player_pause(int on);
void  player_seek(int64_t to_us);
/* called by the audio output thread */
void  player_audio_pull(float *stereo, int frames);
int   audio_out_start(void);
extern int audio_out_latency_us;

/* ---- vdec_*.c: hardware (PS3) or test decoder ---- */
typedef struct VDec VDec;
/* out() is called from the thread that calls vdec_decode/vdec_drain. */
typedef struct {
    Frame *(*get)(void *ctx);                 /* a free frame, or NULL */
    void   (*put)(void *ctx, Frame *f, int ok);
    void    *ctx;
} VDecOut;
#define VD_NOPTS INT64_MIN
VDec *vdec_open(int mpeg2, const VDecOut *out, char *err, size_t esz);
int   vdec_decode(VDec *d, const uint8_t *data, int size, int64_t pts_us, int64_t dts_us, int serial,
                  volatile int *abort_flag);
void  vdec_flush(VDec *d);
void  vdec_drain(VDec *d);
void  vdec_close(VDec *d);
int   frames_alloc(Frame *f, int n);          /* platform: allocate the picture pool */
#define FRAME_W 1920
#define FRAME_H 1088
#define NFRAMES 6

/* ---- ui.c ---- */
#define UI_W 1280
#define UI_H 720
void  ui_init(void);
void  ui_target(uint32_t *pix);
void  ui_fill(int x, int y, int w, int h, uint32_t c);
void  ui_round(int x, int y, int w, int h, int r, uint32_t c);
int   ui_text(int x, int y, int size, uint32_t c, const char *s, int maxw); /* y = top; returns width */
int   ui_text_w(int size, const char *s);
void  ui_clip(int x, int y, int w, int h);
void  ui_noclip(void);
void  ui_offset(int x, int y);
void  ui_alpha(float a);                     /* everything drawn after this fades in: 0..1 */
uint32_t ui_mix(uint32_t from, uint32_t to, float t);
void  ui_spinner(int cx, int cy, int r, uint32_t c, float phase);
/* controller buttons, usable inside any text */
#define I_CROSS  "\xEE\x80\x80"
#define I_CIRCLE "\xEE\x80\x81"
#define I_SQUARE "\xEE\x80\x82"
#define I_TRI    "\xEE\x80\x83"
#define I_L1     "\xEE\x80\x84"
#define I_R1     "\xEE\x80\x85"
#define I_L2     "\xEE\x80\x86"
#define I_R2     "\xEE\x80\x87"
#define I_SELECT "\xEE\x80\x88"
#define I_START  "\xEE\x80\x89"
#define I_UPDOWN "\xEE\x80\x8A"
#define I_LEFTRIGHT "\xEE\x80\x8B"
#define C_BG      0x07080C
#define C_SURFACE 0x0D0F16
#define C_PANEL   0x171A24
#define C_LINE    0x2A2F3D
#define C_TEXT    0xE8EAF0
#define C_DIM     0xA8AEC0
#define C_ACCENT  0x7C93FF
#define C_ACCDIM  0x4B5DB8
#define C_ERROR   0xFF6B6B

/* ---- app.c ---- */
enum { K_UP=1, K_DOWN=2, K_LEFT=4, K_RIGHT=8, K_OK=16, K_BACK=32, K_SQUARE=64, K_TRI=128,
       K_L1=256, K_R1=512, K_START=1024, K_SELECT=2048, K_L2=4096, K_R2=8192 };
void  app_init(void);
void  app_input(unsigned pressed);           /* newly pressed or auto-repeated keys */
/* Draws into the UI canvas if anything changed. Returns 1 if redrawn. */
int   app_draw(uint32_t *pix);
/* Which part of the canvas goes on top of video. Returns 0 = none, 2 = the whole canvas, or 1 = the
 * strip that starts at line y0, moved down by dy (it slides in and out without being redrawn). */
int   app_overlay(int *y0, int *dy);
void  app_shutdown(void);
/* text entry, provided by the platform: asks for a string and later calls app_text_done */
void  plat_text_begin(const char *title, const char *initial, int password);
void  app_text_done(const char *text);       /* NULL = cancelled */
void  app_say(const char *text);              /* short message at the bottom */
extern int app_quit;
#endif
