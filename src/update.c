/*
 * This file is part of CellTV, a PlayStation 3 IPTV player based on OpenTV
 * (https://github.com/opentvproject/opentv, Copyright (C) 2026 The OpenTV Contributors).
 * Licensed under the GNU General Public License v3.0 or later.
 */
/* Updates from the project's GitHub releases. Each release carries two files for this:
 *   update.txt   version=, size=, sha256= and notes=
 *   EBOOT.BIN    the program itself, the same file as inside the .pkg
 * Everything comes over https with a checked certificate. The new program is written next to the old
 * one and only takes its place after its checksum was right on the disk; the old one is kept as
 * EBOOT.OLD. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "mbedtls/sha256.h"
#include "celltv.h"

#ifndef UPDATE_REPO
#define UPDATE_REPO ""             /* "owner/name" on GitHub, set in the Makefile */
#endif
#define BASE "https://github.com/" UPDATE_REPO "/releases"
#define MAX_SIZE (32 * 1024 * 1024)

static struct {
    Thread *t; volatile int done, abort, percent;
    int state, install;
    char version[24], notes[200], msg[256];
    long size; unsigned char sha[32];
} U;

static void parts(const char *v, int o[3]) { o[0] = o[1] = o[2] = 0; sscanf(v, "%d.%d.%d", &o[0], &o[1], &o[2]); }
static int is_newer(const char *a, const char *b)
{
    int x[3], y[3], i;
    parts(a, x); parts(b, y);
    for (i = 0; i < 3; i++) if (x[i] != y[i]) return x[i] > y[i];
    return 0;
}

static int hexbytes(const char *s, unsigned char *o, int n)
{
    int i; unsigned v;
    for (i = 0; i < n; i++) { if (!isxdigit((unsigned char)s[i * 2]) || !isxdigit((unsigned char)s[i * 2 + 1]) || sscanf(s + i * 2, "%2x", &v) != 1) return -1; o[i] = v; }
    return isxdigit((unsigned char)s[n * 2]) ? -1 : 0;
}

static void check(void)
{
    char buf[2048], err[200], *l, *save = NULL; int n = 0, r = 0, sum = 0, status;
    Http *h;
    U.version[0] = U.notes[0] = 0; U.size = 0;
    h = http_open(BASE "/latest/download/update.txt", NULL, 0, 0, HTTP_STRICT, &U.abort, &status, err, sizeof err);
    if (!h) {
        U.state = UP_FAILED;
        snprintf(U.msg, sizeof U.msg, "Could not check for updates. %s", status == 404 ? "No release has been published yet." : err);
        return;
    }
    while (n < (int)sizeof buf - 1 && (r = http_read(h, buf + n, sizeof buf - 1 - n)) > 0) n += r;
    http_close(h);
    buf[n] = 0;
    for (l = strtok_r(buf, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(l, "version=", 8)) snprintf(U.version, sizeof U.version, "%.20s", l + 8);
        else if (!strncmp(l, "size=", 5)) U.size = atol(l + 5);
        else if (!strncmp(l, "sha256=", 7)) sum = !hexbytes(l + 7, U.sha, 32);
        else if (!strncmp(l, "notes=", 6)) snprintf(U.notes, sizeof U.notes, "%.190s", l + 6);
    }
    /* the version becomes part of an address, so only digits and dots */
    if (r < 0 || !sum || U.size < 100000 || U.size > MAX_SIZE || !U.version[0] || U.version[strspn(U.version, "0123456789.")]) {
        U.state = UP_FAILED; snprintf(U.msg, sizeof U.msg, "The update information is incomplete. Try again later.");
        return;
    }
    U.state = is_newer(U.version, APP_VERSION) ? UP_AVAILABLE : UP_CURRENT;
    LOG("update: newest is %s, this is %s", U.version, APP_VERSION);
}

static int file_ok(const char *path)
{
    mbedtls_sha256_context c; unsigned char *b = malloc(65536), got[32]; size_t n; long total = 0; int ok;
    FILE *f = fopen(path, "rb");
    if (!f || !b) { if (f) fclose(f); free(b); return 0; }
    mbedtls_sha256_init(&c); mbedtls_sha256_starts_ret(&c, 0);
    ok = 1;
    while ((n = fread(b, 1, 65536, f)) > 0) { if (!total && (n < 4 || memcmp(b, "SCE\0", 4))) ok = 0; mbedtls_sha256_update_ret(&c, b, n); total += n; }
    mbedtls_sha256_finish_ret(&c, got); mbedtls_sha256_free(&c);
    fclose(f); free(b);
    return ok && total == U.size && !memcmp(got, U.sha, 32);
}

