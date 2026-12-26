/*
 * ps3recomp - Timer and time syscalls (implementation)
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE /* tm_gmtoff on glibc */
#endif
#include "sys_timer.h"
#include "sys_ppu_thread.h"   /* ppu_thread_note_block */
#include <time.h>
#include "sys_event.h"
#include "../memory/vm.h"
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include <stdlib.h>
#include "ps3emu/log_first.h"
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
#include "ps3emu/thread_name.h"

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_timer_info g_sys_timers[SYS_TIMER_MAX];

#ifdef _WIN32
static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_init = 0;

static void ensure_qpc_init(void)
{
    if (!s_qpc_init) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_init = 1;
    }
}

int64_t lv2_usec_deadline(uint64_t usec)
{
    LARGE_INTEGER now;
    ensure_qpc_init();
    QueryPerformanceCounter(&now);
    return now.QuadPart +
        (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
}

int lv2_deadline_passed(int64_t deadline)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart >= deadline;
}
#endif

#ifdef _WIN32
/* Clock hold: while the renderer keeps a picture on screen to compile a new
 * scene's shaders (PSO_HOLD, rsx_d3d12_backend.c), both guest clocks stand
 * still, or the race clock runs on behind it (the game steps by elapsed time).
 * One holder at a time (the render thread). The sequence number lets readers
 * see the start and the sum change together, so time never runs backwards. */
static volatile LONG s_hold_seq;
static volatile LONGLONG s_hold_at, s_hold_sum;
void ps3_clock_hold(int on)
{
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    if (!on == !s_hold_at) return;
    InterlockedIncrement(&s_hold_seq);
    if (on) s_hold_at = n.QuadPart;
    else { s_hold_sum += n.QuadPart - s_hold_at; s_hold_at = 0; }
    InterlockedIncrement(&s_hold_seq);
}
static LONGLONG clock_held(LONGLONG r)
{
    for (;;) {
        const LONG q = s_hold_seq; MemoryBarrier();
        const LONGLONG at = s_hold_at, sum = s_hold_sum; MemoryBarrier();
        if (!(q & 1) && q == s_hold_seq) return (at && r > at ? at : r) - sum;
        YieldProcessor();
    }
}
/* The time both guest clocks go by. */
LONGLONG ps3_clock_guest(LONGLONG r) { return s_hold_seq ? clock_held(r) : r; }
#endif

/* ---------------------------------------------------------------------------
 * PPU timebase (mftb/mftbu) -- THE guest clock.
 *
 * One global monotonic counter scaled to the PS3 timebase (79.8 MHz),
 * anchored at first use. The old lifter emission was a per-call-site
 * static that advanced 16667 ticks PER READ -- not a clock at all: every
 * guest timing loop (media pacers, throttles, profilers) computed garbage
 * from it, and each call site had a PRIVATE counter that only moved when
 * polled. Overflow-safe split multiply (rem < qpf, so
 * rem * 79.8e6 < ~8e14 << 2^63).
 * -----------------------------------------------------------------------*/
uint64_t ppu_timebase_now(void)
{
#ifdef _WIN32
    static LONGLONG t0 = 0;
    ensure_qpc_init();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    now.QuadPart = ps3_clock_guest(now.QuadPart);
    if (!t0) t0 = now.QuadPart;   /* benign race: same anchor either way */
    uint64_t d = (uint64_t)(now.QuadPart - t0);
    uint64_t q = (uint64_t)s_qpc_freq.QuadPart;
    return (d / q) * PS3_TIMEBASE_FREQ + (d % q) * PS3_TIMEBASE_FREQ / q;
#else
    const uint64_t ns = host_monotonic_ns();
    return (ns / 1000000000ull) * PS3_TIMEBASE_FREQ +
           (ns % 1000000000ull) * PS3_TIMEBASE_FREQ / 1000000000ull;
#endif
}

#ifndef _WIN32
uint64_t host_monotonic_ns(void)
{
#ifdef __APPLE__
    static uint32_t numer, denom;
    if (!denom) {                       /* benign race: same values either way */
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        numer = tb.numer; denom = tb.denom;
    }
    const uint64_t t = mach_absolute_time();
    /* Split so t * numer cannot overflow (numer is 125 on Apple silicon). */
    return (t / denom) * numer + (t % denom) * numer / denom;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
#endif

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

static void write_be64(uint32_t addr, uint64_t val)
{
    uint64_t* p = (uint64_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 56) & 0xFFULL) |
          ((val >> 40) & 0xFF00ULL) |
          ((val >> 24) & 0xFF0000ULL) |
          ((val >>  8) & 0xFF000000ULL) |
          ((val <<  8) & 0xFF00000000ULL) |
          ((val << 24) & 0xFF0000000000ULL) |
          ((val << 40) & 0xFF000000000000ULL) |
          ((val << 56) & 0xFF00000000000000ULL);
#endif
    *p = val;
}

/* PS3_LOCKDIAG=1: lock-ownership diagnostic for the guest spinlock pair
 * func_004B63F0 (acquire) / func_004B63E0 (release). Records the owner of
 * each lock word; the usleep(250) backoff path then charges its wait to the
 * (waiter, owner, owner's acquire site) that held the word. Racy counters,
 * diagnostic only. */
static int s_ld = -1;
#define LD_LOCKS 8192
typedef struct { volatile uint32_t addr; uint32_t tid; uint32_t site; uint32_t contended; unsigned long long t; } ld_lock_t;
static ld_lock_t s_ldl[LD_LOCKS];
#define LD_ST 512
typedef struct { volatile unsigned long long key; unsigned long long n, wait_us, holds, hold_us, hold_max; } ld_st_t;
static ld_st_t s_lds[LD_ST];
static int ld_on(void) {
    if (s_ld < 0) { const char* e = getenv("PS3_LOCKDIAG"); s_ld = e && e[0] == '1'; }
    return s_ld;
}
static ld_lock_t* ld_find(uint32_t a, int create) {
    uint32_t h = (a >> 2) * 2654435761u;
    for (int i = 0; i < 64; i++) {
        ld_lock_t* e = &s_ldl[(h + i) & (LD_LOCKS - 1)];
        if (e->addr == a) return e;
        if (e->addr == 0) {
            if (!create) return NULL;
            e->addr = a; return e;
        }
    }
    return NULL;
}
static ld_st_t* ld_stat(unsigned long long key) {
    unsigned long long h = key * 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 64; i++) {
        ld_st_t* e = &s_lds[(h >> 40) + i & (LD_ST - 1)];
        if (e->key == key) return e;
        if (e->key == 0) { e->key = key; return e; }
    }
    return NULL;
}
static uint32_t ld_be32(uint32_t a) {
    const uint8_t* q = vm_base + a;
    return ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
}
void lockdiag_acq(ppu_context* ctx) {
    if (!ld_on() || !vm_base) return;
    uint32_t a = (uint32_t)ctx->gpr[29];
    ld_lock_t* e = ld_find(a, 1);
    if (!e) return;
    /* site: the wrapper's caller (one frame up), falling back to direct lr. */
    uint32_t r1 = (uint32_t)ctx->gpr[1], site = ld_be32(r1 + 0x14);
    uint32_t nf = ld_be32(r1 + 4);
    if (nf > r1 && nf - r1 < 0x100000u) { uint32_t l1 = ld_be32(nf + 0x14); if (l1) site = l1; }
    extern unsigned long long ps3_qpc_us(void);
    e->tid = (uint32_t)ctx->thread_id; e->site = site; e->contended = 0; e->t = ps3_qpc_us();
}
/* GUEST_LOCK_WAKE: a thread backing off from the guest spinlock (func_004B63F0,
 * usleep(250)) sleeps on an event that the releasing thread sets, instead of on
 * a timer alone. With 4 or fewer logical processors every sub-ms sleep blocks on
 * a timer that lasts 0.5-0.9 ms, so main overslept every job-batch lock: ~3.5 ms
 * of a slow frame passed with main asleep and no SPU work running.
 * lockdiag_rel runs just before the guest's own store of 0, so a woken waiter
 * watches the word for that store. A release that slips in between a waiter's
 * check and its sleep is caught by the timer. The guest re-tests the lock. */
