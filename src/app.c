/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* Screens and navigation. Runs on the main thread; loading happens on a worker thread. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <math.h>
#include "celltv.h"

enum { SCR_SETUP, SCR_BROWSE, SCR_EPISODES, SCR_PLAY };
enum { TAB_LIVE, TAB_MOVIE, TAB_SERIES, TAB_FAV, TAB_SETTINGS, NTABS };
static const char *tabname[NTABS] = { "Live TV", "Movies", "Series", "Favourites", "Settings" };

int app_quit;
static int scr, dirty = 1, tab, col;              /* col: 0 tabs, 1 groups, 2 items */
static Source src;
static Catalog cat[KIND_COUNT], eps;
static int gsel[NTABS], isel[NTABS], epsel, setsel;
static int *view, nview, cview, view_tab = -1, view_group = -1, view_gen, gen;
static char notice[320]; static int64_t notice_until;
static char expiry[32];
static int opt_anim = 1, opt_update = 1, opt_icons;     /* settings */

/* favourites: stable keys, in the order they were added */
static char **fav; static int nfav; static int fav_gen;
/* resume points for movies and episodes */
typedef struct { char *key; int64_t pos; } Resume;
static Resume *res; static int nres;

/* playing */
static int go_in;                              /* enter the section once its list is here */
static int64_t tab_t0;                         /* when it was chosen */
static Item play; static int play_kind, play_list, play_back, play_idx, stats; static int64_t last_save, play_t0, epg_due;      /* play_list: the kind of list it is from */
/* the bar at the bottom while watching: goes away by itself, or at once when asked to */
#define BAR_TIME 5000000
static int64_t bar_until, buffering_since; static int bar_off;
static void bar_show(void) { bar_until = now_us() + BAR_TIME; bar_off = 0; }
static void bar_hide(void) { bar_until = 0; bar_off = 1; }
static char epg[900]; static int last_state = -1;

/* work for a thread; one that is given up ends by itself, without anybody waiting for it */
enum { JOB_LOGIN = 1, JOB_LOAD, JOB_EPISODES, JOB_EPG };
typedef struct Job {
    struct Job *next; Thread *t; int type, kind, icons, ok, status; volatile int done, abort, progress;
    Source s; Catalog c; char err[320], info[32], arg[128], out[900];
} Job;
static Job *job, *given_up;
static Source sw_from; static int switched; static char sw_err[320];   /* playlist being tried as a login */

/* ---- files ---- */
static char *path(const char *n) { static char p[512]; snprintf(p, sizeof p, "%s%s", plat_data_dir, n); return p; }
static void say(const char *s) { snprintf(notice, sizeof notice, "%s", s); notice_until = now_us() + 6000000; dirty = 1; }

void app_say(const char *s) { say(s); }

static int read_config(const char *file, Source *s)
{
    FILE *f = fopen(file, "r"); char l[1200], *v; int loose = 0;
    if (!f) return 0;
    memset(s, 0, sizeof *s);
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        v = strchr(l, '='); if (!v || l[0] == '#') continue;
        *v++ = 0;
        if (!strcmp(l, "type")) s->type = !strcmp(v, "xtream") ? SRC_XTREAM : !strcmp(v, "m3u") ? SRC_M3U : SRC_NONE;
        else if (!strcmp(l, "url")) snprintf(s->url, sizeof s->url, "%s", v);
        else if (!strcmp(l, "username")) snprintf(s->user, sizeof s->user, "%s", v);
        else if (!strcmp(l, "password")) snprintf(s->pass, sizeof s->pass, "%s", v);
        else if (!strcmp(l, "allow_untrusted_https")) loose = atoi(v);
        else if (!strcmp(l, "animations")) opt_anim = atoi(v) != 0;
        else if (!strcmp(l, "check_for_updates")) opt_update = atoi(v) != 0;
        else if (!strcmp(l, "channel_icons")) opt_icons = atoi(v) != 0;
    }
    fclose(f);
    if (!s->type && s->url[0]) s->type = s->user[0] ? SRC_XTREAM : SRC_M3U;
    net_insecure = loose;
    return s->type && s->url[0];
}

/* Writes to a temporary file first, so that a power cut cannot destroy the old one. */
static FILE *save_open(const char *n) { char t[64]; snprintf(t, sizeof t, "%s.new", n); return fopen(path(t), "w"); }
static void save_close(FILE *f, const char *n)
{
    char t[600], d[600]; int bad = ferror(f);
    if (fclose(f)) bad = 1;
    snprintf(d, sizeof d, "%s%s", plat_data_dir, n); snprintf(t, sizeof t, "%s.new", d);
    if (bad) { remove(t); say("Could not save. Is the hard drive full?"); return; }
    remove(d); if (rename(t, d)) say("Could not save.");
}

static void save_config(void)
{
    FILE *f = save_open("source.txt");
    if (!f) { say("Could not save your settings."); return; }
    fprintf(f, "type=%s\nurl=%s\nusername=%s\npassword=%s\nallow_untrusted_https=%d\nanimations=%d\ncheck_for_updates=%d\nchannel_icons=%d\n", src.type == SRC_XTREAM ? "xtream" : src.type == SRC_M3U ? "m3u" : "", src.url, src.user, src.pass, net_insecure, opt_anim, opt_update, opt_icons);
    save_close(f, "source.txt");
}

static void load_lists(void)
{
    FILE *f = fopen(path("favourites.txt"), "r"); static char l[1200];
    if (f) { while (fgets(l, sizeof l, f)) { l[strcspn(l, "\r\n")] = 0; if (*l) { fav = realloc(fav, (nfav + 1) * sizeof *fav); fav[nfav++] = strdup(l); } } fclose(f); }
    f = fopen(path("resume.txt"), "r");
    if (f) {
        while (fgets(l, sizeof l, f)) { char *t = strchr(l, '\t'); l[strcspn(l, "\r\n")] = 0; if (t) { res = realloc(res, (nres + 1) * sizeof *res); res[nres].pos = atoll(l) * 1000000LL; res[nres++].key = strdup(t + 1); } }
        fclose(f);
    }
}

/* A favourite is "live:123" for Xtream; for playlists, whose addresses may change, it holds the name. */
static const char *const kinds[KIND_COUNT] = { "live", "movie", "series" };
static const char *keyof(const Item *it) { const char *id = item_id(it); return *id ? id : it->name; }

static struct { unsigned key; int at; } *ftab; static int ftabn, ftab_gen = -1;      /* finds favourites; at: number + 1 */
static int is_fav(int kind, const Item *it)
{
    unsigned h; int i, k; size_t n;
    if (!nfav) return 0;
    if (ftab_gen != fav_gen) {
        for (ftabn = 64; ftabn < nfav * 3; ftabn *= 2) ;
        free(ftab); ftab = calloc(ftabn, sizeof *ftab); if (!ftab) return 0;
        for (i = 0; i < nfav; i++) for (k = 0; k < KIND_COUNT; k++) {
            n = strlen(kinds[k]);
            if (strncmp(fav[i], kinds[k], n) || fav[i][n] != ':') continue;
            for (h = text_hash(fav[i] + n + 1) + k; ftab[h & (ftabn - 1)].at; h++) ;
            ftab[h & (ftabn - 1)].key = text_hash(fav[i] + n + 1) + k; ftab[h & (ftabn - 1)].at = i + 1;
        }
        ftab_gen = fav_gen;
    }
    for (h = it->key + kind; (i = ftab[h & (ftabn - 1)].at); h++)
        if (ftab[h & (ftabn - 1)].key == it->key + kind && (n = strlen(kinds[kind]), !strncmp(fav[i - 1], kinds[kind], n)) && !strcmp(fav[i - 1] + n + 1, keyof(it))) return i;
    return 0;
}

