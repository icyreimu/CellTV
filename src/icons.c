/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* Channel icons. Nothing in here runs or takes up memory unless they are switched on.
 *
 * Providers list thousands of icons, often big pictures on slow servers, so they are never fetched as a
 * whole. The screen says which rows it shows (icons_view), and only those are looked for: in memory, then
 * in one file on the hard drive, and only once the list stands still, on the network. Each icon is shrunk
 * to a small tile once, and that tile is all that is kept. While something plays, nothing is downloaded.
 *
 * One thread reads and writes the file, so that saved icons never wait behind a slow server, and three
 * download, so that one slow server does not hold up the rest. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "celltv.h"

#define TILES   256                    /* in memory: 2 MB, some twenty screens */
#define SAVED   4096                   /* on the hard drive: 32 MB, then the oldest are replaced */
#define SKIPS   4096                   /* room to remember addresses that gave no icon, at most three quarters full */
#define HOSTS   8
#define REST    250000                 /* how long the list must stand still before anything is downloaded */
#define BIGGEST (2 * 1024 * 1024)      /* larger files are not worth the wait */
enum { FILE_THREAD, NET1, NET2, NET3, THREADS };

typedef struct { uint32_t pix[ICON_W * ICON_H]; uint64_t key; uint32_t check, spare[5]; } Tile;      /* also its form in the file */
_Static_assert(sizeof(Tile) == 8192, "one tile must fill two sectors of 4 kB");
typedef struct { uint32_t magic, next, size, spare; } Head;
#define MAGIC 0x43544931               /* "CTI1" */

static struct Icons {
    Mutex *m, *shrink;                 /* m guards what follows; shrink guards shr */
    Thread *t[THREADS]; volatile int quit, done[THREADS];
    volatile int stop[THREADS];        /* give up what the thread is doing */
    Shrinker *shr;
    int ready, broken;                 /* ready: the index was read. broken: the file cannot be written */
    /* what the screen shows, and after nvis what it would show next */
    uint64_t want[ICONS_MAX]; char url[ICONS_MAX][ICON_URL]; int nwant, nvis; int64_t moved;
    uint64_t busy[THREADS]; int64_t since[THREADS];
    /* tiles in memory */
    Tile *tile; uint64_t key[TILES]; int64_t at[TILES]; uint32_t used[TILES], tick; uint8_t unsaved[TILES];
    /* the file: tile number i belongs to saved[i]. map finds a key: number + 1, or 0 */
    FILE *data, *index; uint64_t saved[SAVED]; uint16_t map[SAVED * 2]; uint32_t next;
    uint8_t old[SAVED];                /* still shown, but to be downloaded again */
    struct { uint64_t key; int64_t until; } skip[SKIPS]; int nskip;      /* not asked again before that time */
    struct { unsigned host; int fails, down; int64_t until; } host[HOSTS]; unsigned asks[THREADS];      /* the server a thread is asking */
    volatile int news;                 /* counts tiles that arrived for the screen */
    int got, loaded, none, kb;         /* for the log */
} *I;
static volatile int paused;            /* something plays */

static uint64_t key_of(const char *s) { uint64_t h = 14695981039346656037ULL; while (*s) h = (h ^ (uint8_t)*s++) * 1099511628211ULL; return h ? h : 1; }

/* ---- with the lock held ---- */
static int in_memory(uint64_t k) { int i; for (i = 0; i < TILES; i++) if (I->key[i] == k) return i; return -1; }
static int wanted(uint64_t k) { int i; for (i = 0; i < I->nwant; i++) if (I->want[i] == k) return i; return -1; }
static int in_file(uint64_t k)
{
    unsigned h = (unsigned)k % (SAVED * 2);
    for (; I->map[h]; h = (h + 1) % (SAVED * 2)) if (I->saved[I->map[h] - 1] == k) return I->map[h] - 1;
    return -1;
}
static void map_add(int rec) { unsigned h = (unsigned)I->saved[rec] % (SAVED * 2); while (I->map[h]) h = (h + 1) % (SAVED * 2); I->map[h] = rec + 1; }
static void map_all(void) { int i; memset(I->map, 0, sizeof I->map); for (i = 0; i < SAVED; i++) if (I->saved[i]) map_add(i); }

