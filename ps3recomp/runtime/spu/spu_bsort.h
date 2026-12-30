/* Native form of the draw list sort of jobmod_d275471d7fa1 (loop at LS 46E0).
 *
 * n records of 16 bytes at r10, a bubble sort: neighbours change places when word 0
 * of the first is greater than word 1 of the second. Two different keys, so this is
 * not an ordering and the same passes have to be made; only pairs that cannot have
 * changed since the last pass are skipped. The lifted code repeats the last pair of
 * the last pass, so the registers end as they should.
 * SPU_BSORT: see spu_nat.h. */
#ifndef SPU_BSORT_H
#define SPU_BSORT_H
#include "spu_helpers.h"
#include "spu_nat.h"
#if defined(__AVX2__)
#include <immintrin.h>
#define BS_MAX 2048u
/* the SPU's float order as an integer: no NaN or infinity, denormals are zero */
static inline int32_t bs_key(uint32_t be) {
    const uint32_t w = __builtin_bswap32(be), m = w & 0x7FFFFFFFu;
    return m < 0x00800000u ? 0 : (w >> 31) ? -(int32_t)m : (int32_t)m;
}
static __attribute__((noinline)) void spu_bsort_calc(uint8_t* p, uint32_t n) {
    uint32_t w[2], j = 0;
    for (;;) {
        __m128i a = _mm_loadu_si128((const __m128i*)(p + 16 * j));
        int32_t ka = bs_key((uint32_t)_mm_cvtsi128_si32(a)); uint32_t first = n;
        for (; j + 1 < n; j++) {
            const __m128i b = _mm_loadu_si128((const __m128i*)(p + 16 * j + 16));
            memcpy(w, p + 16 * j + 16, 8);
            if (ka > bs_key(w[1])) { if (first == n) first = j; _mm_storeu_si128((__m128i*)(p + 16 * j), b); _mm_storeu_si128((__m128i*)(p + 16 * j + 16), a); }
            else { a = b; ka = bs_key(w[0]); }
        }
        if (first == n) return;
        j = first ? first - 1 : 0;
    }
}
static _Thread_local struct { int on; uint32_t at, n; uint64_t t0; uint8_t b[16 * BS_MAX]; } t_bsort;
static __attribute__((noinline)) void spu_bsort_run(spu_context* ctx, int mode) {
    static _Thread_local unsigned turn;
    const uint32_t at = ctx->gpr[10]._u32[0], n = ctx->gpr[31]._u32[0];
    if (mode > 1 && t_bsort.on && t_bsort.at == at) return;            /* the lifted code's later passes */
    t_bsort.on = 0;
    if (n < 2 || n > BS_MAX || (at & 15) || at + 16 * n > 0x40000u) { if (mode > 1) spu_nat_note(&g_nat_bsort, 0, __LINE__, n); return; }
    t_bsort.at = at; t_bsort.n = n;
    if (mode == 2) { memcpy(t_bsort.b, ctx->ls + at, 16 * n); spu_bsort_calc(t_bsort.b, n); t_bsort.on = 2; return; }
    if (mode == 3) { t_bsort.on = 3 + (int)(++turn & 1); t_bsort.t0 = __rdtsc(); if (t_bsort.on == 4) return; }
    spu_bsort_calc(ctx->ls + at, n);
    for (int k = 0; k < 4; k++) { ctx->gpr[10]._u32[k] += 16 * (n - 2); ctx->gpr[25]._u32[k] += n - 2; }
}
static __attribute__((noinline)) void spu_bsort_end(spu_context* ctx) {
    if (t_bsort.on >= 3) spu_nat_time(&g_nat_bsort, t_bsort.on == 3, t_bsort.n, __rdtsc() - t_bsort.t0);
    else if (t_bsort.on == 2) spu_nat_note(&g_nat_bsort, memcmp(ctx->ls + t_bsort.at, t_bsort.b, 16 * t_bsort.n) != 0, 0, t_bsort.n);
    t_bsort.on = 0;
}
/* at 46E0, once per pair: r25 is 1 on the first pair of a pass */
#define SPU_BSORT(ctx) do { if ((ctx)->gpr[25]._u32[0] == 1u) { const int m_ = SPU_NAT_MODE(g_nat_bsort); if (m_) spu_bsort_run(ctx, m_); } } while (0)
#define SPU_BSORT_END(ctx) do { if (__builtin_expect(g_nat_bsort.mode > 1, 0)) spu_bsort_end(ctx); } while (0)
#else
#define SPU_BSORT(ctx) ((void)0)
#define SPU_BSORT_END(ctx) ((void)0)
#endif
#endif
