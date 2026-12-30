/* Native form of the instance visibility test of jobmod_67757f5f2148 (LS 4F80).
 *
 * One model, n instances. Per instance: a skip flag, the box against the six view
 * planes, the detail level by distance, a size/depth test, and the box against the
 * occluder volumes. It writes one byte per instance (FF hidden, else level * 2 + 1
 * bit) and eight counters, nothing else. The lifted code tries one box corner
 * against all planes first; with eight corners in one register that is not needed
 * and never changes the answer.
 *
 * Float ops are done in the lifted order under RZ+FTZ+DAZ, so the results are the
 * SPU's as long as nothing leaves the normal range. Inputs are bounded for that;
 * a call with anything outside is left to the lifted code before a byte is written.
 *
 * SPU_CULL: see spu_nat.h. */
#ifndef SPU_CULL_H
#define SPU_CULL_H
#include "spu_verlet.h"
#include "spu_nat.h"
#if defined(__AVX2__) && defined(__FMA__) && defined(SPU_X86_NATIVE_RZ) && !defined(SPU_XR_LEGACY) && !defined(SPU_SCALAR_HELPERS)

#define CU_MAX 4096u
#define CU_BIG 0x4E800000                     /* 2^30 */
VL_I uint32_t cu_w(const uint8_t* ls, uint32_t a) { uint32_t w; memcpy(&w, ls + (a & 0x3FFFCu), 4); return __builtin_bswap32(w); }
VL_I __m128 cu_q(const uint8_t* ls, uint32_t a, __m128i* big) { const __m128 v = vl_ld(ls, a); *big = vl_abs(*big, v); return v; }
VL_I __m128 cu_f(const uint8_t* ls, uint32_t a, __m128i* big) { const __m128 v = vl_word(ls, a); *big = vl_abs(*big, v); return v; }
VL_I int cu_over(__m128i m, int lim) { return _mm_movemask_epi8(_mm_cmpgt_epi32(m, _mm_set1_epi32(lim - 1))) || _mm_movemask_ps(_mm_castsi128_ps(m)); }
/* |x| in [2^-40, 2^100): the reciprocal estimates are exact there */
VL_I int cu_div_ok(__m128 x) { const uint32_t b = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(x)) & 0x7FFFFFFFu; return b >= 0x2B800000u && b < 0x71800000u; }
/* M * (x, y, z, w = 1 or 0) as the lifted code sums it */
VL_I __m128 cu_xf(const __m128* V, __m128 v, int point) {
    const __m128 a = _mm_fmadd_ps(V[2], VL_SPLAT(v, 2), _mm_mul_ps(V[0], VL_SPLAT(v, 0)));
    __m128 b = _mm_mul_ps(V[1], VL_SPLAT(v, 1)); if (point) b = _mm_add_ps(b, V[3]);
    return _mm_add_ps(a, b);
}
VL_I __m128 cu_len2(__m128 v) {
    __m128 r = _mm_mul_ps(v, v), t = VL_SPLAT(v, 1); r = _mm_fmadd_ps(t, t, r); t = VL_SPLAT(v, 2); return _mm_fmadd_ps(t, t, r);
}
VL_I __m128 cu_sqrt(__m128 x) {               /* lane 0 */
    u128 u; _mm_storeu_ps((float*)&u, VL_SPLAT(x, 0)); u = spu_fi(u, spu_frsqest(u));
    const __m128 e = _mm_loadu_ps((const float*)&u), s = _mm_mul_ps(e, x), n = _mm_fnmadd_ps(e, s, _mm_castsi128_ps(_mm_set1_epi32(0x3F800001)));
    return _mm_fmadd_ps(n, _mm_mul_ps(s, _mm_set1_ps(0.5f)), s);
}
VL_I __m128 cu_div(__m128 a, __m128 d, __m128 r) { const __m128 q = _mm_mul_ps(a, r); return _mm_fmadd_ps(_mm_fnmadd_ps(q, d, a), r, q); }
VL_I int cu_gt(__m128 a, __m128 b) { return _mm_comigt_ss(a, b); }
/* distances of the eight corners to a plane */
VL_I __m256 cu_dist(__m256 x, __m256 y, __m256 z, __m128 p) {
    const __m256 q = _mm256_broadcast_ps(&p);
    const __m256 a = _mm256_fmadd_ps(y, _mm256_shuffle_ps(q, q, 0x55), _mm256_mul_ps(x, _mm256_shuffle_ps(q, q, 0)));
    return _mm256_add_ps(a, _mm256_add_ps(_mm256_mul_ps(z, _mm256_shuffle_ps(q, q, 0xAA)), _mm256_shuffle_ps(q, q, 0xFF)));
}
/* is a corner outside this plane, for plane values past the host's range: some
 * tracks (Beachcomber) have volumes full of FFF50000, a huge number to the SPU */