/* The place of k among the addresses that gave no icon, or a free one. */
static int skip_at(uint64_t k)
{
    unsigned h = (unsigned)k % SKIPS;
    while (I->skip[h].key && I->skip[h].key != k) h = (h + 1) % SKIPS;
    return h;
}
static void skip(uint64_t k, int64_t until)
{
    int h;
    if (I->nskip >= SKIPS * 3 / 4) { memset(I->skip, 0, sizeof I->skip); I->nskip = 0; }
    h = skip_at(k); I->nskip += !I->skip[h].key;
    I->skip[h].key = k; I->skip[h].until = until;
}

static unsigned host_of(const char *url)
{
    char h[256]; const char *p = strstr(url, "://"); size_t n;
    if (!p) return 0;
    n = strcspn(p + 3, "/?#"); if (n >= sizeof h) n = sizeof h - 1;
    memcpy(h, p + 3, n); h[n] = 0;
    return text_hash(h);
}
/* A server in trouble gets a pause. If it could not even be reached, one thread tries until it is back. */
static int host_rests(const char *url, int64_t now)
{
    unsigned h = host_of(url); int i, j;
    for (i = 0; i < HOSTS; i++) if (I->host[i].host == h) {
        if (now < I->host[i].until) return 1;
        if (I->host[i].down) for (j = 0; j < THREADS; j++) if (I->busy[j] && I->asks[j] == h) return 1;
        return 0;
    }
    return 0;
}

/* ---- */

/* A server that cannot be reached, or twice does not answer, is left alone for a while. */
enum { HOST_OK, HOST_SILENT, HOST_DOWN };
static void host_result(const char *url, int what, const char *why)
{
    unsigned h = host_of(url); int i, at = 0;
    mutex_lock(I->m);
    for (i = 0; i < HOSTS; i++) { if (I->host[i].host == h) { at = i; break; } if (I->host[i].until < I->host[at].until) at = i; }
    if (I->host[at].host != h && what != HOST_OK) { I->host[at].host = h; I->host[at].fails = I->host[at].down = 0; I->host[at].until = 0; }
    if (I->host[at].host == h) {
        int64_t now = now_us();
        I->host[at].down = what == HOST_DOWN;
        if (what == HOST_OK) I->host[at].fails = I->host[at].until = 0;
        else if (now >= I->host[at].until) {                /* otherwise another thread was told the same */
            int n = ++I->host[at].fails;
            if (what == HOST_DOWN || n > 1) I->host[at].until = now + (n > 4 ? 15 : 5) * 1000000LL;
            if (n == 1 || n == 5) LOG("icons: %s", why);
        }
    }
    mutex_unlock(I->m);
}

/* What thread me should do next: returns a key, or 0 for nothing. */
static uint64_t next_job(int me, char *url, int *rec)
{
    int64_t now = now_us(); uint64_t k = 0; int i, j;
    mutex_lock(I->m);
    I->busy[me] = 0;
    for (i = 0; i < I->nwant && !k; i++) {
        uint64_t q = I->want[i]; int r;
        if (!q) continue;
        r = in_file(q);
        if (in_memory(q) >= 0 && (me == FILE_THREAD || r < 0 || !I->old[r])) continue;
        for (j = 0; j < THREADS && I->busy[j] != q; j++) ;
        if (j < THREADS) continue;                   /* another thread is at it */
        if (me == FILE_THREAD) { if (r >= 0) { k = q; *rec = r; } }
        else if ((r < 0 || I->old[r]) && I->ready && !paused && now - I->moved > REST && I->skip[skip_at(q)].until <= now && !host_rests(I->url[i], now)) { k = q; strcpy(url, I->url[i]); I->asks[me] = host_of(url); }
    }
    if (k) { I->busy[me] = k; I->since[me] = now; I->stop[me] = 0; }
    mutex_unlock(I->m);
    return k;
}

