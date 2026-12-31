/* SPU_DRAIN trampoline model -- runtime state + stub hooks (faithful-adopt).
 *
 * Milestone 1 lands the execution-model plumbing; the per-transfer hooks
 * (lockstep gate, flight recorder, SPURS task-launch) are inert stubs here and
 * gain real bodies in their own milestones. Keeping them as real out-of-line
 * functions (not macros) means the SPU_DRAIN/SPU_RET call sites are already in
 * place -- later milestones only replace the bodies. */
#include "spu_context.h"
#include "spu_lockstep.h"
#include <setjmp.h>
/* setjmp/longjmp also save and restore the signal mask on POSIX: one
 * sigprocmask system call per halt, stack reset or task resume. These frames
 * never cross a signal handler, so the mask is the same at both ends. */
#if defined(_WIN32)
#define SPU_SETJMP(env) setjmp(env)
#define SPU_LONGJMP(env, v) longjmp(env, v)
#else
#define SPU_SETJMP(env) _setjmp(env)
#define SPU_LONGJMP(env, v) _longjmp(env, v)
#endif

/* See spu_context.h `irq_frame`. */
typedef struct spu_irq_frame {
    jmp_buf               env;
    struct spu_irq_frame* prev;
    uint32_t              depth;
    int                   image_id;
} spu_irq_frame;

/* Pending cross-function transfer target for this host thread's SPU context. */
SPU_THREAD_LOCAL void (SPU_FN *g_spu_trampoline_fn)(spu_context*) = 0;
SPU_THREAD_LOCAL uint32_t g_spu_pch[8];
SPU_THREAD_LOCAL unsigned g_spu_pch_n;

/* yz_lockstep_tick now has its real body in spu_lockstep.c (milestone 2). */

/* SPURS task-launch interception at a trampoline hop (milestone: SPURS kernel).
 * No-op until then. */

/* PM flow trace (SPURS_PM_FLOW=1): record every cross-function transfer of ONE
 * policy-module run (the ctx spurs_policy.c arms) so the post-claim decision
 * path can be reconstructed offline. Written by the drain-loop hook below;
 * armed/dumped by spu_run_policy_module. */
uint32_t          g_pm_flow_buf[8192];
volatile unsigned g_pm_flow_n = 0;
void* volatile    g_pm_flow_ctx = 0;

#include <stdlib.h>
#include <stdio.h>
#include "ps3emu/log_first.h"

/* Sync-model ring-drain: the wwsjob PM's job ring drains only when jobs mark
 * their record's "done" bit (0x8000 in the record's first halfword @LS 0xDF0).
 * On hardware the async load-completion INTERRUPT sets it; our loads complete
 * synchronously, so a job whose code never got a ring slot stays "pending"
 * forever and the ring deadlocks (scan re-bails at LS 0x2318). When we observe
 * that bail spin, the in-flight loads HAVE in fact completed in our model, so
 * set the done bit on the pending records -- the faithful sync equivalent of
 * the completion interrupt. Env SPU_JOBDRAIN (default off while validating). */
extern void spu_halt(spu_context*);
/* Last 32 drain steps on this host thread (pc), for post-mortems of a run that
 * ended where it should not have (spurs_policy.c, [pm-end]). */
/* One thread-local object: every Darwin TLV access is a call, and this runs
 * on every drain transfer. */
typedef struct spu_recent_history { uint32_t pc[32]; uint32_t n; } spu_recent_history;
static _Thread_local spu_recent_history t_recent;
unsigned spu_recent_pcs(uint32_t* out, unsigned max)
{
    unsigned n = t_recent.n < 32 ? t_recent.n : 32, k = n < max ? n : max;
    for (unsigned i = 0; i < k; i++) out[i] = t_recent.pc[(t_recent.n - k + i) & 31];
    return k;
}

#if defined(_MSC_VER)
#define SPU_DRAIN_COLD __declspec(noinline)
#define SPU_DRAIN_INLINE static __forceinline
#else
#define SPU_DRAIN_COLD __attribute__((noinline, cold))
#define SPU_DRAIN_INLINE static inline __attribute__((always_inline))
#endif
static SPU_DRAIN_COLD void spu_task_launch_slow(spu_context* ctx);

/* Any of the step diagnostics below armed by the environment. */
static int spu_task_launch_diagnostics(void)
{
    static int s_on = -1;
    if (s_on < 0)
        s_on = getenv("SPU_NO_LS0_END") || getenv("SPU_EXITTRACE") ||
               getenv("SPU_STEPTRACE") || getenv("SPU_JOBDRAIN");
    return s_on;
}

/* A drain may resolve the history TLS address once for its owning frame.
 * Keep checkpoint order: stack reset can unwind before steps increment, and
 * guest calls can change PM-flow, PC and steps before the next hop. */
SPU_DRAIN_INLINE void spu_task_launch_check_inline(spu_context* ctx, void* fn,
                                                  spu_recent_history* recent)
{
    recent->pc[recent->n++ & 31] = (uint32_t)ctx->pc & SPU_LS_MASK;
    extern void spu_check_stack_reset(spu_context*, void (SPU_FN *)(spu_context*));
    if (spu_stack_reset_needed(ctx))
        spu_check_stack_reset(ctx, (void (SPU_FN *)(spu_context*))fn);
    if (!spu_task_launch_diagnostics() && !g_pm_flow_ctx &&
        (!ctx->steps || (ctx->pc & SPU_LS_MASK))) {
        ctx->steps++;
        return;
    }
    spu_task_launch_slow(ctx);
}

/* Preserve the public checkpoint for generated and independent callers. */
/* SPU_DIRECT (spu_context.h) skips the per-step work of the drain loops, so
 * PS3_SPU_DIRECT=0 and the diagnostics that watch every step keep it off:
 * SPU_LOCKSTEP (the quantum tick), SPU_TAILRET (SPU_DRAIN's return check),
 * SPU_PCHIST, SPU_NO_LS0_END, SPU_EXITTRACE, SPU_STEPTRACE, SPU_JOBDRAIN and
 * SPURS_PM_FLOW. */