volatile int g_lat_flags = 0;   /* 1 lock wake, 2 job poll event */
#ifdef _WIN32
#define LKW_N 8
static struct { volatile LONG ea; HANDLE ev; } s_lkw[LKW_N];
static volatile LONG s_lkw_n;
static void lkw_release(uint32_t ea)
{
    for (int i = 0; i < LKW_N; i++)
        if ((uint32_t)s_lkw[i].ea == ea && s_lkw[i].ev) SetEvent(s_lkw[i].ev);
}
/* 1 = waited, 0 = no free slot */
static int lkw_wait(uint32_t ea, HANDLE timer)
{
    volatile const uint32_t* w = (volatile const uint32_t*)(vm_base + ea);
    for (int i = 0; i < LKW_N; i++) {
        if (InterlockedCompareExchange(&s_lkw[i].ea, (LONG)ea, 0) != 0) continue;
        if (!s_lkw[i].ev) s_lkw[i].ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        InterlockedIncrement(&s_lkw_n);
        if (*w) {
            LARGE_INTEGER due; due.QuadPart = -10000;   /* 1 ms at most */
            HANDLE hs[2] = { s_lkw[i].ev, timer };
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0) {
                CancelWaitableTimer(timer);
                for (int n = 0; *w && n < 400; n++) YieldProcessor();
            }
        }
        InterlockedDecrement(&s_lkw_n);
        InterlockedExchange(&s_lkw[i].ea, 0);
        return 1;
    }
    return 0;
}
#endif
void lockdiag_rel(ppu_context* ctx) {
#ifdef _WIN32
    if (s_lkw_n) lkw_release((uint32_t)ctx->gpr[3]);
#endif
    if (!ld_on()) return;
    ld_lock_t* e = ld_find((uint32_t)ctx->gpr[3], 0);
    if (!e || !e->contended) return;
    extern unsigned long long ps3_qpc_us(void);
    unsigned long long d = ps3_qpc_us() - e->t;
    /* key by RELEASER: tid + the call site two frames up (release is a
     * leaf called from the event's set/reset wrapper). */
    uint32_t r1 = (uint32_t)ctx->gpr[1], l1 = 0, l2 = 0;
    if (vm_base) {
        uint32_t f1 = ld_be32(r1 + 4);
        if (f1 > r1 && f1 - r1 < 0x100000u) {
            l1 = ld_be32(f1 + 0x14);
            uint32_t f2 = ld_be32(f1 + 4);
            if (f2 > f1 && f2 - f1 < 0x100000u) l2 = ld_be32(f2 + 0x14);
        }
    }
    ld_st_t* s = ld_stat((1ull << 63) | ((unsigned long long)((uint32_t)ctx->thread_id & 0xFFF) << 32) | l2);
    if (s) { s->holds++; s->hold_us += d; if (d > s->hold_max) s->hold_max = d; s->n = l1; s->wait_us = (uint32_t)ctx->lr | ((unsigned long long)e->tid << 32); }
    e->contended = 0;
}
static void ld_wait(ppu_context* ctx, uint32_t a, unsigned long long us) {
    ld_lock_t* e = ld_find(a, 0);
    uint32_t otid = e ? e->tid : 0xFFF, site = e ? e->site : 0;
    if (e) e->contended = 1;
    ld_st_t* s = ld_stat(((unsigned long long)((uint32_t)ctx->thread_id & 0xFFF) << 44) |
                         ((unsigned long long)(otid & 0xFFF) << 32) | site);
    if (s) { s->n++; s->wait_us += us; }
    static unsigned long long t_last;
    extern unsigned long long ps3_qpc_us(void);
    unsigned long long now = ps3_qpc_us();
    if (!t_last) t_last = now;
    if (now - t_last < 10000000ull) return;
    t_last = now;
    fprintf(stderr, "[LOCKDIAG] waits (waiter owner site n wait_ms) / contended holds (owner site holds hold_ms max_us):\n");
    for (int k = 0; k < 20; k++) {
        int best = -1; unsigned long long bv = 0;
        for (int i = 0; i < LD_ST; i++)
            if (s_lds[i].key && !(s_lds[i].key >> 63) && s_lds[i].wait_us > bv) { bv = s_lds[i].wait_us; best = i; }
        if (best < 0) break;
        ld_st_t* b = &s_lds[best];
        fprintf(stderr, "  W tid%llu <- owner tid%llu site %08llX n=%llu wait=%llums\n",
                (b->key >> 44) & 0xFFF, (b->key >> 32) & 0xFFF, b->key & 0xFFFFFFFFull, b->n, b->wait_us / 1000);
        b->wait_us = 0; b->n = 0;
    }
    for (int k = 0; k < 20; k++) {
        int best = -1; unsigned long long bv = 0;
        for (int i = 0; i < LD_ST; i++)
            if ((s_lds[i].key >> 63) && s_lds[i].hold_us > bv) { bv = s_lds[i].hold_us; best = i; }
        if (best < 0) break;
        ld_st_t* b = &s_lds[best];
        fprintf(stderr, "  H releaser tid%llu site %08llX <- %08llX <- %08llX (owner tid%llu) holds=%llu hold=%llums max=%lluus\n",
                (b->key >> 32) & 0xFFF, b->key & 0xFFFFFFFFull, b->n, b->wait_us & 0xFFFFFFFFull, b->wait_us >> 32, b->holds, b->hold_us / 1000, b->hold_max);
        b->hold_us = 0; b->holds = 0; b->hold_max = 0;
    }
    fflush(stderr);
}

#ifdef _WIN32
static uint32_t box_rd(uint32_t a)
{
    const uint8_t* p = vm_base + a;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
/* A body whose position is not a number goes back to the last state it had with a valid collision box, at rest.
 * Its motion state is +0xE0..+0x1C0: rotation (three columns), position +0x110, centre of mass before/after the
 * step +0x120/+0x130, the same for the rotation +0x140/+0x150, centre of mass in the body +0x160, turn of the step
 * +0x170, mass and damping, speed +0x1A0, spin +0x1B0. */
#define BOX_N 1024u
static struct box_keep { uint32_t body, id, w[56]; } s_box[BOX_N];
static uint32_t box_body(uint32_t h) /* 1 = a body, 0xEC = -20: its collidable starts 20 bytes before the handle */
{
    return h >= 0x10000u && h < 0x40000000u && (box_rd(h + 4u) >> 16) == 0x01ECu ? h - 0x24u : 0u;
}
static int box_bad_word(uint32_t v) { return (v & 0x0000807Fu) == 0x0000807Fu; } /* infinite or NaN, big-endian */
/* The sort has object h with a valid box: keep its state. */
void ms_box_ok(uint32_t h)
{
    const uint32_t b = box_body(h);
    if (!b) return;
    struct box_keep* k = &s_box[(b >> 7) % BOX_N];
    uint32_t w[56], bad = 0;
    memcpy(w, vm_base + b + 0xE0u, sizeof w);
    for (int i = 0; i < 40; i++) bad |= (uint32_t)box_bad_word(w[i]);
    if (bad) return;
    k->body = b; k->id = box_rd(h); memcpy(k->w, w, sizeof w);
}
static int box_heal(uint32_t h)
{
    const uint32_t b = box_body(h);
    const struct box_keep* k = &s_box[(b >> 7) % BOX_N];
    if (!b || k->body != b || k->id != box_rd(h)) return 0;
    uint32_t w[56], now[56];
    memcpy(w, k->w, sizeof w); memcpy(now, vm_base + b + 0xE0u, sizeof now);
    memcpy(w + 16, w + 20, 12); memcpy(w + 24, w + 28, 16);   /* before the step = after it */
    memset(w + 36, 0, 12); memset(w + 48, 0, 12); memset(w + 52, 0, 12);
    for (int i = 19; i < 24; i += 4) if (!box_bad_word(now[i])) w[i] = now[i]; /* the step's times */
    memcpy(vm_base + b + 0xE0u, w, sizeof w);
    return 1;
}

/* The physics engine's sort met an object with no valid position (regen_ppu.py patch_sweep): put it back, and
 * name the first few.
 * Called inside func_00BD3E00: r14 = its box, r1+0x78 = the list of handles, a handle is part of its body. */
void ms_box_bad(ppu_context* ctx)
{
    static volatile LONG n;
    const uint32_t box = (uint32_t)ctx->gpr[14], h = box_rd(box_rd((uint32_t)ctx->gpr[1] + 0x78u));
    const int log = InterlockedIncrement(&n) <= 6;
    if (log) {
        fprintf(stderr, "[physics] object with no valid position: handle 0x%08X tid %llu box", h, (unsigned long long)ctx->thread_id);
        for (uint32_t i = 0; i < 32u; i += 4u) fprintf(stderr, " %08X", box_rd(box + i));
        fprintf(stderr, "\n");
        if (h >= 0x10000u && h < 0x40000000u)
            for (uint32_t a = h - 0x24u, e = a + 0x1C0u; a < e; a += 32u) {
                fprintf(stderr, "[physics]  %08X:", a);
                for (uint32_t i = 0; i < 32u; i += 4u) fprintf(stderr, " %08X", box_rd(a + i));
                fprintf(stderr, "\n");
            }
    }
    const int ok = box_heal(h);
    if (log) fprintf(stderr, "[physics] %s\n", ok ? "put back where it was" : "could not be put back");
}

/* Is the game behind its frame rate? Called by the renderer after each present
 * (one thread). Over each window of a second or more: below 97% of the target
 * (MOTORSTORM_FPS) with more than 4 usable logical processors means behind, and
 * it stays so for 5 s after the last such window, so a race that hovers around
 * the target does not flip back and forth. Read by the JobBatchHandler poll. */
static volatile LONG s_jobpoll_behind;
void sys_timer_note_present(void)
{
    static LARGE_INTEGER fq, w0;
    static unsigned n;
    static double target;
    static ULONGLONG until;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (!fq.QuadPart) {
        const char* e = getenv("MOTORSTORM_FPS");
        QueryPerformanceFrequency(&fq);
        target = e && atoi(e) == 60 ? 60.0 : 30.0;
        w0 = t;
        return;
    }
    n++;
    const double s = (double)(t.QuadPart - w0.QuadPart) / (double)fq.QuadPart;
    if (s < 1.0) return;
    const double fps = n / s;
    n = 0; w0 = t;
    int cpus = 0;   /* read each window: the affinity can change after start */
    DWORD_PTR pm = 0, sm = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm))
        for (; pm; pm &= pm - 1) cpus++;
    const ULONGLONG now = GetTickCount64();
    if (cpus > 4 && fps < target * 0.97) until = now + 5000;
    const LONG behind = now < until;
    if (behind != s_jobpoll_behind) {
        static int lg;
        s_jobpoll_behind = behind;
        if (PS3_LOG_FIRST(lg, 12)) fprintf(stderr, "[jobpoll] %.1f of %.0f fps: job poll %s\n", fps, target, behind ? "spins" : "sleeps");
    }
}
#endif