static void keep(uint64_t k, const uint32_t *pix, int unsaved)
{
    int i, t;
    mutex_lock(I->m);
    t = in_memory(k);
    if (t < 0 || unsaved) {
        /* the one not seen for the longest time makes room; never one that is on the screen */
        for (i = t < 0 ? 0 : TILES; i < TILES; i++) {
            if (!I->key[i]) { t = i; break; }
            if ((t < 0 || I->used[i] < I->used[t]) && !I->unsaved[i] && wanted(I->key[i]) < 0) t = i;
        }
        if (t >= 0) {
            int w = wanted(k);
            memcpy(I->tile[t].pix, pix, sizeof I->tile[t].pix);
            if (I->key[t] != k) I->at[t] = now_us();
            I->key[t] = k; I->used[t] = I->tick; I->unsaved[t] = unsaved && !I->broken;
            if (unsaved && (i = in_file(k)) >= 0) I->old[i] = 0;
            if (w >= 0 && w < I->nvis) I->news++;
        }
    }
    mutex_unlock(I->m);
}

/* ---- the file ---- */
static uint32_t checksum(const Tile *t) { uint32_t h = (uint32_t)t->key; int i; for (i = 0; i < ICON_W * ICON_H; i++) h = (h ^ t->pix[i]) * 16777619u; return h; }
static FILE *open_one(const char *name, int fresh)
{
    char p[300]; FILE *f = NULL;
    snprintf(p, sizeof p, "%s%s", plat_data_dir, name);
    if (!fresh) f = fopen(p, "r+b");
    if (!f) f = fopen(p, "w+b");
    if (f) setvbuf(f, NULL, _IONBF, 0);       /* a tile is read or written in one go */
    return f;
}
static int write_at(FILE *f, long at, const void *p, size_t n) { return !f || fseek(f, at, SEEK_SET) || fwrite(p, n, 1, f) != 1; }
static int write_head(void) { Head h = { MAGIC, I->next, sizeof(Tile), 0 }; return write_at(I->index, 0, &h, sizeof h); }

static void open_file(void)
{
    Head h; static const uint64_t none[SAVED]; int n = 0;
    I->index = open_one("icons.idx", 0);
    if (I->index && fread(&h, sizeof h, 1, I->index) == 1 && h.magic == MAGIC && h.size == sizeof(Tile) && h.next < SAVED && fread(I->saved, sizeof I->saved, 1, I->index) == 1) {
        int i; for (i = 0; i < SAVED; i++) n += I->saved[i] != 0;
        I->next = h.next;
    } else { memset(I->saved, 0, sizeof I->saved); if (write_head() || write_at(I->index, sizeof h, none, sizeof none)) I->broken = 1; }
    I->data = open_one("icons.dat", !n);
    if (!I->data) { I->broken = 1; memset(I->saved, 0, sizeof I->saved); n = 0; }
    mutex_lock(I->m); map_all(); I->ready = 1; mutex_unlock(I->m);       /* only now can the others see them */
    LOG("icons: on, %d saved%s", n, I->broken ? ", but the file cannot be written" : "");
}

static int read_tile(int rec, uint64_t k, Tile *t)
{ return !fseek(I->data, rec * (long)sizeof *t, SEEK_SET) && fread(t, sizeof *t, 1, I->data) == 1 && t->key == k && t->check == checksum(t); }

/* Saves one tile that is only in memory so far. Returns 0 when there is none. */
static int save_one(Tile *t)
{
    int i, bad, again; uint32_t rec; uint64_t k = 0;
    if (I->broken) return 0;
    mutex_lock(I->m);
    for (i = 0; i < TILES && !k; i++) if (I->key[i] && I->unsaved[i]) { k = I->key[i]; memcpy(t, &I->tile[i], sizeof t->pix); }
    again = k ? in_file(k) : -1; rec = again >= 0 ? (uint32_t)again : I->next;
    if (k && again < 0 && I->saved[rec]) { I->saved[rec] = 0; map_all(); }          /* its place is about to be taken */
    mutex_unlock(I->m);
    if (!k) return 0;
    t->key = k; t->check = checksum(t); memset(t->spare, 0, sizeof t->spare);
    bad = write_at(I->data, rec * (long)sizeof *t, t, sizeof *t) || write_at(I->index, sizeof(Head) + rec * 8L, &k, 8);
    mutex_lock(I->m);
    if (bad) { I->broken = 1; memset(I->unsaved, 0, sizeof I->unsaved); }
    else {
        i = in_memory(k); if (i >= 0) I->unsaved[i] = 0;
        if (in_file(k) < 0) { I->saved[rec] = k; I->old[rec] = 0; map_add(rec); I->next = (rec + 1) % SAVED; }
    }
    mutex_unlock(I->m);
    if (bad) LOG("icons: cannot write the file. Is the hard drive full?");
    else write_head();
    return !bad;
}

