/* Runs the PS3 build of CellTV under qemu-ppc64 (big-endian Linux) with stand-ins for the system.
 * A test tool only. GPL-3.0-or-later. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>
#include <ucontext.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <elf.h>
#include <poll.h>
#include <stdarg.h>
#include <sched.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../test/stb_image_write.h"
typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8; typedef int32_t s32;
#define P(a) ((void *)(u64)(a))
#define W32(a,v) (*(volatile u32 *)P(a) = (u32)(v))
#define R32(a) (*(volatile u32 *)P(a))
extern u64 enter_ps3(u64 f, u64 toc, u64 r13, u64 sp, u64 a, u64 b, u64 c, u64 d);
extern void sig_entry(int, siginfo_t *, void *); extern char imp_common_code[];
static int trace; static void finish(const char *why, int rc);
#define usec usec_
static u64 usec(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ULL + t.tv_nsec / 1000; }
static u64 t0;
static void say(const char *f, ...) { va_list a; char b[600]; int n = snprintf(b, 600, "[%7.3f] ", (usec() - t0) / 1e6); va_start(a, f); n += vsnprintf(b + n, 598 - n, f, a); va_end(a); b[n++] = '\n'; write(1, b, n); }
static struct { u32 id; const char *name; } names[] = {
#include "names.h"
};
static u64 map(u64 at, u64 n) { void *p = mmap(P(at), n, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); if (p != P(at)) { say("mmap %lx failed", at); exit(9); } return at; }
/* ---- memory ---- */
static u64 low = 0x50000000, memtotal, mempeak; static void took(u64 n) { memtotal += n; if (memtotal > mempeak) mempeak = memtotal; } static u64 lowalloc(u64 n) { static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; u64 a; n = (n + 0xffff) & ~0xffffULL; pthread_mutex_lock(&m); a = low; low += n; pthread_mutex_unlock(&m); return map(a, n); }
static u64 big = 0x20000000, sbase, snext; static struct { u64 at, n; } blk[256]; static int nblk; static u32 msz[65536]; static int nm = 1;
#define USERMEM (213 * 1048576ULL)
/* ---- threads ---- */
#define STK 0x400000
typedef struct { u64 tp, r13; char name[32]; } Head;
static struct T { pthread_t t; u64 f, toc, arg; char name[32]; int used; } th[64]; static int nth = 1;
static u64 tls_at, tls_f, tls_m;
static u64 mkstack(int i, const char *name)
{ u64 b = map(0xA0000000ULL + (u64)i * STK, STK), tls = lowalloc(tls_m + 0x100); Head *h = P(b); memcpy(P(tls + 0x30), P(tls_at), tls_f); h->r13 = tls + 0x7030; snprintf(h->name, 32, "%s", name); return b; }
static u64 linux_tp(void) { register u64 r asm("r13"); u64 v; asm("mr %0,13" : "=r"(v)); (void)r; return v; }
static void *trun(void *x) { struct T *t = x; int i = t - th; u64 b = mkstack(i, t->name); Head *h = P(b); h->tp = linux_tp(); enter_ps3(t->f, t->toc, h->r13, b + STK - 0x1000, t->arg, 0, 0, 0); return 0; }
static u64 i_sysThreadCreateEx(u64 id, u64 opd, u64 arg, u64 prio, u64 ss, u64 fl, u64 nm_)
{ int i = 1; struct T *t; while (i < 62 && th[i].used) i++; if (i == 62) finish("too many threads alive", 6); t = &th[i]; nth++; t->f = R32(opd); t->toc = R32(opd + 4); t->arg = arg; snprintf(t->name, 32, "%s", nm_ ? (char *)P(nm_) : "?"); t->used = 1; *(u64 *)P(id) = i; if (trace) say("thread %d \"%s\" prio %ld stack %ld", i, t->name, prio, ss); pthread_create(&t->t, 0, trun, t); if (prio < 1000 && getenv("URGENT")) usleep(60000); /* urgent threads run at once on a PS3 */ return 0; }
#include <sys/syscall.h>
static __thread int netmem;       /* the network library holds memory for this thread */
static u64 i_netFreethreadContext(u64 t, u64 self) { netmem = 0; return 0; }
static u64 i_sysThreadExit(u64 r) { if (netmem) say("*** a thread did not give back its network memory"); syscall(SYS_exit, 0); return 0; }
static u64 cb3(u64 opd, u64 a, u64 b, u64 c, u64 d) { u64 sp; Head *h; asm("mr %0,1" : "=r"(sp)); h = P(sp & ~(u64)(STK - 1)); return enter_ps3(R32(opd), R32(opd + 4), h->r13, sp - 4096, a, b, c, d); }
static void finish(const char *why, int rc) { say("END: %s; %d threads were started; memory used %lu, at most %lu of %lu MB", why, nth - 1, memtotal >> 20, mempeak >> 20, USERMEM >> 20); _exit(rc); }
static u64 i_sysProcessExit(u64 r) { finish("program exited", (int)r); return 0; }
static u64 i_sysThreadGetId(u64 p) { *(u64 *)P(p) = 1; return 0; }
/* ---- files ---- */
static char *fp(u64 p) { static __thread char b[2][700]; static __thread int k; k ^= 1; snprintf(b[k], 700, "%s%s", getenv("PS3ROOT"), (char *)P(p)); return b[k]; }
static u64 err(void) { return 0x80010000u | (errno == ENOENT ? 6 : errno == EACCES ? 0x29 : 0x2b); }
static void st(u64 o, struct stat *s) { u8 b[52]; u32 m = s->st_mode; u64 z = s->st_size, k = 4096, t = s->st_mtime; memset(b, 0, 52); memcpy(b, &m, 4); memcpy(b + 12, &t, 8); memcpy(b + 20, &t, 8); memcpy(b + 28, &t, 8); memcpy(b + 36, &z, 8); memcpy(b + 44, &k, 8); memcpy(P(o), b, 52); }
/* ---- mutexes and queues ---- */
static pthread_mutex_t mx[1024]; static int nmx = 1;
static struct Q { pthread_mutex_t m; pthread_cond_t c; int n; } q[16]; static int nq = 1;
static void qpost(int i) { pthread_mutex_lock(&q[i].m); if (q[i].n < 64) q[i].n++; pthread_cond_signal(&q[i].c); pthread_mutex_unlock(&q[i].m); }
static u64 qwait(int i, u64 us) { struct timespec t; u64 r = 0; clock_gettime(CLOCK_REALTIME, &t); t.tv_nsec += us % 1000000 * 1000; t.tv_sec += us / 1000000 + t.tv_nsec / 1000000000; t.tv_nsec %= 1000000000; pthread_mutex_lock(&q[i].m); while (!q[i].n && !r) if (us ? pthread_cond_timedwait(&q[i].c, &q[i].m, &t) : pthread_cond_wait(&q[i].c, &q[i].m)) r = 0x8001000B; if (!r) q[i].n--; pthread_mutex_unlock(&q[i].m); return r; }