static __attribute__((noinline)) int cu_out_far(__m256 X, __m256 Y, __m256 Z, __m128 p) {
    u128 P, C[8]; float x[8], y[8], z[8]; int neg = 0;
    _mm_storeu_ps((float*)&P, p); _mm256_storeu_ps(x, X); _mm256_storeu_ps(y, Y); _mm256_storeu_ps(z, Z);
    const u128 P4 = spu_rotqbyi(P, 4);
    for (int c = 0; c < 8; c++) {
        _mm_storeu_ps((float*)&C[c], _mm_setr_ps(x[c], y[c], z[c], 1.0f));
        const u128 t = spu_fma(spu_rotqbyi(C[c], 4), P4, spu_fm(C[c], P));
        neg |= spu_fcgt(spu_il(0), spu_fa(t, spu_rotqbyi(t, 8)))._u32[0] != 0;
    }
    return neg;
}
VL_I __m256 cu_corners(__m128 lo, __m128 hi, __m128 f0, __m128 f1, int k) {
#define CU_K(v) (k == 0 ? VL_SPLAT(v, 0) : k == 1 ? VL_SPLAT(v, 1) : VL_SPLAT(v, 2))
    const __m128 e = _mm_unpacklo_ps(CU_K(lo), CU_K(hi)), f = _mm_shuffle_ps(CU_K(f0), CU_K(f1), 0);
    return _mm256_set_m128(_mm_sub_ps(e, f), _mm_add_ps(e, f));
#undef CU_K
}
/* f4E00: is the instance too small on screen? -1 = leave it */
VL_I int cu_small(const uint8_t* ls, uint32_t M, __m128 S, __m128 f, __m128i* big) {
    __m128 A[4], B[4];
    for (int k = 0; k < 4; k++) { A[k] = cu_q(ls, M + 0x80 + 16 * k, big); B[k] = cu_q(ls, M + 0xC0 + 16 * k, big); }
    const __m128 c = cu_xf(A, S, 1), r = VL_SPLAT(S, 3);
    const __m128 p = cu_xf(B, _mm_fmadd_ps(r, cu_q(ls, 0x6600, big), c), 1), q = cu_xf(B, _mm_fmadd_ps(r, cu_q(ls, 0x6610, big), c), 1);
    const __m128 pw = VL_SPLAT(p, 3), qw = VL_SPLAT(q, 3), one = _mm_castsi128_ps(_mm_set1_epi32(0x3F800001));
    if (cu_over(*big, CU_BIG) || !cu_div_ok(pw) || !cu_div_ok(qw)) return -1;
    const __m128 pr = VL_SPLAT(vl_recip(pw), 0), qr = VL_SPLAT(vl_recip(qw), 0);
    __m128 a = _mm_mul_ps(p, pr), b = _mm_mul_ps(q, qr);
    a = _mm_fmadd_ps(_mm_fnmadd_ps(pw, pr, one), a, a); b = _mm_fmadd_ps(_mm_fnmadd_ps(qw, qr, one), b, b);
    if (cu_over(vl_abs(vl_abs(_mm_setzero_si128(), a), b), 0x5D800000)) return -1;   /* 2^60 */
    const __m128 d = _mm_sub_ps(a, b), y = VL_SPLAT(d, 1), t = _mm_mul_ps(f, cu_f(ls, M + 8, big));
    return cu_gt(_mm_mul_ps(t, t), _mm_fmadd_ps(y, y, _mm_mul_ps(d, d)));
}