/* ---------------------------------------------------------------------------
 * sys_timer_usleep
 *
 * r3 = microseconds
 * -----------------------------------------------------------------------*/
/* PS3_POLLTOP: measured time per site (the "slept" column is what was asked). */
static uint64_t s_pt_act[128];

/* A lock may be released after the guest observed it busy but before this
 * handler reads it. Treat that case as eligible for the existing early wake;
 * the guest still performs its own atomic acquisition when it resumes. */
static int usleep_lock_word_matches(uint32_t observed, uint64_t previous, int ready)
{
    return observed ? observed == (uint32_t)previous
                    : ready && (uint32_t)previous == 1;
}

/* Opt-in for Pacific Rift's JobBatchHandler completion loop. This is a
 * polling backoff, not a game clock: completed jobs still pass through their
 * original readiness tests and callbacks. Other guest sleeps are untouched. */
static uint64_t motorstorm_job_poll_usec(uint64_t requested, uint64_t caller)
{
    static int poll = -1;
    if (poll < 0) {
        const char* e = getenv("MOTORSTORM_JOB_POLL_US");
        char* end = NULL;
        unsigned long value = e ? strtoul(e, &end, 10) : 200;
        poll = e && *e && end && !*end && value >= 1 && value <= 2000 ? (int)value : 200;
    }
    return requested == 200 && caller == 0x004AF6D0u ? (uint64_t)poll : requested;
}

#ifdef _WIN32
/* MOTORSTORM_JA_LOCKBLOCK=1 (default off): the matched lock back-off
 * usleep(250) (LOCKWAKE shape) blocks on a high-resolution timer plus an
 * event instead of the SwitchToThread spin. The spin keeps the waiter
 * runnable for its whole 2-3 ms episode, so on 4 cores it takes a core share
 * from the JobBatchHandler / SPU threads that must finish before the lock
 * frees. The lock is released by a plain guest store, so the wake comes from
 * the next sys_timer_usleep entry on any thread (JobBatchHandler polls every
 * ~90 us right after the release path func_004AC940) that sees the word free.
 * The timer bounds the wait to the guest's requested 250 us; the guest
 * re-checks the word, so an early or late wake is only a different back-off.
 * =2 also prints wake counters. */
static const uint8_t* volatile g_ja_lw = NULL;
static void* volatile g_ja_evt = NULL;
static volatile long long g_ja_n_evt, g_ja_n_tmo, g_ja_n_pre;
static int ja_lockblock(void)
{
    static int s = -1;
    if (s < 0) { const char* e = getenv("MOTORSTORM_JA_LOCKBLOCK"); s = e ? atoi(e) : 0; }
    return s;
}
static void ja_lockblock_poke(void)
{
    const uint8_t* w = g_ja_lw;
    if (w && *(volatile const uint32_t*)w == 0 &&
        InterlockedCompareExchangePointer((void* volatile*)&g_ja_lw, NULL, (void*)w) == (void*)w)
        SetEvent((HANDLE)g_ja_evt);
}
/* Returns 1 if it handled the wait (blocked), 0 to fall back to the spin. */
static int ja_lockblock_wait(const uint8_t* lw, uint64_t usec)
{
    static __declspec(thread) HANDLE t_tm = NULL;
    if (!g_ja_evt) {
        HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (InterlockedCompareExchangePointer((void* volatile*)&g_ja_evt, ev, NULL)) CloseHandle(ev);
    }
    if (!t_tm) t_tm = CreateWaitableTimerExW(NULL, NULL,
                          0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!t_tm || !g_ja_evt) return 0;
    if (InterlockedCompareExchangePointer((void* volatile*)&g_ja_lw, (void*)lw, NULL) != NULL)
        return 0; /* another waiter registered: spin as before */
    if (*(volatile const uint32_t*)lw == 0) {
        /* released before we registered: take the registration back */
        if (InterlockedCompareExchangePointer((void* volatile*)&g_ja_lw, NULL, (void*)lw) != (void*)lw)
            WaitForSingleObject((HANDLE)g_ja_evt, INFINITE); /* a poker took it: eat its SetEvent */
        g_ja_n_pre++;
        return 1;
    }
    LARGE_INTEGER due; due.QuadPart = -((LONGLONG)usec * 10);
    SetWaitableTimer(t_tm, &due, 0, NULL, NULL, FALSE);
    HANDLE hs[2] = { (HANDLE)g_ja_evt, t_tm };
    DWORD r = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
    if (r == WAIT_OBJECT_0) { CancelWaitableTimer(t_tm); g_ja_n_evt++; }
    else {
        g_ja_n_tmo++;
        if (InterlockedCompareExchangePointer((void* volatile*)&g_ja_lw, NULL, (void*)lw) != (void*)lw)
            WaitForSingleObject((HANDLE)g_ja_evt, INFINITE);
    }
    if (ja_lockblock() == 2 && ((g_ja_n_evt + g_ja_n_tmo + g_ja_n_pre) & 0x3FFF) == 0) {
        fprintf(stderr, "[JA_LOCKBLOCK] evt=%lld tmo=%lld pre=%lld\n", g_ja_n_evt, g_ja_n_tmo, g_ja_n_pre);
        fflush(stderr);
    }
    return 1;
}
#endif