static void toggle_fav(int kind, const Item *it)
{
    int i = is_fav(kind, it); FILE *f;
    if (i) { free(fav[i - 1]); memmove(fav + i - 1, fav + i, (nfav - i) * sizeof *fav); nfav--; say("Removed from favourites."); }
    else { char k[600]; snprintf(k, sizeof k, "%s:%s", kinds[kind], keyof(it)); fav = realloc(fav, (nfav + 1) * sizeof *fav); fav[nfav++] = strdup(k); say("Added to favourites."); }
    fav_gen++; gen++;
    f = save_open("favourites.txt");
    if (!f) { say("Could not save your favourites."); return; }
    for (i = 0; i < nfav; i++) fprintf(f, "%s\n", fav[i]);
    save_close(f, "favourites.txt");
}

static void res_key(char *o, size_t n) { snprintf(o, n, "%s:%s", play_kind == KIND_MOVIE ? "movie" : "episode", keyof(&play)); }
static int64_t res_get(void) { char k[600]; int i; res_key(k, sizeof k); for (i = 0; i < nres; i++) if (!strcmp(res[i].key, k)) return res[i].pos; return 0; }
static void res_save(void)
{
    PlayerInfo p; char k[600]; int i; FILE *f;
    if (play_kind == KIND_LIVE) return;
    player_info(&p);
    if (p.state != PL_PLAYING && p.state != PL_ENDED) return;
    if (p.state == PL_ENDED || (p.dur && p.pos > p.dur - p.dur / 20)) p.pos = 0;      /* finished */
    else if (p.pos < 30000000) return;
    res_key(k, sizeof k);
    for (i = 0; i < nres && strcmp(res[i].key, k); i++) ;
    if (i < nres) { free(res[i].key); memmove(res + i, res + i + 1, (nres - i - 1) * sizeof *res); nres--; }
    if (p.pos) { res = realloc(res, (nres + 1) * sizeof *res); res[nres].key = strdup(k); res[nres++].pos = p.pos; }
    f = save_open("resume.txt"); if (!f) return;
    for (i = nres > 500 ? nres - 500 : 0; i < nres; i++) fprintf(f, "%lld\t%s\n", (long long)(res[i].pos / 1000000), res[i].key);
    save_close(f, "resume.txt");
    last_save = now_us();
}

static char loaderr[KIND_COUNT][320]; static int icons_told, icons_failed;      /* told: the user waits for them */
/* ---- worker ---- */
static void job_run(void *a)
{
    Job *j = a;
    switch (j->type) {
    case JOB_LOGIN: j->ok = !xtream_login(&j->s, j->info, sizeof j->info, &j->abort, j->err, sizeof j->err); break;
    case JOB_LOAD: {
        int64_t t = now_us(); int used, heap;
        j->ok = !(j->s.type == SRC_XTREAM ? xtream_load(&j->c, &j->s, j->kind, j->icons, &j->abort, &j->progress, j->err, sizeof j->err)
                                          : load_m3u(&j->c, &j->s, j->icons, &j->abort, &j->progress, &j->status, j->err, sizeof j->err));
        if (j->ok) { plat_memory(&used, &heap); LOG("%s list: %d entries, %d with an icon, in %.1f s; %d kB of memory used", kinds[j->kind], j->c.nitems, j->c.icons, (now_us() - t) / 1e6, used); }
        break;
    }
    case JOB_EPISODES: j->ok = !xtream_episodes(&j->c, &j->s, j->arg, &j->abort, j->err, sizeof j->err); break;
    case JOB_EPG: j->ok = !xtream_now_next(&j->s, j->arg, j->out, sizeof j->out, &j->abort); break;
    }
    j->done = 1;
}

static void job_free(Job *j) { cat_free(&j->c); free(j); }        /* its thread has been joined */
static void job_drop(void) { if (job) { job->abort = 1; job->next = given_up; given_up = job; job = NULL; } }
static void job_start(int type, int kind, const char *arg)
{
    job_drop();
    job = calloc(1, sizeof *job);
    if (job) {
        job->type = type; job->kind = kind; job->icons = opt_icons && kind == KIND_LIVE; job->s = src; snprintf(job->arg, sizeof job->arg, "%s", arg ? arg : "");
        job->t = thread_start(job_run, job, 0, "worker");
    }
    if (!job || !job->t) {
        free(job); job = NULL; say("Out of memory.");
        if (type == JOB_LOAD) { snprintf(loaderr[kind], sizeof loaderr[0], "Out of memory."); icons_failed = 1; }      /* do not try again and again */
    }
    dirty = 1;
}

/* Loads the list of the section on the screen, unless it is only passed by. */
static void open_tab_data(void)
{
    if (scr != SCR_BROWSE || tab > TAB_SERIES || src.type == SRC_NONE || cat[tab].loaded || loaderr[tab][0] || (src.type == SRC_M3U && tab)) return;
    if (job && (job->type == JOB_LOGIN || (job->type == JOB_LOAD && job->kind == tab))) return;
    if (now_us() - tab_t0 > 300000 || go_in) job_start(JOB_LOAD, tab, NULL);
}

static void source_changed(void)
{
    int i;
    job_drop(); switched = 0;
    for (i = 0; i < KIND_COUNT; i++) cat_free(&cat[i]);
    cat_free(&eps); gen++;
    for (i = 0; i < KIND_COUNT; i++) loaderr[i][0] = 0;
    icons_told = icons_failed = 0;
    memset(gsel, 0, sizeof gsel); memset(isel, 0, sizeof isel); expiry[0] = 0;
    scr = SCR_BROWSE; tab = TAB_LIVE; col = 0; go_in = 1;
    if (src.type == SRC_XTREAM) job_start(JOB_LOGIN, 0, NULL); else job_start(JOB_LOAD, 0, NULL);
}

/* What could be done now, if nothing else is going on */
static void job_next(void)
{
    int k, i;
    if (scr == SCR_PLAY) {
        if (epg_due && now_us() > epg_due) { epg_due = 0; job_start(JOB_EPG, 0, item_id(&play)); }
        return;
    }
    /* favourites can only be shown once their lists are here */
    if (scr == SCR_BROWSE && tab == TAB_FAV)
        for (k = 0; k < (src.type == SRC_XTREAM ? KIND_COUNT : 1); k++) if (!cat[k].loaded && !loaderr[k][0] && (!k || cat[0].loaded))
            for (i = 0; i < nfav; i++) if (!strncmp(fav[i], kinds[k], strlen(kinds[k]))) { job_start(JOB_LOAD, k, NULL); return; }
    /* icons were switched on: the list has to be read again for their addresses, but stays usable meanwhile */
    if (opt_icons && cat[0].loaded && !cat[0].with_icons && !icons_failed) job_start(JOB_LOAD, KIND_LIVE, NULL);
}