static int hp[256];      /* which block owns each megabyte of the heap area */
static u64 i_sysMMapperUnmapMemory(u64 at, u64 idp) { int k = (at - sbase) >> 20, id, i; if (k < 0 || k > 255 || !(id = hp[k])) { say("*** unmap of unknown memory"); return 0x80010002; } for (i = 0; i < 256; i++) if (hp[i] == id) hp[i] = 0; mprotect(P(at), msz[id], PROT_NONE); W32(idp, id); return 0; }
static u64 i_sysMMapperFreeMemory(u64 id) { memtotal -= msz[id]; return 0; }
static u64 i_sysMMapperAllocateMemory(u64 n, u64 fl, u64 id) { if (memtotal + n > USERMEM) { say("OUT OF MEMORY for the heap"); return 0x80010004; } took(n); if (getenv("HEAPLOG")) { u64 sp; int i; Head *h; asm("mr %0,1" : "=r"(sp)); h = P(sp & ~(u64)(STK - 1)); printf("HEAP +%lu MB total %lu thread %s:", n >> 20, (snext - sbase + n) >> 20, h->name); for (i = 0; i < 16; i++) { sp = *(u64 *)P(sp); if (sp < 0xA0000000ULL) break; printf(" %lx", *(u64 *)P(sp + 16)); } printf("\n"); } msz[nm] = n; W32(id, nm++); return 0; }
static u64 lv2(u64 n, u64 *a)
{
    struct stat s; ssize_t r; u64 t;
    switch (n) {
    case 43: sched_yield(); return 0;
    case 44: pthread_join(th[a[0]].t, 0); th[a[0]].used = 0; if (a[1]) *(u64 *)P(a[1]) = 0; return 0;
    case 100: pthread_mutex_init(&mx[nmx], 0); if (nmx > 1000) return 0x80010004; W32(a[0], nmx++); return 0;
    case 101: return a[0] && a[0] < (u64)nmx ? 0 : 0x80010005;
    case 102: if (!a[0] || a[0] >= (u64)nmx) { say("LOCK OF BAD MUTEX %lx", a[0]); return 0x80010005; } pthread_mutex_lock(&mx[a[0]]); return 0;
    case 104: if (!a[0] || a[0] >= (u64)nmx) return 0x80010005; pthread_mutex_unlock(&mx[a[0]]); return 0;
    case 128: pthread_mutex_init(&q[nq].m, 0); pthread_cond_init(&q[nq].c, 0); W32(a[0], nq++); return 0;
    case 129: return 0;
    case 130: return qwait(a[0], a[2]);
    case 133: q[a[0]].n = 0; return 0;
    case 141: usleep(a[0]); return 0;
    case 142: sleep(a[0]); return 0;
    case 145: { struct timespec x; clock_gettime(CLOCK_REALTIME, &x); *(u64 *)P(a[0]) = x.tv_sec; *(u64 *)P(a[1]) = x.tv_nsec; return 0; }
    case 146: W32(a[0], 0); W32(a[1], 0); return 0;
    case 147: { static u64 hz; if (!hz) { u64 a_, b_, t1 = usec(), t2; asm volatile("mftb %0" : "=r"(a_)); usleep(100000); asm volatile("mftb %0" : "=r"(b_)); t2 = usec(); hz = (b_ - a_) * 1000000 / (t2 - t1); say("timebase %lu Hz", hz); } return hz; }
    case 324: if (memtotal + a[1] > USERMEM) return 0x80010004; took(a[1]); W32(a[0], 77); return 0;
    case 325: memtotal -= 4 << 20; return 0;
    case 330: sbase = snext = 0x30000000; W32(a[3], sbase); return 0;
    case 331: return 0;
    case 337: { int n_ = msz[a[1]] >> 20, k, run = 0; for (k = 0; k < 256; k++) { run = hp[k] ? 0 : run + 1; if (run == n_) break; } if (k == 256) return 0x80010004; k -= n_ - 1; t = sbase + ((u64)k << 20); for (run = 0; run < n_; run++) hp[k + run] = a[1]; map(t, msz[a[1]]); W32(a[3], t); return 0; }
    case 348: t = (a[0] + 0xfffff) & ~0xfffffULL; if (memtotal + t > USERMEM) { say("OUT OF MEMORY: %lu MB wanted, %lu used", t >> 20, memtotal >> 20); return 0x80010004; } took(t); if (big + t > 0x30000000) { say("simulator address space full"); _exit(9); } map(big, t); blk[nblk].at = big; blk[nblk++].n = t; W32(a[2], big); big += t; return 0;
    case 349: { int i; for (i = 0; i < nblk; i++) if (blk[i].at == a[0]) { memtotal -= blk[i].n; munmap(P(blk[i].at), blk[i].n); if (blk[i].at + blk[i].n == big) big = blk[i].at; blk[i].at = 0; return 0; } return 0x80010002; }
    case 402: return 0x80010003; case 403: write(1, P(a[1]), a[2]); W32(a[3], a[2]); return 0;
    case 801: r = open(fp(a[0]), ((a[1] & 3)) | (a[1] & 0100 ? O_CREAT : 0) | (a[1] & 0200 ? O_EXCL : 0) | (a[1] & 01000 ? O_TRUNC : 0) | (a[1] & 02000 ? O_APPEND : 0), 0666); if (trace) say("open %s = %ld", (char *)P(a[0]), r); if (r < 0) return err(); W32(a[2], r); return 0;
    case 802: r = read(a[0], P(a[1]), a[2]); if (r < 0) return err(); *(u64 *)P(a[3]) = r; return 0;
    case 803: r = write(a[0], P(a[1]), a[2]); if (r < 0) return err(); *(u64 *)P(a[3]) = r; return 0;
    case 804: return a[0] > 2 && close(a[0]) ? err() : 0;       /* not the ones the simulator writes to */
    case 808: if (stat(fp(a[0]), &s)) return err(); st(a[1], &s); return 0;
    case 809: if (fstat(a[0], &s)) return err(); st(a[1], &s); return 0;
    case 810: case 812: return access(fp(a[1]), F_OK) == 0 ? 0x80010014 : rename(fp(a[0]), fp(a[1])) ? err() : 0;
    case 814: return unlink(fp(a[0])) ? err() : 0;
    case 818: *(u64 *)P(a[3]) = lseek(a[0], a[1], a[2]); return 0;
    case 834: return 0;
    case 984: return 0x80010003;
    }
    say("system call %lu not simulated (%lx %lx %lx)", n, a[0], a[1], a[2]);
    return 0x80010003;
}
static void sig_c_(int sig, siginfo_t *si, ucontext_t *u, u64 ps3r13)
{
    struct pt_regs *g = u->uc_mcontext.regs; u64 *r = g->gpr;
    if (sig == SIGILL && R32(g->nip) == 0) { r[3] = lv2(r[11], &r[3]); g->nip += 4; return; }
    { Head *h = P(r[1] & ~(u64)(STK - 1)); u64 sp = r[1]; int i;
      say("*** CRASH signal %d in thread \"%s\": address %lx, at %lx, called from %lx", sig, h->name, (u64)si->si_addr, (u64)g->nip, (u64)g->link);
      for (i = 0; i < 14; i++) printf(" r%d=%lx", i, r[i]); printf("\n backtrace:");
      for (i = 0; i < 14 && sp > 0xA0000000ULL && sp < 0xC0000000ULL; i++) { sp = *(u64 *)P(sp); if (!sp) break; printf(" %lx", *(u64 *)P(sp + 16)); } printf("\n"); fflush(stdout); }
    finish("CRASH", 3);
}
void sig_c(int s, siginfo_t *i, void *u, u64 x) { int e = errno; sig_c_(s, i, u, x); errno = e; }

