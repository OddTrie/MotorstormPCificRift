/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store. The one other unlocked path is a GETLLAR that re-reserves
 * a marked line (spu_coh_reserve_fast); its ordering argument is there.
 */

#include <stdlib.h>
#include "spu_coherency.h"
#include "spu_coh_bitmap.h"

#include <stdint.h>
#include <stdio.h>
#include "ps3emu/log_first.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * exclusion semantics, now shared. MSVC uses a bounded polite spin loop;
 * POSIX spins briefly and then parks on a mutex (see below).
 * ===========================================================================*/
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
#pragma comment(lib, "synchronization.lib")   /* WakeByAddressAll */
#define SPU_COH_WAKE_ADDR(p) WakeByAddressAll((PVOID)(p))
static volatile long g_lockline = 0;
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time. */
/* LOCKLINE_PARK (default 1): a short spin, then park on the lock word with
 * WaitOnAddress (Drepper's three-state futex mutex: 0 free, 1 held, 2 held with
 * waiters; unlock wakes one only when it was 2). The old loop spun 4096 pauses
 * (~85 us on Zen 2) between yields; on the Steam Deck, with more busy threads
 * than cores, a preempted owner kept every waiter spinning -- spu_wrch's
 * inlined copy of this loop was ~12% of the SPU task threads. Wine implements
 * WaitOnAddress with a futex. LOCKLINE_PARK=0 restores the old loop;
 * LOCKLINE_SPIN=<n> sets the spin count before parking (default 256). */
static int s_ll_park = -1, s_ll_spin = 256;
static void spu_lockline_cfg(void)
{
    const char* e = getenv("LOCKLINE_PARK");
    const char* s = getenv("LOCKLINE_SPIN");
    if (s && atoi(s) > 0) s_ll_spin = atoi(s);
    s_ll_park = (e && e[0] == '0') ? 0 : 1;
}
void spu_lockline_lock(void)
{
    if (__builtin_expect(_InterlockedCompareExchange(&g_lockline, 1, 0) == 0, 1)) return;
    if (__builtin_expect(s_ll_park < 0, 0)) spu_lockline_cfg();
    if (!s_ll_park) {
        unsigned spins = 0;
        while (_InterlockedExchange(&g_lockline, 1)) {
            do {
                _mm_pause();
                if (++spins >= 4096) { spins = 0; SwitchToThread(); }
            } while (g_lockline);
        }
        return;
    }
    for (int i = 0; i < s_ll_spin; i++) {
        _mm_pause();
        if (g_lockline == 0 && _InterlockedCompareExchange(&g_lockline, 1, 0) == 0) return;
    }
    /* Mark contended; whoever we take it from will wake us. */
    while (_InterlockedExchange(&g_lockline, 2) != 0) {
        long two = 2;
        WaitOnAddress((volatile VOID*)&g_lockline, &two, sizeof two, INFINITE);
    }
}
void spu_lockline_unlock(void)
{
    if (_InterlockedExchange(&g_lockline, 0) == 2)
        WakeByAddressSingle((PVOID)&g_lockline);
}
#elif defined(_WIN32)
/* Non-MSVC Windows keeps the plain spin, without a pthread dependency. */
#include <stdatomic.h>
static atomic_flag g_lockline = ATOMIC_FLAG_INIT;
void spu_lockline_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lockline, memory_order_acquire)) { } }
void spu_lockline_unlock(void) { atomic_flag_clear_explicit(&g_lockline, memory_order_release); }
#else
#include <pthread.h>
#include <time.h>
/* Every SPU reservation and every PPU coherent store takes this one lock, so
 * it is acquired very often and held very briefly (a line copy and a short
 * list walk). But its owner is an ordinary host thread: with more guest
 * threads than cores it can be preempted while holding the lock, and a bare
 * test-and-set loop then keeps every waiter spinning on a full core -- the
 * cores the owner needs to run again -- for the rest of its time slice.
 *
 * So: retry for up to 20 us, with exponentially spaced attempts so the
 * waiters do not keep pulling the lock's cache line away from its owner, and
 * then park on the mutex. A running owner releases well inside the spin; a
 * preempted one no longer costs the waiters their cores. The mutex keeps the
 * same non-recursive exclusion and acquire/release publication. */