static void job_done(Job *j)
{
    if (j->type == JOB_LOGIN) {
        if (switched) {
            switched = 0;
            if (j->ok) { save_config(); say("Your provider blocks playlist downloads, so CellTV logged in with the same details."); }
            else { src = sw_from; snprintf(loaderr[0], sizeof loaderr[0], "%.130s The login in your link did not work either: %.150s", sw_err, j->err); return; }
        }
        if (j->ok) { snprintf(expiry, sizeof expiry, "%s", j->info); loaderr[0][0] = 0; job_start(JOB_LOAD, KIND_LIVE, NULL); }
        else snprintf(loaderr[0], sizeof loaderr[0], "%s", j->err);
    } else if (j->type == JOB_LOAD) {
        Source x; Catalog *c = &cat[j->kind];
        if (c->loaded) {                       /* only the icons were missing */
            if (!j->ok) { icons_failed = 1; if (icons_told) { char m[300]; snprintf(m, sizeof m, "The icons could not be loaded. %.240s", j->err); say(m); } return; }
        } else if (!j->ok && j->status >= 400 && m3u_to_xtream(&src, &x)) {
            /* the download was refused, but the link holds a login: try that before giving up */
            LOG("playlist refused with error %d, trying the login in the link", j->status);
            snprintf(sw_err, sizeof sw_err, "Your provider blocks the playlist download (error %d).", j->status);
            sw_from = src; src = x; switched = 1; job_start(JOB_LOGIN, 0, NULL);
            return;
        }
        cat_free(c); *c = j->c; memset(&j->c, 0, sizeof j->c); gen++;
        if (gsel[j->kind] > c->ngroups) gsel[j->kind] = 0;
        if (icons_told && c->with_icons && !c->icons) say("Your provider lists no channel icons.");
        icons_told = 0;
        snprintf(loaderr[j->kind], sizeof loaderr[0], "%s", j->ok ? "" : j->err[0] ? j->err : "The list could not be loaded.");
        if (go_in && j->ok && j->kind == tab && col == 0 && scr == SCR_BROWSE) col = 1;
    } else if (j->type == JOB_EPISODES) {
        if (j->ok) { cat_free(&eps); eps = j->c; memset(&j->c, 0, sizeof j->c); epsel = 0; notice_until = 0; if (scr == SCR_BROWSE) scr = SCR_EPISODES; }
        else say(j->err);
    } else if (j->type == JOB_EPG && j->ok) snprintf(epg, sizeof epg, "%s", j->out);
}

static void job_poll(void)
{
    Job **p = &given_up, *j;
    while ((j = *p)) if (j->done) { *p = j->next; thread_join(j->t); job_free(j); } else p = &j->next;
    open_tab_data();
    if (!job) job_next();
    if (!job || !job->done) return;
    j = job; job = NULL; dirty = 1;
    thread_join(j->t);                             /* before looking at anything it wrote */
    job_done(j); job_free(j);
}

/* ---- lists ---- */
/* view[] holds what the item column shows: index, plus the kind in the high bits */
#define VI(k, i) ((k) << 28 | (i))
static void vpush(int v) { if (nview == cview) { int n = cview ? cview * 2 : 4096; int *p = realloc(view, n * sizeof *p); if (!p) return; view = p; cview = n; } view[nview++] = v; }
static Item *vitem(int n, int *kind) { int k = view[n] >> 28, i = view[n] & 0xFFFFFFF; if (kind) *kind = k; return &cat[k].items[i]; }

static void build_view(void)
{
    int i, k;
    if (view_tab == tab && view_group == gsel[tab] && view_gen == gen) return;
    view_tab = tab; view_group = gsel[tab]; view_gen = gen; nview = 0;
    if (tab == TAB_FAV) {
        int *pos = nfav ? malloc(nfav * sizeof *pos) : NULL;
        if (pos) {
            for (i = 0; i < nfav; i++) pos[i] = -1;
            for (k = 0; k < KIND_COUNT; k++) for (i = 0; i < cat[k].nitems; i++) { int f = is_fav(k, &cat[k].items[i]); if (f && pos[f - 1] < 0) pos[f - 1] = VI(k, i); }
            for (i = 0; i < nfav; i++) if (pos[i] >= 0) vpush(pos[i]);
            free(pos);
        }
    } else if (tab < TAB_FAV) for (i = 0; i < cat[tab].nitems; i++) if (!gsel[tab] || cat[tab].items[i].group == gsel[tab] - 1) vpush(VI(tab, i));
    if (isel[tab] >= nview) isel[tab] = nview ? nview - 1 : 0;
}

static int clampi(int v, int n) { return n <= 0 ? 0 : v < 0 ? 0 : v >= n ? n - 1 : v; }
static int wrapi(int v, int d, int n) { v += d; return n <= 0 ? 0 : v < 0 ? n - 1 : v >= n ? 0 : v; }

/* ---- playing ---- */
/* Playlists mix films in with the channels; a film has an end and can be skipped through. */
static int is_file(const char *u)
{
    static const char *e[] = { ".mp4", ".mkv", ".avi", ".m4v", ".mov", ".flv", ".mpg" };
    size_t n = strcspn(u, "?#|"), i;
    for (i = 0; i < sizeof e / sizeof *e; i++) if (n > 4 && !strncasecmp(u + n - 4, e[i], 4)) return 1;
    return 0;
}

static void start_play(const Item *it, int kind, int back)
{
    static char url[4096];
    job_drop();                                    /* the stream comes first */
    if (it != &play) play = *it;
    item_address(&src, kind, it, url, sizeof url);
    play_list = kind;
    if (kind == KIND_LIVE && is_file(url)) kind = KIND_MOVIE;
    play_kind = kind; play_back = back; scr = SCR_PLAY; epg[0] = 0; last_state = -1;
    bar_show(); buffering_since = 0; last_save = play_t0 = now_us();
    icons_pause(1);
    player_play(url, kind == KIND_LIVE, kind == KIND_LIVE ? 0 : res_get());
    epg_due = kind == KIND_LIVE && *item_id(it) ? play_t0 + 700000 : 0;       /* not for every channel that is only passed by */
    dirty = 1;
}

static void activate(int n)
{
    int k; Item *it;
    if (n < 0 || n >= nview) return;
    it = vitem(n, &k);
    if (k == KIND_SERIES) { char m[320]; snprintf(m, sizeof m, "Loading %.250s…", it->name); say(m); job_start(JOB_EPISODES, 0, item_id(it)); return; }
    play_idx = n; start_play(it, k, SCR_BROWSE);
}

static void zap(int d)
{
    int n = play_idx, k, tries = 0;
    if (play_back != SCR_BROWSE || !nview) return;
    do { n = wrapi(n, d, nview); vitem(n, &k); } while (k != KIND_LIVE && ++tries < nview);
    if (k != KIND_LIVE) return;
    isel[tab] = n; activate(n);
}