/* ---- screen: enough of the RSX to run and to take pictures ---- */
static u64 local, ctxp, iob, labels, ctl; static struct { u64 ea; u32 off, n; } iom[8]; static int niom; static u32 dispoff[8], nextio, front, flips; static u32 dispw = 1280, disph = 720;
static u64 io2ea(u32 o) { int i; for (i = 0; i < niom; i++) if (o >= iom[i].off && o < iom[i].off + iom[i].n) return iom[i].ea + o - iom[i].off; say("*** RSX read of unmapped offset %x", o); return 0; }
static u32 regs[8][2048];
static void method(int sc, u32 m, u32 v)
{
    u32 *R = regs[sc]; R[m >> 2] = v;
    if (m == 0x1d70 && sc == 0) W32(labels + R[0x1d6c >> 2], (v & 0xff00ff00) | (v >> 16 & 0xff) | (v & 0xff) << 16);
    else if (m == 0x50 && sc == 0) W32(ctl + 8, v);
    else if (m == 0x68 && sc == 0) { while (R32(labels + R[0x64 >> 2]) != v) usleep(50); }
    /* 0x1d94, clear the surface: left out, because it had no effect in RPCS3 either */
    else if (sc == 6 && m == 0x40c) {
        u32 *D = regs[3]; u32 dp = D[0x304 >> 2] >> 16, off = D[0x30c >> 2], x, y, ox = R[0x310 >> 2] & 0xffff, oy = R[0x310 >> 2] >> 16, ow = R[0x314 >> 2] & 0xffff, oh = R[0x314 >> 2] >> 16, sp = R[0x404 >> 2] & 0xffff; double dx = (s32)R[0x318 >> 2] / 1048576.0, dy = (s32)R[0x31c >> 2] / 1048576.0;
        u64 s = io2ea(R[0x408 >> 2]); u32 iw = R[0x400 >> 2] & 0xffff, ih = R[0x400 >> 2] >> 16;
        if (!s) return;
        for (y = 0; y < oh && oy + y < disph; y++) for (x = 0; x < ow && ox + x < dispw; x++) { u32 sx = x * dx, sy = y * dy; if (sx >= iw) sx = iw - 1; if (sy >= ih) sy = ih - 1; ((u32 *)P(local + off + (oy + y) * dp))[ox + x] = ((u32 *)P(s + sy * sp))[sx]; }
    }
}
static void *rsx(void *x)
{
    u32 get = 0;
    for (;;) {
        u32 put = R32(ctl), h, i, n;
        if (get == put) { usleep(100); continue; }
        h = R32(io2ea(get)); get += 4;
        if ((h & 0xe0000003) == 0x20000000) get = h & 0x1ffffffc;
        else if (h) { n = h >> 18 & 0x7ff; for (i = 0; i < n; i++) { method(h >> 13 & 7, (h & 0x1ffc) + (h & 0x40000000 ? 0 : i * 4), R32(io2ea(get))); get += 4; } }
        W32(ctl + 4, get);
    }
}
static u32 cbsize;
static u64 fifo_full(u64 c, u64 n) { u32 cur = R32(ctxp + 8); W32(cur, 0x20000000 | (0)); __sync_synchronize(); W32(ctl, 0); while (R32(ctl + 4) != 0) usleep(100); W32(ctxp + 8, R32(ctxp)); return 0; }
static u64 mkopd(u64 (*f)());
static u64 i_gcmInitBodyEx(u64 pp, u64 cs, u64 is, u64 io) { static pthread_t t; iob = io; cbsize = cs; iom[niom].ea = io; iom[niom].off = 0; iom[niom++].n = is; nextio = is; W32(ctxp, io); W32(ctxp + 4, io + cs - 4); W32(ctxp + 8, io); W32(ctxp + 12, mkopd(fifo_full)); W32(pp, ctxp); pthread_create(&t, 0, rsx, 0); return 0; }
static u64 i_gcmGetControlRegister(void) { return ctl; }
static u64 i_gcmGetLabelAddress(u64 i) { return labels + i * 16; }
static u64 i_gcmGetConfiguration(u64 c) { W32(c, local); W32(c + 4, iob); W32(c + 8, 249 << 20); W32(c + 12, iom[0].n); W32(c + 16, 650000000); W32(c + 20, 500000000); return 0; }
static u64 i_gcmMapMainMemory(u64 a, u64 n, u64 o) { if ((a | n) & 0xfffff) { say("*** map not 1 MB aligned"); return 0x802100FF; } if (nextio + n > 256 << 20) return 0x802100FF; iom[niom].ea = a; iom[niom].off = nextio; iom[niom++].n = n; W32(o, nextio); nextio += n; return 0; }
static u64 i_gcmAddressToOffset(u64 a, u64 o) { int i; if (a >= local && a < local + (249 << 20)) { W32(o, a - local); return 0; } for (i = 0; i < niom; i++) if (a >= iom[i].ea && a < iom[i].ea + iom[i].n) { W32(o, a - iom[i].ea + iom[i].off); return 0; } return 0x802100FF; }
static u64 i_gcmSetDisplayBuffer(u64 i, u64 o, u64 p, u64 w, u64 h) { dispoff[i & 7] = o; return 0; }
static u64 lastflip; static pthread_mutex_t fm = PTHREAD_MUTEX_INITIALIZER;
static u8 *film; static volatile int filmn = -1; static u64 filmt[12];
static void film_add(u32 i) { u32 x, y, *s = P(local + dispoff[i]); u8 *o = film + filmn * (dispw / 2) * (disph / 2) * 3; for (y = 0; y + 1 < disph; y += 2) for (x = 0; x + 1 < dispw; x += 2) { u32 v = s[y * dispw + x]; *o++ = v >> 16; *o++ = v >> 8; *o++ = v; } filmt[filmn++] = usec(); }
static u64 i_gcmSetFlip(u64 c, u64 i) { pthread_mutex_lock(&fm); pthread_mutex_unlock(&fm); flips++; W32(ctl, R32(ctxp + 8) - iob); while (R32(ctl + 4) != R32(ctl)) usleep(50); while (usec() - lastflip < 16600) usleep(300); lastflip = usec(); front = i; if (film && filmn >= 0 && filmn < 12) film_add(i); return 0; }
static u64 i_videoGetState(u64 a, u64 b, u64 s) { u8 *p = P(s); memset(p, 0, 16); p[8] = 2; p[9] = 2; p[11] = 2; return 0; }
static u64 i_videoGetResolution(u64 i, u64 r) { u16 *p = P(r); p[0] = dispw; p[1] = disph; return 0; }
static void shot(const char *n) { static u8 b[1920 * 1080 * 3]; u32 i, *s; pthread_mutex_lock(&fm); usleep(150000); s = P(local + dispoff[front]); for (i = 0; i < dispw * disph; i++) { b[i * 3] = s[i] >> 16; b[i * 3 + 1] = s[i] >> 8; b[i * 3 + 2] = s[i]; } pthread_mutex_unlock(&fm); stbi_write_png(n, dispw, disph, 3, b, dispw * 3); say("picture %s (%u screens shown)", n, flips); }