volatile int g_spu_direct = -1;
void spu_direct_init(void)
{
    if (g_spu_direct >= 0) return;
    static const char* const diag[] = {
        "SPU_LOCKSTEP", "SPU_TAILRET", "SPU_PCHIST", "SPU_NO_LS0_END", "SPU_EXITTRACE",
        "SPU_STEPTRACE", "SPU_JOBDRAIN", "SPURS_PM_FLOW",
    };
    const char* e = getenv("PS3_SPU_DIRECT");
    int on = !(e && e[0] == '0' && !e[1]);
    const char* why = on ? NULL : "PS3_SPU_DIRECT=0";
    for (unsigned i = 0; on && i < sizeof diag / sizeof diag[0]; i++) {
        const char* d = getenv(diag[i]);
        if (d && *d && strcmp(d, "0")) { on = 0; why = diag[i]; }
    }
#ifndef SPU_DIRECT_TAILCALLS
    on = 0; why = "no musttail in this compiler";
#endif
    if (!on) fprintf(stderr, "[spu] direct tail calls off (%s)\n", why);
    g_spu_direct = on;
}

/* Native SPU regions (tools/spu_region.py, spu_context.h). SPU_REGION=0 runs
 * the lifted code, =2 checks each region against it. */
int g_spu_region = -1;
/* spu_verlet.h */
int g_spu_verlet = -1;
int spu_verlet_init(void)
{
    const char* e = getenv("SPU_VERLET");
    int m = (e && *e) ? atoi(e) : 1;
    if (m < 0 || m > 2) m = 1;
    if (m != 1) fprintf(stderr, "[spu-verlet] mode %d\n", m);
    return g_spu_verlet = m;
}
void spu_verlet_note(int kind, uint32_t at)
{
    static volatile long n[3];
    if (kind < 0 || kind > 2) return;
    n[kind]++;
    if (kind == 1 && n[1] <= 20) fprintf(stderr, "[spu-verlet] MISMATCH before pair 0x%05X\n", at);
    if (kind != 1 && (n[0] + n[2]) % 200000 == 0)
        fprintf(stderr, "[spu-verlet] %ld steps equal, %ld different, %ld left to the lifted code\n", n[0], n[1], n[2]);
}

/* spu_nat.h: the hand-written native routines. */
#include "spu_nat.h"
spu_nat g_nat_cull = { "CULL", -1 }, g_nat_rain = { "RAIN", -1 }, g_nat_bsort = { "BSORT", -1 }, g_nat_vpc = { "VPC", -1 }, g_nat_leaf = { "LEAF", -1 }, g_nat_sway = { "SWAY", -1 }, g_nat_plant = { "PLANT", -1 }, g_nat_mix = { "MIX", -1 }, g_nat_rsmp = { "RSMP", -1 }, g_nat_part = { "PART", -1 };
int spu_nat_init(spu_nat* r)
{
    char k[32]; snprintf(k, sizeof k, "SPU_%s", r->name);
    const char* e = getenv(k);
    if (!e || !*e) e = getenv("SPU_NATIVE");
    /* MIXER is off unless asked for: it loses streams, so sounds go missing (GitHub #42). SPU_MIXER=1 turns it on. */
    int m = (e && *e) ? atoi(e) : strcmp(r->name, "MIXER") != 0;
    if (m < 0 || m > 3) m = 1;
    if (m != 1) fprintf(stderr, "[spu-nat] %s mode %d\n", r->name, m);
    return r->mode = m;
}
void spu_nat_note(spu_nat* r, int bad, int left, uint32_t n)
{
    long long c = __atomic_add_fetch(&r->calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&r->items, n, __ATOMIC_RELAXED);
    if (left) {
        long long l = __atomic_add_fetch(&r->left, 1, __ATOMIC_RELAXED);
        if (l <= 5 || l % 5000 == 0) fprintf(stderr, "[spu-nat] %s gave up at line %d (%lld times)\n", r->name, left, l);
    }
    if (bad && __atomic_add_fetch(&r->diff, 1, __ATOMIC_RELAXED) <= 20) fprintf(stderr, "[spu-nat] %s MISMATCH %d, %u items\n", r->name, bad, n);
    if (c == 100 || c == 1000 || (c % 5000 == 0 && (c < 50000 || c % 50000 == 0)))
        fprintf(stderr, "[spu-nat] %s %lld calls, %lld items, %lld different, %lld left to the lifted code\n", r->name, c, r->items, r->diff, r->left);
}
void spu_nat_time(spu_nat* r, int native, uint32_t n, uint64_t cycles)
{
    if (cycles > 400000000u) return;      /* the thread was switched out */
    __atomic_fetch_add(&r->cyc[native], (long long)cycles, __ATOMIC_RELAXED); __atomic_fetch_add(&r->in[native], n, __ATOMIC_RELAXED);
    long long c = __atomic_add_fetch(&r->c[native], 1, __ATOMIC_RELAXED);
    if (native && (c == 25 || c == 100 || c == 1000 || c % 5000 == 0) && r->in[0] && r->in[1])
        fprintf(stderr, "[spu-nat] %s cycles per item: lifted %.0f, native %.0f (%lld / %lld calls)\n", r->name,
                (double)r->cyc[0] / r->in[0], (double)r->cyc[1] / r->in[1], r->c[0], r->c[1]);
}

