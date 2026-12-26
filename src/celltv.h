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
#define APP_VERSION "0.3.2"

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
enum {
    HTTP_STRICT = 1,   /* https with a valid certificate or nothing, whatever the settings say; also for redirects */
    HTTP_KEEP = 2,     /* more requests to this server will follow soon: keep the connection for them */
    HTTP_QUICK = 4     /* nice to have only: give up on a slow server sooner */
};
/* headers: extra lines "Name: value\r\n". end: 0 = until the end, else exclusive end offset.
 * On failure returns NULL and writes a readable reason to err. status, if given, gets the server's HTTP
 * status, 0 if there was no answer, or -1 if there was no connection. */
Http *http_open(const char *url, const char *headers, int64_t off, int64_t end, int flags,
                volatile int *abort_flag, int *status, char *err, size_t errsz);
int   http_read(Http *h, void *buf, int n);   /* >0 bytes, 0 end, <0 error */
int   http_peek(Http *h, char *b, int n);  /* what comes next, without taking it; returns how much */
int64_t http_size(Http *h);                  /* total size or 0 */
int   http_seekable(Http *h);
const char *http_url(Http *h);                /* after redirects */
int64_t http_time(Http *h);                  /* the server's clock now, in microseconds since 1970, or 0 */
int64_t days_of(int year, int month, int day);  /* since 1970 */
void  http_close(Http *h);
void  http_tidy(int all);                    /* closes connections nobody used again; now and then, and at the end */
void  url_resolve(char *out, size_t osz, const char *base, const char *loc);
void  url_encode(char *dst, size_t dsz, const char *src);
/* "http://x/y|User-Agent=z&Referer=w" -> url + header block */
void  url_split_headers(const char *spec, char *url, size_t usz, char *hdr, size_t hsz);

/* ---- dash.c: DASH, as HLS playlists ---- */
typedef struct Dash Dash;
/* h: the answer with the list, which this closes. headers must stay. On failure returns NULL and writes a readable reason. */
Dash *dash_open(const char *url, const char *headers, Http *h, volatile int *abort_flag, char *err, size_t errsz);
int   dash_has(const Dash *d, int sound);     /* 0: is there a picture? 1: is there sound? */
char *dash_list(Dash *d, int sound);          /* the playlist as it is now, to be freed; NULL if the server is gone */
void  dash_close(Dash *d);

/* ---- json.c: small tolerant reader ---- */
/* Calls cb for every object that is an element of the outermost array (or, for an outermost
 * object, once with the whole object). Feed arbitrary chunks. */
typedef void (*JsonObjCb)(void *ctx, const char *obj, size_t len);
typedef struct { JsonObjCb cb; void *ctx; char *buf; size_t len, cap; int depth, instr, esc, arr, open, bad; } JsonSplit;
void  json_split_init(JsonSplit *s, JsonObjCb cb, void *ctx);
void  json_split_feed(JsonSplit *s, const char *p, size_t n);
void  json_split_free(JsonSplit *s);
typedef struct { const char *s; size_t n; } JsonKey;
#define JSON_KEY(s) { s, sizeof s - 1 }
typedef struct { const char *p; size_t n; } JsonVal;      /* the text of a value; p is NULL if there is none */
/* Finds several keys directly inside an object, in one pass. */
void  json_pick(const char *obj, size_t len, const JsonKey *key, JsonVal *val, int nkeys);
JsonVal json_get(const char *obj, size_t len, const char *key);
/* Value as string, whatever its JSON type. Returns 1 if present and not null. */
int   json_text(JsonVal v, char *out, size_t osz);
long  json_num(JsonVal v, long def);
/* Calls cb for each object directly inside the given array/object value. */
void  json_each(const char *v, size_t vlen, JsonObjCb cb, void *ctx);

/* ---- lists.c ---- */
enum { KIND_LIVE, KIND_MOVIE, KIND_SERIES, KIND_COUNT };
typedef struct {
    const char *name;    /* in memory followed by the id and the address: item_id(), item_address() */
    const char *icon;    /* address of the channel's icon; NULL if there is none or they are switched off */
    uint32_t key;        /* text_hash() of the id, or of the name if there is no id */
    int      number;
    uint16_t group;      /* index into groups */
} Item;
typedef struct { const char *name; const char *id; int count; } Group;
typedef struct Block { struct Block *next; size_t used, cap; char data[]; } Block;
typedef struct {
    Item  *items;  int nitems, citems;
    Group *groups; int ngroups, cgroups;
    Block *arena;
    int    loaded, with_icons, icons;     /* icons: how many items have one */
    int   *ghash;
} Catalog;
void  cat_free(Catalog *c);
unsigned text_hash(const char *s);