/* ---- sound ---- */
static u64 au, aurd; static int aqid; static volatile int arun; static double loud;
static void *aud(void *x) { u64 t = usec(); int i = 0; for (;;) { float *f = P(au + i * 256 * 8); int k; for (k = 0; k < 512; k++) loud += f[k] * f[k]; i = (i + 1) & 7; *(volatile u64 *)P(aurd) = i; if (aqid) qpost(aqid); t += 5333; { long d = t - usec(); if (d > 0) usleep(d); } } }
static u64 i_audioPortOpen(u64 p, u64 o) { W32(o, 0); return 0; }
static u64 i_audioGetPortConfig(u64 p, u64 c) { W32(c, aurd); W32(c + 4, 1); *(u64 *)P(c + 8) = 2; *(u64 *)P(c + 16) = 8; W32(c + 24, 8 * 256 * 8); W32(c + 28, au); return 0; }
static u64 i_audioCreateNotifyEventQueue(u64 a, u64 k) { u64 x[4] = { a, 0, 0, 0 }; lv2(128, x); *(u64 *)P(k) = R32(a); return 0; }
static u64 i_audioSetNotifyEventQueue(u64 k) { aqid = k; return 0; }
static u64 i_audioPortStart(u64 p) { static pthread_t t; if (!arun) pthread_create(&t, 0, aud, 0); arun = 1; return 0; }