/* spu_ripple.h: the batched ripple loop (Riptide). SPU_RIPPLE=0 off, 2 compare. */
int g_spu_ripple = -1;
int spu_ripple_init(void)
{
    const char* e = getenv("SPU_RIPPLE");
    int m = (e && *e) ? atoi(e) : 1;
    if (m < 0 || m > 2) m = 1;
    if (m != 1) fprintf(stderr, "[spu-ripple] mode %d\n", m);
    return g_spu_ripple = m;
}
void spu_ripple_note(int kind, uint32_t at)
{
    static volatile long n[3];
    if (kind < 0 || kind > 2) return;
    __atomic_fetch_add(&n[kind], 1, __ATOMIC_RELAXED);
    if (kind == 1 && n[1] <= 20) fprintf(stderr, "[spu-ripple] MISMATCH at 0x%05X\n", at);
    if (kind != 1 && (n[0] + n[2]) % 200000 == 0)
        fprintf(stderr, "[spu-ripple] %ld points equal, %ld different, %ld left to the lifted code\n", n[0], n[1], n[2]);
}

int spu_region_init(void)
{
    const char* e = getenv("SPU_REGION");
    int m = (e && *e) ? atoi(e) : 1;
    if (m < 0 || m > 2) m = 1;
    if (m != 1) fprintf(stderr, "[spu-region] mode %d (%s)\n", m,
                        m == 0 ? "lifted code" : "verify against lifted code");
    g_spu_region = m;
    return m;
}

/* SPU_REGION=2: run the region and the lifted code from the same state and
 * compare what each leaves: the 128 registers, LS, pc, image and the pending
 * transfer. The lifted result is kept. Only for regions with no channel work
 * (spu_region.py says so): anything a region does outside LS would run twice. */
static SPU_THREAD_LOCAL struct { u128 gpr[128]; uint8_t* ls; } t_rgv[3];
#if defined(_M_X64) || defined(__x86_64__)
#include <intrin.h>
static inline unsigned long long spu_region_tsc(void) { return __rdtsc(); }
#else
static inline unsigned long long spu_region_tsc(void) { return 0; }
#endif
/* Per-region counters (racy across lanes; only a report). Also times both
 * runs: which one goes first alternates, both start from a just-copied LS. */
static struct { const char* name; long runs, bad; unsigned long long cr, cl; } s_rgst[32];
void spu_region_verify(spu_context* ctx, void (SPU_FN *rf)(spu_context*), void (SPU_FN *lf)(spu_context*),
                       const char* name)
{
    int si = 0;
    while (si < 31 && s_rgst[si].name && s_rgst[si].name != name) si++;
    s_rgst[si].name = name;
    for (int i = 0; i < 3; i++)
        if (!t_rgv[i].ls) t_rgv[i].ls = (uint8_t*)malloc(SPU_LS_SIZE);
    if (!t_rgv[0].ls || !t_rgv[1].ls || !t_rgv[2].ls) { lf(ctx); return; }
    /* t_rgv[0] = the entry state, [1] = the region's result, [2] = the lifted result */
    memcpy(t_rgv[0].gpr, ctx->gpr, sizeof t_rgv[0].gpr);
    memcpy(t_rgv[0].ls, ctx->ls, SPU_LS_SIZE);
    const uint32_t pc0 = ctx->pc; const int img0 = ctx->image_id;
    void (*const tr0)(spu_context*) = g_spu_trampoline_fn;
    uint32_t pc_o[2]; int img_o[2]; void (*tr_o[2])(spu_context*); unsigned long long cyc[2];
    const long runs = ++s_rgst[si].runs;
    for (int k = 0; k < 2; k++) {
        const int which = (runs & 1) ? 1 - k : k;      /* 0 = region, 1 = lifted */
        if (k) {
            memcpy(ctx->gpr, t_rgv[0].gpr, sizeof t_rgv[0].gpr);
            memcpy(ctx->ls, t_rgv[0].ls, SPU_LS_SIZE);
            ctx->pc = pc0; ctx->image_id = img0; g_spu_trampoline_fn = tr0;
        }
        const unsigned long long c0 = spu_region_tsc();
        (which ? lf : rf)(ctx);
        cyc[which] = spu_region_tsc() - c0;
        pc_o[which] = ctx->pc; img_o[which] = ctx->image_id; tr_o[which] = g_spu_trampoline_fn;
        memcpy(t_rgv[1 + which].gpr, ctx->gpr, sizeof ctx->gpr);
        memcpy(t_rgv[1 + which].ls, ctx->ls, SPU_LS_SIZE);
    }
    /* Keep the lifted result. */
    memcpy(ctx->gpr, t_rgv[2].gpr, sizeof ctx->gpr);
    memcpy(ctx->ls, t_rgv[2].ls, SPU_LS_SIZE);
    ctx->pc = pc_o[1]; ctx->image_id = img_o[1]; g_spu_trampoline_fn = tr_o[1];
    s_rgst[si].cr += cyc[0]; s_rgst[si].cl += cyc[1];

    int bad = 0, first_r = -1; uint32_t first_ls = 0xFFFFFFFFu;
    const u128* gr = t_rgv[1].gpr; const u128* gl = t_rgv[2].gpr;
    for (int r = 0; r < 128; r++)
        if (memcmp(&gr[r], &gl[r], 16)) { if (first_r < 0) first_r = r; bad++; }
    for (uint32_t o = 0; o < SPU_LS_SIZE; o += 16)
        if (memcmp(t_rgv[1].ls + o, t_rgv[2].ls + o, 16)) { if (first_ls == 0xFFFFFFFFu) first_ls = o; bad++; }
    if (pc_o[0] != pc_o[1] || img_o[0] != img_o[1] || tr_o[0] != tr_o[1]) bad++;
    if (bad && ++s_rgst[si].bad <= 10) {
        fprintf(stderr, "[spu-region] MISMATCH %s: %d diffs; first reg %d", name, bad, first_r);
        if (first_r >= 0)
            fprintf(stderr, " (region %08X %08X %08X %08X, lifted %08X %08X %08X %08X)",
                    gr[first_r]._u32[0], gr[first_r]._u32[1], gr[first_r]._u32[2], gr[first_r]._u32[3],
                    gl[first_r]._u32[0], gl[first_r]._u32[1], gl[first_r]._u32[2], gl[first_r]._u32[3]);
        fprintf(stderr, "; first LS 0x%05X; pc %05X/%05X img %d/%d tramp %s\n",
                first_ls, pc_o[0] & SPU_LS_MASK, pc_o[1] & SPU_LS_MASK,
                img_o[0], img_o[1], tr_o[0] == tr_o[1] ? "same" : "DIFF");
    }
    if ((runs & (runs - 1)) == 0 && runs >= 64)
        fprintf(stderr, "[spu-region] verify %s: %ld runs, %ld mismatched; cycles region/lifted %.3f (%.0f / %.0f per run)\n",
                name, runs, s_rgst[si].bad,
                s_rgst[si].cl ? (double)s_rgst[si].cr / (double)s_rgst[si].cl : 0.0,
                (double)s_rgst[si].cr / runs, (double)s_rgst[si].cl / runs);
}