static void install(void)
{
    char url[256], err[200], now[300], new_[300], old[300]; unsigned char *b = malloc(65536);
    long total = 0; int r = -1, bad; Http *h; FILE *f;
    snprintf(now, sizeof now, "%sEBOOT.BIN", plat_data_dir);
    snprintf(new_, sizeof new_, "%sEBOOT.NEW", plat_data_dir);
    snprintf(old, sizeof old, "%sEBOOT.OLD", plat_data_dir);
    U.state = UP_FAILED;
    if (!b) { snprintf(U.msg, sizeof U.msg, "Out of memory."); return; }
    snprintf(url, sizeof url, BASE "/download/v%s/EBOOT.BIN", U.version);
    h = http_open(url, NULL, 0, 0, HTTP_STRICT, &U.abort, NULL, err, sizeof err);
    if (!h) { snprintf(U.msg, sizeof U.msg, "The update could not be downloaded. %s", err); free(b); return; }
    f = fopen(new_, "wb");
    if (!f) { snprintf(U.msg, sizeof U.msg, "The update could not be saved."); http_close(h); free(b); return; }
    while (total <= U.size && (r = http_read(h, b, 65536)) > 0) {
        if (fwrite(b, 1, r, f) != (size_t)r) { r = -2; break; }
        total += r; U.percent = (int)(total * 100LL / U.size);
    }
    http_close(h); free(b);
    bad = fclose(f) != 0;
    if (r == -2 || bad) { remove(new_); snprintf(U.msg, sizeof U.msg, "The update could not be saved. Is the hard drive full?"); return; }
    if (r < 0) { remove(new_); snprintf(U.msg, sizeof U.msg, "The connection was lost during the download. CellTV was not changed."); return; }
    if (!file_ok(new_)) { remove(new_); snprintf(U.msg, sizeof U.msg, "The download was damaged. CellTV was not changed."); LOG("update: wrong checksum, %ld of %ld bytes", total, U.size); return; }
    remove(old);
    if (rename(now, old)) { remove(new_); snprintf(U.msg, sizeof U.msg, "The update could not be installed. CellTV was not changed."); return; }
    if (rename(new_, now)) { rename(old, now); remove(new_); snprintf(U.msg, sizeof U.msg, "The update could not be installed. CellTV was not changed."); return; }
    LOG("update: %s installed", U.version);
    U.state = UP_DONE;
}

static void run(void *a) { if (U.install) install(); else check(); U.done = 1; }

static void start(int inst)
{
    if (U.t || U.state == UP_DONE) return;
    U.done = U.abort = U.percent = 0; U.install = inst; U.msg[0] = 0;
    U.state = UP_CHECKING;                          /* replaced by the thread; see update_info */
    U.t = thread_start(run, NULL, 0, "update");
    if (!U.t) { U.state = UP_FAILED; snprintf(U.msg, sizeof U.msg, "Could not start the update."); }
}
void update_check(void)
{
    if (!UPDATE_REPO[0]) { U.state = UP_FAILED; snprintf(U.msg, sizeof U.msg, "This copy of CellTV was built without an update address."); return; }
    start(0);
}
void update_install(void) { if (U.state == UP_AVAILABLE) start(1); }
void update_stop(void)
{
    int i;
    U.abort = 1;
    for (i = 0; U.t && !U.done && i < 200; i++) sleep_us(10000);       /* it can be stuck looking up a name */
    if (U.t && U.done) { thread_join(U.t); U.t = NULL; }
}

void update_info(UpdateInfo *i)
{
    memset(i, 0, sizeof *i);
    if (U.t && U.done) { thread_join(U.t); U.t = NULL; }
    i->state = U.t ? (U.install ? UP_LOADING : UP_CHECKING) : U.state;
    i->percent = U.percent;
    if (!U.t || U.install) { memcpy(i->version, U.version, sizeof i->version); memcpy(i->notes, U.notes, sizeof i->notes); }
    if (!U.t) memcpy(i->msg, U.msg, sizeof i->msg);
}