static void stop_play(void) { res_save(); player_stop(); icons_pause(0); scr = play_back; dirty = 1; }

/* ---- settings / setup ---- */
static int form;                                /* 1 xtream, 2 m3u */
static int fstep; static Source draft;
static void form_next(void)
{
    static const char *t[3] = { "Server address (example: http://server.com:8080)", "Username", "Password" };
    if (form == 2) plat_text_begin("Playlist address (M3U)", draft.type == SRC_M3U && draft.url[0] ? draft.url : "http://", 0);
    else plat_text_begin(t[fstep], fstep == 0 ? (draft.type == SRC_XTREAM && draft.url[0] ? draft.url : "http://") : fstep == 1 ? draft.user : draft.pass, fstep == 2);
}
void app_text_done(const char *s)
{
    char b[1024]; size_t n;
    dirty = 1;
    if (!s || !form) { form = 0; return; }
    while (*s == ' ') s++;
    snprintf(b, sizeof b, "%s", s); n = strlen(b); while (n && b[n - 1] == ' ') b[--n] = 0;
    if (!b[0] || !strcmp(b, "http://")) { say("Nothing entered."); form = 0; return; }
    if (form == 2) { memset(&draft, 0, sizeof draft); draft.type = SRC_M3U; snprintf(draft.url, sizeof draft.url, "%s", b); }
    else {
        if (fstep == 0) snprintf(draft.url, sizeof draft.url, "%s", b);
        else if (fstep == 1) snprintf(draft.user, sizeof draft.user, "%.255s", b);
        else snprintf(draft.pass, sizeof draft.pass, "%.255s", b);
        if (++fstep < 3) { form_next(); return; }
        draft.type = SRC_XTREAM;
    }
    form = 0; src = draft; save_config(); source_changed();
}

static void usb_import(void)
{
    int i; const char *d; char p[256]; Source s; FILE *f;
    for (i = 0; (d = plat_usb_path(i)); i++) {
        int loose = net_insecure;
        snprintf(p, sizeof p, "%s/celltv.txt", d);
        if (read_config(p, &s)) { src = s; save_config(); source_changed(); say("Settings loaded from the USB drive."); return; }
        net_insecure = loose;
        snprintf(p, sizeof p, "%s/playlist.m3u", d);
        f = fopen(p, "rb");
        if (f) {
            FILE *o = save_open("playlist.m3u"); char *b = malloc(65536); size_t n; int bad = !o || !b;
            while (!bad && (n = fread(b, 1, 65536, f)) > 0) bad = fwrite(b, 1, n, o) != n;
            fclose(f); free(b);
            if (o) save_close(o, "playlist.m3u");
            if (bad) { say("Could not copy the playlist."); return; }
            memset(&src, 0, sizeof src); src.type = SRC_M3U; snprintf(src.url, sizeof src.url, "%.900s", path("playlist.m3u"));
            save_config(); source_changed(); say("Playlist copied from the USB drive."); return;
        }
    }
    say("No celltv.txt or playlist.m3u found on a USB drive.");
}

enum { S_XTREAM, S_M3U, S_USB, S_RELOAD, S_ICONS, S_ANIM, S_UPDATE, S_AUTO, S_CERT, NSET };
static int nset(void) { return src.type ? NSET : S_USB + 1; }
static const char *setname(int i, char *right, size_t rsz)
{
    static char b[80]; UpdateInfo u;
    right[0] = 0;
    switch (i) {
    case S_XTREAM: return "Log in with Xtream Codes";
    case S_M3U: return "Enter a playlist address (M3U)";
    case S_USB: return "Import from a USB drive";
    case S_RELOAD: return "Reload channels";
    case S_ICONS: snprintf(right, rsz, "%s", opt_icons ? "On" : "Off"); return "Channel icons";
    case S_ANIM: snprintf(right, rsz, "%s", opt_anim ? "On" : "Off"); return "Animations";
    case S_AUTO: snprintf(right, rsz, "%s", opt_update ? "On" : "Off"); return "Look for updates at start";
    case S_CERT: snprintf(right, rsz, "%s", net_insecure ? "On" : "Off"); return "Allow untrusted HTTPS certificates";
    }
    update_info(&u);
    if (u.state == UP_AVAILABLE) { snprintf(b, sizeof b, "Install version %s", u.version); return b; }
    if (u.state == UP_LOADING) { snprintf(b, sizeof b, "Installing version %s", u.version); snprintf(right, rsz, "%d%%", u.percent); return b; }
    if (u.state == UP_DONE) return "Close CellTV to finish the update";
    snprintf(right, rsz, "%s", u.state == UP_CHECKING ? "Checking…" : u.state == UP_CURRENT ? "Up to date" : "");
    return "Check for updates";
}
static int up_asked;                            /* the user pressed the button, so report the result */
static int64_t up_due;                          /* when to look for updates by itself, or 0 */
static void setact(int i)
{
    UpdateInfo u;
    draft = src;
    switch (i) {
    case S_XTREAM: form = 1; fstep = 0; if (src.type != SRC_XTREAM) memset(&draft, 0, sizeof draft); form_next(); break;
    case S_M3U: form = 2; form_next(); break;
    case S_USB: usb_import(); break;
    case S_RELOAD: icons_refresh(); source_changed(); break;
    case S_ANIM: opt_anim = !opt_anim; save_config(); break;
    case S_ICONS:
        opt_icons = !opt_icons; icons_told = icons_failed = 0; save_config();
        if (opt_icons && cat[0].loaded && !cat[0].with_icons) { icons_told = 1; say("Getting the icons for your channels."); }
        break;
    case S_AUTO: opt_update = !opt_update; save_config(); break;
    case S_CERT: net_insecure = !net_insecure; save_config(); break;
    case S_UPDATE:
        update_info(&u); up_asked = 1; up_due = 0;
        if (u.state == UP_DONE) app_quit = 1;
        else if (u.state == UP_AVAILABLE) update_install();
        else if (u.state != UP_LOADING && u.state != UP_CHECKING) update_check();
    }
    dirty = 1;
}

/* Tells the user about updates, but never while something is playing. */
static void update_poll(void)
{
    static int last = UP_NONE, told; UpdateInfo u; char m[300];
    /* the channel list comes first: loading both at once would take longer */
    if (up_due && now_us() > up_due && !job && scr != SCR_PLAY) { up_due = 0; if (opt_update) update_check(); }
    update_info(&u);
    if (u.state != last || u.state == UP_LOADING) { static int pct; if (u.state != last || u.percent != pct) dirty = 1; pct = u.percent; }
    if (scr == SCR_PLAY) return;
    if (u.state == UP_AVAILABLE && last != u.state && (!told || up_asked)) {
        snprintf(m, sizeof m, "Version %s is available. %s", u.version, scr == SCR_SETUP ? "You can install it in Settings later." : up_asked ? u.notes : "You can install it in Settings.");
        say(m); told = 1;
    } else if (u.state == UP_FAILED && last != u.state && up_asked) say(u.msg);
    else if (u.state == UP_DONE && last != u.state) say("The update is installed. Close CellTV and start it again to use it.");
    if (u.state != last && u.state != UP_CHECKING && u.state != UP_LOADING) up_asked = 0;
    last = u.state;
}