/* One instance by the lane-exact helpers, for values past the host's range. M .. L as in cu_calc; returns
 * the detail level, or -1 - the counter of what hid it. */
#define EX(v) cu_s(v)
VL_I u128 cu_s(uint32_t v) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = v; return r; }
VL_I u128 cu_e(const uint8_t* ls, uint32_t a) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = cu_w(ls, a + 4 * i); return r; }
VL_I u128 cu_exf(const u128* m, u128 p, uint32_t w) { return spu_fa(spu_fma(m[2], EX(p._u32[2]), spu_fm(m[0], EX(p._u32[0]))), spu_fma(m[3], EX(w), spu_fm(m[1], EX(p._u32[1])))); }
VL_I u128 cu_elen2(u128 v) { return spu_fma(EX(v._u32[2]), EX(v._u32[2]), spu_fma(EX(v._u32[1]), EX(v._u32[1]), spu_fm(v, v))); }
VL_I u128 cu_esqrt(u128 x) { x = EX(x._u32[0]); const u128 e = spu_fi(x, spu_frsqest(x)), s = spu_fm(e, x); return spu_fma(spu_fnms(e, s, EX(0x3F800001u)), spu_fm(s, EX(0x3F000000u)), s); }
VL_I u128 cu_ediv(u128 a, u128 d) { const u128 r = spu_fi(d, spu_frest(d)), q = spu_fm(a, r); return spu_fma(spu_fnms(q, d, a), r, q); }
VL_I int cu_egt(u128 a, u128 b) { return spu_fcgt(a, b)._u32[0] != 0; }
VL_I u128 cu_eproj(const u128* m, u128 p) { const u128 v = cu_exf(m, p, 0x3F800000u), w = EX(v._u32[3]), r = spu_fi(w, spu_frest(w)), q = spu_fm(v, r); return spu_fma(spu_fnms(w, r, EX(0x3F800001u)), q, q); }
/* corners behind (side 0: distance < 0) or in front of a plane */
static int cu_eside(const u128* c, u128 p, int front) {
    int n = 0; const u128 p4 = spu_rotqbyi(p, 4);
    for (int k = 0; k < 8; k++) { const u128 t = spu_fma(spu_rotqbyi(c[k], 4), p4, spu_fm(c[k], p)), d = spu_fa(t, spu_rotqbyi(t, 8)); n += front ? cu_egt(d, EX(0)) : cu_egt(EX(0), d); }
    return n;
}
static __attribute__((noinline)) int cu_exact(const uint8_t* ls, const uint32_t* a, uint32_t i, int* flag) {
    const uint32_t M = a[0], L = a[6] + 48 * i, W = a[4] + 64 * i; u128 V[4], c[8]; int lod = 0;
    for (int k = 0; k < 4; k++) V[k] = cu_e(ls, a[5] + 64 * i + 16 * k);
    u128 ax[4]; for (int k = 0; k < 4; k++) { const u128 q = cu_e(ls, W + 16 * k); ax[k] = k ? cu_exf(V, spu_fm(q, EX(q._u32[3])), 0) : cu_exf(V, q, 0x3F800000u); }
    const u128 f0 = spu_fa(ax[2], ax[3]), f1 = spu_fa(ax[3], spu_xor(ax[2], EX(0x80000000u)));
    for (int k = 0; k < 8; k++) { const u128 e = k & 1 ? spu_fa(ax[0], ax[1]) : spu_fs(ax[0], ax[1]), f = k & 2 ? f1 : f0; c[k] = k & 4 ? spu_fa(e, f) : spu_fs(e, f); c[k]._u32[3] = 0x3F800000u; }
    if (ls[(M + 5) & 0x3FFFFu]) for (int k = 0; k < 6; k++) if (cu_eside(c, cu_e(ls, M + 0x140 + 16 * k), 1) == 8) return -2;
    u128 big = cu_elen2(V[0]); for (int k = 1; k < 3; k++) { const u128 l = cu_elen2(V[k]); if (cu_egt(l, big)) big = l; }
    const u128 s0 = cu_e(ls, a[3] + 16 * i), scale = cu_esqrt(big), rad = spu_fm(EX(s0._u32[3]), scale); u128 S = cu_exf(V, s0, 0x3F800000u); S._u32[3] = rad._u32[0];
    const u128 one = EX(0x3F800000u), d = EX(spu_fs(cu_esqrt(cu_elen2(spu_fs(cu_e(ls, M + 0x30), S))), rad)._u32[0]);
    if (cu_egt(d, EX(0))) {
        const u128 r = spu_fi(d, spu_frest(d)), inv = spu_fma(spu_fnms(r, d, one), r, r), lim = spu_fm(EX(a[11]), EX(cu_w(ls, L + 0x20)));
        for (int k = 7; k >= 1; k--) {
            const u128 v = EX(cu_w(ls, L + 4 * k)); if (spu_fceq(v, EX(0))._u32[0]) continue;
            if (cu_egt(lim, spu_fm(spu_fm(inv, spu_fm(scale, v)), spu_fma(spu_csflt(EX((uint32_t)k), 155), EX(0x3E0F5C28u), one))) || k <= (int32_t)cu_w(ls, M + 0x18)) { lod = k; break; }
        }
    }
    if (ls[(M + 6) & 0x3FFFFu]) {
        const u128 nr = EX(cu_w(ls, L + 0x24));
        if (!ls[(M + 0x1E0) & 0x3FFFFu]) {
            u128 A[4], B[4]; for (int k = 0; k < 4; k++) { A[k] = cu_e(ls, M + 0x80 + 16 * k); B[k] = cu_e(ls, M + 0xC0 + 16 * k); }
            const u128 m = cu_exf(A, S, 0x3F800000u), g = spu_fs(cu_eproj(B, spu_fma(rad, cu_e(ls, 0x6600), m)), cu_eproj(B, spu_fma(rad, cu_e(ls, 0x6610), m))), t = spu_fm(nr, EX(cu_w(ls, M + 8)));
            if (cu_egt(spu_fm(t, t), spu_fma(EX(g._u32[1]), EX(g._u32[1]), spu_fm(g, g)))) return -3;
        } else {
            const u128 dir = cu_e(ls, M + 0x20), dep = EX(spu_fa(spu_fma(EX(S._u32[2]), EX(dir._u32[2]), spu_fma(EX(S._u32[1]), EX(dir._u32[1]), spu_fm(dir, S))), EX(dir._u32[3]))._u32[0]);
            const u128 size = cu_ediv(rad, dep), v = spu_fm(cu_ediv(EX(cu_w(ls, L + 4 * lod)), dep), spu_fm(EX(cu_w(ls, M + 0x1C)), EX(0x44200000u)));
            const int front = cu_egt(dep, EX(0)), behind = !cu_egt(dep, spu_xor(rad, EX(0x80000000u)));
            *flag = front ? (cu_egt(EX(a[10]), size) ? 1 : cu_egt(EX(0x41200000u), v)) : behind ? 1 : cu_egt(v, EX(0xC1200000u));
            if (front ? cu_egt(spu_fm(EX(a[9]), nr), size) : behind) return -3;
        }
    }
    const uint32_t nsub = ls[(M + 4) & 0x3FFFFu] ? cu_w(ls, M) : 0;
    for (uint32_t j = 0; j < nsub; j++) {
        const uint32_t sub = a[1] + 304 * j, np = cu_w(ls, sub + 0x120); uint32_t k = 0;
        while (k < np && !cu_eside(c, cu_e(ls, sub + 16 * k), 0)) k++;
        if (k >= np) return -1;
    }
    return lod;
}
#undef EX