int64_t sys_timer_usleep(ppu_context* ctx)
{
#ifdef _WIN32
    if (g_ja_lw) ja_lockblock_poke();
#endif
    uint64_t usec = motorstorm_job_poll_usec(LV2_ARG_U64(ctx, 0), ctx->lr);
    { extern int cellSync_trywait_usleep(uint64_t usec);   /* SYNC_TRYWAIT (cellSync.c) */
      if (cellSync_trywait_usleep(usec)) return CELL_OK; }
    int pt_slot = -1; unsigned long long pt_t0 = 0;
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */
    { extern unsigned long long ps3_qpc_us(void);
      static int n=0; if (PS3_LOG_FIRST(n, 60))
        fprintf(stderr, "[WAIT] t=%lluus timer_usleep(%llu us) lr=0x%08llX cia=0x%08llX\n", ps3_qpc_us(),
        (unsigned long long)usec, (unsigned long long)ctx->lr, (unsigned long long)ctx->cia); }
    /* PS3_POLLTOP=<seconds>: name the usleep poll sites.
     *
     * A title that is "hung" is usually not blocked on anything -- every thread
     * is spinning on sys_timer_usleep waiting for a flag, and [BLOCKSUM] only
     * says "syscall 141, 12s". This histograms the callers over a window and
     * prints the top ones, so the answer is a guest address rather than a
     * count. Keyed on ctx->lr: a host-stack backtrace through lifted code has
     * no unwind tables and invents chains (see the Guitar Hero III writeup),
     * and lr is the only guest chain that survives.
     *
     * Deliberately unlocked: the counts are a diagnostic, and a lost increment
     * under a race cannot change which site is at the top of a 30k-per-second
     * poll. */
    { static long s_pt = -1;
      if (s_pt < 0) { const char* e = getenv("PS3_POLLTOP");
                      s_pt = e ? (long)strtoul(e, 0, 10) : 0;
                      if (s_pt < 0) s_pt = 0; }
      if (s_pt > 0) {
        enum { PT_MAX = 128 };
        static uint32_t pt_lr[PT_MAX]; static uint32_t pt_n[PT_MAX];
        static uint64_t pt_us[PT_MAX]; static int pt_used = 0;
        static uint32_t pt_tid[PT_MAX];
        static unsigned long long pt_win = 0;
        uint32_t lr = (uint32_t)ctx->lr;
        int i = 0;
        for (; i < pt_used; i++) if (pt_lr[i] == lr) break;
        if (i == pt_used && pt_used < PT_MAX) {
            pt_lr[pt_used] = lr;
            /* The thread matters as much as the site: "who is waiting" is the
             * half that says whether a poll is the engine idling or the main
             * thread stuck. */
            pt_tid[pt_used] = (uint32_t)ctx->thread_id;
            pt_used++;
        }
        if (i < PT_MAX) { pt_n[i]++; pt_us[i] += usec; pt_slot = i; }
        { extern unsigned long long ps3_qpc_us(void);
          unsigned long long now = ps3_qpc_us();
          if (!pt_win) pt_win = now;
          else if (now - pt_win >= (unsigned long long)s_pt * 1000000ull) {
            fprintf(stderr, "--- usleep poll sites (last %lds) ---\n", s_pt);
            for (int k = 0; k < 8; k++) {
              int best = -1;
              for (int j = 0; j < pt_used; j++)
                if (pt_n[j] && (best < 0 || pt_n[j] > pt_n[best])) best = j;
              if (best < 0) break;
              fprintf(stderr, "  %8u calls  %6llums slept  %6llums real  tid=%-3u lr=0x%08X\n",
                      pt_n[best], (unsigned long long)(pt_us[best] / 1000),
                      (unsigned long long)(s_pt_act[best] / 1000),
                      pt_tid[best], pt_lr[best]);
              pt_n[best] = 0;
            }
            fflush(stderr);
            for (int j = 0; j < pt_used; j++) { pt_n[j] = 0; pt_us[j] = 0; s_pt_act[j] = 0; }
            pt_win = now;
          } } } }

    /* PS3_WAIT_EP=<lr-hex>: histogram of wait EPISODES at one usleep site.
     * Consecutive sleeps from the same lr on the same thread with < 2 ms
     * between them form one episode; its length is how long the caller was
     * blocked. Prints every 10 s: count, mean, and buckets. */
    { static long s_we = -1;
      if (s_we < 0) { const char* e = getenv("PS3_WAIT_EP"); s_we = e ? (long)strtoul(e, 0, 16) : 0; }
      if (s_we && (uint32_t)ctx->lr == (uint32_t)s_we) {
        extern unsigned long long ps3_qpc_us(void);
        static __declspec(thread) unsigned long long t_first, t_last;
        static unsigned long long win0, ep_n, ep_sum, ep_max, sl_n, b[8];
        const unsigned long long now = ps3_qpc_us();
        if (t_last && now - t_last < 2000) { t_last = now; }
        else {
          if (t_last) { unsigned long long d = t_last - t_first + usec;
            ep_n++; ep_sum += d; if (d > ep_max) ep_max = d;
            int k = d < 250 ? 0 : d < 500 ? 1 : d < 1000 ? 2 : d < 2000 ? 3 : d < 4000 ? 4 : d < 8000 ? 5 : d < 16000 ? 6 : 7; b[k]++; }
          t_first = t_last = now; }
        sl_n++;
        if (!win0) win0 = now;
        if (now - win0 >= 10000000ull) {
          fprintf(stderr, "[wait-ep] lr=0x%08X 10s: eps=%llu sleeps=%llu mean=%lluus max=%lluus  <250:%llu <500:%llu <1k:%llu <2k:%llu <4k:%llu <8k:%llu <16k:%llu >=16k:%llu\n",
            (uint32_t)s_we, ep_n, sl_n, ep_n ? ep_sum / ep_n : 0, ep_max, b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7]);
          fflush(stderr); win0 = now; ep_n = ep_sum = ep_max = sl_n = 0; for (int i = 0; i < 8; i++) b[i] = 0; }
      } }

    /* PS3_WAIT_OBJ=<lr-hex>: when a usleep spin is reached from this return
     * address, dump the registers and the object they point at. A poll loop
     * tells you WHERE it is spinning; this tells you WHAT it is spinning on,
     * which is the part you actually need to find who never releases it. */
    { static long s_wo = -1, s_wo2 = 0;
      if (s_wo < 0) { const char* e = getenv("PS3_WAIT_OBJ"); char* x = 0;
                      s_wo = e ? (long)strtoul(e, &x, 16) : 0;
                      /* "lr1,lr2": watch two sites in one run. */
                      if (x && *x == ',') s_wo2 = (long)strtoul(x + 1, 0, 16); }
      if (s_wo && ((uint32_t)ctx->lr == (uint32_t)s_wo ||
                   (s_wo2 && (uint32_t)ctx->lr == (uint32_t)s_wo2))) {
        static int _n[2] = {0, 0};
        static unsigned _c[2] = {0, 0};  /* 1 in 4096 per site, so a hot poll site cannot starve the other */
        const int _si = (uint32_t)ctx->lr == (uint32_t)s_wo ? 0 : 1;
        if ((++_c[_si] & 0xFFFu) == 1u && PS3_LOG_FIRST(_n[_si], 30)) {
          /* Dump the words at EVERY plausible object register, not just r29.
           * Which register holds the object is per-title -- r29 was right for
           * the title this was written for and is a spin COUNTER in Guitar
           * Hero III, where the object is in r30/r31. Printing one guess makes
           * the tool silently report the wrong memory as "the thing it waits
           * on", which is worse than printing nothing. */
          fprintf(stderr, "[wait-obj] lr=0x%08X sleep=%lluus", (uint32_t)ctx->lr,
                  (unsigned long long)usec);
          static const int regs[] = { 26, 27, 28, 29, 30, 31, 3, 8, 10 };
          for (unsigned ri = 0; ri < sizeof regs / sizeof regs[0]; ri++) {
            const int r = regs[ri];
            const uint32_t o = (uint32_t)ctx->gpr[r];
            fprintf(stderr, "  r%d=0x%08X", r, o);
            /* Only deref something that looks like a guest pointer: a small
             * integer is a count, and dumping "memory at 4" is noise. */
            if (vm_base && o >= 0x10000u) {
              fprintf(stderr, "[");
              for (int w = 0; w < 4; w++) {
                const uint8_t* q = vm_base + o + (unsigned)w * 4u;
                uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                             ((uint32_t)q[2] << 8)  | (uint32_t)q[3];
                fprintf(stderr, "%s%08X", w ? " " : "", v);
              }
              fprintf(stderr, "]");
            }
          }
          /* Guest back chain: saved lr of each frame is at chain+0x10. */
          if (vm_base) {
            uint32_t f = (uint32_t)ctx->gpr[1];
            fprintf(stderr, "  bt:");
            for (int d = 0; d < 8 && f >= 0x10000u; d++) {
              const uint8_t* q = vm_base + f + 4u;   /* low word of back chain */
              uint32_t nf = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
              if (nf <= f || nf - f > 0x100000u) break;
              q = vm_base + nf + 0x14u;               /* low word of saved lr */
              uint32_t lr = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
              fprintf(stderr, " %08X", lr); f = nf;
            }
          }
          fprintf(stderr, "\n"); fflush(stderr);
        } } }

    /* POLLSITE: resolve the host chain of the 1ms poller (LBP bringup) to
     * guest functions -- names the stage that is starving. */
    { static int _ps = -1; if (_ps < 0) _ps = getenv("POLLSITE") ? 12 : 0;
      if (_ps > 0 && usec == 1000) { _ps--;
        extern void ppu_log_host_chain(const char*);
        ppu_log_host_chain("usleep1ms"); } }

    if (pt_slot >= 0) { extern unsigned long long ps3_qpc_us(void); pt_t0 = ps3_qpc_us(); }