/* ---- input ---- */
static int bar_wanted(int64_t t)
{
    if (bar_off) return 0;
    return t < bar_until || last_state == PL_ENDED || (last_state == PL_BUFFERING && buffering_since && t - buffering_since > 700000);
}
void app_input(unsigned k)
{
    int d = (k & K_DOWN ? 1 : 0) - (k & K_UP ? 1 : 0);
    if (!k) return;
    dirty = 1;
    if (scr == SCR_PLAY) {
        PlayerInfo p; int seek, shown = bar_wanted(now_us());
        player_info(&p);
        if (k & K_BACK) { stop_play(); return; }
        if ((k & K_TRI) || (play_kind == KIND_LIVE && (k & K_OK) && p.state != PL_ERROR)) { if (shown) bar_hide(); else bar_show(); return; }
        bar_show();
        if (k & K_SELECT) stats = !stats;
        if ((k & K_SQUARE) && play_back == SCR_BROWSE) toggle_fav(play_list, &play);
        if (play_kind == KIND_LIVE) {
            if (k & (K_UP | K_R1)) zap(-1); else if (k & (K_DOWN | K_L1)) zap(1);
            else if (k & K_OK) start_play(&play, play_list, play_back);      /* after an error */
            return;
        }
        if (k & (K_OK | K_START)) { if (p.state == PL_ERROR) start_play(&play, play_list, play_back); else if (p.state == PL_ENDED) stop_play(); else player_pause(!p.paused); }
        seek = k & K_LEFT ? -10 : k & K_RIGHT ? 30 : k & K_L1 ? -300 : k & K_R1 ? 300 : 0;
        if (seek && p.seekable) player_seek(p.pos + seek * 1000000LL);
        else if (seek) say("You cannot skip within this file.");
        return;
    }
    if (scr == SCR_SETUP) {
        if (d) setsel = wrapi(setsel, d, nset());
        if (k & K_OK) setact(setsel);
        return;
    }
    if (scr == SCR_EPISODES) {
        if (d) epsel = wrapi(epsel, d, eps.nitems);
        if (k & K_L1) epsel = clampi(epsel - 10, eps.nitems);
        if (k & K_R1) epsel = clampi(epsel + 10, eps.nitems);
        if (k & (K_BACK | K_LEFT)) { scr = SCR_BROWSE; return; }
        if ((k & K_OK) && eps.nitems) start_play(&eps.items[epsel], KIND_SERIES, SCR_EPISODES);
        return;
    }
    /* browse */
    build_view();
    if (k & (K_UP | K_DOWN | K_L2 | K_R2 | K_LEFT)) go_in = 0;
    if (col == 0 && (k & (K_RIGHT | K_OK))) go_in = 1;     /* pressed while it still loads: open it when it is there */
    if (k & K_LEFT) { if (col == 2 && tab == TAB_FAV) col = 0; else if (col) col--; }
    if (k & K_RIGHT) { if (tab == TAB_SETTINGS) col = 1; else if (tab == TAB_FAV) col = nview ? 2 : 0; else if (col < 2 && cat[tab].nitems) col++; }
    if (k & K_BACK) { if (col) col = col == 2 && tab == TAB_FAV ? 0 : col - 1; }
    if (k & (K_L2 | K_R2)) { tab = wrapi(tab, k & K_R2 ? 1 : -1, NTABS); tab_t0 = now_us(); col = 0; }
    if (col == 0) {
        if (d) { tab = wrapi(tab, d, NTABS); tab_t0 = now_us(); }
        else if (k & K_OK) {
            if (tab == TAB_SETTINGS) col = 1;
            else if (tab == TAB_FAV) col = nview ? 2 : 0;
            else if (cat[tab].nitems) col = 1;
            else if (!job && src.type) { if (tab == 0) source_changed(); loaderr[tab][0] = 0; }
        }
    } else if (tab == TAB_SETTINGS) {
        if (d) setsel = wrapi(setsel, d, nset());
        if (k & K_OK) setact(setsel);
    } else if (col == 1) {
        int n = cat[tab].ngroups + 1, o = gsel[tab];
        if (d) gsel[tab] = wrapi(gsel[tab], d, n);
        if (k & K_L1) gsel[tab] = clampi(gsel[tab] - 10, n);
        if (k & K_R1) gsel[tab] = clampi(gsel[tab] + 10, n);
        if (o != gsel[tab]) isel[tab] = 0;
        if (k & K_OK) { build_view(); if (nview) col = 2; }
    } else {
        if (d) isel[tab] = wrapi(isel[tab], d, nview);
        if (k & K_L1) isel[tab] = clampi(isel[tab] - 12, nview);
        if (k & K_R1) isel[tab] = clampi(isel[tab] + 12, nview);
        if (k & K_SQUARE && nview) { int kd; Item *it = vitem(isel[tab], &kd); toggle_fav(kd, it); build_view(); if (!nview) col = 0; }
        else if (k & K_OK) activate(isel[tab]);
    }
}

/* ---- drawing ---- */
/* Movements follow the clock, not the number of pictures, so they last equally long when the console
 * is busy. Nothing is drawn while nothing moves. */
#define ROW 44
#define ROWS 12
static float dt;                              /* seconds since the last picture */
static int moving;                            /* something still moves: draw again next time */
static int fading;                            /* an icon appears: the same, but without hurry */
static int64_t now_t;

static float ease_out(float t) { if (t >= 1 || !opt_anim) return 1; if (t < 0) t = 0; t = 1 - t; return 1 - t * t * t; }
/* 0..1 since t0, over ms */
static float since(int64_t t0, int ms) { float t = (now_t - t0) / (ms * 1000.f); if (t < 1 && opt_anim) moving = 1; return ease_out(t); }
static void glide(float *v, float to, float tau, float snap)
{
    float d = to - *v;
    if (!opt_anim || fabsf(d) < snap) { *v = to; return; }
    *v += d * (1 - expf(-dt / tau)); moving = 1;
}

/* the place of an icon, and the icon as soon as it is there */
static void draw_icon(int x, int y, const IconView *v)
{
    static uint32_t blank[ICON_W * ICON_H]; float a = v->pix ? opt_anim ? (now_t - v->at) / 160000.f : 1 : 0;
    if (!blank[0]) blank_icon(blank);
    if (a < 1) ui_image(x, y, ICON_W, ICON_H, blank, 1);
    if (!v->pix) return;
    if (a < 1) fading = 1;
    ui_image(x, y, ICON_W, ICON_H, v->pix, a);
}

/* a list with a highlight that slides and rows that scroll */
typedef struct { float pos, scroll, focus; int ready, sel, up; } List;      /* up: the last step went up */
static List l_tab, l_group, l_item, l_set, l_ep;
typedef struct { const char *text; char right[40]; int star; } Row;
typedef void (*RowFn)(int i, Row *r);
typedef const char *(*IconFn)(int i);          /* address of a row's icon */

