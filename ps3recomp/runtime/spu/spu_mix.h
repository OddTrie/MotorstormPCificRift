/* Native form of the mixer's block loops of fmod_dsp_E: copy (loop at LS 37290) and
 * dst += src * gain (loop at LS 376B8), 256 bytes a pass.
 *
 * All passes but the last are done here; the lifted loop does the last one, so its
 * registers end as they should. A pass with a value outside the bounds, or with source
 * and destination overlapping, is left to the lifted code.
 * SPU_MIX: see spu_nat.h. */
#ifndef SPU_MIX_H
#define SPU_MIX_H
#include "spu_cull.h"
#ifdef CU_LEAVE
#define MX_MAX 64u      /* passes */
static uint32_t mx_calc(uint8_t* ls, uint32_t s, uint32_t d, uint32_t n, const float* gain) {
    if (!gain) { memcpy(ls + d, ls + s, 256u * n); return n; }
    const __m256i sw = _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)), am = _mm256_set1_epi32(0x7FFFFFFF);
    const __m256 g = _mm256_broadcast_ps((const __m128*)gain), z = _mm256_setzero_ps();
    for (uint32_t p = 0; p < n; p++, s += 256, d += 256) {
        __m256 o[8]; __m256i big = _mm256_setzero_si256();
        for (int k = 0; k < 8; k++) {
            const __m256i a = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(ls + s + 32 * k)), sw), b = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(ls + d + 32 * k)), sw);
            big = _mm256_max_epi32(big, _mm256_max_epi32(_mm256_and_si256(a, am), _mm256_and_si256(b, am)));
            o[k] = _mm256_add_ps(_mm256_fmadd_ps(_mm256_castsi256_ps(a), g, _mm256_castsi256_ps(b)), z);     /* no negative zero */
        }
        if (_mm256_movemask_epi8(_mm256_cmpgt_epi32(big, _mm256_set1_epi32((int)CU_BIG)))) return p;
        for (int k = 0; k < 8; k++) _mm256_storeu_si256((__m256i*)(ls + d + 32 * k), _mm256_shuffle_epi8(_mm256_castps_si256(o[k]), sw));
    }
    return n;
}
static _Thread_local struct { int on; uint32_t d, n, rd, at; uint64_t t0; uint8_t b[256 * MX_MAX]; } t_mix;
/* rs, rd: address registers; rc, rn: samples done and wanted; add: offset of the destination */
static __attribute__((noinline)) void spu_mix_run(spu_context* ctx, int mode, int rs, int rd, int rc, int rn, uint32_t add, int gain) {
    static _Thread_local unsigned turn;
    uint8_t* ls = ctx->ls;
    const uint32_t s = ctx->gpr[rs]._u32[0], d = ctx->gpr[rd]._u32[0] + add;
    if (mode > 1 && t_mix.on) {
        if (t_mix.rd == (uint32_t)rd && d != t_mix.at) return;
        if (t_mix.rd == (uint32_t)rd) {
            if (t_mix.on == 2) spu_nat_note(&g_nat_mix, memcmp(ls + t_mix.d, t_mix.b, 256 * t_mix.n) != 0, 0, t_mix.n);
            else spu_nat_time(&g_nat_mix, 0, t_mix.n, __rdtsc() - t_mix.t0);
            t_mix.on = 0; return;
        }
        t_mix.on = 0;
    }
    const int32_t left = ctx->gpr[rn]._s32[0] - ctx->gpr[rc]._s32[0];
    if (left <= 16 || left > 0x10000 || ((s | d) & 15u) || !g_spu_native_rz_active) return;
    uint32_t n = ((uint32_t)left + 15u) / 16u - 1u;
    if (n > MX_MAX) n = MX_MAX;
    const uint32_t len = 256 * n;
    if (s > 0x40000u - len || d > 0x40000u - len || (s < d + len && d < s + len)) { if (mode > 1) spu_nat_note(&g_nat_mix, 0, __LINE__, n); return; }
    const float* g = gain ? (const float*)&ctx->gpr[gain] : 0;
    if (g && cu_over(vl_abs(_mm_setzero_si128(), _mm_loadu_ps(g)), CU_BIG)) { if (mode > 1) spu_nat_note(&g_nat_mix, 0, __LINE__, n); return; }
    if (mode == 2) {
        uint8_t k[256 * MX_MAX]; memcpy(k, ls + d, len);
        const uint32_t e = mx_calc(ls, s, d, n, g);
        memcpy(t_mix.b, ls + d, 256 * e); memcpy(ls + d, k, len);
        t_mix.d = d; t_mix.n = e; t_mix.rd = (uint32_t)rd; t_mix.at = d + 256 * e; t_mix.on = e ? 2 : 0;
        if (e < n) spu_nat_note(&g_nat_mix, 0, __LINE__, 0);
        return;
    }
    if (mode == 3 && (++turn & 1)) { t_mix.on = 3; t_mix.rd = (uint32_t)rd; t_mix.n = n; t_mix.at = d + len; t_mix.t0 = __rdtsc(); return; }
    const uint64_t t0 = mode == 3 ? __rdtsc() : 0;
    const uint32_t e = mx_calc(ls, s, d, n, g);
    for (int k = 0; k < 4; k++) { ctx->gpr[rs]._u32[k] += 256 * e; ctx->gpr[rd]._u32[k] += 256 * e; ctx->gpr[rc]._u32[k] += 16 * e; }
    if (mode == 3 && e) spu_nat_time(&g_nat_mix, 1, e, __rdtsc() - t0);
}
#define SPU_MIX_COPY(ctx) do { const int m_ = SPU_NAT_MODE(g_nat_mix); if (m_) spu_mix_run(ctx, m_, 5, 9, 6, 7, 0, 0); } while (0)
#define SPU_MIX_ADD(ctx)  do { const int m_ = SPU_NAT_MODE(g_nat_mix); if (m_) spu_mix_run(ctx, m_, 21, 20, 23, 24, 0xC00, 22); } while (0)
#endif
#endif
#ifndef SPU_MIX_ADD
#define SPU_MIX_COPY(ctx) ((void)0)
#define SPU_MIX_ADD(ctx) ((void)0)
#endif