/* PORT_SPU_FP_NATIVE diagnostic (SPU_FP_NATIVE=2): float results outside the
 * IEEE single range, per lifted file, logged at powers of two. */
void spu_fpn_note(const char* file)
{
    static struct { const char* f; unsigned long long n; } t[64];
    int i = 0;
    while (i < 63 && t[i].f && t[i].f != file) i++;
    t[i].f = file;
    unsigned long long n = ++t[i].n;
    if ((n & (n - 1)) == 0)
        fprintf(stderr, "[spu-fpn] %s: %llu results out of range\n", file, n);
}

/* SPU_FIXDIAG=1: exact-float fixes (spu__xq_fixv) per call site, every 10 s. Kind per failing
 * lane: E = an input with SPU exponent 255 (x86 inf/NaN), else O = the result overflowed. */
#include <intrin.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
int g_spu_fixdiag = -1;
static int spu_fixdiag_init(void) { const char* e = getenv("SPU_FIXDIAG"); g_spu_fixdiag = (e && *e == '1'); return g_spu_fixdiag; }
void spu_fixdiag_note(void* ra, const char* file, unsigned op, __m128i ok, __m128i a, __m128i b, __m128i c)
{
    if (g_spu_fixdiag < 0 && !spu_fixdiag_init()) return;
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { void* ra; const char* f; unsigned op; unsigned long long n, e, o; } t[256];
    static unsigned long long t0, tot;
    uint32_t A[4], B[4], C[4], K[4];
    _mm_storeu_si128((__m128i*)A, a); _mm_storeu_si128((__m128i*)B, b); _mm_storeu_si128((__m128i*)C, c); _mm_storeu_si128((__m128i*)K, ok);
    int ne = 0, no = 0;
    for (int i = 0; i < 4; i++) {
        if (K[i]) continue;
        const int ex = ((A[i] >> 23) & 0xFF) == 0xFF || ((B[i] >> 23) & 0xFF) == 0xFF || (op == 2 && ((C[i] >> 23) & 0xFF) == 0xFF);
        if (ex) ne++; else no++;
    }
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 255 && t[i].ra && t[i].ra != ra) i++;
    t[i].ra = ra; t[i].f = file; t[i].op = op; t[i].n++; t[i].e += ne; t[i].o += no; tot++;
    const unsigned long long now = GetTickCount64();
    if (!t0) t0 = now;
    if (now - t0 > 10000) {
        HMODULE m = GetModuleHandleA(NULL);
        fprintf(stderr, "[spu-fix] 10 s: %llu fixes\n", tot);
        for (int k = 0; k < 12; k++) {
            int b = -1;
            for (int j = 0; j < 256 && t[j].ra; j++) if (t[j].n && (b < 0 || t[j].n > t[b].n)) b = j;
            if (b < 0) break;
            fprintf(stderr, "[spu-fix]   %8llu rva %llX op %u lanes exp255 %llu overflow %llu %s\n", t[b].n,
                    (unsigned long long)((uintptr_t)t[b].ra - (uintptr_t)m), t[b].op, t[b].e, t[b].o, t[b].f);
            t[b].n = 0;
        }
        for (int j = 0; j < 256; j++) t[j].n = t[j].e = t[j].o = 0;
        tot = 0; t0 = now;
    }
    ReleaseSRWLockExclusive(&lk);
}

static void spu_job_ls0_note(const spu_context* ctx)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        fprintf(stderr, "[spurs-job] img=%d branched to LS 0 -- job complete\n",
                ctx->image_id);
}

void spu_task_launch_check(spu_context* ctx, void* fn)
{
    spu_task_launch_check_inline(ctx, fn, &t_recent);
}

SPU_DRAIN_INLINE void spu_drain_hop_inline(spu_context* ctx,
    void (SPU_FN *fn)(spu_context*), spu_recent_history* recent)
{
    /* Read the live gate each hop. -1 still takes the original initialization
     * path; a callee can enable lockstep before the next checkpoint. */
    if (g_yz_lockstep_on != 0) yz_lockstep_tick(ctx);
    spu_task_launch_check_inline(ctx, (void*)fn, recent);
}

void spu_drain_hop(spu_context* ctx, void (SPU_FN *fn)(spu_context*))
{
    spu_drain_hop_inline(ctx, fn, &t_recent);
}