static int first_row(int sel, int n) { int f = sel - ROWS / 2; if (f > n - ROWS) f = n - ROWS; return f < 0 ? 0 : f; }
static void move_list(List *l, int n, int sel, int focus)
{
    int first = first_row(sel, n); float d;
    if (!l->ready) { l->pos = l->sel = sel; l->scroll = first; l->focus = focus; l->up = 0; l->ready = 1; }
    if (sel != l->sel) { l->up = sel < l->sel; l->sel = sel; }
    d = sel - l->pos;
    if (fabsf(d) > ROWS * 1.5f) {              /* far away: arrive from two rows off instead of racing past thousands */
        l->pos = sel - (d > 0 ? 2 : -2); l->scroll = first - (d > 0 ? 2 : -2);
        if (l->scroll > n - ROWS) l->scroll = n - ROWS;
        if (l->scroll < 0) l->scroll = 0;
    }
    glide(&l->pos, sel, .045f, .01f); glide(&l->scroll, first, .06f, .01f); glide(&l->focus, focus, .05f, .02f);
}

static void draw_row(int x, int y, int w, const Row *r, const IconView *v, uint32_t text, uint32_t dim, uint32_t mark)
{
    int rw = 0, tx = x + 16;
    if (v) { draw_icon(x + 8, y + (ROW - ICON_H) / 2, v); tx += ICON_W + 4; }
    if (r->right[0]) { rw = ui_text_w(18, r->right) + 12; ui_text(x + w - rw - 4, y + 13, 18, dim, r->right, 0); }
    if (r->star) { ui_text(tx, y + 10, 22, mark, "\xE2\x98\x85", 0); tx += 28; }
    ui_text(tx, y + 10, 23, text, r->text, x + w - tx - rw - 12);
}

static void draw_list(List *l, int x, int y, int w, int n, int sel, int focus, RowFn fn, IconFn icon)
{
    Row row[ROWS + 1]; IconView view[ROWS + 1]; int sc, hy, top, bot, i, first, m, h = ROWS * ROW;
    move_list(l, n, sel, focus);
    sc = (int)(l->scroll * ROW + .5f); hy = y + (int)(l->pos * ROW + .5f) - sc + 2; first = sc / ROW;
    for (m = 0; first + m < n && (first + m) * ROW - sc < h; m++) { row[m].right[0] = 0; row[m].star = 0; fn(first + m, &row[m]); }
    if (icon) {
        const char *url[ICONS_MAX]; int k, all = m;
        for (i = 0; i < m; i++) url[i] = icon(first + i);
        /* and the ones that come next: three pages ahead, one behind */
        for (k = 0; k < ROWS * 4 && all < ICONS_MAX; k++) {
            int away = k < ROWS * 3 ? k + 1 : ROWS * 3 - k - 1;
            if (l->up) away = -away;
            i = away > 0 ? first + m - 1 + away : first + away;
            if (i >= 0 && i < n) url[all++] = icon(i);
        }
        icons_view(url, all, m, view);
    }
    ui_clip(x, y, w, h);
    for (i = 0; i < m; i++) { int ry = y + (first + i) * ROW - sc; if (ry + 2 != hy) draw_row(x, ry, w, &row[i], icon ? &view[i] : NULL, C_TEXT, C_DIM, C_ACCENT); }
    /* the highlight covers the rows, then their text again in dark, only inside it */
    ui_round(x, hy, w, ROW - 4, 8, ui_mix(C_PANEL, C_ACCENT, l->focus));
    top = hy < y ? y : hy; bot = hy + ROW - 4 > y + h ? y + h : hy + ROW - 4;
    if (bot > top) {
        uint32_t c = ui_mix(C_TEXT, C_BG, l->focus), c2 = ui_mix(C_DIM, C_BG, l->focus), c3 = ui_mix(C_ACCENT, C_BG, l->focus);
        ui_clip(x, top, w, bot - top);
        for (i = 0; i < m; i++) { int ry = y + (first + i) * ROW - sc; if (ry < bot && ry + ROW > top) draw_row(x, ry, w, &row[i], icon ? &view[i] : NULL, c, c2, c3); }
    }
    ui_noclip();
    if (n > ROWS) {
        int t = h * ROWS / n; if (t < 24) t = 24;
        ui_fill(x + w + 6, y, 4, h, C_PANEL); ui_fill(x + w + 6, y + (int)((h - t) * l->scroll / (n - ROWS)), 4, t, C_ACCDIM);
    }
}

static int64_t scr_t0, content_t0, items_t0, notice_t0;
static float scr_a = 1; static int scr_dir;      /* how far the current screen has arrived, and from which side */
static void fx(float a) { ui_alpha(scr_a * a); ui_offset((int)((1 - scr_a) * 48 * scr_dir), 0); }

static void hint(const char *s)
{
    int note = now_t < notice_until; float a = since(notice_t0, 180);
    ui_fill(0, UI_H - 60, UI_W, 1, C_LINE);
    fx(a); ui_text(64, UI_H - 46 + (int)((1 - a) * 8), 19, note ? C_TEXT : C_DIM, note ? notice : s, UI_W - 128); fx(1);
}

/* Wraps at spaces, centred around cx. Returns the bottom. */
static int para(int cx, int y, int w, int size, uint32_t c, const char *s)
{
    char l[320];
    while (*s) {
        int n = 0, last = 0;
        while (s[n] && n < 319) { l[n] = s[n]; l[n + 1] = 0; if (s[n] == ' ' || !s[n + 1]) { int keep = s[n + 1] ? n : n + 1; l[keep] = 0; if (ui_text_w(size, l) > w && last) break; last = n + 1; l[n] = s[n]; } n++; }
        if (!last) last = n;
        memcpy(l, s, last); l[last] = 0;
        if (last && l[last - 1] == ' ') l[last - 1] = 0;      /* a trailing space must not make it too wide */
        ui_text(cx - ui_text_w(size, l) / 2, y, size, c, l, w);
        s += last; y += size + 8;
    }
    return y;
}

static int spinning;
static void spinner(int cx, int cy, int r) { if (opt_anim) { ui_spinner(cx, cy, r, C_ACCENT, (now_t % 900000) / 900000.f); spinning = 1; } }

static void row_set(int i, Row *r) { r->text = setname(i, r->right, sizeof r->right); }
static void row_tab(int i, Row *r) { r->text = tabname[i]; }
static void row_group(int i, Row *r)
{
    const Catalog *c = &cat[tab];
    snprintf(r->right, sizeof r->right, "%d", i ? c->groups[i - 1].count : c->nitems); r->text = i ? c->groups[i - 1].name : "All";
}
static void row_item(int i, Row *r)
{
    int k; const Item *it = vitem(i, &k);
    if (k == KIND_LIVE && it->number > 0) snprintf(r->right, sizeof r->right, "%d", it->number);
    r->star = tab != TAB_FAV && is_fav(k, it); r->text = it->name;
}
static void row_ep(int i, Row *r) { const Item *it = &eps.items[i]; snprintf(r->right, sizeof r->right, "%s", eps.groups[it->group].name); r->text = it->name; }
static const char *icon_item(int i) { return vitem(i, NULL)->icon; }