/* light mutexes: may be recursive */
static struct { pthread_mutex_t m; u64 who; int n; } lw[8192]; static int nlw = 1;
static u64 i_sysLwMutexCreate(u64 p, u64 a) { int i = __sync_fetch_and_add(&nlw, 1); W32(p + 8, 0x12); pthread_mutex_init(&lw[i].m, 0); W32(p + 16, i); return 0; }
static u64 i_sysLwMutexDestroy(u64 p) { return 0; }
static u64 i_sysLwMutexLock(u64 p, u64 t) { int i = R32(p + 16); u64 me = linux_tp(); if (!i || i >= nlw) { say("*** light mutex used before it was created"); return 0x80010005; } if (lw[i].who == me) { lw[i].n++; return 0; } pthread_mutex_lock(&lw[i].m); lw[i].who = me; lw[i].n = 1; return 0; }
static u64 i_sysLwMutexTryLock(u64 p) { return i_sysLwMutexLock(p, 0); }
static u64 i_sysLwMutexUnlock(u64 p) { int i = R32(p + 16); if (lw[i].who != linux_tp()) return 0x80010009; if (!--lw[i].n) { lw[i].who = 0; pthread_mutex_unlock(&lw[i].m); } return 0; }

/* ---- controller, keyboard, events; driven by the script on the command line ---- */
static u32 btn; static char *script[512]; static int nscr; static char *typed[16]; static int ntyped, atyped;
static u64 cbopd, cbusr; static volatile int ev[32], evr, evw; static u64 oskin; static int oskopen;
static void event(int e) { ev[evw++ & 31] = e; }
static u64 i_sysUtilRegisterCallbackEx(u64 s, u64 o, u64 u) { cbopd = o; cbusr = u; return 0; }
static u64 i_sysUtilCheckCallback(void) { while (evr < evw) { int e = ev[evr++ & 31]; cb3(cbopd, e, 0, cbusr, 0); } return 0; }
static u64 i_ioPadGetInfo(u64 p) { memset(P(p), 0, 12 + 127 * 5); W32(p, 7); W32(p + 4, 1); ((u8 *)P(p))[12 + 127 * 4] = 1; return 0; }
static u64 i_ioPadGetData(u64 n, u64 p) { u16 *b = P(p + 4); if (n) return 0x80121107; memset(P(p), 0, 132); W32(p, 24); b[2] = btn & 0xff; b[3] = btn >> 8; b[4] = b[5] = b[6] = b[7] = 0x80; return 0; }
static u64 i_oskLoadAsync(u64 c, u64 p, u64 in) { u16 *t = P(R32(in)); char b[200]; int i; if (!R32(in) || !R32(in + 4) || (s32)R32(in + 8) > 512) return 0x8002b502; if (oskopen) return 0x8002b101; for (i = 0; i < 199 && t[i]; i++) b[i] = t[i]; b[i] = 0; say("KEYBOARD opens: %s", b); oskopen = 1; event(0x502); return 0; }
static u64 i_oskUnloadAsync(u64 r) { char *s = atyped < ntyped ? typed[atyped++] : NULL; u16 *o = P(R32(r + 8)); int i, n = R32(r + 4); if (!s) W32(r, 1); else { for (i = 0; s[i] && i < n; i++) o[i] = s[i]; o[i] = 0; W32(r, 0); } say("KEYBOARD returns %s", s ? "text" : "cancel"); oskopen = 0; event(0x504); return 0; }
static u64 i_oskAbort(void) { return 0; }
static u64 i_sysGetRandomNumber(u64 p, u64 n) { int f = open("/dev/urandom", O_RDONLY); read(f, P(p), n); close(f); return 0; }
static u64 i_sysProcessExitSpawn2Ex(void) { return 0; }