#define CU_LEAVE do { t_cull_why = __LINE__; return 0; } while (0)
#define CU_ODD do { if (exact) goto odd; CU_LEAVE; } while (0)
static _Thread_local int t_cull_why;           /* line that gave up, for the compare modes */
/* 0: not done, nothing changed. 1: C and out hold the counters and bytes. */
/* a: the words of the argument block. exact: 0 leaves odd values to the caller, 1 does them (one by one), 2 does all so */
static __attribute__((noinline)) int spu_cull_core(const uint8_t* ls, const uint32_t* a, int exact, uint32_t* C, uint8_t* out) {
    static const uint8_t xyz1[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19 };
    static volatile const uint32_t kf[2] = { 0x3E0F5C28u, 0x3F800000u };   /* volatile: the compiler would fold with the wrong rounding */
    const uint32_t M = a[0], Sub = a[1], n = a[2], Sph = a[3], Wm = a[4], Vp = a[5], Lod = a[6];
    if (!g_spu_native_rz_active || n > CU_MAX || ((M | Sub | Sph | Wm | Vp | Lod | a[7]) & 15) || memcmp(ls + 0x65E0, xyz1, 16)) CU_LEAVE;
    __m128i big0 = _mm_setzero_si128();
    const __m128 zero = _mm_setzero_ps(), lodk = _mm_castsi128_ps(_mm_set1_epi32((int)a[9])), lodk2 = _mm_castsi128_ps(_mm_set1_epi32((int)a[10])), lodk3 = _mm_castsi128_ps(_mm_set1_epi32((int)a[11]));
    big0 = vl_abs(vl_abs(vl_abs(big0, lodk), lodk2), lodk3);
    const uint8_t frustum = ls[(M + 5) & 0x3FFFFu], fade = ls[(M + 6) & 0x3FFFFu], simple = ls[(M + 0x1E0) & 0x3FFFFu], occl = ls[(M + 4) & 0x3FFFFu];
    const uint32_t nsub = occl ? cu_w(ls, M) : 0;
    const __m128 eye = cu_q(ls, M + 0x30, &big0), dir = cu_q(ls, M + 0x20, &big0), m1c = cu_f(ls, M + 0x1C, &big0);
    const int32_t minlod = (int32_t)cu_w(ls, M + 0x18);
    __m128 pl[6]; if (frustum) for (int k = 0; k < 6; k++) pl[k] = cu_q(ls, M + 0x140 + 16 * k, &big0);
    int all = exact == 2;
    if (cu_over(big0, CU_BIG)) { if (!exact) CU_LEAVE; all = 1; }
    const __m128 kstep = _mm_castsi128_ps(_mm_cvtsi32_si128((int)kf[0])), one = _mm_castsi128_ps(_mm_cvtsi32_si128((int)kf[1]));
    int flag = 0;
    memset(C, 0, 32);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t L = Lod + 48 * i;
        out[i] = 0xFF;
        if (ls[(L + 42) & 0x3FFFFu] | ls[(L + 43) & 0x3FFFFu]) { C[5]++; continue; }
        if (all) goto odd;
        __m128i big = _mm_setzero_si128(); __m128 V[4], W[4];
        W[0] = _mm_insert_ps(vl_ld(ls, Wm + 64 * i), _mm_setzero_ps(), 0x30);     /* its w is junk, 1 is used */
        big = vl_abs(big, W[0]);
        for (int k = 0; k < 4; k++) { if (k) W[k] = cu_q(ls, Wm + 64 * i + 16 * k, &big); V[k] = cu_q(ls, Vp + 64 * i + 16 * k, &big); }
        const __m128 s0 = cu_q(ls, Sph + 16 * i, &big);
        if (cu_over(big, CU_BIG)) CU_ODD;
        const __m128 c = cu_xf(V, W[0], 1), a1 = cu_xf(V, _mm_mul_ps(W[1], VL_SPLAT(W[1], 3)), 0),
                     a2 = cu_xf(V, _mm_mul_ps(W[2], VL_SPLAT(W[2], 3)), 0), a3 = cu_xf(V, _mm_mul_ps(W[3], VL_SPLAT(W[3], 3)), 0);
        const __m128 lo = _mm_sub_ps(c, a1), hi = _mm_add_ps(c, a1), f0 = _mm_add_ps(a2, a3), f1 = _mm_sub_ps(a3, a2);
        const __m256 X = cu_corners(lo, hi, f0, f1, 0), Y = cu_corners(lo, hi, f0, f1, 1), Z = cu_corners(lo, hi, f0, f1, 2), z8 = _mm256_setzero_ps();
        if (frustum) {
            int k = 0;
            for (; k < 6; k++) if (_mm256_movemask_ps(_mm256_cmp_ps(cu_dist(X, Y, Z, pl[k]), z8, _CMP_GT_OQ)) == 0xFF) break;
            if (k < 6) { C[1]++; continue; }
        }
        /* the sphere in the view's space, and the distance to it */
        const __m128 l0 = cu_len2(V[0]), l1 = cu_len2(V[1]), l2 = cu_len2(V[2]), big2 = _mm_max_ss(_mm_max_ss(l0, l1), l2);
        if (!cu_div_ok(big2)) CU_ODD;
        const __m128 scale = cu_sqrt(big2), ctr = cu_xf(V, s0, 1), rad = _mm_mul_ps(VL_SPLAT(s0, 3), scale);
        const __m128 S = _mm_insert_ps(ctr, rad, 0x30);
        if (cu_over(vl_abs(_mm_setzero_si128(), S), 0x58800000)) CU_ODD;               /* 2^50 */
        const __m128 dd = cu_len2(_mm_sub_ps(eye, S));
        if (!cu_div_ok(dd)) CU_ODD;
        const __m128 d = _mm_sub_ss(cu_sqrt(dd), rad);
        uint32_t lod = 0;
        if (cu_gt(d, zero)) {
            if (!cu_div_ok(d)) CU_ODD;
            const __m128 r = vl_recip(d), inv = _mm_fmadd_ss(_mm_fnmadd_ss(r, d, one), r, r);
            const __m128 lim = _mm_mul_ss(lodk3, cu_f(ls, L + 0x20, &big));
            for (int k = 7; k >= 1; k--) {
                const __m128 v = cu_f(ls, L + 4 * k, &big);
                if (_mm_comieq_ss(v, zero)) continue;
                const __m128 fk = _mm_fmadd_ss(_mm_cvtsi32_ss(zero, k), kstep, one);
                if (cu_gt(lim, _mm_mul_ss(_mm_mul_ss(inv, _mm_mul_ss(scale, v)), fk)) || k <= minlod) { lod = (uint32_t)k; break; }
            }
        }
        if (fade) {
            const __m128 nr = cu_f(ls, L + 0x24, &big);
            if (!simple) {
                const int r = cu_small(ls, M, S, nr, &big);
                if (r < 0 || cu_over(big, CU_BIG)) CU_ODD;
                if (r) { C[2]++; continue; }
            } else {
                __m128 t = _mm_mul_ps(dir, S); t = _mm_fmadd_ps(VL_SPLAT(S, 1), VL_SPLAT(dir, 1), t);
                t = _mm_fmadd_ps(VL_SPLAT(S, 2), VL_SPLAT(dir, 2), t);
                const __m128 dep = _mm_add_ps(t, VL_SPLAT(dir, 3)), r = vl_recip(dep), lv = cu_f(ls, L + 4 * lod, &big);
                if (!cu_div_ok(dep) || cu_over(big, CU_BIG)) CU_ODD;
                const __m128 size = cu_div(rad, dep, r), v = _mm_mul_ss(cu_div(lv, dep, r), _mm_mul_ss(m1c, _mm_set_ss(640.0f)));
                const int front = cu_gt(dep, zero), behind = !cu_gt(dep, _mm_xor_ps(rad, _mm_set1_ps(-0.0f)));
                flag = front ? (cu_gt(lodk2, size) ? 1 : cu_gt(_mm_set_ss(10.0f), v)) : behind ? 1 : cu_gt(v, _mm_set_ss(-10.0f));
                if (front ? cu_gt(_mm_mul_ss(lodk, nr), size) : behind) { C[2]++; continue; }
            }
        }
        if (cu_over(big, CU_BIG)) CU_ODD;
        uint32_t j = 0;
        for (; j < nsub; j++) {
            const uint32_t sub = Sub + 304 * j, np = cu_w(ls, sub + 0x120); uint32_t k = 0;
            for (; k < np; k++) {
                __m128i pb = _mm_setzero_si128();
                const __m128 q = cu_q(ls, sub + 16 * k, &pb);
                if (__builtin_expect(cu_over(pb, CU_BIG), 0)) { if (cu_out_far(X, Y, Z, q)) break; continue; }
                if (_mm256_movemask_ps(_mm256_cmp_ps(cu_dist(X, Y, Z, q), z8, _CMP_LT_OQ))) break;
            }
            if (k >= np) break;               /* inside this volume: hidden */
        }
        if (j < nsub) { C[0]++; continue; }
        C[3]++;
        if (!flag) C[4]++;
        out[i] = (uint8_t)(lod * 2 + !flag);
            continue;
    odd:;
        const int r = cu_exact(ls, a, i, &flag);
        if (r < 0) { C[-1 - r]++; continue; }
        C[3]++; if (!flag) C[4]++;
        out[i] = (uint8_t)(r * 2 + !flag);
    }
    return 1;
}

