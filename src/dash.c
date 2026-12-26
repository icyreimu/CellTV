/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* DASH. It sends the same pieces of MP4 as HLS does and only lists them in another way: an XML file says how
 * the pieces are named and how long each one is. This reads that file, picks one picture and one sound, and
 * writes the two HLS playlists that mean the same; FFmpeg's HLS reader does the rest. For a live channel it
 * asks for the playlists again and again, and each time the new pieces are added at the end. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include "celltv.h"

#define ADDR     4096
#define BIGGEST  (4 * 1024 * 1024)
#define PERIODS  64
#define KEEP     24                    /* how many pieces a live playlist holds */
#define MOST     20000                 /* and one of a film */
#define NEVER    INT64_MAX
#define SECOND   1000000LL
#define DAY      86400
enum { VIDEO, AUDIO };

/* What applies at one level of the file; each level starts with what the one above it says. */
typedef struct {
    char base[ADDR], media[1024], init[1024], id[128], mime[64], codecs[96];
    int64_t scale, dur, zero, first;   /* in units of 1/scale seconds; first: number of the first piece */
    long bandwidth; int height, kind, locked, based, set;
    const char *line, *list;           /* where <SegmentTimeline> or <SegmentList> begins */
    int pattern, single;
} Level;
typedef struct { int64_t start, dur; Level *pick[2]; } Period;

typedef struct { int64_t start, dur; int period; char *url, *init; } Piece;
typedef struct { Piece *p; int n, room; int64_t seq, last; } Track;        /* last: where the newest piece begins */

struct Dash {
    char url[ADDR], origin[ADDR]; const char *headers; volatile int *abort_flag;
    char *doc; int live, fails, locked, video_other; int64_t fetched, every, ahead;     /* ahead: the server's clock minus ours */
    int64_t born, total, delay;        /* availabilityStartTime, length, suggestedPresentationDelay */
    Track t[2];
};

/* ---- XML ---- */
typedef struct { const char *p, *attr, *end; char name[32]; int opens, closes; } Tag;

/* Finds the next tag. Afterwards t->p is behind it. */
static int next_tag(Tag *t)
{
    const char *p = t->p, *n; size_t k; char quote = 0;
    for (;;) {
        p = strchr(p, '<'); if (!p) return 0;
        if (!strncmp(p, "<!--", 4)) { p = strstr(p, "-->"); if (!p) return 0; }
        else if (!strncmp(p, "<![CDATA[", 9)) { p = strstr(p, "]]>"); if (!p) return 0; }
        else if (p[1] == '?' || p[1] == '!') p++;
        else break;
    }
    p++; t->opens = *p != '/'; t->closes = !t->opens; p += t->closes;
    n = p; k = strcspn(p, " \t\r\n/>"); p += k;
    { const char *c = memchr(n, ':', k); if (c) { k -= c + 1 - n; n = c + 1; } }
    if (k >= sizeof t->name) k = sizeof t->name - 1;
    memcpy(t->name, n, k); t->name[k] = 0;
    t->attr = p;
    for (; *p && (quote || *p != '>'); p++) { if (quote) { if (*p == quote) quote = 0; } else if (*p == '"' || *p == '\'') quote = *p; }
    if (!*p) return 0;
    t->end = p; t->p = p + 1;
    if (t->opens && p > t->attr && p[-1] == '/') t->closes = 1;
    return 1;
}

