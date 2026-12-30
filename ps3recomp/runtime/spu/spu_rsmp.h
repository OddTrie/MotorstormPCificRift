/* Native form of two sound loops of spu_0001_at_00F73A00:
 *   LS CDCC  cubic resampler: 16 samples a pass from 16-bit input
 *   LS E4A8  dst += src * gain, the gain ramping, 128 bytes a pass
 *
 * All passes but the last are done here; the lifted loop does the last one, so its
 * registers end as they should. Values outside the bounds are left to the lifted code.
 * SPU_RSMP: see spu_nat.h. */
#ifndef SPU_RSMP_H
#define SPU_RSMP_H
#include "spu_cull.h"
#ifdef CU_LEAVE
#define RS_MAX 64u      /* passes */
#define RS_SW _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12))
/* A run whose result waits to be compared with the lifted loop (modes 2 and 3) */
static _Thread_local struct { int on, reg, regs[8], nr; uint32_t at, d, len, n; uint64_t t0; __m128i r[8]; uint8_t b[128 * RS_MAX]; } t_rs;
static int rs_pending(spu_context* ctx, int reg) {
    if (!t_rs.on) return 0;
    if (t_rs.reg != reg) { t_rs.on = 0; return 0; }
    if (ctx->gpr[reg]._u32[0] != t_rs.at) return 1;
    if (t_rs.on == 2) {
        int bad = memcmp(ctx->ls + t_rs.d, t_rs.b, t_rs.len) != 0;
        for (int i = 0; i < t_rs.nr; i++) bad |= memcmp(&ctx->gpr[t_rs.regs[i]], &t_rs.r[i], 16) != 0;
        spu_nat_note(&g_nat_rsmp, bad, 0, t_rs.n);
    } else spu_nat_time(&g_nat_rsmp, 0, t_rs.n, __rdtsc() - t_rs.t0);
    t_rs.on = 0;
    return 1;
}
static uint32_t rs_calc(const uint8_t* ls, uint8_t* out, uint32_t base, uint32_t n, __m128* ph, __m128 step4) {
    const __m256i sw = RS_SW;
    const __m128i s16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    const __m256 half = _mm256_set1_ps(0.5f), sc = _mm256_set1_ps(1.0f / 32768.0f), z = _mm256_setzero_ps();
    __m128 p0 = ph[0], p1 = ph[1], p2 = ph[2], p3 = ph[3];
    for (uint32_t p = 0; p < n; p++, out += 64) {
        __m256 q[2] = { _mm256_insertf128_ps(_mm256_castps128_ps256(p0), p1, 1), _mm256_insertf128_ps(_mm256_castps128_ps256(p2), p3, 1) };
        for (int h = 0; h < 2; h++) {
            const __m256i ix = _mm256_cvttps_epi32(q[h]);
            const __m256 f = _mm256_sub_ps(q[h], _mm256_cvtepi32_ps(ix));
            uint32_t k[8]; _mm256_storeu_si256((__m256i*)k, ix);
#define RS_L(i) _mm_loadl_epi64((const __m128i*)(ls + base + 2 * k[i]))
            const __m128i a0 = _mm_unpacklo_epi16(RS_L(0), RS_L(1)), a1 = _mm_unpacklo_epi16(RS_L(2), RS_L(3));
            const __m128i a2 = _mm_unpacklo_epi16(RS_L(4), RS_L(5)), a3 = _mm_unpacklo_epi16(RS_L(6), RS_L(7));
#undef RS_L
            const __m128i b0 = _mm_unpacklo_epi32(a0, a1), b1 = _mm_unpackhi_epi32(a0, a1), b2 = _mm_unpacklo_epi32(a2, a3), b3 = _mm_unpackhi_epi32(a2, a3);
#define RS_T(x) _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(_mm_shuffle_epi8(x, s16))), sc)
            const __m256 t0 = RS_T(_mm_unpacklo_epi64(b0, b2)), t1 = RS_T(_mm_unpackhi_epi64(b0, b2)), t2 = RS_T(_mm_unpacklo_epi64(b1, b3)), t3 = RS_T(_mm_unpackhi_epi64(b1, b3));
#undef RS_T
            const __m256 c = _mm256_mul_ps(_mm256_sub_ps(t2, t0), half), d = _mm256_sub_ps(t1, t2);
            const __m256 e = _mm256_add_ps(c, d);
            const __m256 g = _mm256_fmadd_ps(_mm256_sub_ps(t3, t1), half, _mm256_add_ps(d, e));
            const __m256 r = _mm256_fmadd_ps(f, _mm256_fmadd_ps(f, _mm256_fmsub_ps(f, g, _mm256_add_ps(e, g)), c), t1);
            _mm256_storeu_si256((__m256i*)(out + 32 * h), _mm256_shuffle_epi8(_mm256_castps_si256(_mm256_add_ps(r, z)), sw));   /* no negative zero */
        }
        p0 = _mm_add_ps(p3, step4); p1 = _mm_add_ps(p0, step4); p2 = _mm_add_ps(p1, step4); p3 = _mm_add_ps(p2, step4);
    }
    ph[0] = p0; ph[1] = p1; ph[2] = p2; ph[3] = p3;
    return n;
}
static __attribute__((noinline)) void spu_rsmp_run(spu_context* ctx, int mode) {
    static _Thread_local unsigned turn;
    uint8_t* ls = ctx->ls;
    if (mode > 1 && rs_pending(ctx, 66)) return;
    const int32_t left = ctx->gpr[72]._s32[0] - ctx->gpr[71]._s32[0];
    const uint32_t base = ctx->gpr[81]._u32[0], d = ctx->gpr[66]._u32[0], tab = ctx->gpr[82]._u32[0], sp = ctx->gpr[1]._u32[0];
    if (left <= 1 || left > 0x10000 || !g_spu_native_rz_active) return;
    uint32_t n = (uint32_t)left - 1u;
    if (n > RS_MAX) n = RS_MAX;
#define RS_NO { if (mode > 1) spu_nat_note(&g_nat_rsmp, 0, __LINE__, n); return; }
    if (((base | d | tab | sp) & 15u) || base >= 0x40000u || d > 0x40000u - 64 * n || tab > 0x40000u - 128 || sp > 0x40000u - 48) RS_NO
    /* the tables on the stack and in the image: the usual ones */
    static const uint8_t m[8] = { 0, 1, 0x80, 0x80, 2, 3, 0x80, 0x80 };
    static const uint32_t c[16] = { 0x00010203, 0x10111213, 0x04050607, 0x14151617, 0x08090A0B, 0x18191A1B, 0x0C0D0E0F, 0x1C1D1E1F,
                                    0x00010203, 0x04050607, 0x10111213, 0x14151617, 0x08090A0B, 0x0C0D0E0F, 0x18191A1B, 0x1C1D1E1F };
    if (memcmp(ls + tab, m, 8) || memcmp(&ctx->gpr[65], c, 16) || memcmp(&ctx->gpr[64], c + 4, 16) || memcmp(&ctx->gpr[63], c + 8, 16) || memcmp(&ctx->gpr[62], c + 12, 16)) RS_NO
    const __m128 step = _mm_loadu_ps((const float*)&ctx->gpr[60]), hf = _mm_loadu_ps((const float*)&ctx->gpr[61]);
    __m128 ph[4] = { _mm_loadu_ps((const float*)&ctx->gpr[70]), _mm_loadu_ps((const float*)&ctx->gpr[69]), _mm_loadu_ps((const float*)&ctx->gpr[68]), _mm_loadu_ps((const float*)&ctx->gpr[67]) };
    const __m128 lo = _mm_min_ps(_mm_min_ps(ph[0], ph[1]), _mm_min_ps(ph[2], ph[3])), hi = _mm_max_ps(_mm_max_ps(ph[0], ph[1]), _mm_max_ps(ph[2], ph[3]));
    const __m128 end = _mm_add_ps(hi, _mm_mul_ps(step, _mm_set1_ps((float)(4 * n + 4))));
    const __m128 lim = _mm_set1_ps((float)((0x40000u - base) / 2) - 8.0f);
    if (_mm_movemask_ps(_mm_and_ps(_mm_and_ps(_mm_cmpge_ps(lo, _mm_setzero_ps()), _mm_cmpge_ps(step, _mm_setzero_ps())),
                                   _mm_and_ps(_mm_cmplt_ps(end, lim), _mm_cmpeq_ps(hf, _mm_set1_ps(0.5f))))) != 15) RS_NO
    /* the output must not reach the input still to be read, nor the tables */
    float e4[4]; _mm_storeu_ps(e4, end);
    float em = e4[0]; for (int i = 1; i < 4; i++) if (e4[i] > em) em = e4[i];
    const uint32_t len = 64 * n, se = base + 2 * (uint32_t)em + 16;
    if ((d < se && base < d + len) || (d < tab + 128 && tab < d + len) || (d < sp + 48 && sp < d + len)) RS_NO
    if (mode == 2) {
        rs_calc(ls, t_rs.b, base, n, ph, step);
        static const int rr[4] = { 70, 69, 68, 67 };
        for (int i = 0; i < 4; i++) { t_rs.regs[i] = rr[i]; t_rs.r[i] = _mm_castps_si128(ph[i]); }
        t_rs.nr = 4; t_rs.reg = 66; t_rs.d = d; t_rs.len = len; t_rs.n = n; t_rs.at = d + len; t_rs.on = 2;
        return;
    }
    if (mode == 3 && (++turn & 1)) { t_rs.reg = 66; t_rs.at = d + len; t_rs.n = n; t_rs.on = 3; t_rs.t0 = __rdtsc(); return; }
    const uint64_t t0 = mode == 3 ? __rdtsc() : 0;
    rs_calc(ls, ls + d, base, n, ph, step);
    for (int i = 0; i < 4; i++) _mm_storeu_ps((float*)&ctx->gpr[70 - i], ph[i]);
    for (int i = 0; i < 4; i++) { ctx->gpr[66]._u32[i] += len; ctx->gpr[71]._u32[i] += n; }
    if (mode == 3) spu_nat_time(&g_nat_rsmp, 1, n, __rdtsc() - t0);
}