static pthread_mutex_t g_lockline = PTHREAD_MUTEX_INITIALIZER;
static inline uint64_t spu_lockline_now_ns(void)
{
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}
static inline void spu_lockline_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
void spu_lockline_lock(void)
{
    if (!pthread_mutex_trylock(&g_lockline)) return;
    const uint64_t give_up = spu_lockline_now_ns() + 20000u;
    for (unsigned backoff = 16;; backoff = backoff < 1024u ? backoff * 2u : backoff) {
        for (unsigned i = 0; i < backoff; ++i) spu_lockline_relax();
        if (!pthread_mutex_trylock(&g_lockline)) return;
        if (spu_lockline_now_ns() >= give_up) break;
    }
    if (pthread_mutex_lock(&g_lockline)) abort();
}
void spu_lockline_unlock(void) { if (pthread_mutex_unlock(&g_lockline)) abort(); }
#endif

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

/* Exported at a fixed address: the lifted PPU store path (PPU_ST_LEAN2) reads it directly,
 * PORT_PPU_FASTMEM as 32-bit words, so it is word aligned. */
__attribute__((aligned(64))) unsigned char g_spu_coh_bitmap[SPU_COH_BITMAP_SZ];
#define s_coh_bitmap g_spu_coh_bitmap

/* g_spu_coh_bits (spu_coh_bitmap.h) stays NULL until the first GETLLAR
 * anywhere. That keeps the PPU fast path off the bitmap entirely for a title
 * that runs no SPU code, and keeps every existing test that stores through
 * vm_write* paying one compare against a hot global. Written under the lock;
 * read unlocked, where a stale NULL costs at most one missed event on the very
 * first reservation of the run. */

/* Every live virtual context may retain a reservation between scheduling
 * quanta; physical SPU count is not a bound on this set. All access is under
 * the lock-line lock. Nodes are removed before their context's lifetime ends. */
typedef struct spu_coh_entry {
    spu_context* ctx;
    struct spu_coh_entry* next;
} spu_coh_entry;
static spu_coh_entry* s_coh_ctxs;

/* The line each context reserved last, side by side: a commit checks them all in
 * a few cache lines instead of following a pointer to every context (two misses
 * each, ~20 contexts, on every atomic). A slot is only a hint and may be out of
 * date the safe way: it is written before the reservation is published and not
 * cleared when that ends, and a match still goes through spu_coh_holds. Slot
 * number + 1 is kept in ctx->coh_listed; contexts past the last slot get
 * SPU_COH_NOSLOT and are found by walking the list. */
#define SPU_COH_SLOTS  64
#define SPU_COH_NOSLOT (SPU_COH_SLOTS + 1)
static __attribute__((aligned(64))) uint32_t s_coh_line[SPU_COH_SLOTS];   /* line | 1, 0 = none */
static spu_context* s_coh_slot_ctx[SPU_COH_SLOTS];
static unsigned s_coh_slot_top;       /* slots ever used, rounded up to 4 */
static unsigned s_coh_unslotted;      /* listed contexts without a slot */

static inline void spu_coh_note_line(spu_context* ctx, uint32_t ea)
{
    const unsigned k = (unsigned)__atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED) - 1u;
    const uint32_t v = (ea & ~127u) | 1u;
    if (k < SPU_COH_SLOTS && __atomic_load_n(&s_coh_line[k], __ATOMIC_RELAXED) != v)
        __atomic_store_n(&s_coh_line[k], v, __ATOMIC_RELAXED);
}
static void spu_coh_slot_free(spu_context* ctx)      /* caller holds the lock-line lock */
{
    for (unsigned k = 0; k < s_coh_slot_top; k++)
        if (s_coh_slot_ctx[k] == ctx) { s_coh_slot_ctx[k] = NULL; __atomic_store_n(&s_coh_line[k], 0, __ATOMIC_RELAXED); return; }
    if (s_coh_unslotted) s_coh_unslotted--;
}
static spu_coh_watch* s_coh_watches;