static void file_loop(void *arg)
{
    Tile *t = malloc(sizeof *t);
    open_file();
    while (t && !I->quit) {
        int rec; uint64_t k;
        k = next_job(FILE_THREAD, NULL, &rec);
        if (!k) { if (!save_one(t)) sleep_us(paused ? 60000 : 20000); continue; }
        if (read_tile(rec, k, t)) { keep(k, t->pix, 0); I->loaded++; }
        else { mutex_lock(I->m); if (I->saved[rec] == k) { I->saved[rec] = 0; map_all(); } mutex_unlock(I->m); }      /* damaged: fetch it again */
    }
    while (t && save_one(t)) ;
    if (I->data) fclose(I->data);
    if (I->index) fclose(I->index);
    free(t);
    I->done[FILE_THREAD] = 1;
}

/* ---- the network ---- */

/* Returns the size of the file, 0 if there is no icon at this address, -1 if this went wrong and may work
 * later, or -2 if it was not the fault of this address. */
static int fetch(int me, const char *url, uint8_t **buf, int *cap)
{
    char err[200]; int status, n = 0, r; int64_t t0 = now_us();
    Http *h = http_open(url, "Accept: image/png,image/jpeg,image/webp,image/gif\r\n", 0, 0, HTTP_KEEP | HTTP_QUICK, &I->stop[me], &status, err, sizeof err);
    if (!h) {
        if (I->stop[me]) return -2;
        if (status > 0 && status < 500 && status != 408 && status != 429) {
            if (!I->none) LOG("icons: %s", err);
            host_result(url, HOST_OK, err); return 0;
        }
        host_result(url, status < 0 || status == 429 || status == 503 ? HOST_DOWN : HOST_SILENT, err);
        return status < 0 ? -2 : -1;
    }
    for (r = http_size(h) > BIGGEST ? -2 : 1; r > 0; ) {
        if (*cap - n <= 4096 + 64) {
            uint8_t *b = n < BIGGEST ? realloc(*buf, *cap ? *cap * 2 : 131072) : NULL;
            if (!b) { r = -2; break; }
            *buf = b; *cap = *cap ? *cap * 2 : 131072;
        }
        r = http_read(h, *buf + n, *cap - n - 64);
        if (r > 0) n += r;
        if (now_us() - t0 > 15000000) r = -1;
    }
    http_close(h);
    if (I->stop[me]) return -2;
    if (r == -2) return 0;
    host_result(url, r ? HOST_SILENT : HOST_OK, "a download broke off");
    if (r) return -1;
    memset(*buf + n, 0, 64);
    return n;
}

static void net_loop(void *arg)
{
    int me = (int)(intptr_t)arg, cap = 0; uint8_t *buf = NULL; char url[ICON_URL]; uint32_t *pix = malloc(ICON_W * ICON_H * 4);
    while (pix && !I->quit) {
        uint64_t k = next_job(me, url, NULL); int n, ok = 0;
        if (!k) { sleep_us(paused ? 100000 : 30000); continue; }
        n = fetch(me, url, &buf, &cap);
        if (n > 0 && !I->stop[me]) { mutex_lock(I->shrink); ok = shrink_icon(I->shr, buf, n, pix, &I->stop[me]); mutex_unlock(I->shrink); }
        if (I->stop[me]) continue;
        mutex_lock(I->m);
        if (ok) { I->got++; I->kb += n / 1024 + 1; }
        else if (n == -1) skip(k, now_us() + 60000000);
        else if (n >= 0) { skip(k, INT64_MAX); I->none++; }
        mutex_unlock(I->m);
        if (ok) keep(k, pix, 1);
    }
    free(buf); free(pix);
    I->done[me] = 1;
}

/* ---- for the screen; all of this runs on the main thread ---- */
static void stop_downloads(void) { int i; for (i = NET1; i < THREADS; i++) I->stop[i] = 1; }