static const uint8_t rs_gr[8] = { 28, 27, 26, 25, 24, 23, 21, 22 };
static uint32_t rs_ramp(const uint8_t* src, const uint8_t* dst, uint8_t* out, uint32_t n, __m128* g4, __m128 step4) {
    const __m256i sw = RS_SW, am = _mm256_set1_epi32(0x7FFFFFFF);
    const __m256 z = _mm256_setzero_ps(), st = _mm256_insertf128_ps(_mm256_castps128_ps256(step4), step4, 1);
    __m256 g[4]; for (int k = 0; k < 4; k++) g[k] = _mm256_insertf128_ps(_mm256_castps128_ps256(g4[2 * k]), g4[2 * k + 1], 1);
    uint32_t p = 0;
    for (; p < n; p++, src += 128, dst += 128, out += 128) {
        __m256 o[4]; __m256i big = _mm256_setzero_si256();
        for (int k = 0; k < 4; k++) {
            const __m256i a = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(src + 32 * k)), sw), b = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(dst + 32 * k)), sw);
            big = _mm256_max_epi32(big, _mm256_max_epi32(_mm256_and_si256(a, am), _mm256_max_epi32(_mm256_and_si256(b, am), _mm256_and_si256(_mm256_castps_si256(g[k]), am))));
            o[k] = _mm256_add_ps(_mm256_fmadd_ps(g[k], _mm256_castsi256_ps(a), _mm256_castsi256_ps(b)), z);
        }
        if (_mm256_movemask_epi8(_mm256_cmpgt_epi32(big, _mm256_set1_epi32((int)CU_BIG)))) break;
        for (int k = 0; k < 4; k++) {
            _mm256_storeu_si256((__m256i*)(out + 32 * k), _mm256_shuffle_epi8(_mm256_castps_si256(o[k]), sw));
            g[k] = _mm256_add_ps(_mm256_add_ps(g[k], st), z);
        }
    }
    for (int k = 0; k < 4; k++) { g4[2 * k] = _mm256_castps256_ps128(g[k]); g4[2 * k + 1] = _mm256_extractf128_ps(g[k], 1); }
    return p;
}
static __attribute__((noinline)) void spu_ramp_run(spu_context* ctx, int mode) {
    static _Thread_local unsigned turn;
    uint8_t* ls = ctx->ls;
    if (mode > 1 && rs_pending(ctx, 18)) return;
    const int32_t left = ctx->gpr[30]._s32[0] - ctx->gpr[29]._s32[0];
    const uint32_t s = ctx->gpr[19]._u32[0], d = ctx->gpr[18]._u32[0];
    if (left <= 8 || left > 0x10000 || !g_spu_native_rz_active) return;
    uint32_t n = ((uint32_t)left + 7u) / 8u - 1u;
    if (n > RS_MAX) n = RS_MAX;
    const uint32_t len = 128 * n;
    if (((s | d) & 15u) || s > 0x40000u - len || d > 0x40000u - len || (s < d + len && d < s + len)) RS_NO
    const __m128 step = _mm_loadu_ps((const float*)&ctx->gpr[20]);
    if (cu_over(vl_abs(_mm_setzero_si128(), step), CU_BIG)) RS_NO
    __m128 g[8]; for (int k = 0; k < 8; k++) g[k] = _mm_loadu_ps((const float*)&ctx->gpr[rs_gr[k]]);
    if (mode == 2) {
        const uint32_t e = rs_ramp(ls + s, ls + d, t_rs.b, n, g, step);
        for (int i = 0; i < 8; i++) { t_rs.regs[i] = rs_gr[i]; t_rs.r[i] = _mm_castps_si128(g[i]); }
        t_rs.nr = 8; t_rs.reg = 18; t_rs.d = d; t_rs.len = 128 * e; t_rs.n = e; t_rs.at = d + 128 * e; t_rs.on = e ? 2 : 0;
        if (e < n) spu_nat_note(&g_nat_rsmp, 0, __LINE__, 0);
        return;
    }
    if (mode == 3 && (++turn & 1)) { t_rs.reg = 18; t_rs.at = d + len; t_rs.n = n; t_rs.on = 3; t_rs.t0 = __rdtsc(); return; }
    const uint64_t t0 = mode == 3 ? __rdtsc() : 0;
    const uint32_t e = rs_ramp(ls + s, ls + d, ls + d, n, g, step);
    for (int k = 0; k < 8; k++) _mm_storeu_ps((float*)&ctx->gpr[rs_gr[k]], g[k]);
    for (int i = 0; i < 4; i++) { ctx->gpr[18]._u32[i] += 128 * e; ctx->gpr[19]._u32[i] += 128 * e; ctx->gpr[29]._u32[i] += 8 * e; }
    if (mode == 3 && e) spu_nat_time(&g_nat_rsmp, 1, e, __rdtsc() - t0);
}
#undef RS_NO
#define SPU_RSMP(ctx) do { const int m_ = SPU_NAT_MODE(g_nat_rsmp); if (m_) spu_rsmp_run(ctx, m_); } while (0)
#define SPU_RAMP(ctx) do { const int m_ = SPU_NAT_MODE(g_nat_rsmp); if (m_) spu_ramp_run(ctx, m_); } while (0)
#endif
#endif
#ifndef SPU_RSMP
#define SPU_RSMP(ctx) ((void)0)
#define SPU_RAMP(ctx) ((void)0)
#endif