static void spu_task_launch_slow(spu_context* ctx)
{
    /* A SPURS job returning to LS 0 is finished -- its crt tail-jumps to the
     * resident job manager, and with the job loaded at 0 that lands on its own
     * entry. Planting a return address in r0 catches the jobs that get there
     * via `bi $r0`, but some branch to 0 DIRECTLY, which the lifter turns into
     * a plain trampoline that never reaches spu_indirect_branch. The drain sees
     * every step, so catch it here too. Step 0 is the real entry. */
    static int s_no_ls0 = -1;
    if (s_no_ls0 < 0) s_no_ls0 = getenv("SPU_NO_LS0_END") ? 1 : 0;
    /* SPU_EXITTRACE=<img>: remember the last PCs this image executed and dump
     * them when the job ends. "Why did it exit here" is a question about the
     * path taken, and a forward trace from the entry never reaches far enough
     * to show it. */
    static int64_t s_et = -2;
    if (s_et == -2) { const char* e = getenv("SPU_EXITTRACE");
                      s_et = e ? strtol(e, 0, 0) : -1; }
    static uint32_t s_ring[64]; static uint32_t s_ri;
    if (s_et >= 0 && ctx->image_id == s_et)
        s_ring[s_ri++ & 63] = (uint32_t)ctx->pc & SPU_LS_MASK;

    if (!s_no_ls0 && ctx->steps++ && (ctx->pc & SPU_LS_MASK) == 0 &&
        !ctx->policy_mode && ctx->image_id > 0) {
        spu_job_ls0_note(ctx);
        if (s_et >= 0 && ctx->image_id == s_et) {
            fprintf(stderr, "[spu-exit] img=%d last PCs:", ctx->image_id);
            for (int i = 32; i >= 1; i--)
                fprintf(stderr, " %05X", s_ring[(s_ri - i) & 63]);
            fputc(10, stderr); fflush(stderr);
        }
        spu_halt(ctx);
        return;
    }
    /* SPU_STEPTRACE=<img>: pc and the argument registers at every trampoline
     * step. This runs on each drain iteration, so it is the finest-grained
     * view of a register file changing under a running job. */
    { static int64_t s_t = -2;
      if (s_t == -2) { const char* e = getenv("SPU_STEPTRACE"); s_t = e ? strtol(e,0,0) : -1; }
      static int64_t s_from = -2;
      if (s_from == -2) { const char* e = getenv("SPU_STEPTRACE_FROM");
                          s_from = e ? strtol(e,0,16) : -1; }
      static int s_armed = 0;
      if (s_t >= 0 && ctx->image_id == s_t) {
          if (s_from >= 0 && !s_armed &&
              ((uint32_t)ctx->pc & SPU_LS_MASK) == (uint32_t)s_from) s_armed = 1;
          static int n = 0;
          if ((s_from < 0 || s_armed) && PS3_LOG_FIRST(n, 40)) {
              fprintf(stderr, "[step] pc=0x%05X r1=0x%05X r2=0x%08X r3=0x%08X r4=0x%08X\n",
                      (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[1]._u32[0],
                      ctx->gpr[2]._u32[0], ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
              fflush(stderr);
          }
      } }
    if (g_pm_flow_ctx == (void*)ctx && g_pm_flow_n < 8192)
        g_pm_flow_buf[g_pm_flow_n++] = ctx->pc;

    static int s_on = -1;
    if (s_on < 0) s_on = getenv("SPU_JOBDRAIN") ? 1 : 0;
    if (!s_on || ctx->image_id != 2 || !ctx->policy_mode) return;

    /* 0x2318 = the type-2 load's ring-full bail (resets scan, retries). */
    if ((ctx->pc & 0x3FFFF) != 0x2318) return;

    static unsigned s_bail = 0;
    if (++s_bail < 4096) return;      /* only after a real spin, not one pass */
    s_bail = 0;

    /* Set bit 31 (the 0x8000 first-halfword done flag) on each pending record
     * the release sweep scans (16 slots, 4-byte stride at LS 0xDF0), for any
     * record that is non-empty and not already done. */
    int marked = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t* r = &ctx->ls[0xDF0 + i * 4];
        uint32_t w = ((uint32_t)r[0] << 24) | ((uint32_t)r[1] << 16) |
                     ((uint32_t)r[2] << 8) | r[3];
        if (w == 0 || (w & 0x80000000u)) continue;
        w |= 0x80000000u;
        r[0] = (uint8_t)(w >> 24); r[1] = (uint8_t)(w >> 16);
        r[2] = (uint8_t)(w >> 8);  r[3] = (uint8_t)w;
        marked++;
    }
    static int _n = 0;
    if (marked && PS3_LOG_FIRST(_n, 12))
        fprintf(stderr, "[pm-jobdrain] ring-full spin: marked %d pending records done\n", marked);
}

/* Restore the active image after a lifted call bracket. The brsl/bisl emission
 * saves image_id in a call-site local and hands it back here so an image
 * adopted inside the callee cannot leak into the caller's continuation. A
 * persistent LS-0xA00 workload module (module_img_a00) is re-applied since the
 * plain restore would undo it. */
void spu_img_restore(spu_context* ctx, int32_t saved_img)
{
    ctx->image_id = ctx->module_img_a00 ? ctx->module_img_a00 : saved_img;
}

/* spu_ch_wake now has its real body in spu_channels.c (milestone 3). */

/* --- SPU interrupt dispatch (drain-loop hook) ------------------------------
 * Called when int_enable && (event_status & event_mask): architectural SPU
 * interrupt. srr0 <- the interrupted continuation (ctx->pc already holds the
 * pending transfer target), interrupts disable, and control vectors through
 * the guest-planted branch instruction at LS 0 (the WWS jobmanager's entry
 * writes `bra 0xA2C` there; its handler drives the DMA-list job pipeline and
 * returns via iret). If LS 0 holds no br/bra, the interrupt is NOT taken --
 * we log once and resume normal flow rather than jump into zeros. */
#include <stdio.h>
#include <stdlib.h>

/* ---- Deferred DMA-list stall-and-notify delivery --------------------------
 * Real MFC hardware processes a queued list command (the WWS job manager's
 * barriered null list, MFC_GETLB) ASYNCHRONOUSLY: the stall-and-notify -- and
 * the interrupt it raises -- land after the SPU has run on past the code that
 * armed it. We execute the list synchronously inside `wrch MFC_Cmd`, so the
 * interrupt was delivered before the job manager had stored
 * g_WwsJob_loadJobState = kReadCommands (LS 0x12A0).
 *
 * Its interrupt handler gates the Load->Run advance on BOTH the ch25 stall mask
 * carrying tag 0 (kLoadJob_readCommands) AND loadJobState == kReadCommands. With
 * the state still kNone it correctly declined to advance -- and because
 * MFC_RdListStallStat is "accumulative, clear on read" that single stall was
 * consumed, so no later interrupt could ever advance it: the job never ran and
 * LBP's loading thread deadlocked on a completion that never came.
 *
 * Holding the interrupt off for N drain ticks was tried and DISPROVEN: a probe
 * at the stall site shows loadJobState is ALREADY 0 when the GETLB is issued, so
 * the arming store never ran on this path at all -- it is not an interrupt-timing
 * race. (The pm takes trychangefreetoloadjob's early-exit `ceqhi jobHeader,1 /
 * brhz cond1,Exit` to LS 0x2D30, skipping the Load setup.) Default OFF; kept
 * env-gated for experiments: SPU_SN_DEFER=<n> ticks (0 = immediate, faithful
 * to the current synchronous list execution). */
void* volatile   g_sn_defer_ctx = 0;
volatile unsigned g_sn_defer     = 0;

unsigned spu_sn_defer_ticks(void)
{
    static int s_n = -1;
    if (s_n < 0) { const char* e = getenv("SPU_SN_DEFER"); s_n = e ? atoi(e) : 0; }
    return (unsigned)(s_n < 0 ? 0 : s_n);
}

/* ---- Interrupt register preservation --------------------------------------
 * Hardware contract: an SPU interrupt handler preserves every register (the
 * WWS jobmanager guarantees it with a save/restore shim it installs at the
 * TOP of LS, ~0x3FEC0 -- interrupthandlerasm.spu.s). That shim lies OUTSIDE
 * the PM image our lifter processed, so the lifted handler runs WITHOUT the
 * save/restore and eats the interrupted code's live registers. Measured
 * mid-GetBufferTag: the fsmbi mask registers (r13/r15) arrived zeroed at the
 * packing selbs, the BufferTag's lanes collapsed, the job saw a NULL buffer
 * and bailed -- LBP's loading freeze.
 *
 * Enforce the contract host-side: snapshot the full GPR file when the
 * interrupt is taken, restore it when the handler irets (detected in
 * spu_indirect_branch: pc == saved srr0 with interrupts re-enabled -- during
 * the handler int_enable stays 0, so the first enabled dispatch at srr0 IS
 * the irete). State the handler legitimately publishes lives in LS/channels
 * and is untouched. Per-ctx slots; no nesting (interrupts stay disabled
 * until iret). */
static void spu_irq_regs_save(spu_context* ctx)
{
    ctx->irq_saved = 1;
    ctx->irq_resume_pc = ctx->srr0;
    memcpy(ctx->irq_gpr, ctx->gpr, sizeof ctx->irq_gpr);
}

/* Called from spu_indirect_branch on every dispatch. Restores + clears when
 * the iret lands. Returns 1 if a restore happened (diagnostic). */
/* Drop any saved register file belonging to this context. The save slots are
 * keyed by RAW POINTER, and an spu_context is typically a stack local -- so a
 * later, unrelated run lands on the same address and inherits the earlier
 * context's registers wholesale. A fresh run must never do that. */
void spu_irq_regs_forget(spu_context* ctx)
{
    ctx->irq_saved = 0;
}

int spu_irq_regs_maybe_restore(spu_context* ctx)
{
    {
        if (ctx->irq_saved) {
            if ((ctx->pc & SPU_LS_MASK) == (ctx->irq_resume_pc & SPU_LS_MASK) &&
                ctx->int_enable) {
                memcpy(ctx->gpr, ctx->irq_gpr, sizeof ctx->irq_gpr);
                ctx->irq_saved = 0;
                /* The iret completed below the frame that took the interrupt:
                 * abandon the handler's host frames and resume there. */
                spu_irq_frame* f = (spu_irq_frame*)ctx->irq_frame;
                if (f && ctx->host_depth <= f->depth)
                    ctx->irq_frame = f->prev;      /* returned to its loop the ordinary way */
                if (f && ctx->host_depth > f->depth) {
                    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
                      static int _n = 0;
                      if (s_it && PS3_LOG_FIRST(_n, 200))
                          fprintf(stderr, "[irq] IRET at depth %u unwinds to taking frame depth %u (srr0=0x%05X)\n",
                                  ctx->host_depth, f->depth, ctx->pc & SPU_LS_MASK); }
                    SPU_LONGJMP(f->env, 1);
                }
                if (!f && ctx->host_depth > 0) {
                    /* Taken by the top-level driver loop (depth 0), which
                     * keeps no frame: the driver's own restart re-enters at
                     * srr0 with the host stack empty, which is that frame. */
                    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
                      static int _n = 0;
                      if (s_it && PS3_LOG_FIRST(_n, 200))
                          fprintf(stderr, "[irq] IRET at depth %u unwinds to the driver (srr0=0x%05X)\n",
                                  ctx->host_depth, ctx->pc & SPU_LS_MASK); }
                    extern void spu_restart_dispatch(spu_context*);
                    spu_restart_dispatch(ctx);
                }
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

/* SPU_IRQWAIT_DIAG=1: an SPU with interrupts enabled and nothing pending to
 * take, every 2^22 such dispatches on a host thread (24 lines at most): pc,
 * event status and mask, and the MFC list-stall mask and status, which is
 * enough to see which event the guest is waiting for and that it never
 * arrives. SPU_IRQWAIT_LS=<hex LS address> adds the 16 bytes there (the
 * waiter's own state, once its layout is known). */
void spu_irqwait_diag(spu_context* ctx)
{
    if (g_spu_irqwait_diag < 0) {
        const char* e = getenv("SPU_IRQWAIT_DIAG");
        g_spu_irqwait_diag = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!g_spu_irqwait_diag) return;
    static _Thread_local unsigned long long s_n = 0;
    static int s_printed = 0;
    if ((++s_n & ((1ull << 22) - 1)) != 0 || s_printed >= 24) return;
    s_printed++;
    static long s_ls = -2;
    if (s_ls == -2) {
        const char* e = getenv("SPU_IRQWAIT_LS");
        s_ls = e && *e ? (long)(strtoul(e, NULL, 16) & (SPU_LS_SIZE - 16) & ~0xFul) : -1;
    }
    char extra[64] = "";
    if (s_ls >= 0) {
        const uint8_t* p = ctx->ls + s_ls;
        snprintf(extra, sizeof extra, " LS[%05lX]=%02X%02X%02X%02X %02X%02X%02X%02X "
                 "%02X%02X%02X%02X %02X%02X%02X%02X", s_ls,
                 p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
                 p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15]);
    }
    fprintf(stderr, "[irq-wait] img=%d pc=0x%05X dispatches=%llu status=0x%X mask=0x%X "
            "list_stall_mask=0x%X list_stall_stat=0x%X%s\n",
            ctx->image_id, (unsigned)(ctx->pc & SPU_LS_MASK), s_n, ctx->event_status,
            ctx->event_mask, ctx->list_stall_mask, ctx->list_stall_stat, extra);
    fflush(stderr);
}

int spu_pm_takes(spu_context* ctx, uint32_t handler);   /* spu_pm_kernel.h: 1 = the job manager's interrupt is done */
void (SPU_FN *spu_take_interrupt(spu_context* ctx,
                          void (SPU_FN *tf)(spu_context*)))(spu_context*)
{
    /* Stall-and-notify still settling: let the SPU run on (see above). */
    if (g_sn_defer && g_sn_defer_ctx == (void*)ctx) {
        if (--g_sn_defer == 0) g_sn_defer_ctx = 0;
        return tf;
    }
    const uint8_t* v = ctx->ls;      /* vector word at LS 0, big-endian */
    uint32_t w = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
                 ((uint32_t)v[2] << 8) | v[3];
    uint32_t op9 = w >> 23;          /* top 9 opcode bits */
    uint32_t target;
    if (op9 == 0x060) {              /* bra i16 (absolute) */
        target = ((w >> 7) & 0xFFFF) << 2;
    } else if (op9 == 0x064) {       /* br i16 (relative to LS 0) */
        target = (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK;
    } else {
        static int _w = 0;
        if (PS3_LOG_FIRST(_w, 4))
            fprintf(stderr, "[spu-int] pending (st=0x%X mask=0x%X) but LS0 word "
                    "0x%08X is no branch -- not taken\n",
                    ctx->event_status, ctx->event_mask, w);
        return tf;
    }
    /* the job manager's own handler (spu_pm_kernel.h), registers untouched */
    if ((target & SPU_LS_MASK) == 0xA2C && spu_pm_takes(ctx, 0xA2C)) return tf;
    ctx->srr0 = ctx->pc;             /* resume point for iret */
    ctx->int_enable = 0;
    spu_irq_regs_save(ctx);          /* hardware contract: handler preserves regs */
    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
      if (s_it) { static int _n = 0; if (PS3_LOG_FIRST(_n, 200))
        fprintf(stderr, "[irq] TAKE srr0=0x%05X depth=%d r13=%08X r15=%08X\n",
                ctx->srr0 & SPU_LS_MASK, ctx->host_depth,
                ctx->gpr[13]._u32[0], ctx->gpr[15]._u32[0]); } }
    ctx->pc = target & SPU_LS_MASK;
    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 16)) {
          /* WWS Load->Run diagnosis: the job-manager interrupt handler advances
           * g_WwsJob_loadJobState kReadCommands(1)->kExecuteCommands(2) only if
           * (a) the ch25 stall mask has tag 0 (kLoadJob_readCommands) AND
           * (b) loadJobState's HALFWORDS compare equal to 1 (ceqhi).
           * Log both at interrupt entry so we can see which test fails. */
          const uint8_t* js = ctx->ls + 0x12A0;   /* g_WwsJob_loadJobState quadword */
          fprintf(stderr, "[spu-int] TAKEN img=%d events=0x%X&0x%X vector->0x%05X "
                  "(srr0=0x%05X) stallstat=0x%X parked=0x%X loadJobState@12A0=%02X%02X%02X%02X "
                  "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n", ctx->image_id,
                  ctx->event_status, ctx->event_mask, ctx->pc, ctx->srr0,
                  ctx->list_stall_stat, ctx->list_stall_mask,
                  js[0],js[1],js[2],js[3], js[4],js[5],js[6],js[7],
                  js[8],js[9],js[10],js[11], js[12],js[13],js[14],js[15]); } }
    return spu_indirect_branch;
}