unsigned long g_spu_lr_raise = 0;

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    /* Read before writing. The kernel reserves the same few lines over and
     * over, and a store of the same value still takes the cache line away
     * from every other core: each PPU store then missed on the pointer and on
     * the bitmap byte. */
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    if (!(s_coh_bitmap[line >> 3] & bit)) {
        s_coh_bitmap[line >> 3] |= bit;
        /* Mark before the line copy and before any later PUTLLC reads the
         * PPU CAS announcements (spu_coh_ppu_cas_begin). */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    if (!g_spu_coh_bits)
        g_spu_coh_bits = s_coh_bitmap;

    if (!ctx) return;
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next)
        if (entry->ctx == ctx) {
            /* Normally coh_listed still names the slot; a context reused in place was zeroed. */
            if (!__atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED)) {
                unsigned k = 0;
                while (k < s_coh_slot_top && s_coh_slot_ctx[k] != ctx) k++;
                __atomic_store_n(&ctx->coh_listed, k < s_coh_slot_top ? (int)k + 1 : SPU_COH_NOSLOT, __ATOMIC_RELAXED);
            }
            spu_coh_note_line(ctx, ea);
            return;
        }
    spu_coh_entry* entry = (spu_coh_entry*)malloc(sizeof(*entry));
    if (!entry) {
        fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* A missed holder loses invalidation events, including ABA. */
    }
    entry->ctx = ctx;
    entry->next = s_coh_ctxs;
    s_coh_ctxs = entry;
    unsigned k = 0;
    while (k < SPU_COH_SLOTS && s_coh_slot_ctx[k]) k++;
    if (k < SPU_COH_SLOTS) { s_coh_slot_ctx[k] = ctx; if (k >= s_coh_slot_top) s_coh_slot_top = (k + 4u) & ~3u; }
    else s_coh_unslotted++;
    __atomic_store_n(&ctx->coh_listed, k < SPU_COH_SLOTS ? (int)k + 1 : SPU_COH_NOSLOT, __ATOMIC_RELAXED);
    spu_coh_note_line(ctx, ea);
}

void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque)
{
    /* Arming the existing bitmap makes PPU stores/CAS and MFC writes use
     * the same serialized commit/notify path as SPU reservations. */
    spu_coh_reserve(NULL, ea);
    watch->line = ea & ~127u;
    watch->wake = wake;
    watch->opaque = opaque;
    watch->next = s_coh_watches;
    s_coh_watches = watch;
}

void spu_coh_watch_remove(spu_coh_watch* watch)
{
    for (spu_coh_watch** link = &s_coh_watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        watch->next = NULL;
        return;
    }
}

static void spu_coh_wake_watches(uint32_t line)
{
    for (spu_coh_watch* w = s_coh_watches; w; w = w->next)
        if (w->line == line) w->wake(w->opaque);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before removal would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_coh_entry* entry = *link;
        *link = entry->next;
        free(entry);
        spu_coh_slot_free(ctx);
        break;
    }
    __atomic_store_n(&ctx->coh_listed, 0, __ATOMIC_RELAXED);
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link;) {
        spu_coh_entry* entry = *link;
        uintptr_t c = (uintptr_t)entry->ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, entry->ctx->image_id);
            *link = entry->next;
            spu_coh_slot_free((spu_context*)c);
            free(entry);
        } else {
            link = &entry->next;
        }
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    return spu_coh_line_reserved(addr);
}

/* PPU atomics in flight on unmarked lines (see spu_coherency.h). Dekker
 * shape: the PPU announces (seq_cst RMW) and then reads the mark; the SPU's
 * first GETLLAR of a line stores the mark, fences, and its PUTLLC later reads
 * the announcements. Either the PPU sees the mark and takes the locked path,
 * or the PUTLLC sees the announcement and waits for that CAS to land, so its
 * compare catches it. Slots are per line hash, one cache line each. The race
 * it closes froze MotorStorm's main thread in a semaphore wait (2026-12-08):
 * the waiter count it had added with stwcx. was overwritten by an SPU post. */
