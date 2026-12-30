/* spu_njob.c -- runs native job mains (spu_njob.h) */
#include <stdlib.h>
#include <stdio.h>
#include "spu_context.h"
#include "spu_njob.h"
#include "spu_nwrap.h"
#ifdef SPU_NJOB_OK
static SPU_THREAD_LOCAL int t_in;                /* the lifted main of a comparison is running */
static SPU_THREAD_LOCAL uint8_t* t_buf;
SPU_THREAD_LOCAL uint32_t t_dust_seed[2];

static void run_lifted(spu_context* ctx, void (SPU_FN *lifted)(spu_context*)) {
    /* no interrupt meanwhile: its handler writes local store too */
    const uint32_t ret = ctx->gpr[0]._u32[0]; const int ie = ctx->int_enable;
    ctx->int_enable = 0; t_in = 1;
    ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, ret); ctx->host_depth--;
    t_in = 0; ctx->int_enable = ie;
}
spu_nat g_nat_half = { "HALF", -1 }, g_nat_vis = { "VIS", -1 }, g_nat_oct = { "OCT", -1 }, g_nat_mp3 = { "MP3", -1 }, g_nat_wrap = { "WRAP", -1 }, g_nat_ms = { "MS", -1 }, g_nat_haze = { "HAZE", -1 }, g_nat_hit = { "HIT", -1 }, g_nat_cloth = { "CLOTH", -1 }, g_nat_trail = { "TRAIL", -1 }, g_nat_weather = { "WEATHER", -1 }, g_nat_bendm = { "BENDM", -1 }, g_nat_see = { "SEE", -1 }, g_nat_crowd = { "CROWD", -1 }, g_nat_dust = { "DUST", -1 }, g_nat_hide = { "HIDE", -1 }, g_nat_pose = { "POSE", -1 }, g_nat_aim = { "AIM", -1 }, g_nat_car = { "CAR", -1 };

#include "spu_nj_car.h"
#include "spu_dma.h"
#include "spu_nj_car_impl.h"
#include "spu_nj_snd.h"
#include "spu_nj_snd_impl.h"
#include "spu_nj_mixer.h"
#include "spu_nj_mixer_impl.h"
#include "spu_nj_hk_impl.h"