/* See the declaration in spu_context.h. */
uint32_t g_spu_depth_guard_limit;
SPU_DRAIN_COLD void spu_depth_guard(spu_context* ctx)
{
    if (!g_spu_depth_guard_limit) {
        const char* e = getenv("SPU_HOST_DEPTH_MAX");
        g_spu_depth_guard_limit = e ? (uint32_t)strtoul(e, 0, 0) : 2000u;
    }
    const uint32_t s_max = g_spu_depth_guard_limit;

    /* Ring of recent drain sites. When the depth trips, the useful question is
     * not "where are we" but "what cycle got us here" -- one pc names a point,
     * a ring names the loop. */
    enum { RING = 24 };
    static uint32_t s_ring[RING];
    static uint32_t s_n;
    /* Record only in the upper half of the budget: a runaway passes through it
     * on its way to the limit, and ordinary transfers from every SPU thread no
     * longer write this shared line. */
    if (ctx->host_depth < s_max / 2) return;
    s_ring[s_n % RING] = ((uint32_t)ctx->pc & SPU_LS_MASK);
    s_n++;

    if (ctx->host_depth < s_max) return;
    static int s_reported = 0;
    if (s_reported < 1) {   /* one report: five SPU threads all trip together */
        s_reported++;
        fprintf(stderr, "[spu-depth] img=%d pc=0x%05X lr=0x%05X host_depth=%u"
                        " -- lifted call recursion, halting the SPU\n",
                ctx->image_id, (uint32_t)ctx->pc & SPU_LS_MASK,
                ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->host_depth);
        fprintf(stderr, "[spu-depth] recent drain sites (oldest first):");
        uint32_t start = (s_n > RING) ? (s_n - RING) : 0;
        for (uint32_t k = start; k < s_n; k++)
            fprintf(stderr, " %05X", s_ring[k % RING]);
        fprintf(stderr, "\n");
        fflush(stderr);
    }
    { extern void spu_halt(spu_context*); spu_halt(ctx); }
}