VL_I int spu_cull_calc(const uint8_t* ls, uint32_t p, uint32_t* C, uint8_t* out) {
    uint32_t a[12]; for (int k = 0; k < 12; k++) a[k] = cu_w(ls, p + 4 * k);
    if (p & 3) CU_LEAVE; return spu_cull_core(ls, a, 0, C, out);
}

static _Thread_local struct { int on; uint32_t n, C, out, cnt[8]; uint64_t t0; uint8_t b[CU_MAX]; } t_cull;
/* at 4F80; 1 = done, return to the caller */
static __attribute__((noinline)) int spu_cull_run(spu_context* ctx) {
    static _Thread_local unsigned turn;
    const uint32_t p = ctx->gpr[3]._u32[0], n = cu_w(ctx->ls, p + 8);
    t_cull.on = 0;
    if (g_nat_cull.mode == 3 && (++turn & 1)) { t_cull.on = 3; t_cull.n = n; t_cull.t0 = __rdtsc(); return 0; }
    const uint64_t t0 = g_nat_cull.mode == 3 ? __rdtsc() : 0;
    const int ok = spu_cull_calc(ctx->ls, p, t_cull.cnt, t_cull.b);
    if (!ok) { if (g_nat_cull.mode > 1) spu_nat_note(&g_nat_cull, 0, t_cull_why, n); return 0; }
    t_cull.n = n; t_cull.C = cu_w(ctx->ls, p + 28); t_cull.out = cu_w(ctx->ls, p + 32);
    if (t_cull.out + n > 0x40000u || t_cull.C > 0x3FFE0u) return 0;
    if (g_nat_cull.mode == 2) { t_cull.on = 2; return 0; }
    for (int k = 0; k < 8; k++) { const uint32_t w = __builtin_bswap32(t_cull.cnt[k]); memcpy(ctx->ls + t_cull.C + 4 * k, &w, 4); }
    memcpy(ctx->ls + t_cull.out, t_cull.b, n);
    if (g_nat_cull.mode == 3) spu_nat_time(&g_nat_cull, 1, n, __rdtsc() - t0);
    return 1;
}
/* at 59C4, the lifted code's way out */
static __attribute__((noinline)) void spu_cull_end(spu_context* ctx) {
    if (t_cull.on == 3) spu_nat_time(&g_nat_cull, 0, t_cull.n, __rdtsc() - t_cull.t0);
    else if (t_cull.on == 2) {
        int bad = memcmp(ctx->ls + t_cull.out, t_cull.b, t_cull.n) != 0;
        for (int k = 0; k < 8; k++) bad |= cu_w(ctx->ls, t_cull.C + 4 * k) != t_cull.cnt[k];
        spu_nat_note(&g_nat_cull, bad, 0, t_cull.n);
    }
    t_cull.on = 0;
}
#define SPU_CULL(ctx) do { \
        if (SPU_NAT_MODE(g_nat_cull) && spu_cull_run(ctx)) SPU_RET(ctx); \
    } while (0)
#define SPU_CULL_END(ctx) do { if (__builtin_expect(g_nat_cull.mode > 1, 0)) spu_cull_end(ctx); } while (0)
#else
#define SPU_CULL(ctx) ((void)0)
#define SPU_CULL_END(ctx) ((void)0)
#endif
#endif