#ifdef _WIN32
    /* USLEEP_JOBPOLL_SLEEP: the JobBatchHandler poll (lr 0x004AF6D0) either
     * sleeps on the high-resolution timer (1) or yield-spins below (0). The
     * timer's ~0.5 ms floor makes the main thread wait longer for its job
     * batches; the spin costs 0.4-0.65 of a core. Default 2: spin only while
     * the game is behind its frame rate and has more than 4 logical
     * processors (jobpoll_behind). Race mean, 60 mode, 2026-12-22, sleep/spin:
     * 6 E-cores 39.5/40.1, 8 E-cores 44.0/51.5, 4 P-cores + SMT 53.2/58.1,
     * 12 E-cores 54.1/57.1.
     * USLEEP_SUBMS_SLEEP=<us>: same for every sub-ms sleep of at least <us>. */
    static int s_jps = -1, s_sms = -1;
    if (s_jps < 0) { const char* e = getenv("USLEEP_JOBPOLL_SLEEP"); s_jps = e ? atoi(e) : 2; }
    if (s_sms < 0) { const char* e = getenv("USLEEP_SUBMS_SLEEP"); s_sms = e ? atoi(e) : 0; }
    const int sub_sleep = usec > 0 && usec < 1000 &&
        ((s_jps && (uint32_t)ctx->lr == 0x004AF6D0u && !(s_jps == 2 && s_jobpoll_behind)) || (s_sms > 0 && usec >= (uint64_t)s_sms));
    /* USLEEP_WINE_DELAY (default 1 under Wine/Proton, 0 on Windows): sleeps
     * under 2 ms go through NtDelayExecution, which Wine implements in-process
     * with select() (microsecond timeouts, no wineserver call). A waitable
     * timer is a wineserver object: every wait is a server round trip and its
     * timeout is rounded by the server's timer loop, so a guest usleep(30)
     * (the JobBatchHandler poll) or usleep(250) (the main thread's job-lock
     * back-off) can take far longer than asked on the Deck. The matched lock
     * back-off (LOCKWAKE shape) sleeps in USLEEP_WINE_SLICE-us slices (default
     * 40) and leaves as soon as the lock word reads 0, as the spin path does. */
    { static int s_wd = -1, s_wslice = -1, s_wmin = -1;
      typedef LONG (NTAPI *nt_delay_fn)(BOOLEAN, PLARGE_INTEGER);
      static nt_delay_fn s_ntd;
      if (s_wd < 0) {
          HMODULE nt = GetModuleHandleA("ntdll.dll");
          const char* e = getenv("USLEEP_WINE_DELAY");
          const int wine = nt && GetProcAddress(nt, "wine_get_version") != NULL;
          s_ntd = nt ? (nt_delay_fn)GetProcAddress(nt, "NtDelayExecution") : NULL;
          const char* sl = getenv("USLEEP_WINE_SLICE");
          s_wslice = sl ? atoi(sl) : 40; if (s_wslice < 1) s_wslice = 1;
          /* USLEEP_WINE_MIN (default 20): shorter sleeps keep the old path.
           * The main thread's SPU-task polls ask for ~1 us; through
           * NtDelayExecution they returned at once and main spun ~100k
           * polls a second, which lost FPS on the loaded Deck. */
          const char* mn = getenv("USLEEP_WINE_MIN");
          s_wmin = mn ? atoi(mn) : 20;
          s_wd = (e ? atoi(e) : wine) && s_ntd ? 1 : 0;
          if (s_wd) fprintf(stderr, "[usleep] short sleeps use NtDelayExecution (wine=%d, slice %d us)\n", wine, s_wslice);
      }
      if (s_wd && usec >= (uint64_t)(s_wmin > 0 ? s_wmin : 1) && usec < 2000) {
          const uint8_t* wlw = NULL;
          static int s_wlw = -1;
          if (s_wlw < 0) { const char* e = getenv("USLEEP_LOCKWAKE"); s_wlw = e ? atoi(e) : 1; }
          if (s_wlw && usec == 250 && vm_base && ctx->gpr[29] == ctx->gpr[31]) {
              const uint32_t a = (uint32_t)ctx->gpr[29];
              if (a >= 0x10000u && !(a & 3u)) {
                  const uint8_t* q = vm_base + a;
                  const uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                                     ((uint32_t)q[2] << 8)  | (uint32_t)q[3];
                  if (usleep_lock_word_matches(v, ctx->gpr[6], 0)) wlw = q;
              }
          }
          ensure_qpc_init();
          LARGE_INTEGER w0, wn;
          QueryPerformanceCounter(&w0);
          const int64_t wdl = w0.QuadPart + (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
          for (;;) {
              if (wlw && *(volatile const uint32_t*)wlw == 0) break;
              QueryPerformanceCounter(&wn);
              const int64_t rem = (wdl - wn.QuadPart) * 1000000LL / s_qpc_freq.QuadPart;
              if (rem <= 0) break;
              const int64_t d = wlw && rem > s_wslice ? s_wslice : rem;
              LARGE_INTEGER due; due.QuadPart = -(LONGLONG)d * 10;
              s_ntd(FALSE, &due);
          }
          goto wine_done;
      } }
    /* GCM_REF_WAIT (default 1, =0 restores the old path): the frame-fence
     * poll in func_0072E1E0 { while ((int)(ctrl->ref - target) < 0)
     * usleep(30); } (r8 = the GCM control block 0x20002000, read from [r30];
     * r10 = target; r11 = 0x8D) sleeps until the FIFO walker drains or
     * publishes a fence (cellGcm_ref_wait) instead of yield-spinning. Above
     * 8 logical CPUs (6-core/12-thread laptops included) the spin kept ppu
     * main ~0.9 core busy in 30 FPS mode, ~55% of it in this loop. */
    if (usec == 30 && vm_base && ctx->gpr[11] == 0x8D &&
        (uint32_t)ctx->gpr[8] == (VM_HLE_INJECT_BASE + 0x2000u)) {
        static int s_rw = -1;
        if (s_rw < 0) { const char* e = getenv("GCM_REF_WAIT"); s_rw = !(e && e[0] == '0'); }
        const uint32_t p30 = (uint32_t)ctx->gpr[30];
        if (s_rw && p30 >= 0x10000u && !(p30 & 3u) &&
            (((uint32_t)vm_base[p30] << 24) | ((uint32_t)vm_base[p30 + 1] << 16) |
             ((uint32_t)vm_base[p30 + 2] << 8) | (uint32_t)vm_base[p30 + 3]) == (uint32_t)ctx->gpr[8]) {
            extern int cellGcm_ref_wait(uint32_t target, unsigned max_us);
            cellGcm_ref_wait((uint32_t)ctx->gpr[10], 2000);
            goto wine_done;
        }
    }
    /* Use high-resolution sleep via waitable timer for better precision */
    if (usec >= 1000 || sub_sleep) {
        /* A plain waitable timer fires on the system timer tick, and Windows 11
         * ignores timeBeginPeriod(1) for a process whose window is hidden,
         * minimised or unfocused, so a guest usleep(1000) slept ~15.6 ms. The
         * race main thread polls this way, and it held races at ~9 fps. The
         * HIGH_RESOLUTION timer is precise regardless of focus (Win10 1803+).
         * One timer per thread, kept: creating one per call cost a kernel
         * object each time. USLEEP_HRT=0 restores the old timer. */
        static int hrt = -1;
        if (hrt < 0) { const char* e = getenv("USLEEP_HRT"); hrt = e ? atoi(e) : 1; }
        static __declspec(thread) HANDLE t_timer = NULL;
        HANDLE timer = t_timer;
        if (!timer) {
            timer = hrt ? CreateWaitableTimerExW(NULL, NULL,
                              0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                              TIMER_ALL_ACCESS) : NULL;
            if (!timer) timer = CreateWaitableTimerW(NULL, TRUE, NULL);
            t_timer = timer;
        }
        if (timer && (g_lat_flags & 1) && usec == 250 && vm_base && ctx->gpr[29] == ctx->gpr[31]) {
            const uint32_t a = (uint32_t)ctx->gpr[29];
            if (a >= 0x10000u && !(a & 3u) && usleep_lock_word_matches(ld_be32(a), ctx->gpr[6], 0) &&
                lkw_wait(a, timer)) goto wine_done;
        }
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -((LONGLONG)usec * 10); /* 100ns units, negative = relative */
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            /* USLEEP_JOBEVENT: the JobBatchHandler poll also wakes when an
             * SPU commits to a tracked line (spu_coherency.c). Its 30 us timer
             * sleep really lasts ~0.5 ms (the high-resolution timer's floor),
             * and the main thread waits on that poll ~1.3 ms a frame. Default:
             * on with 8+ usable logical CPUs (PC 60 fps race 58.3 -> 59.4), off
             * below (4 threads at 30 fps: 29.5 -> 28.9, the extra wakes cost
             * the cores the SPU workers need). =0 / =1 force it. */
            static int s_jev = -1, s_jev_env = -2;
            static ULONGLONG s_jev_t;
            if (s_jev_env == -2) { const char* e = getenv("USLEEP_JOBEVENT"); s_jev_env = e ? atoi(e) : -1; }
            if (s_jev_env >= 0) s_jev = s_jev_env;
            else if (s_jev < 0 || GetTickCount64() - s_jev_t > 2000) {
                /* Re-read now and then: the affinity can change after start. */
                DWORD_PTR pm = 0, sm = 0; int nc = 0;
                if (GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm))
                    for (; pm; pm &= pm - 1) nc++;
                s_jev = nc >= 8; s_jev_t = GetTickCount64();
            }
            extern volatile long g_jobwake_waiting; extern void* g_jobwake_evt;
            if ((s_jev || (g_lat_flags & 2)) && (uint32_t)ctx->lr == 0x004AF6D0u) {
                if (!g_jobwake_evt) {
                    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
                    if (InterlockedCompareExchangePointer(&g_jobwake_evt, ev, NULL)) CloseHandle(ev);
                }
                HANDLE hs[2] = { timer, (HANDLE)g_jobwake_evt };
                InterlockedExchange(&g_jobwake_waiting, 1);
                DWORD r = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
                InterlockedExchange(&g_jobwake_waiting, 0);
                if (r != WAIT_OBJECT_0) CancelWaitableTimer(timer);
            } else
            WaitForSingleObject(timer, INFINITE);
        } else {
            Sleep((DWORD)(usec / 1000));
        }
    } else if (usec > 0) {
        /* Sub-millisecond sleep. Sleep()/waitable timers round up to the
         * ~0.5-1 ms scheduler quantum, far too coarse for a guest that relies
         * on accurate microsecond pacing -- a short usleep() spin waiting on
         * another thread to make progress otherwise collapses to a single yield
         * and busy-spins at full speed (so the wait is effectively a no-op).
         * Busy-wait to a precise QPC deadline, yielding inside the spin
         * (SwitchToThread) so a sibling host thread the guest may be waiting on
         * still gets the core. Mirrors RPCS3's "Usleep Only" TSC busy-tail. */
        ensure_qpc_init();
        LARGE_INTEGER qpc_start, qpc_now;
        QueryPerformanceCounter(&qpc_start);
        const int64_t qpc_deadline = qpc_start.QuadPart +
            (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
        /* USLEEP_LOCKWAKE: the guest spinlock func_004B63F0 backs off with
         * usleep(250) and then re-tries the lock word at r29. In races the main
         * thread spent ~39% of its time in these sleeps (PS3_POLLTOP shows it
         * under the CALLER's lr, e.g. 0x0094CCA8: the lifted syscall does not
         * set lr) while the holder released far sooner. Leave the sleep once
         * the word reads 0 (free); the guest re-checks it, so an early return
         * is only a shorter backoff. Matched by the lock's register shape
         * (r29 == r31 -> word, r6 = the non-zero word it just read), not by
         * lr, since every caller has its own. USLEEP_LOCKWAKE=0 disables. */
        static int s_lw = -1;
        if (s_lw < 0) { const char* e = getenv("USLEEP_LOCKWAKE"); s_lw = e ? atoi(e) : 1; }
        /* USLEEP_LOCKREADY=1 also admits an already-free word. Extra saved
         * register checks identify the same one-bit lock before skipping its
         * backoff; unrelated sleeps keep their requested duration. */
        static int s_lr = -1;
        if (s_lr < 0) { const char* e = getenv("USLEEP_LOCKREADY"); s_lr = e && e[0] == '1'; }
        const uint8_t* lw = NULL;
        int lw_ready = 0;
        if (s_lw && usec == 250 && vm_base && ctx->gpr[29] == ctx->gpr[31]) {
            const uint32_t a = (uint32_t)ctx->gpr[29];
            if (a >= 0x10000u && !(a & 3u)) {
                const uint8_t* q = vm_base + a;
                const uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                                   ((uint32_t)q[2] << 8)  | (uint32_t)q[3];
                if (usleep_lock_word_matches(v, ctx->gpr[6], s_lr &&
                        ctx->gpr[28] == 1 && ctx->gpr[30] == (uint32_t)ctx->gpr[29])) {
                    lw = q; lw_ready = (v == 0);
                }
            }
        }
        /* USLEEP_FENCEWAKE: func_0072E1E0 polls a GPU label with usleep(30)
         * until (int32)(label[+8] - target) >= 0, where r8 = label struct
         * (read from [r30]) and r10 = target. Leave the sleep as soon as the
         * label passes; the guest re-tests it. Shape-matched (r3=30, r11=0x8D,
         * r8 == [r30]), not lr-matched. Default off: measured, the label never passes early and the sleep is already a precise 30 us, so main waits on the GPU itself. */
        static int s_fw = -1;
        if (s_fw < 0) { const char* e = getenv("USLEEP_FENCEWAKE"); s_fw = e ? atoi(e) : 0; }
        const uint8_t* fw = NULL; uint32_t fw_target = 0;
        if (s_fw && usec == 30 && vm_base && ctx->gpr[11] == 0x8D) {
            const uint32_t p30 = (uint32_t)ctx->gpr[30], p8 = (uint32_t)ctx->gpr[8];
            if (p30 >= 0x10000u && !(p30 & 3u) && p8 >= 0x10000u && !(p8 & 3u) &&
                (((uint32_t)vm_base[p30] << 24) | ((uint32_t)vm_base[p30 + 1] << 16) |
                 ((uint32_t)vm_base[p30 + 2] << 8) | (uint32_t)vm_base[p30 + 3]) == p8) {
                fw = vm_base + p8 + 8u; fw_target = (uint32_t)ctx->gpr[10];
            }
        }
        /* USLEEP_SPINPAUSE: for the matched lock/fence waits, spin on PAUSE
         * instead of SwitchToThread. A yield hands the core to any ready thread
         * for its quantum, so a 30 us poll measured ~150 us. Only these
         * shape-matched waits spin; other short sleeps keep yielding. */
        static int s_sp = -1;
        if (s_sp < 0) { const char* e = getenv("USLEEP_SPINPAUSE"); s_sp = e ? atoi(e) : 0; }
        /* USLEEP_JOBWAKE (default off): JobBatchHandler's poll func_004AF670
         * loops { func_004AC940(h); func_004AE908(h); usleep(200) } while
         * byte h[0x4064] != 0, h = r31. func_004AC940 walks the h[0x2050]
         * pending job objects at h+0x2054 and asks each, through vtable slot
         * 0x34, whether it is done. =2 logs those objects (diagnostic). */
        static int s_jw = -1;
        if (s_jw < 0) { const char* e = getenv("USLEEP_JOBWAKE"); s_jw = e ? atoi(e) : 0; }
        if (s_jw == 2 && (uint32_t)ctx->lr == 0x004AF6D0u && vm_base) {
            static unsigned jw_c = 0; static int jw_n = 0;
            const uint32_t h = (uint32_t)ctx->gpr[31];
            if ((++jw_c & 0x3FFu) == 1u && jw_n < 24 && h >= 0x10000u) {
                jw_n++;
                const uint32_t n = ld_be32(h + 0x2050);
                fprintf(stderr, "[jobwake] h=0x%08X n=%u busy=%u", h, n, vm_base[h + 0x4064]);
                for (uint32_t i = 0; i < n && i < 8; i++) {
                    const uint32_t o = ld_be32(h + 0x2054 + 4 * i);
                    if (o < 0x10000u) { fprintf(stderr, " | o=0x%08X", o); continue; }
                    const uint32_t vt = ld_be32(o), fd = vt >= 0x10000u ? ld_be32(vt + 0x34) : 0;
                    fprintf(stderr, " | o=0x%08X vt=0x%08X fn=0x%08X [", o, vt,
                            fd >= 0x10000u ? ld_be32(fd) : 0);
                    for (int w = 0; w < 16; w++) fprintf(stderr, "%s%08X", w ? " " : "", ld_be32(o + 4 * w));
                    fprintf(stderr, "]");
                }
                fprintf(stderr, "\n"); fflush(stderr);
            }
        }
        /* USLEEP_JOBSPIN=1: PAUSE-spin the JobBatchHandler poll (lr 0x004AF6D0)
         * too; its SwitchToThread yields stretch a 30 us poll several-fold. */
        static int s_js = -1;
        if (s_js < 0) { const char* e = getenv("USLEEP_JOBSPIN"); s_js = e ? atoi(e) : 0; }
        const int spin = (s_sp && (lw || fw)) || (s_js && (uint32_t)ctx->lr == 0x004AF6D0u);
        int lw_early = 0;
        unsigned it = 0;
        /* USLEEP_HYBRID=<us> (default 400; 0 = off): a plain sub-ms sleep of at
         * least that long (no lock/fence word to watch, no spin requested)
         * sleeps on a high-resolution timer until 250 us before the deadline
         * and yield-spins only the rest. The yield loop alone busy-runs the
         * whole sleep: the audio "Multistream PPU Update Thread" asks for
         * ~800 us ~800 times a second, which kept most of a core busy and took
         * it from main and the SPU lanes on 4-thread CPUs. */
        {
            static int s_hy = -1;
            if (s_hy < 0) { const char* e = getenv("USLEEP_HYBRID"); s_hy = e ? atoi(e) : 400; }
            if (s_hy > 0 && usec >= (uint64_t)s_hy && !lw && !fw && !spin) {
                static __declspec(thread) HANDLE t_hy;
                if (!t_hy) t_hy = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
                if (t_hy) {
                    LARGE_INTEGER due; due.QuadPart = -((LONGLONG)(usec - 250) * 10);
                    if (SetWaitableTimer(t_hy, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(t_hy, INFINITE);
                }
            }
        }
        if (lw && !lw_ready && ja_lockblock() && ja_lockblock_wait(lw, usec)) {
            lw = NULL; fw = NULL; /* handled: skip the spin */
            goto ja_done;
        }
        do {
            if (lw && *(volatile const uint32_t*)lw == 0) { lw_early = 1; break; }
            if (fw) {
                volatile const uint8_t* q = fw;
                uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                             ((uint32_t)q[2] << 8)  | (uint32_t)q[3];
                if ((int32_t)(v - fw_target) >= 0) break;
            }
            if (spin && (++it & 63u)) { YieldProcessor(); YieldProcessor(); }
            else SwitchToThread();
            QueryPerformanceCounter(&qpc_now);
        } while (qpc_now.QuadPart < qpc_deadline);
    ja_done:;
        if (s_fw == 2 && usec == 30) {
            static unsigned long long f_all, f_match, f_us, f_us_m;
            QueryPerformanceCounter(&qpc_now);
            unsigned long long us = (unsigned long long)((qpc_now.QuadPart - qpc_start.QuadPart) * 1000000LL / s_qpc_freq.QuadPart);
            f_all++; f_us += us; if (fw) { f_match++; f_us_m += us; }
            if ((f_all & 0xFFF) == 0) {
                fprintf(stderr, "[FENCEWAKE] usleep30=%llu avg=%lluus matched=%llu avg_m=%lluus\n",
                        f_all, f_us / f_all, f_match, f_match ? f_us_m / f_match : 0ull);
                fflush(stderr);
            }
        }
        if (lw && ld_on()) {
            QueryPerformanceCounter(&qpc_now);
            ld_wait(ctx, (uint32_t)ctx->gpr[29],
                    (unsigned long long)((qpc_now.QuadPart - qpc_start.QuadPart) * 1000000LL / s_qpc_freq.QuadPart));
        }
        /* USLEEP_LOCKWAKE=2: also print how often the lock sleep matched and
         * left early (unlocked counters; a diagnostic). */
        if (s_lw == 2 && usec == 250) {
            static unsigned long long n_all, n_match, n_early, n_ready;
            n_all++; if (lw) n_match++; if (lw_early) n_early++; if (lw_ready) n_ready++;
            if ((n_all & 0x3FFF) == 0) {
                fprintf(stderr, "[LOCKWAKE] usleep250=%llu matched=%llu early=%llu ready=%llu\n",
                        n_all, n_match, n_early, n_ready);
                fflush(stderr);
            }
        }
    }
wine_done:;
#else
    if (usec > 0) {
        struct timespec ts;
        ts.tv_sec  = (time_t)(usec / 1000000);
        ts.tv_nsec = (long)((usec % 1000000) * 1000);
        nanosleep(&ts, NULL);
    }
#endif
    if (pt_slot >= 0) { extern unsigned long long ps3_qpc_us(void); s_pt_act[pt_slot] += ps3_qpc_us() - pt_t0; }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_sleep
 *
 * r3 = seconds
 * -----------------------------------------------------------------------*/
int64_t sys_timer_sleep(ppu_context* ctx)
{
    uint32_t sec = LV2_ARG_U32(ctx, 0);
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */

#ifdef _WIN32
    Sleep(sec * 1000);
#else
    sleep(sec);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_current_time
 *
 * r3 = pointer to receive seconds (u64*)
 * r4 = pointer to receive nanoseconds (u64*)
 * -----------------------------------------------------------------------*/
/* LV2 144: r3/r4 point to signed BE32 minute offsets. The first is the
 * standard UTC offset; the second is the current seasonal adjustment.
 * Derive the adjustment instead of assuming every DST shift is 60 minutes. */
int64_t sys_time_get_timezone(ppu_context* ctx)
{
    uint32_t zone_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t dst_addr = LV2_ARG_PTR(ctx, 1);
    if (!zone_addr || !dst_addr || zone_addr > UINT32_MAX - 3 || dst_addr > UINT32_MAX - 3)
        return (int32_t)CELL_EFAULT;

    int32_t standard_minutes, daylight_minutes;
#ifdef _WIN32
    /* Ask the system, not the C runtime: _get_timezone and _get_dstbias do not exist in the msvcrt.dll that a
     * MinGW-w64 toolchain with the msvcrt runtime links against. Bias is minutes west of UTC. */
    TIME_ZONE_INFORMATION tz;
    DWORD zone_id = GetTimeZoneInformation(&tz);
    if (zone_id == TIME_ZONE_ID_INVALID)
        return (int32_t)CELL_EAGAIN;
    standard_minutes = -(int32_t)(tz.Bias + tz.StandardBias);
    daylight_minutes = zone_id == TIME_ZONE_ID_DAYLIGHT ? -(int32_t)(tz.DaylightBias - tz.StandardBias) : 0;
#else
    time_t now = time(NULL);
    struct tm local;
    if (!localtime_r(&now, &local)) return (int32_t)CELL_EAGAIN;
    daylight_minutes = 0;
    if (local.tm_isdst > 0) {
        struct tm standard = local;
        standard.tm_isdst = 0;
        time_t standard_epoch = mktime(&standard);
        if (standard_epoch == (time_t)-1) return (int32_t)CELL_EAGAIN;
        daylight_minutes = (int32_t)(difftime(standard_epoch, now) / 60);
    }
    standard_minutes = (int32_t)(local.tm_gmtoff / 60) - daylight_minutes;
#endif
    write_be32(zone_addr, (uint32_t)standard_minutes);
    write_be32(dst_addr, (uint32_t)daylight_minutes);
    return CELL_OK;
}

int64_t sys_time_get_current_time(ppu_context* ctx)
{
    uint32_t sec_addr  = LV2_ARG_PTR(ctx, 0);
    uint32_t nsec_addr = LV2_ARG_PTR(ctx, 1);

    uint64_t sec, nsec;

#ifdef _WIN32
    ensure_qpc_init();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    /* Convert QPC to seconds + nanoseconds */
    sec  = (uint64_t)(now.QuadPart / s_qpc_freq.QuadPart);
    uint64_t remainder = (uint64_t)(now.QuadPart % s_qpc_freq.QuadPart);
    nsec = (remainder * 1000000000ULL) / (uint64_t)s_qpc_freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    sec  = (uint64_t)ts.tv_sec;
    nsec = (uint64_t)ts.tv_nsec;
#endif

    if (sec_addr != 0) {
        write_be64(sec_addr, sec);
    }
    if (nsec_addr != 0) {
        write_be64(nsec_addr, nsec);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_timebase_frequency
 *
 * Returns the PS3 timebase frequency in r3.
 * -----------------------------------------------------------------------*/
int64_t sys_time_get_timebase_frequency(ppu_context* ctx)
{
    (void)ctx;
    return (int64_t)PS3_TIMEBASE_FREQ;
}

/* ---------------------------------------------------------------------------
 * Periodic timer thread
 * -----------------------------------------------------------------------*/

/* Forward declaration */
static void timer_send_event(sys_timer_info* t);

/* Microseconds on a monotonic host clock: the timer's expiration times. */
static uint64_t timer_now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return (uint64_t)(n.QuadPart / f.QuadPart) * 1000000ull +
           (uint64_t)(n.QuadPart % f.QuadPart) * 1000000ull / (uint64_t)f.QuadPart;
#else
    return host_monotonic_ns() / 1000ull;
#endif
}

#ifdef _WIN32
static DWORD WINAPI timer_thread_proc(LPVOID param)
{
    sys_timer_info* t = (sys_timer_info*)param;
    ps3_thread_name("lv2 timer");

    while (t->running) {
        DWORD ms = (DWORD)(t->period_usec / 1000);
        if (ms == 0) ms = 1;

        DWORD result = WaitForSingleObject(t->stop_event, ms);
        if (result == WAIT_OBJECT_0) {
            break; /* stop signaled */
        }

        if (t->running) {
            timer_send_event(t);
        }
    }

    return 0;
}
#else
static void* timer_thread_proc(void* param)
{
    sys_timer_info* t = (sys_timer_info*)param;

    pthread_mutex_lock(&t->mtx);
    while (!t->stop_flag) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(t->period_usec / 1000000);
        ts.tv_nsec += (long)((t->period_usec % 1000000) * 1000);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }

        int rc = pthread_cond_timedwait(&t->cv, &t->mtx, &ts);
        if (t->stop_flag) break;

        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&t->mtx);
            timer_send_event(t);
            pthread_mutex_lock(&t->mtx);
        }
    }
    pthread_mutex_unlock(&t->mtx);

    return NULL;
}
#endif

static void timer_send_event(sys_timer_info* t)
{
    if (t->event_queue_id <= 0 || t->event_queue_id > SYS_EVENT_QUEUE_MAX)
        return;

    sys_event_queue_info* q = &g_sys_event_queues[t->event_queue_id - 1];
    if (!q->active)
        return;

    sys_event_t evt;
    evt.source = t->source;
    /* lv2 (and RPCS3) deliver the connect's data1/data2 and, in data3, the
     * EXPIRATION TIME -- which advances every period. It was 0 here, so a
     * consumer that paces itself by the delta between ticks saw no time pass:
     * Twisted Metal's BoomRangBuss audio driver wakes on this timer, derives
     * how many blocks to service from data3, and serviced none, ever -- so
     * brb_StartSession timed out and every later BRB request hung. */
    evt.data1  = t->data1;
    evt.data2  = t->data2;
    evt.data3  = t->next_expire;
    t->next_expire += t->period_usec;

    /* Push event (ignore if queue full) */
#ifdef _WIN32
    EnterCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
#endif

    if (q->count < q->capacity) {
        q->buffer[q->tail] = evt;
        q->tail = (q->tail + 1) % q->capacity;
        q->count++;
#ifdef _WIN32
        WakeConditionVariable(&q->not_empty);
#else
        pthread_cond_signal(&q->not_empty);
#endif
    }

#ifdef _WIN32
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_unlock(&q->lock);
#endif
}

/* ---------------------------------------------------------------------------
 * sys_timer_create
 *
 * r3 = pointer to receive timer ID (u32*)
 * -----------------------------------------------------------------------*/
int64_t sys_timer_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);

    int slot = -1;
    for (int i = 0; i < SYS_TIMER_MAX; i++) {
        if (!g_sys_timers[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_EAGAIN;

    sys_timer_info* t = &g_sys_timers[slot];
    memset(t, 0, sizeof(*t));
    t->active  = 1;
    t->running = 0;
    t->event_queue_id = 0;

#ifdef _WIN32
    t->stop_event    = NULL;
    t->thread_handle = NULL;
    t->timer_handle  = NULL;
#else
    pthread_mutex_init(&t->mtx, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->stop_flag = 0;
#endif

    uint32_t timer_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, timer_id);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_destroy
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_destroy(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    /* Stop if running */
    if (t->running) {
        t->running = 0;
#ifdef _WIN32
        if (t->stop_event) SetEvent(t->stop_event);
        if (t->thread_handle) {
            WaitForSingleObject(t->thread_handle, 3000);
            CloseHandle(t->thread_handle);
        }
        if (t->stop_event) CloseHandle(t->stop_event);
#else
        pthread_mutex_lock(&t->mtx);
        t->stop_flag = 1;
        pthread_cond_signal(&t->cv);
        pthread_mutex_unlock(&t->mtx);
        pthread_join(t->thread, NULL);
        pthread_mutex_destroy(&t->mtx);
        pthread_cond_destroy(&t->cv);
#endif
    }

    t->active = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_connect_event_queue
 *
 * r3 = timer_id
 * r4 = queue_id
 * r5 = source
 * r6 = data1
 * -----------------------------------------------------------------------*/
int64_t sys_timer_connect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);
    uint32_t queue_id = LV2_ARG_U32(ctx, 1);
    uint64_t source   = LV2_ARG_U64(ctx, 2);
    uint64_t data1    = LV2_ARG_U64(ctx, 3);
    uint64_t data2    = LV2_ARG_U64(ctx, 4);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = (int32_t)queue_id;
    t->source         = source;
    t->data1          = data1;
    t->data2          = data2;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_disconnect_event_queue
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_disconnect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_start
 *
 * r3 = timer_id
 * r4 = base_time (absolute start time, 0 = now)
 * r5 = period_usec
 * -----------------------------------------------------------------------*/
int64_t sys_timer_start(ppu_context* ctx)
{
    uint32_t timer_id    = LV2_ARG_U32(ctx, 0);
    /* uint64_t base_time = LV2_ARG_U64(ctx, 1); -- ignored for now */
    uint64_t period      = LV2_ARG_U64(ctx, 2);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (t->running)
        return (int64_t)(int32_t)CELL_EBUSY;

    if (period == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    t->period_usec = period;
    t->running     = 1;
    t->next_expire = timer_now_us() + period;

#ifdef _WIN32
    t->stop_event    = CreateEventA(NULL, TRUE, FALSE, NULL);
    t->thread_handle = CreateThread(NULL, 0, timer_thread_proc, t, 0, NULL);
#else
    t->stop_flag = 0;
    pthread_create(&t->thread, NULL, timer_thread_proc, t);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_stop
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_stop(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (!t->running)
        return CELL_OK;

    t->running = 0;

#ifdef _WIN32
    if (t->stop_event) SetEvent(t->stop_event);
    if (t->thread_handle) {
        WaitForSingleObject(t->thread_handle, 3000);
        CloseHandle(t->thread_handle);
        t->thread_handle = NULL;
    }
    if (t->stop_event) {
        CloseHandle(t->stop_event);
        t->stop_event = NULL;
    }
#else
    pthread_mutex_lock(&t->mtx);
    t->stop_flag = 1;
    pthread_cond_signal(&t->cv);
    pthread_mutex_unlock(&t->mtx);
    pthread_join(t->thread, NULL);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 *
 * NOTE: There are syscall number collisions in the existing table:
 *   SYS_TIMER_USLEEP (141) == SYS_EVENT_FLAG_WAIT (141)
 *   SYS_TIMER_SLEEP  (142) == SYS_EVENT_FLAG_TRYWAIT (142)
 *   SYS_TIME_GET_CURRENT_TIME (145) == SYS_EVENT_FLAG_CANCEL (145)
 * The event flag handlers are registered separately and will win.
 * Timer sleep/time functions should be called via wrapper functions
 * or fixed syscall numbers should be assigned.
 * For now, we register the timer-specific syscalls that don't collide.
 * -----------------------------------------------------------------------*/
void sys_timer_init(lv2_syscall_table* tbl)
{
    memset(g_sys_timers, 0, sizeof(g_sys_timers));

#ifdef _WIN32
    ensure_qpc_init();
#endif

    lv2_syscall_register(tbl, SYS_TIMER_CREATE,                   sys_timer_create);
    lv2_syscall_register(tbl, SYS_TIMER_DESTROY,                  sys_timer_destroy);
    lv2_syscall_register(tbl, SYS_TIMER_START,                    sys_timer_start);
    lv2_syscall_register(tbl, SYS_TIMER_STOP,                     sys_timer_stop);
    lv2_syscall_register(tbl, SYS_TIMER_CONNECT_EVENT_QUEUE,      sys_timer_connect_event_queue);
    lv2_syscall_register(tbl, SYS_TIMER_DISCONNECT_EVENT_QUEUE,   sys_timer_disconnect_event_queue);

    /* These have conflicting numbers with event flag syscalls.
     * Register them here -- last registration wins. If events are
     * registered after timers, the event handlers will override.
     * The runtime should dispatch timer_usleep/sleep/get_current_time
     * via direct function calls instead. */
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEBASE_FREQUENCY, sys_time_get_timebase_frequency);
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEZONE, sys_time_get_timezone);

    /* Register these but be aware of collisions */
    lv2_syscall_register(tbl, SYS_TIMER_USLEEP,            sys_timer_usleep);
    lv2_syscall_register(tbl, SYS_TIMER_SLEEP,             sys_timer_sleep);
    lv2_syscall_register(tbl, SYS_TIME_GET_CURRENT_TIME,   sys_time_get_current_time);
}