/* See spu_context.h. Env-gated: SPU_TAILRET=1. */
int spu_tailret_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = getenv("SPU_TAILRET"); s_on = (e && e[0] == 0x31) ? 1 : 0; }
    return s_on;
}

/* A return may use any register, not only r0. Running that branch target
 * inside this drain executes the caller's continuation twice (once here,
 * once when its real host frame resumes), including its stack adjustment.
 *
 * One kind of "wrong" pc is safe to run here, and must be: a lifted ENTRY
 * that has no host frame of its own. Every WWS job module starts with
 *
 *     ila $r0, entry+0xAC ; a $r0, $r0, $r126 ; br body
 *
 * so the body ends `bi $r0` at a point the entry function tail-jumped to and
 * whose host frame is therefore gone: the continuation exists only as the
 * lifted function seeded at that address. Unwinding instead (the restart
 * below) leaves the manager unable to resume at ITS return point, which is a
 * plain r0 drain with no entry, and the job ends on a garbage r0. So when the
 * callee comes back on a lifted entry, run it in this drain until the pc
 * reaches return_pc; only a pc with no lifted code behind it is unwound. */
typedef void (SPU_FN *spu_drain_fn)(spu_context*);
extern spu_drain_fn spu_lookup(uint32_t addr, int image_id);


