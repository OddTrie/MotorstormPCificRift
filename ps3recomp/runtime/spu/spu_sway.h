/* Native form of the vertex sway loop of jobmod_36bf670eaedc (loop at LS 4D80 with the
 * function at 4800 it calls for every vertex).
 *
 * n vertices, 4 bytes of position and 4 of displacement each. A vertex with an amount
 * is pushed by a constant force and by rings around its part's centre, kept within its
 * amount, and packed again; each part adds up how far its vertices went. Ops are in the
 * lifted order (RZ+FTZ+DAZ); the last vertex and any with a value outside the bounds
 * are left to the lifted code, which comes back here after each one.
 * SPU_SWAY: see spu_nat.h. */
#ifndef SPU_SWAY_H
#define SPU_SWAY_H
#include "spu_leaf.h"
#ifdef CU_LEAVE
#define SW_MAX 4096u
VL_I __m128 sw_clamp0(__m128 x) { return cu_gt(_mm_setzero_ps(), x) ? _mm_setzero_ps() : x; }
typedef struct { uint32_t P, C, E, acc, obj, count; __m128 g; } sway_in;
static __attribute__((noinline)) uint32_t spu_sway_calc(uint8_t* ls, const sway_in* s, uint32_t i, uint32_t to) {
    __m128i b0 = _mm_setzero_si128();
    const uint32_t O = s->obj, nl = cu_w(ls, O + 0x1B8);
    const __m128 xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0)), k255 = lf_k(0x3B808080u), k127 = lf_k(0x3C010204u), one = _mm_set1_ps(1.0f),
                 up = lf_k(0x3F800001u), half = _mm_set1_ps(0.5f), zero = _mm_setzero_ps(), neg = _mm_set1_ps(-0.0f), g = VL_SPLAT(s->g, 0);
    const __m128 k99 = cu_q(ls, 0x5B10, &b0), k98 = cu_q(ls, 0x5B20, &b0), k97 = cu_q(ls, 0x5B30, &b0), kg = cu_f(ls, 0x5B80, &b0), kamt = cu_f(ls, O + 484, &b0);
    const __m128 R = cu_f(ls, O + 0x1AC, &b0), e0 = cu_f(ls, O + 0x1E0, &b0), e2 = cu_f(ls, O + 0x1E8, &b0), c0 = _mm_xor_ps(cu_f(ls, O + 0x1C0, &b0), neg), b1 = cu_f(ls, O + 0x1B4, &b0);
    const int off = ls[O + 0x1F0] != 0, lastonly = ls[O + 0x25] != 0;
    static const uint8_t p012[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
    b0 = vl_abs(b0, g);
    if (cu_over(b0, CU_BIG) || nl > 64 || O + 64 * nl > 0x3FFC0u || memcmp(ls + 0x5B00, p012, 12)) { t_cull_why = __LINE__; return i; }
    const __m128 bias = _mm_setr_ps(128.0f, 128.0f, 128.0f, 0.0f), f27 = _mm_mul_ss(_mm_mul_ss(b1, lf_k(0x41F03D81u)), kg);
    for (; i < to; i++) {
        const uint8_t* p = ls + s->P + 4 * i; uint8_t* c = ls + s->C + 4 * i;
        if (p[3] == 0xFF) continue;
        int32_t w; memcpy(&w, p, 4); const __m128i pi = _mm_cvtepi8_epi32(_mm_cvtsi32_si128(w)); memcpy(&w, c, 4); const __m128i ci = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(w));
        const uint32_t idx = p[3] < s->count ? p[3] : 0, E = s->E + 32 * idx, A = 0x6410u + 112 * idx;
        __m128i big = _mm_setzero_si128();
        const __m128 e = cu_q(ls, E, &big), sc = cu_q(ls, E + 16, &big), acc = cu_f(ls, s->acc + 4 * idx, &big);
        const __m128 org = _mm_and_ps(_mm_fmadd_ps(_mm_mul_ps(_mm_and_ps(_mm_cvtepi32_ps(pi), xyz), k127), sc, e), xyz);
        const __m128 dq = _mm_fmsub_ps(_mm_mul_ps(_mm_cvtepi32_ps(ci), k255), k99, k98), wd = VL_SPLAT(dq, 3), amt = _mm_mul_ps(wd, VL_SPLAT(kamt, 0));
        __m128 pos = _mm_and_ps(_mm_add_ps(dq, org), xyz), sum = acc;
        if (cu_over(big, CU_BIG)) { t_cull_why = __LINE__; break; }
        const int go = cu_gt(amt, zero);
        if (go) {
            if (!cu_div_ok(amt)) { t_cull_why = __LINE__; break; }
            const __m128 F = _mm_and_ps(vl_ld(ls, A), xyz), ctr = _mm_and_ps(vl_ld(ls, A + 16), xyz);
            big = vl_abs(vl_abs(big, F), ctr);
            const __m128 d2 = cu_len2(_mm_sub_ps(pos, ctr));
            int ok = 1;
            if (!off && cu_gt(R, d2)) {
                if (!cu_div_ok(R)) { t_cull_why = __LINE__; break; }
                const __m128 q = cu_div(_mm_xor_ps(e0, neg), R, vl_recip(R)), f = _mm_mul_ss(sw_clamp0(_mm_fmadd_ss(d2, q, e0)), _mm_mul_ss(g, e2));
                pos = _mm_fmadd_ps(F, VL_SPLAT(f, 0), pos);
            }
            for (uint32_t k = lastonly && nl ? nl - 1 : 0; k < nl; k++) {
                const uint32_t L = O + 64 * k;
                if (ls[L + 52]) continue;
                const __m128 a = cu_q(ls, L + 16, &big);
                if (!cu_gt(d2, VL_SPLAT(a, 2)) || !cu_gt(VL_SPLAT(a, 3), d2)) continue;
                if (!cu_div_ok(c0)) { ok = 0; break; }
                const __m128 q = cu_div(_mm_andnot_ps(neg, _mm_sub_ss(VL_SPLAT(a, 1), d2)), c0, vl_recip(c0));
                __m128 t = _mm_add_ss(q, one); if (cu_gt(t, one)) t = one; t = sw_clamp0(t);
                const __m128 f = _mm_mul_ss(_mm_mul_ss(g, cu_f(ls, L + 0x2C, &big)), _mm_mul_ss(t, cu_f(ls, L + 0x30, &big)));
                pos = _mm_fmadd_ps(_mm_and_ps(vl_ld(ls, A + 32 + 16 * k), xyz), VL_SPLAT(f, 0), pos);
            }
            if (ok && nl) {
                const __m128 v = cu_f(ls, O + 64 * nl - 36, &big);
                if (cu_div_ok(v)) {
                    const __m128 q = cu_div(_mm_xor_ps(f27, neg), v, vl_recip(v)), f = _mm_mul_ss(sw_clamp0(_mm_fmadd_ss(d2, q, f27)), g);
                    pos = _mm_fmadd_ps(F, VL_SPLAT(f, 0), pos);
                } else ok = 0;
            }
            const __m128 df = _mm_sub_ps(org, pos), l2 = cu_len2(df);
            if (!ok || cu_over(vl_abs(big, _mm_and_ps(pos, xyz)), CU_BIG)) { t_cull_why = __LINE__; break; }
            __m128 len = zero;
            if ((uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(l2)) >= 0x00800000u) {
                if (!cu_div_ok(l2)) { t_cull_why = __LINE__; break; }
                len = cu_sqrt(l2);
                if (cu_gt(len, amt)) {
                    const __m128 ov = _mm_sub_ss(len, amt), l4 = VL_SPLAT(l2, 0), r = lf_rsqe(l2), rs = _mm_mul_ps(r, l4);
                    pos = _mm_fmadd_ps(_mm_mul_ps(df, _mm_fmadd_ps(_mm_fnmadd_ps(r, rs, up), _mm_mul_ps(r, half), r)), VL_SPLAT(ov, 0), pos);
                    len = _mm_sub_ss(len, ov);
                }
            }
            sum = _mm_add_ss(acc, cu_div(len, amt, vl_recip(amt)));
        }
        const __m128 o = _mm_fmadd_ps(_mm_blend_ps(_mm_sub_ps(pos, org), wd, 8), k97, bias);
        if (cu_over(vl_abs(_mm_setzero_si128(), o), 0x4F000000)) { t_cull_why = __LINE__; break; }
        const __m128i oi = _mm_max_epi32(_mm_cvttps_epi32(o), _mm_setzero_si128());
        w = _mm_cvtsi128_si32(_mm_shuffle_epi8(oi, _mm_setr_epi8(0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1)));
        memcpy(c, &w, 4);
        if (go) lf_st(ls + s->acc + 4 * idx, sum);
    }
    return i;
}
static _Thread_local struct { int on; uint32_t at, n, C, c, acc; uint64_t t0; uint8_t b[4 * SW_MAX], a[1024]; } t_sway;
static __attribute__((noinline)) void spu_sway_run(spu_context* ctx, int mode) {
    static _Thread_local unsigned turn;
    uint8_t* ls = ctx->ls;
    const uint32_t i = ctx->gpr[85]._u32[0], sp = ctx->gpr[1]._u32[0];
    if (mode > 1 && t_sway.on) {
        if (i != t_sway.at) return;
        if (t_sway.on == 2) spu_nat_note(&g_nat_sway, (memcmp(ls + t_sway.C, t_sway.b, 4 * t_sway.n) != 0) + 2 * (memcmp(ls + t_sway.acc, t_sway.a, 1024) != 0), 0, t_sway.n);
        else spu_nat_time(&g_nat_sway, 0, t_sway.n, __rdtsc() - t_sway.t0);
        t_sway.on = 0; return;
    }
    uint32_t to = ctx->gpr[90]._u32[0] - 1u;
    if (sp > 0x3FF00u || (sp & 15) || to > 0x10000u || i >= to || ctx->gpr[83]._u32[0] != 4 * i || !g_spu_native_rz_active) return;
    if (to - i > SW_MAX) to = i + SW_MAX;
    sway_in s = { cu_w(ls, sp + 0xA0), cu_w(ls, sp + 0xB0), cu_w(ls, sp + 0x70), cu_w(ls, sp + 0x60), cu_w(ls, sp + 0x80), cu_w(ls, sp + 0x40), _mm_loadu_ps((const float*)&ctx->gpr[91]) };
    if (((s.P | s.C | s.acc) & 3) || ((s.E | s.obj) & 15) || s.P + 4 * to > 0x40000u || s.C + 4 * to > 0x40000u || s.acc > 0x3FC00u || s.obj > 0x3F000u) {
        if (mode > 1) spu_nat_note(&g_nat_sway, 0, __LINE__, to - i);
        return;
    }
    if (mode == 2) {
        uint8_t kc[4 * SW_MAX], ka[1024]; const uint32_t at = s.C + 4 * i, len = 4 * (to - i);
        memcpy(kc, ls + at, len); memcpy(ka, ls + s.acc, 1024);
        const uint32_t e = spu_sway_calc(ls, &s, i, to);
        memcpy(t_sway.b, ls + at, 4 * (e - i)); memcpy(t_sway.a, ls + s.acc, 1024); memcpy(ls + at, kc, len); memcpy(ls + s.acc, ka, 1024);
        t_sway.C = at; t_sway.n = e - i; t_sway.at = e; t_sway.acc = s.acc; t_sway.on = e > i ? 2 : 0;
        if (e < to) spu_nat_note(&g_nat_sway, 0, t_cull_why, 0);
        return;
    }
    if (mode == 3 && (++turn & 1)) { t_sway.on = 3; t_sway.at = to; t_sway.n = to - i; t_sway.t0 = __rdtsc(); return; }
    const uint64_t t0 = mode == 3 ? __rdtsc() : 0;
    const uint32_t d = spu_sway_calc(ls, &s, i, to) - i;
    for (int k = 0; k < 4; k++) { ctx->gpr[85]._u32[k] += d; ctx->gpr[83]._u32[k] += 4 * d; }
    if (mode == 3 && d) spu_nat_time(&g_nat_sway, 1, d, __rdtsc() - t0);
}
/* once per vertex */
#define SPU_SWAY(ctx) do { const int m_ = SPU_NAT_MODE(g_nat_sway); if (m_) spu_sway_run(ctx, m_); } while (0)
#endif
#endif
#ifndef SPU_SWAY
#define SPU_SWAY(ctx) ((void)0)
#endif