/* ---- network ---- */
static __thread u64 nerrp; static u64 nerrat(void) { if (!nerrp) nerrp = lowalloc(64); netmem = 1; return nerrp; }
static u64 nerr(void) { int e = errno; W32(nerrat(), e == EAGAIN ? 35 : e == EINPROGRESS ? 36 : e == ECONNREFUSED ? 61 : e == EINTR ? 4 : 5); return (u64)-1; }
static u64 i_netErrnoLoc(void) { return nerrat(); }
static u64 i_netHErrnoLoc(void) { W32(nerrat() + 32, 1); return nerrp + 32; }
static u64 i_netSocket(u64 d, u64 t, u64 p) { int s = socket(AF_INET, SOCK_STREAM, 0); return s < 0 ? nerr() : (u64)s; }
static u64 i_netConnect(u64 s, u64 a, u64 l) { struct sockaddr_in x; memcpy(&x, P(a), 16); x.sin_family = AF_INET; if (getenv("FAKEGITHUB") && x.sin_port == htons(443)) x.sin_port = htons(atoi(getenv("FAKEGITHUB"))); return connect(s, (void *)&x, 16) ? nerr() : 0; }
static u64 i_netSend(u64 s, u64 b, u64 n, u64 f) { ssize_t r = send(s, P(b), n, MSG_NOSIGNAL); return r < 0 ? nerr() : (u64)r; }
static u64 i_netRecv(u64 s, u64 b, u64 n, u64 f) { ssize_t r = recv(s, P(b), n, 0); return r < 0 ? nerr() : (u64)r; }
static u64 i_netPoll(u64 p, u64 n, u64 t) { int r = poll(P(p), n, (int)t); return r < 0 ? nerr() : (u64)r; }
static u64 i_netClose(u64 s) { return close(s) ? nerr() : 0; }
static u64 i_netShutdown(u64 s, u64 h) { return shutdown(s, h) ? nerr() : 0; }
static u64 i_netSetSockOpt(u64 s, u64 l, u64 o, u64 v, u64 n) { if (l == 0xffff && o == 0x1100) fcntl(s, F_SETFL, R32(v) ? O_NONBLOCK : 0); if (l == 6 && o == 1) { int on = R32(v); setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on); } return 0; }
static u64 i_netGetSockOpt(u64 s, u64 l, u64 o, u64 v, u64 n) { int e = 0; socklen_t k = 4; getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &k); W32(v, e ? 61 : 0); return 0; }
/* the system keeps the answer per thread. Names ending in .dead take 8 seconds to fail, as on a real network. */
static u64 i_netGetHostByName(u64 n) { static __thread u64 hostm; struct in_addr a; char *s = P(n); size_t sl = strlen(s);
    netmem = 1; if (!hostm) hostm = lowalloc(4096);
    if (sl > 5 && !strcmp(s + sl - 5, ".dead")) { sleep(8); return 0; }
    if (!strcmp(s, "localhost") || (getenv("FAKEGITHUB") && (!strcmp(s, "github.com") || !strcmp(s, "downloads.test")))) s = "127.0.0.1"; if (!inet_aton(s, &a)) return 0; W32(hostm, n); W32(hostm + 4, hostm + 64); W32(hostm + 8, 2); W32(hostm + 12, 4); W32(hostm + 16, hostm + 32); W32(hostm + 32, hostm + 48); W32(hostm + 36, 0); memcpy(P(hostm + 48), &a, 4); return hostm; }