typedef struct { int type; /* 0 none, 1 xtream, 2 m3u */ char url[1024], user[256], pass[256]; } Source;
enum { SRC_NONE, SRC_XTREAM, SRC_M3U };

const char *item_id(const Item *it);         /* Xtream: number of the stream. Playlists: "" */
void  item_address(const Source *s, int kind, const Item *it, char *out, size_t osz);
#define ICON_URL 512                         /* longer addresses of icons are left out */

/* All return 0 on success; otherwise err holds text for the user. icons: remember their addresses too. */
int   load_m3u(Catalog *c, const Source *s, int icons, volatile int *abort_flag, volatile int *progress, int *status, char *err, size_t esz);
/* A playlist link of the form http://server/get.php?username=..&password=.. holds a complete
 * Xtream login. Returns 1 and fills x if s is one. */
int   m3u_to_xtream(const Source *s, Source *x);
int   xtream_login(const Source *s, char *info, size_t isz, volatile int *abort_flag, char *err, size_t esz);
int   xtream_load(Catalog *c, const Source *s, int kind, int icons, volatile int *abort_flag, volatile int *progress, char *err, size_t esz);
int   xtream_episodes(Catalog *c, const Source *s, const char *series_id, volatile int *abort_flag, char *err, size_t esz);
int   xtream_now_next(const Source *s, const char *stream_id, char *out, size_t osz, volatile int *abort_flag);

/* ---- update.c ---- */
enum { UP_NONE, UP_CHECKING, UP_CURRENT, UP_AVAILABLE, UP_LOADING, UP_DONE, UP_FAILED };
typedef struct { int state, percent; char version[24], notes[200], msg[256]; } UpdateInfo;
void  update_check(void);                    /* both run in the background */
void  update_install(void);
void  update_info(UpdateInfo *i);
void  update_stop(void);

/* ---- picture.c ---- */
#define ICON_W 60                            /* size of an icon on the canvas */
#define ICON_H 34
typedef struct Shrinker Shrinker;            /* working memory, about 700 kB; free() it afterwards */
Shrinker *shrinker_new(void);
/* PNG, JPEG, WebP or GIF to a finished tile (ARGB, with round corners). file must be followed by 64 zero
 * bytes. Returns 0 if it is no usable picture, or if *stop was set meanwhile. */
int   shrink_icon(Shrinker *s, const uint8_t *file, int n, uint32_t *tile, volatile int *stop);
void  blank_icon(uint32_t *tile);            /* for channels without an icon, or while it is not here yet */

/* ---- icons.c: channel icons. All of it is for the main thread and returns at once. ---- */
#define ICONS_MAX 64
typedef struct {
    const uint32_t *pix;                     /* ICON_W x ICON_H, good until the next icons_view; or NULL */
    int64_t at;                              /* when it arrived */
    int     known;                           /* is there, or will be in a moment, without a download */
} IconView;
/* Once per picture: starts or stops as wanted. Returns 1 if a new icon for the screen has arrived. */
int   icons_poll(int on);
/* The addresses (or NULL) of the rows on the screen, and after the first nvis those that come next. */
void  icons_view(const char *const *url, int n, int nvis, IconView *out);
void  icons_pause(int on);                   /* no downloads while something plays */
void  icons_refresh(void);                   /* download all again; the old ones stay until then */
void  icons_stop(void);                      /* at the end of the program: waits, but not for long */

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
    int state; char msg[256]; int64_t pos, dur; int paused, seekable;
    char video[96], audio[96]; int dropped, shown, vq, aq; float fps;
} PlayerInfo;
int   player_init(void);
void  player_play(const char *spec, int live, int64_t start_us);
void  player_stop(void);
void  player_exit(void);           /* at the end of the program */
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
void  ui_image(int x, int y, int w, int h, const uint32_t *pix, float a);    /* ARGB; a: 0..1 */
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
#define I_UPDOWN "\xEE\x80\x89"
#define I_LEFTRIGHT "\xEE\x80\x8A"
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