typedef struct { volatile long n; char pad[60]; } spu_coh_cas_slot;
static __attribute__((aligned(64))) spu_coh_cas_slot s_ppu_cas[64];
static inline volatile long* spu_coh_cas_n(uint32_t ea) { return &s_ppu_cas[(ea >> 7) & 63u].n; }

int spu_coh_ppu_cas_begin(uint32_t ea)
{
    volatile long* n = spu_coh_cas_n(ea);
    __atomic_fetch_add(n, 1, __ATOMIC_SEQ_CST);
    if (spu_coh_line_reserved(ea)) {
        __atomic_fetch_sub(n, 1, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}

void spu_coh_ppu_cas_end(uint32_t ea)
{
    __atomic_fetch_sub(spu_coh_cas_n(ea), 1, __ATOMIC_RELEASE);
}

void spu_coh_ppu_cas_drain(uint32_t ea)
{
    volatile long* n = spu_coh_cas_n(ea);
    while (__atomic_load_n(n, __ATOMIC_ACQUIRE)) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
/* ppu_loader.cpp, when linked. The loader is compiled per game, so the host,
 * the fixtures and any build without it have no PPU reservations to break.
 * POSIX: a weak no-op definition the loader's overrides (a weak undefined
 * reference is not enough: ld64 only lets those stay unresolved for dylib
 * symbols). link.exe/lld-link: the linker's own default (see ppu_gcm_pump in
 * ppu_loader.cpp). */
#if defined(_MSC_VER)
void ppu_resv_break_line(uint32_t ea);
void ppu_resv_break_line_absent(uint32_t ea) { (void)ea; }
#pragma comment(linker, "/alternatename:ppu_resv_break_line=ppu_resv_break_line_absent")
#else
__attribute__((weak)) void ppu_resv_break_line(uint32_t ea) { (void)ea; }
#endif

/* ===========================================================================
 * GETLLAR without the lock-line lock
 *
 * Every SPURS policy module polls its workload lines with GETLLAR, so taking
 * the one global lock for each poll serialized every SPU on a 128-byte copy.
 * A poll is almost always a context that already holds a node in s_coh_ctxs
 * re-reading a line that is already marked, and for that case the lock buys
 * nothing the reservation itself does not:
 *
 *   reader (spu_coh_reserve_fast + caller)    writer (any notifier caller)
 *     resv_valid = 0, resv_ea = ea,             store the new line data
 *     resv_valid = 1                            spu_coh_writer_fence()
 *     seq_cst fence                             load resv_valid / resv_ea
 *     copy the line                             if they cover the line:
 *                                                 LR, resv_valid = 0
 *
 * This is the store-buffering (Dekker) shape: with a seq_cst fence between the
 * store and the load on both sides, the two fences are ordered, so at least
 * one side sees the other. Either the reader's copy already holds the write
 * (an ordinary GETLLAR after the store), or the writer sees the reservation
 * and ends it -- the reader may then hold a stale or torn copy, but its
 * PUTLLC fails and it has SPU_EVENT_LR, exactly as for a write landing just
 * after a locked GETLLAR. A writer that loads stale resv_valid/resv_ea is one
 * whose fence came first, so the copy already holds its data; at worst it
 * ends the new reservation spuriously. What the reader gives up is a copy
 * atomic against a writer's multi-store critical section, but such a copy is
 * always followed by that writer's notify, so the reservation is ended.
 *
 * Two preconditions keep every writer of the line on that right-hand side:
 *  - the line is already marked. Marks are never cleared, so every store path
 *    that checks spu_coh_is_reserved takes the notifier for this line.
 *  - ctx is already in s_coh_ctxs (coh_listed). The node was linked under the
 *    lock by an earlier GETLLAR of this same thread, so any writer whose
 *    critical section could overlap this read walks past it.
 * Anything else takes the lock and spu_coh_reserve as before.
 *
 * Writers still hold the lock-line lock, so they stay serialized with each
 * other and with PUTLLC's compare-and-commit; only the reader stopped
 * waiting. resv_valid and resv_ea are accessed atomically on both sides of
 * the race; everything else about a reservation is still only touched by the
 * owning thread or under the lock.
 * ===========================================================================*/
static inline void spu_coh_writer_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

static inline int spu_coh_holds(const spu_context* c, uint32_t line)
{
    return __atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) &&
           (__atomic_load_n(&c->resv_ea, __ATOMIC_RELAXED) & ~127u) == line;
}

int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea)
{
    if (!ctx || !__atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED) ||
        !spu_coh_is_reserved(ea))
        return 0;
    /* Retire any older reservation before retargeting it. The fence is what
     * the argument above rests on. */
    __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_ea, ea, __ATOMIC_RELAXED);
    spu_coh_note_line(ctx, ea);      /* before the fence, like the reservation itself */
    __atomic_store_n(&ctx->resv_valid, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 1;
}