static void draw_setup(void)
{
    ui_text(340, 110, 54, C_ACCENT, APP_NAME, 0);
    ui_text(340, 180, 24, C_TEXT, "Add your TV provider or playlist to begin.", 0);
    draw_list(&l_set, 324, 240, 620, nset(), setsel, 1, row_set, NULL);
    ui_text(340, 420, 20, C_DIM, "Typing long addresses is slow on a controller. Instead, put a file named", 0);
    ui_text(340, 448, 20, C_DIM, "celltv.txt or playlist.m3u on a USB drive and choose Import.", 0);
    hint(I_UPDOWN "Move     " I_CROSS "Select");
}

static void draw_browse(void)
{
    static int last_tab = -1, last_group = -1; int i, y0 = 96, n; char t[96]; float a;
    build_view();
    if (tab != last_tab) { last_tab = tab; last_group = gsel[tab]; content_t0 = now_t; l_group.ready = l_item.ready = l_set.ready = 0; }
    else if (gsel[tab] != last_group) { last_group = gsel[tab]; items_t0 = now_t; l_item.ready = 0; }
    ui_text(64, 34, 34, C_ACCENT, APP_NAME, 0);
    draw_list(&l_tab, 48, y0, 190, NTABS, tab, col == 0, row_tab, NULL);
    a = since(content_t0, 200);                    /* a new section fades in and rises a little */
    fx(a); y0 += (int)((1 - a) * 14);
    ui_text(tab == TAB_SETTINGS ? 286 : 278, 44, 26, C_TEXT, tabname[tab], 0);
    if (tab == TAB_SETTINGS) {
        int y = y0 + NSET * ROW + 18;
        draw_list(&l_set, 270, y0, 640, nset(), setsel, col == 1, row_set, NULL);
        ui_text(286, y, 20, C_DIM, src.type == SRC_XTREAM ? "Connected with Xtream Codes" : src.type == SRC_M3U ? "Using a playlist" : "", 0);
        if (src.type && src.url[0] == 'h') { const char *h = strstr(src.url, "://"); char b[128]; snprintf(b, sizeof b, "%.*s", h ? (int)strcspn(h + 3, "/") : 0, h ? h + 3 : ""); ui_text(286, y + 27, 20, C_DIM, strrchr(b, '@') ? strrchr(b, '@') + 1 : b, 700); }
        if (expiry[0] && atol(expiry) > 0) { time_t e = atol(expiry); struct tm *x = gmtime(&e); strftime(t, sizeof t, "Subscription ends %d %b %Y", x); ui_text(286, y + 54, 20, C_DIM, t, 0); }
        ui_text(286, 618, 18, C_DIM, APP_NAME " " APP_VERSION " is based on OpenTV and is free software (GPL v3 or later). No warranty.", 0);
        fx(1);
        hint(I_CROSS "Select     " I_CIRCLE "Back");
        return;
    }
    if (tab != TAB_FAV && cat[tab].nitems) draw_list(&l_group, 262, y0, 330, cat[tab].ngroups + 1, gsel[tab], col == 1, row_group, NULL);
    if (nview) {
        int x = tab == TAB_FAV ? 262 : 618;
        fx(a * (.3f + .7f * since(items_t0, 150)));
        draw_list(&l_item, x, y0, UI_W - 58 - x, nview, isel[tab], col == 2, row_item, opt_icons && cat[0].icons && tab != TAB_MOVIE && tab != TAB_SERIES ? icon_item : NULL);
        fx(a);
    } else {
        int lists = tab < TAB_FAV, busy = job && (job->type == JOB_LOGIN || (job->type == JOB_LOAD && (lists ? job->kind == tab : nfav && !cat[job->kind].loaded))); const char *m; char b[80];
        n = lists ? tab : 0;
        if (busy) { if (job->type == JOB_LOGIN) m = "Connecting…"; else if (job->progress) { snprintf(b, sizeof b, "Loading… %d", job->progress); m = b; } else m = "Loading…"; spinner(760, 280, 24); }
        else if (lists && loaderr[n][0]) m = loaderr[n];
        else if (!lists) m = "No favourites yet. Press " I_SQUARE "on a channel to add it.";
        else if (src.type == SRC_M3U && tab) m = "Playlists put everything under Live TV. Movies and series need an Xtream Codes login.";
        else m = cat[tab].loaded ? "Your provider lists nothing here." : "";
        i = para(760, 330, 700, 25, !busy && lists && loaderr[n][0] ? C_ERROR : C_DIM, m);
        if (lists && !busy && loaderr[n][0]) para(760, i + 10, 700, 20, C_DIM, "Press " I_CROSS "to try again, or change the login under Settings.");
    }
    fx(1);
    hint(col == 2 ? I_CROSS "Play     " I_SQUARE "Favourite     " I_L1 I_R1 "Page     " I_CIRCLE "Back"
                  : I_CROSS "Open     " I_L1 I_R1 "Page     " I_L2 I_R2 "Switch section" );
}

static void draw_episodes(void)
{
    ui_text(80, 40, 28, C_ACCENT, "Episodes", 0);
    draw_list(&l_ep, 64, 96, UI_W - 140, eps.nitems, epsel, 1, row_ep, NULL);
    hint(I_CROSS "Play     " I_L1 I_R1 "Page     " I_CIRCLE "Back");
}

static void hms(char *o, size_t n, int64_t us) { int s = us / 1000000; if (s >= 3600) snprintf(o, n, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60); else snprintf(o, n, "%d:%02d", s / 60, s % 60); }

