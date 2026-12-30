/* Native form of the weather particle step of jobmod_f9c84b832738 (loop at LS 59E0).
 *
 * Particles live in a box in front of the camera. Each step ages one, moves it, wraps
 * it back into the box, and sets its brightness from its age and depth; a counter says
 * how many more or fewer are wanted. 32 bytes each: position xyz, w kept; life, ageing
 * rate, brightness (written), speed. Ops are in the lifted order (RZ+FTZ+DAZ), the
 * last particle is left to the lifted loop so the registers end as they should, and
 * so is everything from the first particle outside the bounds on.
 * SPU_RAIN: see spu_nat.h. */
#ifndef SPU_RAIN_H
#define SPU_RAIN_H
#include "spu_cull.h"
#ifdef CU_LEAVE
#define RN_MAX 4096u
VL_I __m128 rn_rcp(__m128 v) { u128 u; _mm_storeu_ps((float*)&u, v); u = spu_fi(u, spu_frest(u)); return _mm_loadu_ps((const float*)&u); }
/* 3x^2 - 2x^3 */
VL_I __m128 rn_smooth(__m128 x) {
    const __m128 q = _mm_mul_ps(x, x); return _mm_fmadd_ps(_mm_mul_ps(q, _mm_set1_ps(-2.0f)), x, _mm_mul_ps(q, _mm_set1_ps(3.0f)));
}
VL_I __m128 rn_min1(__m128 x, __m128 one) { return _mm_blendv_ps(x, one, _mm_cmpgt_ps(x, one)); }
/* S: the job's state (r82), lo0 and size0 the box, P the particles, from..to. Returns the first
 * particle not done. */
static __attribute__((noinline)) uint32_t spu_rain_core(const uint8_t* ls, uint32_t S, __m128 lo0, __m128 size0, uint8_t* P, uint32_t from, uint32_t to, int32_t* counter) {
    static const uint8_t xyz1[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19 };
    if (!g_spu_native_rz_active || memcmp(ls + 0x6790, xyz1, 12)) { t_cull_why = __LINE__; return from; }
    __m128i big = _mm_setzero_si128(); __m128 A[4], B[4];
    for (int k = 0; k < 4; k++) { A[k] = cu_q(ls, S + 16 * k, &big); B[k] = cu_q(ls, S + 64 + 16 * k, &big); }
    const __m128 par = cu_q(ls, S + 0x1D0, &big), xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0)), one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
    const __m128 vel = _mm_and_ps(vl_ld(ls, S + 0x140), xyz), lo = _mm_and_ps(lo0, xyz), size = _mm_and_ps(size0, xyz);
    big = vl_abs(vl_abs(vl_abs(big, vel), lo), size);
    const __m128 dt = VL_SPLAT(par, 1), m = VL_SPLAT(par, 3), up = _mm_castsi128_ps(_mm_set1_epi32(0x3F800001)), sign = _mm_set1_ps(-0.0f);
    const __m128 rs = _mm_and_ps(rn_rcp(size), xyz), es = _mm_fnmadd_ps(size, rs, up), r1 = rn_rcp(one), e1 = _mm_fnmadd_ps(one, r1, up);
    const __m128 lz = VL_SPLAT(lo, 2), hz = _mm_add_ps(lz, VL_SPLAT(size, 2)), dn = _mm_sub_ps(_mm_add_ps(lz, _mm_add_ps(m, m)), lz), df = _mm_sub_ps(_mm_sub_ps(hz, m), hz),
                 rn = rn_rcp(dn), rf = rn_rcp(df);
    if (cu_over(vl_abs(vl_abs(vl_abs(big, rs), rn), rf), CU_BIG)) { t_cull_why = __LINE__; return from; }
    int32_t cnt = *counter;
    uint32_t i = from;
    for (; i < to; i++) {
        uint8_t* p = P + 32 * i;
        const __m128 pos = vl_ld(p, 0), st = vl_ld(p, 16);
        const __m128 mv = _mm_and_ps(pos, xyz);
        if (cu_over(vl_abs(vl_abs(_mm_setzero_si128(), mv), st), CU_BIG)) { t_cull_why = __LINE__; break; }
        if (!cu_gt(st, zero)) continue;
        const __m128 life = _mm_fnmadd_ps(VL_SPLAT(st, 1), dt, st), ns = _mm_move_ss(st, life);
        if (!cu_gt(life, zero)) { vl_st(p, 16, ns); cnt++; continue; }
        const __m128 at = _mm_fmadd_ps(_mm_mul_ps(vel, VL_SPLAT(st, 3)), dt, mv);
        const __m128 v = cu_xf(A, at, 1), d = _mm_mul_ps(_mm_sub_ps(v, lo), rs), q = _mm_and_ps(_mm_fmadd_ps(es, d, d), xyz);
        if (cu_over(vl_abs(_mm_setzero_si128(), q), 0x49000000)) { t_cull_why = __LINE__; break; }      /* 2^19 */
        const __m128 under = _mm_cmpgt_ps(zero, q);
        if (cnt < 0 && _mm_movemask_ps(_mm_or_ps(_mm_cmpgt_ps(q, one), under))) {       /* left the box, and there are too many */
            vl_st(p, 0, _mm_blend_ps(at, pos, 8)); vl_st(p, 16, _mm_move_ss(ns, zero)); cnt++; continue;
        }
        /* q - trunc(q), as fmodf(q, 1) does it, + 1 below the box */
        const __m128 t0 = _mm_mul_ps(q, r1), t = _mm_fmadd_ps(e1, t0, t0), aq = _mm_andnot_ps(sign, q), aq2 = _mm_add_ps(aq, aq);
        const __m128i n = _mm_cvttps_epi32(_mm_andnot_ps(sign, t)), i1 = _mm_set1_epi32(1);
        const __m128 f = _mm_cvtepi32_ps(n), fp = _mm_cvtepi32_ps(_mm_add_epi32(n, i1)), fm = _mm_cvtepi32_ps(_mm_sub_epi32(n, i1));
        __m128 w = _mm_blendv_ps(f, fm, _mm_cmpgt_ps(aq, _mm_sub_ps(aq2, f)));
        w = _mm_blendv_ps(fp, w, _mm_cmpgt_ps(aq, _mm_sub_ps(aq2, fp)));
        const __m128 fr = _mm_and_ps(_mm_sub_ps(q, _mm_or_ps(_mm_andnot_ps(sign, w), _mm_and_ps(sign, t))), xyz);
        const __m128 in = _mm_fmadd_ps(_mm_add_ps(fr, _mm_and_ps(under, one)), size, lo), z = VL_SPLAT(in, 2);
        const __m128 np = cu_xf(B, in, 1);
        /* brightness: in and out over a third of the life, near and far */
        const __m128 three = _mm_set1_ps(3.0f);
        const __m128 age = cu_gt(ns, _mm_set1_ps(0.5f)) ? rn_smooth(rn_min1(_mm_fmadd_ps(ns, _mm_set1_ps(-3.0f), three), one)) : rn_smooth(rn_min1(_mm_mul_ps(ns, three), one));
        __m128 a = cu_div(_mm_sub_ps(z, lz), dn, rn), b = cu_div(_mm_sub_ps(z, hz), df, rf);
        a = rn_min1(a, one); a = _mm_andnot_ps(_mm_cmpgt_ps(zero, a), a); b = rn_min1(b, one); b = _mm_andnot_ps(_mm_cmpgt_ps(zero, b), b);
        const __m128 br = _mm_mul_ps(rn_smooth(b), _mm_mul_ps(age, rn_smooth(a)));
        vl_st(p, 0, _mm_blend_ps(np, pos, 8)); vl_st(p, 16, _mm_insert_ps(ns, br, 0x20));
    }
    *counter = cnt; return i;
}