/* Copies text and replaces &amp; and the like. */
static void plain(char *o, size_t osz, const char *s, size_t n)
{
    static const struct { const char *name; char c; } e[] = { { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
    size_t k = 0, i; const char *end = s + n;
    while (s < end && k < osz - 1) {
        if (*s == '&') {
            for (i = 0; i < 5; i++) if ((size_t)(end - s) >= strlen(e[i].name) && !strncmp(s, e[i].name, strlen(e[i].name))) break;
            if (i < 5) { o[k++] = e[i].c; s += strlen(e[i].name); continue; }
            if (s + 2 < end && s[1] == '#') {
                char *q; long c = s[2] == 'x' ? strtol(s + 3, &q, 16) : strtol(s + 2, &q, 10);
                if (*q == ';' && q < end && c > 0 && c < 128) { o[k++] = c; s = q + 1; continue; }
            }
        }
        o[k++] = *s++;
    }
    o[k] = 0;
}

static int attr(const Tag *t, const char *name, char *o, size_t osz)
{
    const char *p = t->attr; size_t n = strlen(name);
    while (p < t->end) {
        const char *a, *v; size_t k; char q;
        while (p < t->end && (isspace((unsigned char)*p) || *p == '/')) p++;
        a = p; while (p < t->end && *p != '=' && !isspace((unsigned char)*p)) p++;
        k = p - a;
        while (p < t->end && isspace((unsigned char)*p)) p++;
        if (p >= t->end || *p != '=') { if (!k) break; continue; }
        p++; while (p < t->end && isspace((unsigned char)*p)) p++;
        if (p >= t->end || (*p != '"' && *p != '\'')) break;
        q = *p++; v = p; while (p < t->end && *p != q) p++;
        if (k == n && !strncmp(a, name, n)) { plain(o, osz, v, p - v); return 1; }
        p++;
    }
    return 0;
}
static int64_t number(const Tag *t, const char *name, int64_t none) { char v[40]; return attr(t, name, v, sizeof v) && (isdigit((unsigned char)v[0]) || v[0] == '-') ? strtoll(v, NULL, 10) : none; }

/* PT1H2M3.5S, in microseconds */
static int64_t duration(const Tag *t, const char *name, int64_t none)
{
    char v[64], *p = v; double s = 0; int clock = 0;
    if (!attr(t, name, v, sizeof v) || *p++ != 'P') return none;
    while (*p) {
        char *q; double x;
        if (*p == 'T') { clock = 1; p++; continue; }
        x = strtod(p, &q); if (q == p) return none;
        switch (*q) {
        case 'Y': s += x * 365 * 86400; break;
        case 'M': s += x * (clock ? 60 : 30 * 86400); break;
        case 'W': s += x * 7 * 86400; break;
        case 'D': s += x * 86400; break;
        case 'H': s += x * 3600; break;
        case 'S': s += x; break;
        default: return none;
        }
        p = q + 1;
    }
    return s >= 0 && s < 1e12 ? (int64_t)(s * 1e6 + .5) : none;
}

/* 2026-10-19T16:43:31.618Z, in microseconds since 1970 */
static int64_t date(const Tag *t, const char *name)
{
    char v[64], *p; int y, mo, d, h = 0, mi = 0, n = 0, zh, zm; double s = 0; int64_t r;
    if (!attr(t, name, v, sizeof v) || sscanf(v, "%d-%d-%dT%d:%d%n", &y, &mo, &d, &h, &mi, &n) < 5) return 0;
    p = v + n; if (*p == ':') s = strtod(p + 1, &p);
    r = (days_of(y, mo, d) * 86400 + h * 3600 + mi * 60) * SECOND + (int64_t)(s * 1e6 + .5);
    if ((*p == '+' || *p == '-') && sscanf(p + 1, "%d:%d", &zh, &zm) == 2) r -= (*p == '+' ? 1 : -1) * (zh * 3600 + zm * 60) * SECOND;
    return r;
}

/* ---- names and times ---- */
static int64_t micro(int64_t t, int64_t scale) { return t / scale * SECOND + t % scale * SECOND / scale; }

/* Fills in a pattern such as video-$RepresentationID$-$Number%05d$.mp4 */
static void name_of(char *o, size_t osz, const char *s, const Level *l, int64_t num, int64_t time)
{
    size_t k = 0;
    while (*s && k < osz - 1) {
        const char *e = *s == '$' ? strchr(s + 1, '$') : NULL, *w; size_t n; int width = 0; int64_t v = 0;
        if (!e) { o[k++] = *s++; continue; }
        n = strcspn(s + 1, "%$"); w = s + 1 + n;
        if (*w == '%') width = atoi(w + 1);
        if (width < 0 || width > 32) width = 0;
        if (e == s + 1) o[k++] = '$';
        else if (n == 16 && !strncmp(s + 1, "RepresentationID", n)) k += snprintf(o + k, osz - k, "%s", l->id);
        else {
            if (n == 6 && !strncmp(s + 1, "Number", n)) v = num;
            else if (n == 4 && !strncmp(s + 1, "Time", n)) v = time;
            else if (n == 9 && !strncmp(s + 1, "Bandwidth", n)) v = l->bandwidth;
            else { o[k++] = *s++; continue; }
            k += snprintf(o + k, osz - k, "%0*lld", width, (long long)v);
        }
        if (k > osz - 1) k = osz - 1;
        s = e + 1;
    }
    o[k] = 0;
}

/* The whole address, safe to write into a playlist */
static char *address(const Level *l, const char *pattern, int64_t num, int64_t time)
{
    char a[ADDR], b[ADDR], *o; size_t i, k = 0;
    name_of(a, sizeof a, pattern, l, num, time);
    if (a[0]) url_resolve(b, sizeof b, l->base, a); else snprintf(b, sizeof b, "%s", l->base);
    o = malloc(strlen(b) * 3 + 1); if (!o) return NULL;
    for (i = 0; b[i]; i++) if ((unsigned char)b[i] <= ' ' || b[i] == '"') k += sprintf(o + k, "%%%02X", (unsigned char)b[i]); else o[k++] = b[i];
    o[k] = 0;
    return o;
}

/* ---- the pieces ---- */
static void drop(Track *t, int n)
{
    int i;
    if (n <= 0) return;
    for (i = 0; i < n; i++) { free(t->p[i].url); free(t->p[i].init); }
    memmove(t->p, t->p + n, (t->n - n) * sizeof *t->p); t->n -= n; t->seq += n;
}

/* Adds a piece if it is newer than all that are there. */
static void add(Dash *d, Track *t, const Level *l, int period, int64_t start, int64_t dur, const char *media, int64_t num, int64_t time)
{
    Piece *p;
    if (dur <= 0 || t->n >= MOST || (t->last != -NEVER && start <= t->last + dur / 2)) return;
    if (t->n == t->room) {
        int room = t->room ? t->room * 2 : 32;
        p = realloc(t->p, room * sizeof *p); if (!p) return;
        t->p = p; t->room = room;
    }
    p = &t->p[t->n];
    p->start = start; p->dur = dur; p->period = period;
    p->url = address(l, media, num, time); p->init = l->init[0] ? address(l, l->init, num, time) : NULL;
    if (!p->url || (l->init[0] && !p->init)) { free(p->url); free(p->init); return; }
    t->n++; t->last = start;
    if (d->live && t->n > KEEP) drop(t, t->n - KEEP);
}

/* Adds the pieces of one period that exist by now. now and all times count from availabilityStartTime. */
static void add_period(Dash *d, Track *t, const Level *l, int period, int64_t start, int64_t end, int64_t now)
{
    int64_t num = l->first;
    if (l->line) {
        Tag g = { l->line }; int64_t at = l->zero;
        while (next_tag(&g) && !strcmp(g.name, "S")) {
            int64_t len = number(&g, "d", 0), more = number(&g, "r", 0), stop = NEVER;
            at = number(&g, "t", at);
            if (!g.opens || len <= 0 || len > l->scale * DAY) continue;
            if (more < 0) {                    /* until the next one, or for as long as there is time */
                Tag n = g; int64_t last = d->live && now < end ? now : end;
                stop = next_tag(&n) && !strcmp(n.name, "S") && n.opens ? number(&n, "t", at + len) : last == NEVER ? at + len : l->zero + (last - start) / SECOND * l->scale;
                more = stop > at ? (stop - at) / len : 0;
            }
            /* a live playlist holds only the last ones anyway */
            if (d->live && more > KEEP) { at += (more - KEEP) * len; num += more - KEEP; more = KEEP; }
            for (; more >= 0 && at < stop && t->n < MOST; more--, at += len, num++) {
                int64_t s = start + micro(at - l->zero, l->scale);
                if (s >= end) break;
                add(d, t, l, period, s, micro(len, l->scale), l->media, num, at);
            }
        }
    } else if (l->list) {
        Tag g = { l->list }; int64_t k = 0;
        while (next_tag(&g) && strcmp(g.name, "SegmentList")) {
            char media[1024];
            if (strcmp(g.name, "SegmentURL") || !g.opens) continue;
            if (attr(&g, "media", media, sizeof media)) add(d, t, l, period, start + micro(k * l->dur, l->scale), micro(l->dur, l->scale), media, num + k, k * l->dur);
            k++;
        }
    } else if (l->pattern && l->dur > 0 && l->dur <= l->scale * DAY) {
        int64_t len = micro(l->dur, l->scale), k = 0, n, last = end;
        if (d->live) {
            /* the server's clock and ours never agree fully, and many servers are a bit late */
            int64_t late = d->delay - 3 * len;
            if (late < 2 * SECOND) late = 2 * SECOND;
            if (now - late < last) last = now - late;
        }
        if (last == NEVER || last <= start || len <= 0) return;
        n = (last - start) / len; if (!d->live && (last - start) % len > len / 20) n++;
        if (n > MOST && !d->live) n = MOST;
        if (d->live && n > KEEP) k = n - KEEP;
        for (; k < n; k++) add(d, t, l, period, start + micro(k * l->dur, l->scale), len, l->media, num + k, k * l->dur + l->zero);
    } else if (!d->live) add(d, t, l, period, start, end == NEVER ? 3600 * SECOND : end - start, "", 0, 0);       /* one big file */
}

/* ---- the file ---- */
static void segment_attrs(const Tag *t, Level *l)
{
    int64_t s;
    attr(t, "media", l->media, sizeof l->media); attr(t, "initialization", l->init, sizeof l->init);
    s = number(t, "timescale", l->scale); if (s > 0 && s <= 1000000000) l->scale = s;
    l->dur = number(t, "duration", l->dur);
    l->zero = number(t, "presentationTimeOffset", l->zero); l->first = number(t, "startNumber", l->first);
}
static void media_attrs(const Tag *t, Level *l)
{
    char v[32];
    attr(t, "mimeType", l->mime, sizeof l->mime); attr(t, "codecs", l->codecs, sizeof l->codecs);
    l->height = number(t, "height", l->height);
    if (attr(t, "contentType", v, sizeof v)) l->kind = !strcmp(v, "video") ? VIDEO : !strcmp(v, "audio") ? AUDIO : -1;
    if (!strncmp(l->mime, "video/", 6)) l->kind = VIDEO; else if (!strncmp(l->mime, "audio/", 6)) l->kind = AUDIO; else if (l->mime[0]) l->kind = -1;
}

/* Is this version one that can be played, and better than the one picked so far? */
static void consider(Dash *d, Period *p, const Level *l)
{
    const char *c = l->codecs; Level **pick;
    if ((l->kind != VIDEO && l->kind != AUDIO) || strstr(l->mime, "webm") || (!l->media[0] && !l->list && d->live)) return;
    if (l->locked) { d->locked = 1; return; }
    if (l->kind == VIDEO && ((c[0] && strncmp(c, "avc", 3)) || l->height > 1088)) { d->video_other = 1; return; }
    if (l->kind == AUDIO && c[0] && strncmp(c, "mp4a", 4) && strncmp(c, "ac-3", 4) && strncmp(c, "ec-3", 4)) return;
    pick = &p->pick[l->kind];
    /* the best picture; of the sounds, the best one of the first language */
    if (*pick && ((l->kind == AUDIO && (*pick)->set != l->set) || (*pick)->bandwidth >= l->bandwidth)) return;
    if (!*pick) *pick = malloc(sizeof **pick);
    if (*pick) **pick = *l;
}

/* Goes through the file and adds the pieces that are new. */
static void read_doc(Dash *d)
{
    Tag t = { d->doc }; Level *l = calloc(4, sizeof *l); Period *p = calloc(PERIODS, sizeof *p);
    int lv = 0, np = 0, sets = 0, i, k; int64_t now = 0, published = 0;
    d->locked = d->video_other = 0;
    if (l && p) {
        l[0].scale = l[0].first = 1; l[0].kind = -1; snprintf(l[0].base, ADDR, "%s", d->url);
        while (next_tag(&t)) {
            const char *n = t.name; Level *at = &l[lv]; char v[ADDR];
            if (t.opens) {
                if (!strcmp(n, "MPD")) {
                    d->live = attr(&t, "type", v, sizeof v) && !strcmp(v, "dynamic");
                    d->born = date(&t, "availabilityStartTime"); published = date(&t, "publishTime");
                    d->total = duration(&t, "mediaPresentationDuration", NEVER); d->delay = duration(&t, "suggestedPresentationDelay", 0);
                    d->every = duration(&t, "minimumUpdatePeriod", 60 * SECOND);
                } else if (!strcmp(n, "Period")) {
                    /* for a live channel with very many, the last ones count */
                    if (np == PERIODS) { free(p[0].pick[0]); free(p[0].pick[1]); memmove(p, p + 1, --np * sizeof *p); }
                    memset(&p[np], 0, sizeof *p);
                    p[np].dur = duration(&t, "duration", NEVER);
                    p[np].start = duration(&t, "start", !np ? 0 : p[np - 1].dur == NEVER ? p[np - 1].start : p[np - 1].start + p[np - 1].dur);
                    np++; l[1] = l[0]; l[1].based = 0; lv = 1;
                } else if (!strcmp(n, "AdaptationSet") && lv == 1) { l[2] = l[1]; l[2].based = 0; l[2].set = ++sets; media_attrs(&t, &l[2]); lv = 2; }
                else if (!strcmp(n, "Representation") && lv == 2) {
                    l[3] = l[2]; l[3].based = 0; media_attrs(&t, &l[3]);
                    attr(&t, "id", l[3].id, sizeof l[3].id); l[3].bandwidth = number(&t, "bandwidth", 0); lv = 3;
                } else if (!strcmp(n, "ContentProtection")) at->locked = 1;
                else if ((!strcmp(n, "BaseURL") || !strcmp(n, "Location")) && !t.closes) {
                    char *w = v; size_t len = strcspn(t.p, "<");
                    plain(v, sizeof v, t.p, len);
                    while (isspace((unsigned char)*w)) w++;
                    len = strlen(w); while (len && isspace((unsigned char)w[len - 1])) w[--len] = 0;
                    if (len && n[0] == 'L') { char u[ADDR]; url_resolve(u, sizeof u, d->url, w); snprintf(d->url, sizeof d->url, "%s", u); }
                    else if (len && !at->based) { char *u = strdup(at->base); if (u) url_resolve(at->base, ADDR, u, w); free(u); at->based = 1; }
                } else if (!strcmp(n, "SegmentTemplate")) { at->pattern = 1; segment_attrs(&t, at); }
                else if (!strcmp(n, "SegmentTimeline")) at->line = t.closes ? NULL : t.p;
                else if (!strcmp(n, "SegmentList")) { segment_attrs(&t, at); at->list = t.closes ? NULL : t.p; }
                else if (!strcmp(n, "Initialization")) attr(&t, "sourceURL", at->init, sizeof at->init);
            }
            if (t.closes) {
                if (!strcmp(n, "Representation") && lv == 3) { if (np) consider(d, &p[np - 1], &l[3]); lv = 2; }
                else if (!strcmp(n, "AdaptationSet") && lv == 2) lv = 1;
                else if (!strcmp(n, "Period")) lv = 0;
            }
        }
        /* the time on the server: what it said with its answer, but at least when it wrote the file */
        if (d->ahead == -NEVER && !published) d->ahead = (int64_t)time(NULL) * SECOND - now_us();
        if (published && published - now_us() > d->ahead) d->ahead = published - now_us();
        now = now_us() + d->ahead - d->born;
        for (i = 0; i < np; i++) {
            int64_t end = p[i].dur == NEVER ? NEVER : p[i].start + p[i].dur;
            if (i + 1 < np && p[i + 1].start < end) end = p[i + 1].start;
            if (end == NEVER && !d->live) end = d->total;
            for (k = 0; k < 2; k++) if (p[i].pick[k]) add_period(d, &d->t[k], p[i].pick[k], (int)(p[i].start / SECOND), p[i].start, end, now);
        }
    }
    if (p) for (i = 0; i < np; i++) { free(p[i].pick[0]); free(p[i].pick[1]); }
    free(p); free(l);
}

/* Reads the file from h, closes h. Returns 0 if that worked. */
static int fetch(Dash *d, Http *h)
{
    char *b = NULL, *x; int n = 0, room = 0, r = 1; int64_t clock = http_time(h);
    while (r > 0 && n < BIGGEST) {
        if (room - n < 2) { room = room ? room * 2 : 32768; x = realloc(b, room); if (!x) { r = -1; break; } b = x; }
        r = http_read(h, b + n, room - n - 1); if (r > 0) n += r;
    }
    snprintf(d->url, sizeof d->url, "%s", http_url(h));
    http_close(h);
    if (r || !b) { free(b); return -1; }
    b[n] = 0;
    if (strlen(b) != (size_t)n || !strstr(b, "MPD")) { free(b); return -1; }
    free(d->doc); d->doc = b;
    if (clock && clock - now_us() > d->ahead) d->ahead = clock - now_us();
    d->fetched = now_us();
    return 0;
}

/* Brings the list of pieces up to date. Returns -1 if the server has not answered several times. */
static int refresh(Dash *d)
{
    int timeline = strstr(d->doc, "SegmentTimeline") != NULL; int64_t wait = d->every;
    if (!d->live) return 0;
    if (timeline) { if (wait > 5 * SECOND) wait = 5 * SECOND; if (wait < 1500000) wait = 1500000; }
    else if (wait < 10 * SECOND) wait = 10 * SECOND;       /* the clock says which pieces there are */
    if (now_us() - d->fetched >= wait) {
        char err[200]; Http *h = http_open(d->url, d->headers, 0, 0, HTTP_KEEP, d->abort_flag, NULL, err, sizeof err);
        /* the address that this one led to can expire */
        if (!h && strcmp(d->url, d->origin)) h = http_open(d->origin, d->headers, 0, 0, HTTP_KEEP, d->abort_flag, NULL, err, sizeof err);
        if (h && !fetch(d, h)) d->fails = 0;
        else if (++d->fails > 3) { if (d->fails == 4) LOG("dash: %s", h ? "the list was damaged" : err); return -1; }
        else d->fetched += SECOND;
    }
    read_doc(d);
    return 0;
}

Dash *dash_open(const char *origin, const char *headers, Http *h, volatile int *abort_flag, char *err, size_t esz)
{
    Dash *d = calloc(1, sizeof *d); int k;
    if (!d) { http_close(h); snprintf(err, esz, "Out of memory."); return NULL; }
    snprintf(d->origin, sizeof d->origin, "%s", origin); d->headers = headers; d->abort_flag = abort_flag;
    d->ahead = d->t[0].last = d->t[1].last = -NEVER;
    if (fetch(d, h)) { snprintf(err, esz, "The channel's list of pieces did not arrive whole."); goto fail; }
    read_doc(d);
    if (!d->t[VIDEO].n && (d->locked || d->video_other)) {
        snprintf(err, esz, d->locked ? "This channel is copy-protected (DRM), so CellTV cannot play it." : "This channel's video is in a format that the PS3 cannot decode.");
        goto fail;
    }
    if (!d->t[VIDEO].n && !d->t[AUDIO].n) { snprintf(err, esz, "This channel is sent in a form of DASH that CellTV does not know."); goto fail; }
    /* picture and sound begin with the same piece */
    if (d->live && d->t[VIDEO].n && d->t[AUDIO].n) {
        int64_t end[2];
        for (k = 0; k < 2; k++) end[k] = d->t[k].last + d->t[k].p[d->t[k].n - 1].dur;
        for (k = 0; k < 2; k++) {
            Track *t = &d->t[k];
            while (t->n > 1 && t->p[t->n - 1].start + t->p[t->n - 1].dur / 2 > end[!k]) { t->n--; free(t->p[t->n].url); free(t->p[t->n].init); t->last = t->p[t->n - 1].start; }
        }
    }
    LOG("dash: %s, %d pieces of picture, %d of sound", d->live ? "live" : "a film", d->t[VIDEO].n, d->t[AUDIO].n);
    return d;
fail:
    dash_close(d);
    return NULL;
}

int dash_has(const Dash *d, int sound) { return d->t[sound].n > 0; }

char *dash_list(Dash *d, int sound)
{
    Track *t = &d->t[sound]; size_t room = 256, n; char *o; int i; int64_t most = SECOND;
    if (refresh(d)) return NULL;
    for (i = 0; i < t->n; i++) { Piece *p = &t->p[i]; room += strlen(p->url) + 80 + (p->init ? strlen(p->init) : 0); if (p->dur > most) most = p->dur; }
    o = malloc(room); if (!o) return NULL;
    n = sprintf(o, "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:%lld\n#EXT-X-MEDIA-SEQUENCE:%lld\n", (long long)((most + SECOND - 1) / SECOND), (long long)t->seq);
    for (i = 0; i < t->n; i++) {
        Piece *p = &t->p[i], *b = i ? p - 1 : NULL;
        if (b && b->period != p->period) n += sprintf(o + n, "#EXT-X-DISCONTINUITY\n");
        if (p->init && (!b || !b->init || strcmp(b->init, p->init))) n += sprintf(o + n, "#EXT-X-MAP:URI=\"%s\"\n", p->init);
        n += sprintf(o + n, "#EXTINF:%lld.%06lld,\n%s\n", (long long)(p->dur / SECOND), (long long)(p->dur % SECOND), p->url);
    }
    if (!d->live) strcpy(o + n, "#EXT-X-ENDLIST\n");
    return o;
}

void dash_close(Dash *d)
{
    int k;
    if (!d) return;
    for (k = 0; k < 2; k++) { drop(&d->t[k], d->t[k].n); free(d->t[k].p); }
    free(d->doc); free(d);
}