void icons_view(const char *const *url, int n, int nvis, IconView *out)
{
    uint64_t key[ICONS_MAX] = { 0 }; int i, j; int64_t now = now_us();
    memset(out, 0, nvis * sizeof *out);
    if (!I || I->quit) return;
    for (i = 0; i < n; i++) key[i] = url[i] ? key_of(url[i]) : 0;
    mutex_lock(I->m);
    if (n != I->nwant || nvis != I->nvis || memcmp(key, I->want, n * sizeof *key)) {
        for (i = 0; i < n; i++) if (url[i]) snprintf(I->url[i], ICON_URL, "%s", url[i]);
        memcpy(I->want, key, n * sizeof *key); I->nwant = n; I->nvis = nvis; I->moved = now;
        /* a slow download for a row that is long gone makes way, unless the new rows need the same server:
         * then the connection will soon be useful, and starting over would only take longer */
        for (j = NET1; j < THREADS; j++) if (I->busy[j] && now - I->since[j] > 1000000 && wanted(I->busy[j]) < 0) {
            for (i = 0; i < n && !(url[i] && host_of(url[i]) == I->asks[j]); i++) ;
            if (i == n) I->stop[j] = 1;
        }
    }
    I->tick++;
    for (i = 0; i < n; i++) {
        int t = key[i] ? in_memory(key[i]) : -1;
        if (t >= 0) I->used[t] = I->tick;
        if (i >= nvis) continue;
        if (t >= 0) { out[i].pix = I->tile[t].pix; out[i].at = I->at[t]; }
        out[i].known = t >= 0 || (key[i] && in_file(key[i]) >= 0);
    }
    mutex_unlock(I->m);
}

void icons_pause(int on)
{
    if (I) mutex_lock(I->m);
    paused = on;
    if (I) { if (on) stop_downloads(); mutex_unlock(I->m); }
}

void icons_refresh(void)
{
    if (!I) return;
    mutex_lock(I->m);
    memset(I->old, 1, sizeof I->old);          /* the ones there are stay until the new ones have arrived */
    memset(I->skip, 0, sizeof I->skip); I->nskip = 0; memset(I->host, 0, sizeof I->host);
    I->nwant = 0;
    mutex_unlock(I->m);
}

static void release(void)
{
    int i;
    for (i = 0; i < THREADS; i++) if (I->t[i]) thread_join(I->t[i]);
    if (I->m) mutex_free(I->m);
    if (I->shrink) mutex_free(I->shrink);
    free(I->tile); free(I->shr); free(I); I = NULL;
}
static int all_done(void) { int i; for (i = 0; i < THREADS; i++) if (I->t[i] && !I->done[i]) return 0; return 1; }
static void leave(void)
{
    I->quit = 1; stop_downloads();
    LOG("icons: off, %d downloaded (%d kB), %d from the hard drive, %d addresses without one", I->got, I->kb, I->loaded, I->none);
}

static int start(void)
{
    int i;
    I = calloc(1, sizeof *I);
    if (!I) return -1;
    I->m = mutex_new(); I->shrink = mutex_new(); I->tile = malloc(TILES * sizeof *I->tile); I->shr = shrinker_new();
    if (I->m && I->shrink && I->tile && I->shr) {
        for (i = 0; i < THREADS; i++) if (!(I->t[i] = thread_start(i == FILE_THREAD ? file_loop : net_loop, (void *)(intptr_t)i, 0, "icons"))) break;
        if (i == THREADS) return 0;
    }
    leave();
    return -1;
}

int icons_poll(int on)
{
    static int seen, failed;
    if (!on) failed = 0;
    if (I && I->quit) { if (all_done()) release(); return 0; }
    if (I && !on) leave();
    else if (!I && on && !failed) { seen = 0; if (start()) { failed = 1; LOG("icons: not enough memory"); } }
    if (!I || I->news == seen) return 0;
    seen = I->news;
    return 1;
}

void icons_stop(void)
{
    int i;
    if (!I) return;
    leave();
    /* new icons are saved first; but a download can be stuck looking up a name, which is not worth waiting for */
    for (i = 0; i < 300 && !all_done() && !(I->done[FILE_THREAD] && i > 30); i++) sleep_us(10000);
    if (all_done()) release();
}