VL_I uint32_t spu_rain_calc(const uint8_t* ls, uint32_t S, uint32_t sp, uint8_t* P, uint32_t from, uint32_t to, int32_t* counter) { return spu_rain_core(ls, S, vl_ld(ls, sp + 0x60), vl_ld(ls, sp + 0x50), P, from, to, counter); }

static _Thread_local struct { int on; uint32_t at, n, sp; int32_t cnt; uint64_t t0; uint8_t b[32 * RN_MAX]; } t_rain;
static __attribute__((noinline)) void spu_rain_run(spu_context* ctx, int mode) {
    static _Thread_local unsigned turn;
    uint8_t* ls = ctx->ls;
    const uint32_t S = ctx->gpr[82]._u32[0], sp = ctx->gpr[1]._u32[0], at = ctx->gpr[80]._u32[0], n = cu_w(ls, S + 0x1D0);
    t_rain.on = 0;
    if (n < 2 || n > RN_MAX || ctx->gpr[81]._u32[0] || ((S | sp | at) & 15) || at + 32 * n > 0x40000u || S > 0x3FD00u || sp > 0x3FF00u ||
        ctx->gpr[84]._u32[0] != sp + 48 || ctx->gpr[83]._u32[0] != S + 64 || ctx->gpr[91]._u32[0] != sp + 96 || ctx->gpr[85]._u32[0] != sp + 80) {
        if (mode > 1) spu_nat_note(&g_nat_rain, 0, __LINE__, n);
        return;
    }
    int32_t cnt = (int32_t)cu_w(ls, sp + 32);
    if (mode == 2) {
        memcpy(t_rain.b, ls + at, 32 * n);
        if (spu_rain_calc(ls, S, sp, t_rain.b, 0, n, &cnt) != n) { spu_nat_note(&g_nat_rain, 0, t_cull_why, n); return; }
        t_rain.on = 2; t_rain.at = at; t_rain.n = n; t_rain.sp = sp; t_rain.cnt = cnt; return;
    }
    t_rain.n = n; t_rain.on = mode == 3 ? 3 + (int)(++turn & 1) : 0; t_rain.t0 = mode == 3 ? __rdtsc() : 0;
    if (t_rain.on == 4) return;
    const uint32_t done = spu_rain_calc(ls, S, sp, ls + at, 0, n - 1, &cnt), c = __builtin_bswap32((uint32_t)cnt);
    memcpy(ls + sp + 32, &c, 4);
    for (int k = 0; k < 4; k++) { ctx->gpr[81]._u32[k] += done; ctx->gpr[80]._u32[k] += 32 * done; }
}
static __attribute__((noinline)) void spu_rain_end(spu_context* ctx) {
    if (t_rain.on >= 3) spu_nat_time(&g_nat_rain, t_rain.on == 3, t_rain.n, __rdtsc() - t_rain.t0);
    else if (t_rain.on == 2)
        spu_nat_note(&g_nat_rain, (memcmp(ctx->ls + t_rain.at, t_rain.b, 32 * t_rain.n) != 0) + 2 * ((int32_t)cu_w(ctx->ls, t_rain.sp + 32) != t_rain.cnt), 0, t_rain.n);
    t_rain.on = 0;
}
#define SPU_RAIN(ctx) do { const int m_ = SPU_NAT_MODE(g_nat_rain); if (m_) spu_rain_run(ctx, m_); } while (0)
#define SPU_RAIN_END(ctx) do { if (__builtin_expect(g_nat_rain.mode > 1, 0)) spu_rain_end(ctx); } while (0)
#endif
#endif
#ifndef SPU_RAIN
#define SPU_RAIN(ctx) ((void)0)
#define SPU_RAIN_END(ctx) ((void)0)
#endif