void spu_drain_call(spu_context* ctx, uint32_t return_pc)
{
    if (__builtin_expect(g_spu_direct < 0, 0)) spu_direct_init();
    spu_depth_guard_check(ctx);
    /* On the way out, the enclosing drain's return pc is the innermost one
     * again. It used to be 0 until that drain's next step re-set it, and with
     * SPU_DIRECT the code after a call can tail-call on for a long while
     * before it takes a step. */
    const uint32_t outer_ret_pc = ctx->drain_ret_pc;
    /* The frame an interrupt taken in THIS loop returns to. It stays armed
     * after the handler's first host function returns -- the handler keeps
     * running as trampolines of this loop -- until its iret fires or the
     * loop exits, whichever first. */
    spu_irq_frame f;
    f.prev = 0; f.depth = 0; f.image_id = 0;
    /* Nested contexts/drains share this thread's cursor. Only its address is
     * stable across guest calls and IRQ longjmps, never the stored contents. */
    spu_recent_history* const recent = &t_recent;
    /* The pending-transfer slot is thread-local, and on Darwin every access
     * to a thread-local is a call to the TLV resolver. The slot's address is
     * fixed for the life of this host thread, and a drain never leaves its
     * thread, so resolve it once per drain instead of once per access. */
    void (SPU_FN **const tramp)(spu_context*) = &g_spu_trampoline_fn;

#define SPU_DRAIN_POP_IRQ() do { if (ctx->irq_frame == &f) ctx->irq_frame = f.prev; ctx->drain_ret_pc = outer_ret_pc; } while (0)
    for (;;) {
        while (*tramp) {
            if (*tramp == spu_indirect_branch &&
                (ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) {
                *tramp = 0;
                SPU_DRAIN_POP_IRQ();
                return;
            }
            void (SPU_FN *fn)(spu_context*) = *tramp;
            *tramp = 0;
            ctx->drain_ret_pc = return_pc & SPU_LS_MASK;   /* re-set: a nested drain changed it */
            spu_drain_hop_inline(ctx, fn, recent);
            if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) {
                void (SPU_FN *vf)(spu_context*) = spu_take_interrupt(ctx, fn);
                if (!ctx->int_enable) {   /* taken (a take clears the enable; a deferral leaves it) */
                    /* Interrupt taken here: this loop is the frame the iret
                     * comes back to, however deep the handler leaves from. */
                    if (ctx->irq_frame != &f) {
                        f.prev = (spu_irq_frame*)ctx->irq_frame;
                        f.depth = ctx->host_depth;
                        f.image_id = ctx->image_id;
                        ctx->irq_frame = &f;
                    }
                    if (SPU_SETJMP(f.env) == 0) {
                        extern void spu_jmp_no_unwind(void*);   /* spu_channels.c */
                        spu_jmp_no_unwind(f.env);
                        vf(ctx);
                    } else {
                        /* iret fired deeper: registers restored, pc = srr0 */
                        ctx->host_depth = f.depth;
                        ctx->image_id = f.image_id;
                        *tramp = spu_indirect_branch;
                        SPU_DRAIN_POP_IRQ();
                    }
                    continue;
                }
            }
            fn(ctx);
        }
        if ((ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) {
            SPU_DRAIN_POP_IRQ();
            return;
        }
        {
            uint32_t pc = ctx->pc & SPU_LS_MASK;
            spu_drain_fn fn = ctx->resident_ovl ? spu_lookup(pc, ctx->resident_ovl) : 0;
            if (!fn) fn = spu_lookup(pc, ctx->image_id);
            if (fn) {
                { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
                    fprintf(stderr, "[spu] drain-resume return_pc=0x%05X at lifted entry 0x%05X img=%d depth=%d ovl=%d\n",
                            (unsigned)(return_pc & SPU_LS_MASK), pc, ctx->image_id, ctx->host_depth,
                            (int)ctx->resident_ovl); }
                *tramp = spu_indirect_branch;
                continue;
            }
        }
        {
            extern void spu_restart_dispatch(spu_context*);
            SPU_DRAIN_POP_IRQ();
            spu_restart_dispatch(ctx);
            return;
        }
    }
#undef SPU_DRAIN_POP_IRQ
}