/* a native main that uses the context: on this local store, registers as before afterwards */
static int on_ctx(spu_context* ctx, spu_nctx_fn fn, uint8_t* ls) {
    u128 keep[48]; uint8_t* const was = ctx->ls; memcpy(keep, &ctx->gpr[80], sizeof keep);
    ctx->ls = ls; const int ok = fn(ctx); ctx->ls = was; memcpy(&ctx->gpr[80], keep, sizeof keep); return ok;
}
static int run(spu_context* ctx, spu_nat* nat, int mode, spu_njob_fn job, spu_nfunc_fn func, spu_nctx_fn cf, void (SPU_FN *lifted)(spu_context*), int has_result) {
    static SPU_THREAD_LOCAL unsigned turn;
    if (t_in) return 0;
    u128 r[10]; memcpy(r, &ctx->gpr[3], sizeof r);
    const uint32_t table = r[0]._u32[0] & 0x3FFFFu;
#define NATIVE(ls) (cf ? on_ctx(ctx, cf, ls) : job ? job(ls, table) : func(ls, r))
    if (mode == 1) { if (!NATIVE(ctx->ls)) return 0; if (has_result) ctx->gpr[3] = r[0]; return 1; }
    if (mode == 3) {
        const uint64_t t0 = __rdtsc();
        if (++turn & 1) { run_lifted(ctx, lifted); spu_nat_time(nat, 0, 1, __rdtsc() - t0); return 1; }
        if (!NATIVE(ctx->ls)) return 0;
        if (has_result) ctx->gpr[3] = r[0];
        spu_nat_time(nat, 1, 1, __rdtsc() - t0); return 1;
    }
    if (!t_buf && !(t_buf = (uint8_t*)malloc(0x40000))) return 0;
    memcpy(t_buf, ctx->ls, 0x40000);
    if (nat == &g_nat_car) { t_far.on = 1; t_far.n = 0; }
    const int did = NATIVE(t_buf); if (nat == &g_nat_car) ca_undo();
    if (!did) { spu_nat_note(nat, 0, __LINE__, 1); return 0; }
    const uint32_t sp = ctx->gpr[1]._u32[0] & 0x3FFF0u, deep = nat == &g_nat_hide ? 0x18000 : 0x3000, lo = sp > deep ? sp - deep : 0;
    run_lifted(ctx, lifted);
    if (nat == &g_nat_hide)                 /* word 12C of its records is padding: its sort leaves stack junk there */
        for (uint32_t i = 0, o = nj_w(ctx->ls, table + 16), n = nj_w(ctx->ls, nj_w(ctx->ls, table)); i < n && o + 0x130 <= lo; i++, o += 0x130) memcpy(t_buf + o + 0x12C, ctx->ls + o + 0x12C, 4);
    int bad = (has_result && r[0]._u32[0] != ctx->gpr[3]._u32[0]) || (nat == &g_nat_car && !ca_same());
    if (bad || memcmp(t_buf, ctx->ls, lo) || memcmp(t_buf + sp + 0x20, ctx->ls + sp + 0x20, 0x40000 - sp - 0x20)) {
        uint32_t n = 0, first = 0;
        for (uint32_t i = 0; i < 0x40000; i += 4) {
            if (i >= lo && i < sp + 0x20) continue;
            if (memcmp(t_buf + i, ctx->ls + i, 4)) { if (!n++) first = i; }
        }
        static volatile long shown;
        if (__atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 40)
            fprintf(stderr, "[njob] %s table 0x%05X: %u words differ, first at 0x%05X lifted %08X native %08X%s\n",
                    nat->name, table, n, first, nj_w(ctx->ls, first), nj_w(t_buf, first), bad ? ", result differs" : "");
        bad = 1;
    }
    spu_nat_note(nat, bad, 0, 1);
    return 1;
}
static SPU_THREAD_LOCAL struct { spu_nreg_fn fn; int on; uint64_t t0; uint8_t* ls; u128 g[128]; } t_reg;
int spu_nreg_begin(spu_context* ctx, spu_nat* nat, int mode, spu_nreg_fn fn) {
    static SPU_THREAD_LOCAL unsigned turn;
    if (t_in) return 0;
    if (mode == 3) {
        const uint64_t t0 = __rdtsc();
        if (++turn & 1) { t_reg.fn = fn; t_reg.on = 3; t_reg.t0 = t0; return 0; }
        if (!fn(ctx->ls, ctx->gpr)) return 0;
        spu_nat_time(nat, 1, 1, __rdtsc() - t0); return 1;
    }
    t_reg.on = 0;
    if (++turn & 15) return 0;
    if (!t_reg.ls && !(t_reg.ls = (uint8_t*)malloc(0x40000))) return 0;
    memcpy(t_reg.ls, ctx->ls, 0x40000); memcpy(t_reg.g, ctx->gpr, sizeof t_reg.g);
    if (!fn(t_reg.ls, t_reg.g)) { spu_nat_note(nat, 0, __LINE__, 1); return 0; }
    t_reg.fn = fn; t_reg.on = 2; return 0;
}
void spu_nreg_end(spu_context* ctx, spu_nat* nat, spu_nreg_fn fn, const int* r, int n) {
    if (!t_reg.on || t_reg.fn != fn || t_in) return;
    const int on = t_reg.on; t_reg.on = 0;
    if (on == 3) { spu_nat_time(nat, 0, 1, __rdtsc() - t_reg.t0); return; }
    const uint32_t sp = ctx->gpr[1]._u32[0] & 0x3FFF0u, lo = sp > 0x400 ? sp - 0x400 : 0, hi = sp + 0x1000 < 0x40000 ? sp + 0x1000 : 0x40000;
    uint32_t diff = 0, first = 0; int reg = -1;
    if (memcmp(t_reg.ls, ctx->ls, lo) || memcmp(t_reg.ls + hi, ctx->ls + hi, 0x40000 - hi))
        for (uint32_t i = 0; i < 0x40000; i += 4) if ((i < lo || i >= hi) && memcmp(t_reg.ls + i, ctx->ls + i, 4) && !diff++) first = i;
    for (int i = 0; i < n; i++) if (memcmp(&t_reg.g[r[i]], &ctx->gpr[r[i]], 16)) reg = r[i];
    static volatile long shown;
    if ((diff || reg >= 0) && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 40)
        fprintf(stderr, "[njob] %s at 0x%05X: %u words differ, first at 0x%05X lifted %08X native %08X; register %d lifted %08X native %08X\n", nat->name, ctx->pc,
                diff, first, nj_w(ctx->ls, first), nj_w(t_reg.ls, first), reg, reg < 0 ? 0 : ctx->gpr[reg]._u32[0], reg < 0 ? 0 : t_reg.g[reg]._u32[0]);
    spu_nat_note(nat, diff || reg >= 0, 0, 1);
}
int spu_nreg_call(spu_context* ctx, spu_nat* nat, int mode, spu_nreg_fn fn, void (SPU_FN *lifted)(spu_context*)) {
    static SPU_THREAD_LOCAL unsigned turn;
    if (t_in || t_reg.on || (++turn & 255) > 1) return 0;            /* not inside a region that is being compared */
    if (mode == 3) {
        const uint64_t t0 = __rdtsc();
        if (turn & 1) { run_lifted(ctx, lifted); spu_nat_time(nat, 0, 1, __rdtsc() - t0); return 1; }
        if (!fn(ctx->ls, ctx->gpr)) return 0;
        spu_nat_time(nat, 1, 1, __rdtsc() - t0); return 1;
    }
    if (!t_reg.ls && !(t_reg.ls = (uint8_t*)malloc(0x40000))) return 0;
    memcpy(t_reg.ls, ctx->ls, 0x40000); memcpy(t_reg.g, ctx->gpr, sizeof t_reg.g);
    if (!fn(t_reg.ls, t_reg.g)) { spu_nat_note(nat, 0, __LINE__, 1); return 0; }
    run_lifted(ctx, lifted); t_reg.fn = fn; t_reg.on = 2; spu_nreg_end(ctx, nat, fn, 0, 0);
    return 1;
}
#include "spu_nj_trail.h"
int spu_njob_run(spu_context* ctx, spu_nat* nat, int mode, spu_njob_fn fn, void (SPU_FN *lifted)(spu_context*)) { return run(ctx, nat, mode, fn, 0, 0, lifted, 0); }
int spu_nfunc_run(spu_context* ctx, spu_nat* nat, int mode, spu_nfunc_fn fn, void (SPU_FN *lifted)(spu_context*), int has_result) { return run(ctx, nat, mode, 0, fn, 0, lifted, has_result); }
int spu_nctx_run(spu_context* ctx, spu_nat* nat, int mode, spu_nctx_fn fn, void (SPU_FN *lifted)(spu_context*)) { return run(ctx, nat, mode, 0, 0, fn, lifted, 0); }
#endif
#ifdef SPU_NJOB_OK
#include "spu_nj_mp3.h"
#include <math.h>
int nm3_compare(spu_context* ctx, void (SPU_FN *lifted)(spu_context*)) {
    static struct { uint64_t key, used; uint8_t keep[sizeof(nm3_keep)]; } slot[32]; static volatile int lock; static uint64_t clock_; static int shown;
    if (t_in) return 0;
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) _mm_pause();
    uint8_t* ls = ctx->ls; const uint32_t st = ctx->gpr[3]._u32[0], out = ctx->gpr[4]._u32[0] & 0x3FFFFu, pn = ctx->gpr[6]._u32[0], b = nj_w(ls, st + 9076);
    const uint32_t anc[3] = { ctx->gpr[9]._u32[0], ctx->gpr[11]._u32[0], ctx->gpr[12]._u32[0] };
    const uint32_t end = nj_w(ls, b + 124), want16 = nj_w(ls, b + 16) - (end - nj_w(ls, b + 24)), want28 = (nj_w(ls, b + 28) + end - nj_w(ls, b + 24)) & (nj_w(ls, b + 12) - 1);
