/* Native form of the foliage vertex expansion of jobmod_fa9693a99364 (loop at LS 6B88).
 *
 * A list of 16-byte records at r19 (word 1 = instance index), last one at r36. Each
 * picks a 16-byte packed instance (r83) and a vector (r98) and becomes a 64-byte
 * vertex, written downwards from r20. Ops are in the lifted order (RZ+FTZ+DAZ); the
 * last record and any with a value outside the bounds are left to the lifted code,
 * which comes back here after each one.
 * SPU_LEAF: see spu_nat.h. */
#ifndef SPU_LEAF_H
#define SPU_LEAF_H
#include "spu_cull.h"
#ifdef CU_LEAVE
VL_I __m128 lf_k(uint32_t b) { return _mm_castsi128_ps(_mm_set1_epi32((int)b)); }
VL_I void lf_st(uint8_t* p, __m128 v) { const uint32_t w = __builtin_bswap32((uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(v))); memcpy(p, &w, 4); }
VL_I __m128 lf_rsqe(__m128 x) { u128 u; _mm_storeu_ps((float*)&u, VL_SPLAT(x, 0)); u = spu_fi(u, spu_frsqest(u)); return _mm_loadu_ps((const float*)&u); }
/* a computed value: the SPU makes no negative zero */
VL_I void lf_stz(uint8_t* p, __m128 v) { lf_st(p, _mm_add_ss(v, _mm_setzero_ps())); }
/* v / |v.xyz|, all lanes scaled */
VL_I __m128 lf_unit(__m128 v, __m128 up, __m128 half, int* ok) {
    const __m128 l = cu_len2(v), l4 = VL_SPLAT(l, 0);
    if (!cu_div_ok(l)) { *ok = 0; return v; }
    const __m128 e = lf_rsqe(l), s = _mm_mul_ps(e, l4);
    return _mm_mul_ps(v, _mm_fmadd_ps(_mm_fnmadd_ps(e, s, up), _mm_mul_ps(e, half), e));
}
/* returns the records done */
static __attribute__((noinline)) uint32_t spu_leaf_calc(uint8_t* ls, uint32_t rec, uint32_t dst, uint32_t vb, uint32_t wb, uint32_t tb, __m128 r87, __m128 r90, uint32_t n) {
    const __m128 k255 = lf_k(0x3B808080u), k127 = lf_k(0x3C010204u), q = _mm_set1_ps(0.25f), one = _mm_set1_ps(1.0f), up = lf_k(0x3F800001u), half = _mm_set1_ps(0.5f), zero = _mm_setzero_ps();
    uint32_t i = 0;
#define LF_U8(o) _mm_cvtsi32_ss(zero, (int)v[o])
#define LF_S8(o) _mm_cvtsi32_ss(zero, (int)(int8_t)v[o])
    for (; i < n; i++) {
        const uint32_t idx = cu_w(ls, rec + 16 * i + 4), va = (vb + 16 * idx) & 0x3FFFFu, d = dst - 64 * (i + 1);
        if (va > 0x3FFF0u) break;
        const uint8_t* v = ls + va; uint8_t* o = ls + d;
        const uint32_t t = (tb + 32u * v[11]) & 0x3FFFFu;
        if (t > 0x3FFE0u) break;
        __m128i big = _mm_setzero_si128();
        const __m128 h = cu_f(ls, va, &big), T = cu_q(ls, t, &big), T2 = cu_q(ls, t + 16, &big), W = cu_q(ls, wb + 16 * idx, &big);
        if (cu_over(big, CU_BIG)) break;
        const __m128 a = _mm_mul_ss(LF_U8(10), k255);
        const __m128 y = _mm_fnmadd_ss(r87, a, h);
        __m128 f = _mm_fmadd_ss(_mm_sub_ss(a, q), lf_k(0xBFAAAAAAu), one); f = _mm_mul_ss(f, f); f = _mm_mul_ss(f, f);
        if (cu_gt(q, a)) f = one;
        const __m128 u0 = _mm_add_ss(_mm_mul_ss(f, VL_SPLAT(T2, 2)), zero), tv = _mm_fmadd_ss(_mm_fmsub_ss(f, VL_SPLAT(T2, 3), u0), _mm_mul_ss(LF_U8(15), k255), u0);
        const __m128 nx = _mm_mul_ss(LF_S8(12), k127), nz = _mm_mul_ss(LF_S8(13), k127);
        const __m128 r = _mm_add_ss(_mm_fnmadd_ss(nz, nz, _mm_xor_ps(_mm_mul_ss(nx, nx), _mm_set1_ps(-0.0f))), one);
        if (!cu_div_ok(r)) break;
        const __m128 ny = cu_sqrt(r), wash = _mm_mul_ss(LF_U8(14), k255);
        /* the wind vector */
        const __m128 wy = VL_SPLAT(W, 1), ww = VL_SPLAT(W, 3), s20 = _mm_mul_ss(ww, _mm_set1_ps(20.0f)), up1 = _mm_sub_ss(one, ww);
        const __m128 amp = _mm_mul_ss(r90, _mm_fmadd_ss(_mm_sub_ss(one, wy), lf_k(0x3EA8F5C2u), wy));
        int ok = 1;
        __m128 g = _mm_setr_ps(0, 0, 0, 0);
        g = _mm_insert_ps(g, _mm_mul_ss(W, s20), 0x00); g = _mm_insert_ps(g, up1, 0x10); g = _mm_insert_ps(g, _mm_mul_ss(VL_SPLAT(W, 2), s20), 0x20);
        g = lf_unit(g, up, half, &ok); if (!ok) break;
        g = _mm_add_ps(g, _mm_setzero_ps());        /* an offset that is always zero, then once more */
        g = lf_unit(g, up, half, &ok); if (!ok) break;
        const __m128 inv = _mm_sub_ss(one, up1), gx = g, gz = VL_SPLAT(g, 2);
        const int flat = (v[8] + v[9]) & 8;
        /* reads done */
        memcpy(o, ls + rec + 16 * i + 8, 4); lf_stz(o + 4, y); memcpy(o + 8, ls + rec + 16 * i + 12, 4); lf_stz(o + 12, tv);
        lf_stz(o + 16, nx); lf_st(o + 20, ny); lf_stz(o + 24, nz); lf_st(o + 28, wash);
        __m128 uv = T;
        if (!flat) { const __m128 t2 = VL_SPLAT(T, 2); uv = _mm_insert_ps(T, _mm_add_ss(_mm_add_ss(T, t2), zero), 0x00); uv = _mm_insert_ps(uv, _mm_xor_ps(t2, _mm_set1_ps(-0.0f)), 0x20); }
        vl_st(ls, d + 32, uv);
        lf_st(o + 48, gx); lf_stz(o + 52, _mm_mul_ss(inv, lf_k(0xBF4CCCCCu))); lf_st(o + 56, gz); lf_stz(o + 60, _mm_fmadd_ss(amp, inv, _mm_sub_ss(one, inv)));
    }
#undef LF_U8
#undef LF_S8
    return i;
}
#define LF_MAX 256u
static _Thread_local struct { int on; uint32_t at, n, d; uint64_t t0; uint8_t b[64 * LF_MAX]; } t_leaf;
static __attribute__((noinline)) void spu_leaf_run(spu_context* ctx, int mode) {
    static _Thread_local unsigned turn;
    uint8_t* ls = ctx->ls;
    const uint32_t rec = ctx->gpr[19]._u32[0], nx = ctx->gpr[32]._u32[0], end = ctx->gpr[36]._u32[0], dst = ctx->gpr[20]._u32[0];
    if (mode > 1 && t_leaf.on) {
        if (rec != t_leaf.at) return;
        if (t_leaf.on == 2) spu_nat_note(&g_nat_leaf, memcmp(ls + t_leaf.d, t_leaf.b, 64 * t_leaf.n) != 0, 0, t_leaf.n);
        else spu_nat_time(&g_nat_leaf, 0, t_leaf.n, __rdtsc() - t_leaf.t0);
        t_leaf.on = 0; return;
    }
    uint32_t n = (end - nx) / 16u;
    if (nx != rec + 16u || end <= nx || ((end | nx | dst) & 15u) || end > 0x40000u || dst > 0x40000u || !g_spu_native_rz_active) return;
    if (n > LF_MAX) n = LF_MAX;
    if (dst < 64 * n) return;
    const __m128 r87 = _mm_loadu_ps((const float*)&ctx->gpr[87]), r90 = _mm_loadu_ps((const float*)&ctx->gpr[90]);
    if (cu_over(vl_abs(vl_abs(_mm_setzero_si128(), VL_SPLAT(r87, 0)), VL_SPLAT(r90, 0)), CU_BIG)) { if (mode > 1) spu_nat_note(&g_nat_leaf, 0, __LINE__, n); return; }
    const uint32_t vb = ctx->gpr[83]._u32[0], wb = ctx->gpr[98]._u32[0], tb = ctx->gpr[88]._u32[0];
    if ((vb | wb | tb) & 15u) { if (mode > 1) spu_nat_note(&g_nat_leaf, 0, __LINE__, n); return; }
    if (mode == 2) {
        uint8_t k[64 * LF_MAX]; const uint32_t d0 = dst - 64 * n;
        memcpy(k, ls + d0, 64 * n);
        const uint32_t d = spu_leaf_calc(ls, rec, dst, vb, wb, tb, r87, r90, n);
        t_leaf.n = d; t_leaf.d = dst - 64 * d; t_leaf.at = rec + 16 * d; t_leaf.on = d ? 2 : 0;
        memcpy(t_leaf.b, ls + t_leaf.d, 64 * d); memcpy(ls + d0, k, 64 * n);
        if (!d) spu_nat_note(&g_nat_leaf, 0, __LINE__, n);
        return;
    }
    if (mode == 3 && (++turn & 1)) { t_leaf.on = 3; t_leaf.at = rec + 16 * n; t_leaf.n = n; t_leaf.t0 = __rdtsc(); return; }
    const uint64_t t0 = mode == 3 ? __rdtsc() : 0;
    const uint32_t d = spu_leaf_calc(ls, rec, dst, vb, wb, tb, r87, r90, n);
    for (int k = 0; k < 4; k++) { ctx->gpr[19]._u32[k] += 16 * d; ctx->gpr[32]._u32[k] += 16 * d; ctx->gpr[43]._u32[k] += d; ctx->gpr[20]._u32[k] -= 64 * d; }
    if (mode == 3 && d) spu_nat_time(&g_nat_leaf, 1, d, __rdtsc() - t0);
}
/* once per record */
#define SPU_LEAF(ctx) do { if ((ctx)->gpr[32]._u32[0] != (ctx)->gpr[36]._u32[0] || g_nat_leaf.mode > 1) { \
        const int m_ = SPU_NAT_MODE(g_nat_leaf); if (m_) spu_leaf_run(ctx, m_); } } while (0)
#endif
#endif
#ifndef SPU_LEAF
#define SPU_LEAF(ctx) ((void)0)
#endif