#ifndef SPU_COH_WAKE_ADDR
#define SPU_COH_WAKE_ADDR(p) ((void)(p))   /* the GETLLAR sleep is Windows-only */
#endif

/* USLEEP_JOBEVENT (sys_timer.c): the JobBatchHandler poll waits on this event
 * as well as its timer, and an SPU/PPU commit to a reservation-tracked line
 * (how SPU jobs publish completion) sets it, so the poll wakes on completion
 * instead of at the end of its 200 us sleep. Set only while a poller waits. */
#ifdef _WIN32
volatile long g_jobwake_waiting = 0;
void* g_jobwake_evt = NULL;
static inline void spu_jobwake_kick(void)
{
    if (g_jobwake_waiting && _InterlockedExchange(&g_jobwake_waiting, 0))
        SetEvent((HANDLE)g_jobwake_evt);
}
#else
static inline void spu_jobwake_kick(void) {}
#endif

/* End c's reservation of this line. */
static inline void spu_coh_end_resv(spu_context* c, uint32_t line)
{
    if (!spu_coh_holds(c, line)) return;
    SPU_EVENT_SET(c, SPU_EVENT_LR);
    __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELEASE);   /* reservation lost, PUTLLC must fail */
    SPU_COH_WAKE_ADDR(&c->resv_valid);   /* a GETLLAR spinner parked on it */
    /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
     * always fails for "no reservation" is useless without knowing who
     * took it away -- a peer SPU, or the PPU committing to the line. */
    { static int s_w = -1;
      if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
      if (s_w) { static unsigned long long n;
          if ((++n % 200000) == 1)
              fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                      n, line, c->image_id, (void*)c); } }
    g_spu_lr_raise++;
    /* The event_status store has to be visible before the wake. The
     * waiter re-polls its predicate on a timeout as well, so a
     * straggling store costs latency and not the wakeup itself. */
    spu_ch_wake(c);
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    const uint32_t line = ea & ~127u;
    spu_jobwake_kick();
    ppu_resv_break_line(ea);
    spu_coh_writer_fence();
    spu_coh_wake_watches(line);
    if (__builtin_expect(s_coh_unslotted != 0, 0)) {
        for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next)
            if (entry->ctx && (const void*)entry->ctx != self) spu_coh_end_resv(entry->ctx, line);
        return;
    }
    const uint32_t v = line | 1u;
    for (unsigned k = 0; k < s_coh_slot_top; k += 4) {
        const uint32_t* const q = &s_coh_line[k];
        if (__builtin_expect((__atomic_load_n(&q[0], __ATOMIC_RELAXED) == v) | (__atomic_load_n(&q[1], __ATOMIC_RELAXED) == v) |
                             (__atomic_load_n(&q[2], __ATOMIC_RELAXED) == v) | (__atomic_load_n(&q[3], __ATOMIC_RELAXED) == v), 0))
            for (unsigned m = k; m < k + 4; m++) {
                spu_context* const c = s_coh_slot_ctx[m];
                if (c && (const void*)c != self && __atomic_load_n(&s_coh_line[m], __ATOMIC_RELAXED) == v) spu_coh_end_resv(c, line);
            }
    }
}

void spu_coh_notify_write(uint32_t ea) { spu_coh_notify_write_except(ea, NULL); }

#ifdef __cplusplus
}
#endif