#ifdef VDEC
#include "vdec.inc"
#endif

typedef u64 (*Fn)();
#define I(n) { #n, (Fn)i_##n }
static struct { const char *n; Fn f; } impl[] = { I(sysLwMutexCreate), I(sysLwMutexDestroy), I(sysLwMutexLock), I(sysLwMutexTryLock), I(sysLwMutexUnlock), I(sysMMapperAllocateMemory), I(sysMMapperUnmapMemory), I(sysMMapperFreeMemory), I(sysThreadCreateEx), I(sysThreadExit), I(sysProcessExit), I(sysThreadGetId), I(gcmInitBodyEx), I(gcmGetControlRegister), I(gcmGetLabelAddress), I(gcmGetConfiguration), I(gcmMapMainMemory), I(gcmAddressToOffset), I(gcmSetDisplayBuffer), I(gcmSetFlip), I(videoGetState), I(videoGetResolution),
 I(audioPortOpen), I(audioGetPortConfig), I(audioCreateNotifyEventQueue), I(audioSetNotifyEventQueue), I(audioPortStart), I(sysUtilRegisterCallbackEx), I(sysUtilCheckCallback), I(ioPadGetInfo), I(ioPadGetData), I(oskLoadAsync), I(oskUnloadAsync), I(oskAbort), I(sysGetRandomNumber),
 I(netErrnoLoc), I(netHErrnoLoc), I(netSocket), I(netConnect), I(netSend), I(netRecv), I(netPoll), I(netClose), I(netShutdown), I(netSetSockOpt), I(netGetSockOpt), I(netGetHostByName), I(netFreethreadContext),
#ifdef VDEC
 VDEC_IMPL
#endif
 { 0, 0 } };