#define KEY(k) uint64_t k = 14695981039346656037ull; for (uint32_t i = 0; i < 4160; i++) k = (k ^ ls[(st + 4880 + i) & 0x3FFFF]) * 1099511628211ull
    KEY(k0); int s = -1, lru = 0;
    for (int i = 0; i < 32; i++) { if (slot[i].key == k0) s = i; if (slot[i].used < slot[lru].used) lru = i; }
    const int fresh = s < 0; if (fresh) { s = lru; memset(slot[s].keep, 0, sizeof slot[s].keep); }
    static uint32_t pcm[2304]; int nch = 0;
    const int ok = nm3_frame(ls, st, slot[s].keep, slot[s].keep, pcm, &nch);
    if (!ok && shown < 40) { shown++; fprintf(stderr, "[mp3] native cannot: bits %u at %u size %u hdr %08X %u %u %u\n", end - nj_w(ls, b + 24), nj_w(ls, b + 28), nj_w(ls, b + 8), nj_uw(ls, nj_w(ls, b + 36) + (nj_w(ls, b + 28) >> 3)), nj_w(ls, st + 24204), nj_w(ls, st + 24208), nj_w(ls, st + 24212)); }
    run_lifted(ctx, lifted);
    KEY(k1); slot[s].key = k1; slot[s].used = ++clock_;
    if (ok) {
        double e = 0, p = 0, m = 0;
        for (int i = 0; i < 1152 * nch; i++) { union { uint32_t u; float f; } x, y; x.u = nj_w(ls, out + 4 * i); y.u = __builtin_bswap32(pcm[i]); const double d = x.f - y.f; e += d * d; p += (double)x.f * x.f; if (fabs(d) > m) m = fabs(d); }
        const int bad = m > 2e-5 || nj_w(ls, pn) != 4608u * nch || ctx->gpr[3]._u32[0] || nj_w(ls, b + 16) != want16 || nj_w(ls, b + 24) != end || nj_w(ls, b + 28) != want28;
        static int first; const int say = first < 12 ? (first++, 1) : 0;
        if ((bad && shown < 40) || say) { shown += bad; fprintf(stderr, "[mp3] %s%s max diff %.3g rms %.3g of %.3g ch %d bytes %u ret %08X pos %d %d %d anc %d %d %d\n", bad ? "DIFFERENT" : "same", fresh ? " (new stream)" : "", m, sqrt(e / (1152 * nch)), sqrt(p / (1152 * nch)), nch, nj_w(ls, pn), ctx->gpr[3]._u32[0],
            (int)(nj_w(ls, b + 16) - want16), (int)(nj_w(ls, b + 24) - end), (int)(nj_w(ls, b + 28) - want28), anc[0] ? (int)nj_w(ls, anc[0]) : -1, anc[1] ? (int)nj_w(ls, anc[1]) : -1, anc[2] ? (int)nj_w(ls, anc[2]) : -1); }
        spu_nat_note(&g_nat_mp3, bad, 0, 1);
    } else spu_nat_note(&g_nat_mp3, 0, __LINE__, 1);
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    return 1;
}
#endif
#ifdef SPU_NJOB_OK
#include "spu_nwrap_impl.h"
#endif