#define STRIP 560
static void draw_play(const PlayerInfo *p, int whole)
{
    char t[320]; const char *st = p->state == PL_OPENING ? "Connecting…" : p->state == PL_ENDED ? "The end" : p->paused ? "Paused" : p->state == PL_BUFFERING ? "Loading…" : "";
    float a; int x = 64; IconView v;
    if (whole) {
        ui_offset(0, 0);
        if (p->state == PL_ERROR) { int y = para(640, 240, 860, 27, C_ERROR, p->msg); para(640, y + 18, 860, 21, C_DIM, play_kind == KIND_LIVE ? I_CROSS "Try again     " I_UPDOWN "Other channel     " I_CIRCLE "Back" : I_CROSS "Try again     " I_CIRCLE "Back"); }
        else if (st[0]) { if (p->state == PL_OPENING || p->state == PL_BUFFERING) spinner(640, 260, 28); para(640, 316, 800, 25, C_DIM, st); }
        else para(640, 300, 800, 28, C_DIM, "Sound only");
        ui_offset(0, (int)((1 - scr_a) * (UI_H - STRIP)));
    }
    ui_alpha(1);
    ui_fill(0, STRIP, UI_W, UI_H - STRIP, C_SURFACE); ui_fill(0, STRIP, UI_W, 2, C_ACCDIM);
    a = since(play_t0, 220); ui_alpha(a);          /* a new channel's name fades in */
    icons_view(&play.icon, 1, 1, &v);
    if (opt_icons && v.known) { draw_icon(x, STRIP + 21, &v); x += ICON_W + 16; }
    ui_text(x, STRIP + 20, 30, C_TEXT, play.name, 964 - x);
    ui_alpha(1);
    ui_text(UI_W - 64 - ui_text_w(22, st), STRIP + 26, 22, C_ACCENT, st, 0);
    if (now_t < notice_until) ui_text(64, STRIP + 64, 20, C_TEXT, notice, UI_W - 128);
    else if (stats) {
        snprintf(t, sizeof t, "%s  |  %s  |  %.1f fps  |  shown %d, skipped %d  |  buffer %d kB, sound %d ms", p->video[0] ? p->video : "no picture", p->audio[0] ? p->audio : "no sound", p->fps, p->shown, p->dropped, p->vq, p->aq);
        ui_text(64, STRIP + 64, 19, C_DIM, t, UI_W - 128);
    } else if (play_kind == KIND_LIVE) ui_text(64, STRIP + 64, 21, C_DIM, epg, UI_W - 128);
    if (play_kind != KIND_LIVE && p->dur > 0) {
        char e[32], b[32]; int w = UI_W - 128 - 220;
        hms(e, sizeof e, p->pos); hms(b, sizeof b, p->dur);
        ui_text(64, STRIP + 94, 20, C_TEXT, e, 0); ui_text(UI_W - 64 - ui_text_w(20, b), STRIP + 94, 20, C_DIM, b, 0);
        ui_round(174, STRIP + 100, w, 8, 4, C_LINE);
        w = (int)(w * (double)p->pos / p->dur); if (w > 8) ui_round(174, STRIP + 100, w > UI_W - 348 ? UI_W - 348 : w, 8, 4, C_ACCENT);
    }
    if (p->state == PL_ERROR) return;               /* the buttons are explained above already */
    if (play_kind == KIND_LIVE) ui_text(64, STRIP + 124, 18, C_DIM, I_UPDOWN "Channel     " I_SQUARE "Favourite     " I_SELECT "Details     " I_TRI "Hide     " I_CIRCLE "Back", 0);
    else { snprintf(t, sizeof t, I_CROSS "%s     " I_LEFTRIGHT "Skip     " I_L1 I_R1 "5 min     " I_SELECT "Details     " I_TRI "Hide     " I_CIRCLE "Back", p->paused ? "Play" : p->state == PL_ENDED ? "Close" : "Pause"); ui_text(64, STRIP + 124, 18, C_DIM, t, 0); }
}

static int video_on_screen;
static float bar_v;                             /* 0 = the bar is away, 1 = fully there */
int app_overlay(int *y0, int *dy)
{
    if (scr != SCR_PLAY || !video_on_screen) return 2;
    if (bar_v <= 0) return 0;
    *y0 = STRIP; *dy = (int)((1 - bar_v * bar_v * (3 - 2 * bar_v)) * (UI_H - STRIP));
    return UI_H - STRIP - *dy > 1 ? 1 : 0;
}

/* how long drawing takes on this console, for the log and to slow the animations down if needed */
static struct { double sum; float avg, max; int n; } cost;

int app_draw(uint32_t *pix)
{
    static int64_t tick, last, tidied; static int was, fresh, drawn_scr = -1; PlayerInfo p; int64_t t = now_us(), t2; float f;
    int bar = 0;
    now_t = t;
    dt = last ? (t - last) / 1e6f : 0; last = t;
    if (dt > .05f) dt = .05f;
    job_poll(); update_poll();
    if (icons_poll(opt_icons)) fresh = 1;
    if (t - tidied > 1000000) { http_tidy(0); tidied = t; }
    if (scr == SCR_PLAY) {
        int v; float to;
        player_info(&p);
        v = p.shown > 0 && p.state != PL_ERROR && p.state != PL_OPENING;
        if (p.state != last_state || v != video_on_screen) {
            if (p.state == PL_BUFFERING && last_state != PL_BUFFERING) buffering_since = t;
            if (v && !video_on_screen) { bar_v = 1; if (!bar_off) bar_show(); }        /* five seconds from the first picture */
            last_state = p.state; video_on_screen = v; dirty = 1;
        }
        if (p.state == PL_PLAYING && play_kind != KIND_LIVE && t - last_save > 60000000) res_save();
        bar = bar_wanted(t); to = bar;
        if (bar && bar_v <= 0) dirty = 1;           /* it may show old contents */
        if (!opt_anim) bar_v = to;
        else if (bar_v < to) { bar_v += dt / .22f; if (bar_v > 1) bar_v = 1; }
        else if (bar_v > to) { bar_v -= dt / .25f; if (bar_v < 0) bar_v = 0; }
        if (t - tick > 500000 && (bar || !v)) dirty = 1;
        if (v && !bar) { was = t < notice_until; if (!dirty || bar_v <= 0) dirty = moving = fading = fresh = 0; }        /* nothing of it can be seen */
    } else if (video_on_screen) { video_on_screen = 0; dirty = 1; }
    if (job && scr != SCR_PLAY && t - tick > 300000) dirty = 1;
    if ((t < notice_until) != was) { was = t < notice_until; notice_t0 = t; dirty = 1; }
    if (moving && t - tick > (cost.avg > 11 ? 30000 : 0)) dirty = 1;       /* a slow console gets half as many steps */
    if ((spinning || fading || fresh) && t - tick > 32000) dirty = 1;
    if (!dirty) return 0;
    dirty = moving = spinning = fading = fresh = 0; tick = t;
    if (scr != drawn_scr) {
        scr_dir = scr == SCR_EPISODES ? 1 : drawn_scr == SCR_EPISODES && scr == SCR_BROWSE ? -1 : 0;
        l_ep.ready = 0; drawn_scr = scr; scr_t0 = t;
    }
    ui_target(pix); ui_noclip(); ui_alpha(1); ui_offset(0, 0);
    scr_a = since(scr_t0, 240);
    if (scr != SCR_PLAY || !video_on_screen) ui_fill(0, 0, UI_W, UI_H, C_BG);
    fx(1);
    if (scr == SCR_SETUP) draw_setup();
    else if (scr == SCR_BROWSE) draw_browse();
    else if (scr == SCR_EPISODES) draw_episodes();
    else { ui_offset(0, 0); draw_play(&p, !video_on_screen); }
    t2 = now_us(); f = (t2 - t) / 1000.f;
    cost.sum += f; cost.n++; cost.avg += (f - cost.avg) * .1f;
    if (f > cost.max && cost.n > 30) cost.max = f;      /* the first ones load letters */
    if (cost.n == 300) LOG("drawing takes %.1f ms on average, %.1f ms at most", cost.sum / cost.n, cost.max);
    return 1;
}

void app_init(void)
{
    ui_init(); load_lists();
    if (read_config(path("source.txt"), &src)) source_changed(); else { memset(&src, 0, sizeof src); scr = SCR_SETUP; }
    up_due = now_us() + 3000000;
}

void app_shutdown(void)
{
    int i; Job *j;
    if (scr == SCR_PLAY) stop_play();
    job_drop(); update_stop(); icons_stop();
    /* a thread can be stuck looking up a name: that is not worth waiting for */
    for (i = 0; i < 200 && (j = given_up); ) if (j->done) { given_up = j->next; thread_join(j->t); job_free(j); } else { sleep_us(10000); i++; }
    http_tidy(1);
    if (cost.n) LOG("drawing: %d times, %.1f ms on average, %.1f ms at most", cost.n, cost.sum / cost.n, cost.max);
}