static u64 codeat;
/* builds a 32-bit descriptor that lands in imp_common_code with r12 = native descriptor */
static u64 mkopd(Fn f)
{ u64 o = codeat, d = (u64)f, c = (u64)imp_common_code; u32 *p = P(o + 16); W32(o, o + 16); W32(o + 4, 0); p[0] = 0x3d800000 | (d >> 16 & 0xffff); p[1] = 0x618c0000 | (d & 0xffff); p[2] = 0x3d600000 | (c >> 16); p[3] = 0x616b0000 | (c & 0xffff); p[4] = 0x7d6903a6; p[5] = 0x4e800420; __builtin___clear_cache((char *)p, (char *)(p + 6)); codeat += 48; return o; }
static const char *unk[1024]; static u8 told[1024]; static int nunk;
static u64 dflt(u64 a, u64 b, u64 c, u64 d) { return 0; }
#define U4(n) static u64 u##n(void) { if (!told[n]) { told[n] = 1; if (trace) say("not simulated: %s", unk[n]); } return 0; }
static void *play(void *x)
{
    int i; static const struct { char c; u32 b; } k[] = { {'u',0x10},{'d',0x40},{'l',0x80},{'r',0x20},{'e',1},{'x',0x4000},{'o',0x2000},{'s',0x8000},{'1',0x400},{'2',0x800},{'3',0x100},{'4',0x200},{'t',0x1000} };
    for (i = 0; i < nscr; i++) {
        char *s = script[i];
        if (!strncmp(s, "text:", 5)) typed[ntyped++] = s + 5;
        else if (!strncmp(s, "wait:", 5)) usleep(atof(s + 5) * 1e6);
        else if (!strncmp(s, "shot:", 5)) shot(s + 5);
        else if (!strncmp(s, "film:", 5)) {
            size_t j; int n;
            if (!film) film = malloc(12 * 1920 * 1080);
            for (j = 0; j < sizeof k / sizeof *k; j++) if (k[j].c == s[5]) btn = k[j].b;
            filmn = 0; usleep(120000); btn = 0; for (n = 0; n < 100 && filmn < 12; n++) usleep(10000);
            n = filmn; filmn = -1; stbi_write_png(s + 6, dispw / 2, disph / 2 * n, 3, film, dispw / 2 * 3);
            for (j = 1; (int)j < n; j++) printf(" +%d", (int)(filmt[j] - filmt[0]) / 1000);
            printf(" ms: %s\n", s + 6);
        }
        else if (!strcmp(s, "done")) { usleep(200000); event(0x503); usleep(400000); }
        else if (!strcmp(s, "sound")) { say("loudness %.1f", loud); loud = 0; }
        else for (; *s; s++) { size_t j; for (j = 0; j < sizeof k / sizeof *k; j++) if (k[j].c == *s) { btn = k[j].b; usleep(120000); btn = 0; usleep(120000); } }
    }
    event(0x101); sleep(8); finish("did not stop when asked to", 4); return 0;
}
int main(int c, char **v)
{
    int f = open(v[1], O_RDONLY), i; size_t sz = lseek(f, 0, SEEK_END); u8 *e = malloc(sz); Elf64_Ehdr *h = (void *)e; Elf64_Phdr *p; Elf64_Shdr *s; char *ss; u64 end[2] = { 0, 0 }; struct sigaction sa; pthread_t t; u64 b; Head *hd;
    pread(f, e, sz, 0); t0 = usec(); trace = getenv("TRACE") != NULL; setvbuf(stdout, 0, _IONBF, 0); signal(SIGPIPE, SIG_IGN);
    for (i = 2; i < c && nscr < 512; i++) script[nscr++] = v[i];
    p = P(e + h->e_phoff); map(0x10000, 0x800000); map(0x10000000, 0x800000);
    for (i = 0; i < h->e_phnum; i++) { if (p[i].p_type == PT_LOAD) memcpy(P(p[i].p_vaddr), e + p[i].p_offset, p[i].p_filesz); if (p[i].p_type == PT_TLS) { tls_at = p[i].p_vaddr; tls_f = p[i].p_filesz; tls_m = p[i].p_memsz; } }
    local = map(0xC0000000ULL, 256 << 20); ctxp = lowalloc(64); labels = lowalloc(4096); ctl = lowalloc(64); au = lowalloc(65536); aurd = lowalloc(64); codeat = lowalloc(65536);
    s = P(e + h->e_shoff); ss = (char *)e + s[h->e_shstrndx].sh_offset;
    for (i = 0; i < h->e_shnum; i++) {
        u64 o; char *n = ss + s[i].sh_name;
        if ((s[i].sh_flags & SHF_EXECINSTR) && s[i].sh_type == SHT_PROGBITS && strcmp(n, ".opd")) for (o = 0; o < s[i].sh_size; o += 4) if (R32(s[i].sh_addr + o) == 0x44000002) W32(s[i].sh_addr + o, 0);
        if (!strcmp(n, ".lib.stub")) for (o = 0; o < s[i].sh_size; o += 0x2c) {
            u64 r = s[i].sh_addr + o; int k, cnt = *(u16 *)P(r + 6);
            for (k = 0; k < cnt; k++) { u32 id = R32(R32(r + 20) + k * 4); const char *nm_ = "?"; size_t j; Fn fn = dflt; for (j = 0; j < sizeof names / sizeof *names; j++) if (names[j].id == id) nm_ = names[j].name; for (j = 0; impl[j].n; j++) if (!strcmp(impl[j].n, nm_)) fn = impl[j].f; W32(R32(r + 24) + k * 4, mkopd(fn)); }
        }
    }
    (void)end; (void)unk; (void)told; (void)nunk;
    __builtin___clear_cache((char *)0x10000, (char *)0x810000);
    memset(&sa, 0, sizeof sa); sa.sa_sigaction = sig_entry; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigaction(SIGILL, &sa, 0); sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGTRAP, &sa, 0);
    b = mkstack(0, "main"); hd = P(b); hd->tp = linux_tp();
    pthread_create(&t, 0, play, 0);
    say("start"); enter_ps3(R32(h->e_entry), R32(h->e_entry + 4), hd->r13, b + STK - 0x1000, 0, 0, 0, 0);
    finish("main returned", 0);
}
