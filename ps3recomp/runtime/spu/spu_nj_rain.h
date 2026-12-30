/* Native main of jobmod_f9c8..: weather (rain, snow, dust). Particles fill a box around what the camera sees.
 * A job works that box out, steps the particles (spu_rain.h), starts new ones where some are missing and
 * writes the visible ones out as sprites. */
#ifndef SPU_NJ_RAIN_H
#define SPU_NJ_RAIN_H
#include "spu_nj_fx.h"
#include "spu_rain.h"
#if defined(SPU_NJOB_OK) && defined(CU_LEAVE)
extern spu_nat g_nat_weather;
#define ONE nj_splat(0x3F800000u)
#define ONEP nj_splat(0x3F800001u)
#define HALF nj_splat(0x3F000000u)
#define NEG nj_splat(0x80000000u)
#define F(x) nj_splat(x)
NJ_I u128 wt_pick(u128 a, u128 b, int i, int j, int k, int l) { u128 r; r._u32[0] = a._u32[i]; r._u32[1] = b._u32[j]; r._u32[2] = a._u32[k]; r._u32[3] = b._u32[l]; return r; }
NJ_I u128 wt_two(u128 a, u128 b, int i) { u128 r; r._u32[0] = a._u32[i]; r._u32[1] = a._u32[i + 1]; r._u32[2] = b._u32[i]; r._u32[3] = b._u32[i + 1]; return r; }
NJ_I u128 wt_swp(u128 a) { return wt_pick(a, a, 1, 0, 3, 2); }
NJ_I u128 wt_r8(u128 a) { return spu_rotqbyi(a, 8); }
NJ_I u128 wt_min(u128 a, u128 b) { return spu_selb(a, b, spu_fcgt(a, b)); }
NJ_I u128 wt_max(u128 a, u128 b) { return spu_selb(a, b, spu_fcgt(b, a)); }
NJ_I u128 wt_01(u128 v) { return wt_max(wt_min(v, ONE), F(0)); }
/* m * (x, y, z, w) and the same divided by its w */
NJ_I u128 wt_xf(const u128* m, u128 p, u128 w) { return spu_fa(spu_fma(m[2], fx_l(p, 2), spu_fm(m[0], fx_l(p, 0))), spu_fma(m[3], w, spu_fm(m[1], fx_l(p, 1)))); }
NJ_I u128 wt_proj(const u128* m, u128 p) { const u128 v = wt_xf(m, p, ONE), w = fx_l(v, 3), r = fx_rc(w), q = spu_fm(v, r); return spu_fma(spu_fnms(w, r, ONEP), q, q); }
NJ_I void wt_mat(const uint8_t* ls, uint32_t a, u128* m) { for (int k = 0; k < 4; k++) m[k] = nj_q(ls, a + 16 * k); }
NJ_I u128 wt_smooth(u128 x) { const u128 q = spu_fm(x, x); return spu_fma(spu_fm(q, F(0xC0000000u)), x, spu_fm(q, F(0x40400000u))); }

/* The box: the corners of the view from near to far, through the inverse of the projection */
static void wt_box(const uint8_t* ls, uint32_t P, u128* lo, u128* size) {
    u128 m[4]; wt_mat(ls, P + 128, m);
    const u128 a = wt_pick(m[0], m[1], 0, 0, 2, 2), b = wt_pick(m[2], m[3], 0, 0, 2, 2), c = wt_pick(m[2], m[3], 1, 1, 3, 3), d = wt_pick(m[0], m[1], 1, 1, 3, 3);
    const u128 e = wt_two(a, b, 2), f = wt_two(c, d, 0), g = wt_two(c, d, 2), h = wt_two(a, b, 0), e8 = wt_r8(e);
    const u128 fe = wt_swp(spu_fm(f, e)), eg = wt_swp(spu_fm(e, g)), gf = wt_swp(spu_fm(g, wt_r8(f))), hf = wt_swp(spu_fm(h, f)), hg = wt_swp(spu_fm(h, g)), he = wt_swp(spu_fm(h, e8));
    const u128 fe8 = wt_r8(fe), eg8 = wt_r8(eg), gf8 = wt_r8(gf), hf8 = wt_r8(hf), hg8 = wt_r8(hg), he8 = wt_r8(he);
    u128 r[4];
    r[0] = spu_fnms(e8, gf8, spu_fma(e8, gf, spu_fnms(g, fe8, spu_fma(g, fe, spu_fms(f, eg8, spu_fm(f, eg))))));
    const u128 s1 = wt_r8(spu_fms(h, eg8, spu_fm(h, eg))), s2 = wt_r8(spu_fms(h, gf8, spu_fm(h, gf))), s3 = wt_r8(spu_fms(h, fe8, spu_fm(h, fe)));
    r[1] = spu_fnms(g, he8, spu_fma(g, he, spu_fma(e8, hg8, spu_fnms(e8, hg, s1))));
    r[2] = spu_fnms(f, hg8, spu_fma(f, hg, spu_fms(g, hf8, spu_fma(g, hf, s2))));
    r[3] = spu_fma(f, he8, spu_fnms(f, he, spu_fnms(e8, hf8, spu_fms(e8, hf, s3))));
    const u128 t = spu_fm(h, r[0]), det = spu_fa(spu_fa(t, spu_rotqbyi(t, 4)), spu_fa(spu_rotqbyi(t, 12), wt_r8(t))), i0 = fx_rc(det), inv = spu_fma(spu_fnms(det, i0, ONEP), i0, i0);
    for (int k = 0; k < 4; k++) r[k] = spu_fm(r[k], inv);
    u128 z[2]; const u128 far = F(nj_w(ls, P + 0x1B4));
    for (int k = 0; k < 2; k++) { const u128 at = F(nj_w(ls, P + 0x1B0 + 4 * k)); z[k] = fx_div(spu_fma(fx_l(m[2], 2), at, fx_l(m[3], 2)), spu_fma(fx_l(m[2], 3), at, fx_l(m[3], 3))); }
    u128 mn = F(0x7FFFFFFFu), mx = F(0xFFFFFFFFu);
    for (int k = 0; k < 8; k++) {
        u128 p; p._u32[0] = k & 1 ? 0x3F800000u : 0xBF800000u; p._u32[1] = k & 2 ? 0x3F800000u : 0xBF800000u; p._u32[2] = z[k >> 2]._u32[0]; p._u32[3] = 0;
        const u128 v = wt_proj(r, p); mn = wt_min(mn, v); mx = wt_max(mx, v);
    }
    const u128 wide = fx_l(wt_max(fx_div(spu_fm(far, F(0xBF9FF770u)), spu_fs(mx, mn)), ONE), 0), a0 = spu_fm(wide, mn), a1 = spu_fm(wide, mx);
    u128 off = F(0); off._u32[0] = off._u32[1] = spu_fm(F(nj_w(ls, P + 0x1BC)), HALF)._u32[0];
    for (int k = 0; k < 2; k++) { mn._u32[k] = a0._u32[k]; mx._u32[k] = a1._u32[k]; }
    *lo = spu_fs(mn, off); *size = spu_fs(spu_fa(mx, off), *lo);
}
/* Four rounds of TEA for each number; 28 bits of it, as a float */
typedef struct { uint32_t a, b; } wt_rng;
NJ_I u128 wt_rnd(wt_rng* g) {
    const uint32_t s = 0x9E3779B9u, s2 = 0x3C6EF372u; uint32_t a = g->a, b = g->b;
    a += ((b << 4) + 0x61CA272Bu) ^ (b + s) ^ ((b >> 5) + 0x974B10E5u); b += ((a << 4) + 0x1C281893u) ^ (a + s) ^ ((a >> 5) + 0x449BEED9u);
    a += ((b << 4) + 0x61CA272Bu) ^ (b + s2) ^ ((b >> 5) + 0x974B10E5u); b += ((a << 4) + 0x1C281893u) ^ (a + s2) ^ ((a >> 5) + 0x449BEED9u);
    g->a = b; g->b = a; return spu_cuflt(F(b & 0x0FFFFFFFu), 155);
}
NJ_I u128 wt_between(wt_rng* g, uint32_t lo, uint32_t hi) { return spu_fma(wt_rnd(g), spu_fm(spu_fs(F(hi), F(lo)), F(0x31800000u)), F(lo)); }
static void wt_spawn(uint8_t* ls, uint32_t P, uint32_t p, const u128* m, u128 lo, u128 hi, wt_rng* g, int any_age) {
    u128 at = F(0); const u128 span = spu_fs(hi, lo);
    for (int k = 0; k < 3; k++) at._u32[k] = spu_fma(fx_l(span, k), spu_fm(wt_rnd(g), F(0x31800000u)), fx_l(lo, k))._u32[0];
    at = wt_xf(m, at, ONE); at._u32[3] = wt_between(g, nj_w(ls, P + 0x1B8), nj_w(ls, P + 0x1BC))._u32[0];
    const u128 life = wt_between(g, nj_w(ls, P + 0x1C0), nj_w(ls, P + 0x1C4)), speed = wt_between(g, nj_w(ls, P + 0x1C8), nj_w(ls, P + 0x1CC)), age = spu_fm(wt_rnd(g), F(0x31800000u));
    const u128 from = any_age ? F(0) : ONE;
    nj_sq(ls, p, at); nj_sw(ls, p + 16, spu_fma(spu_fs(ONE, from), age, from)._u32[0]); nj_sw(ls, p + 20, fx_div(ONE, life)._u32[0]); nj_sw(ls, p + 24, 0); nj_sw(ls, p + 28, speed._u32[0]);
}
/* One particle's step, for any value (spu_rain_core leaves the odd ones to this) */
static void wt_step(uint8_t* ls, uint32_t P, uint32_t p, u128 lo, u128 size, int32_t* counter) {
    u128 st = nj_q(ls, p + 16); if (!nj_gt(st._u32[0], 0)) return;
    const u128 dt = F(nj_w(ls, P + 0x1D4)), m = F(nj_w(ls, P + 0x1DC)), life = spu_fnms(fx_l(st, 1), dt, fx_l(st, 0));
    st._u32[0] = life._u32[0]; nj_sw(ls, p + 16, life._u32[0]);
    if (!nj_gt(life._u32[0], 0)) { ++*counter; return; }
    u128 A[4], B[4], pos = nj_q(ls, p); wt_mat(ls, P, A); wt_mat(ls, P + 64, B);
    pos = fx_xyz(spu_fma(spu_fm(nj_q(ls, P + 0x140), fx_l(st, 3)), dt, pos), pos._u32[3]); nj_sq(ls, p, pos);
    const u128 rs = fx_rc(size), d = spu_fm(spu_fs(wt_xf(A, pos, ONE), lo), rs), q = spu_fma(spu_fnms(size, rs, ONEP), d, d), under = spu_and(spu_fcgt(F(0), q), ONE), over = spu_fcgt(q, ONE);
    if (((under._u32[0] | under._u32[1] | under._u32[2]) || (over._u32[0] | over._u32[1] | over._u32[2])) && *counter < 0) { ++*counter; nj_sw(ls, p + 16, 0); return; }
    /* fmodf(q, 1) */
    const u128 r1 = fx_rc(ONE), t0 = spu_fm(q, r1), t = spu_fma(spu_fnms(ONE, r1, ONEP), t0, t0), aq = spu_andc(q, NEG), aq2 = spu_fa(aq, aq), n = spu_cflts(spu_andc(t, NEG), 173);
    const u128 f = spu_csflt(n, 155), up = spu_csflt(spu_ai(n, 1), 155), dn = spu_csflt(spu_ai(n, -1), 155);
    const u128 w = spu_selb(up, spu_selb(f, dn, spu_fcgt(aq, spu_fnms(f, ONE, aq2))), spu_fcgt(aq, spu_fnms(up, ONE, aq2)));
    const u128 ok = spu_and(spu_fcmgt(F(0x49800000u), t), spu_fcmgt(F(0x7F800000u), q)), fr = spu_and(spu_fnms(spu_selb(w, t, NEG), ONE, q), ok);
    const u128 in = spu_fma(spu_fa(fr, under), size, lo), z = fx_l(in, 2), l = fx_l(lo, 2), top = spu_fa(l, fx_l(size, 2));
    nj_sq(ls, p, fx_xyz(wt_xf(B, in, ONE), pos._u32[3]));
    const u128 a = wt_01(fx_div(spu_fs(z, l), spu_fs(spu_fa(l, spu_fa(m, m)), l))), b = wt_01(fx_div(spu_fs(z, top), spu_fs(spu_fs(top, m), top)));
    const u128 three = F(0x40400000u), age = nj_gt(life._u32[0], 0x3F000000u) ? wt_smooth(wt_min(spu_fma(life, F(0xC0400000u), three), ONE)) : wt_smooth(wt_min(spu_fm(life, three), ONE));
    nj_sw(ls, p + 24, spu_fm(wt_smooth(b), spu_fm(age, wt_smooth(a)))._u32[0]);
}
/* What a sprite is stretched along, and how bright it is: three kinds */
typedef struct { u128 view[4], was[4], wind, up, dt; uint32_t k[8]; int still; } wt_look;      /* k: the words at +1E8.. */
NJ_I u128 wt_shift(const wt_look* v, u128 pos, u128 st) {       /* how far it moved on screen since the last frame */
    const u128 then = spu_fnms(spu_fm(v->wind, fx_l(st, 3)), v->dt, pos); return spu_fs(wt_proj(v->was, wt_proj(v->view, then)), pos);
}
NJ_I u128 wt_streak(const wt_look* v, u128 d, u128 pos, u128 calm) {
    const u128 u = spu_fma(spu_fm(spu_fm(v->up, calm), fx_l(pos, 3)), F(0x3E800000u), d); return spu_fma(u, fx_isq(fx_dot(u, u)), spu_fm(d, F(v->k[0])));
}
NJ_I u128 wt_rain(const wt_look* v, u128 pos, u128 st) {
    const u128 d = wt_shift(v, pos, st), p = wt_proj(v->view, spu_fnms(spu_fm(v->wind, fx_l(st, 3)), v->dt, pos)), x = fx_l(p, 0), y = fx_l(p, 1), k5 = F(v->k[5]), k1 = F(v->k[1]);
    const u128 edge = wt_01(fx_div(spu_fs(spu_fma(x, x, spu_fm(y, y)), k5), spu_fs(F(v->k[6]), k5)));
    const u128 dd = fx_dot(d, d), calm = wt_max(spu_fs(ONE, dd), F(0)), e = spu_fi(dd, spu_frsqest(dd)), l = spu_fm(e, dd), len = spu_fma(spu_fnms(e, l, ONEP), spu_fm(l, HALF), l);
    const u128 fast = wt_01(fx_div(spu_fs(len, k1), spu_fs(F(v->k[2]), k1)));
    return fx_xyz(wt_streak(v, d, pos, calm), spu_fm(fast, spu_fm(edge, F(v->k[4])))._u32[0]);
}
static u128 wt_snow(const wt_look* v, u128 pos, u128 st) {
    const u128 d = v->still ? F(0) : wt_shift(v, pos, st), s = spu_fm(d, F(v->k[7])), calm = wt_max(spu_fs(ONE, fx_dot(d, d)), F(0)), k1 = F(v->k[1]);
    const u128 b = wt_max(F(v->k[2]), spu_fma(k1, calm, spu_fs(ONE, k1)));
    return fx_xyz(wt_streak(v, d, pos, calm), spu_fm(b, wt_min(fx_dot(s, s), ONE))._u32[0]);
}
static u128 wt_leaf(const u128* m, uint32_t rate, u128 st) {       /* turns as it goes */
    const u128 x = spu_fm(fx_div(fx_l(st, 0), fx_l(st, 1)), spu_fm(fx_l(st, 3), F(rate))), y = spu_fm(x, F(0x3F22F983u)), n = spu_cflts(spu_fa(y, spu_selb(HALF, y, NEG)), 173), f = spu_csflt(n, 155);
    const u128 r = spu_fnms(f, F(0x33A22168u), spu_fnms(f, F(0x3FC90FD9u), x)), r2 = spu_fm(r, r);
    const u128 c = spu_fma(spu_fma(spu_fma(r2, F(0xBAB24992u), F(0x3D2AA035u)), r2, F(0xBEFFFFDFu)), r2, ONE), s = spu_fma(spu_fma(spu_fma(r2, F(0xB94C8C6Du), F(0x3C088342u)), r2, F(0xBE2AAAA1u)), spu_fm(r2, r), r);
    const uint32_t q = n._u32[0] & 3, q1 = q + 1, sn = (q & 1 ? c : s)._u32[0] ^ (q & 2 ? 0x80000000u : 0), cs = (q1 & 1 ? c : s)._u32[0] ^ (q1 & 2 ? 0x80000000u : 0);
    return fx_xyz(spu_fma(m[2], F(0), spu_fma(m[1], F(sn), spu_fm(m[0], F(cs)))), 0x3F800000u);
}
static __attribute__((noinline)) int nj_weather_main(uint8_t* ls, uint32_t t) {
    const uint32_t P = nj_w(ls, t), tint = nj_w(ls, t + 8), parts = nj_w(ls, t + 16), n = nj_w(ls, P + 0x1D0), kind = nj_w(ls, P + 0x1F4), fresh = nj_b(ls, P + 0x208);
    uint32_t out = nj_w(ls, t + 24), count = 0;
    if (n > RN_MAX || kind > 2 || ((parts | P) & 15) || parts + 32 * n > 0x40000u) return 0;
    wt_rng rng = { nj_w(ls, P + 0x1E0), nj_w(ls, P + 0x1E4) };
    u128 lo, size; wt_box(ls, P, &lo, &size); const u128 hi = spu_fa(lo, size);
    if (fresh) for (uint32_t i = 0; i < n; i++) nj_sw(ls, parts + 32 * i + 16, 0);
    int32_t want = (int32_t)spu_cflts(spu_fm(fx_l(size, 2), spu_fm(spu_fm(fx_l(size, 0), fx_l(size, 1)), F(nj_w(ls, P + 0x1D8)))), 173)._u32[0];
    if (want > (int32_t)n) want = (int32_t)n;
    for (uint32_t i = 0; i < n; i++) want -= nj_gt(nj_w(ls, parts + 32 * i + 16), 0);
    __m128 l4, s4; memcpy(&l4, &lo, 16); memcpy(&s4, &size, 16);
    for (uint32_t i = 0; i < n; i++) { i = spu_rain_core(ls, P, l4, s4, ls + parts, i, n, &want); if (i < n) wt_step(ls, P, parts + 32 * i, lo, size, &want); }
    u128 m[4]; wt_mat(ls, P + 64, m);
    for (uint32_t i = 0; i < n && want > 0; i++) if (!nj_gt(nj_w(ls, parts + 32 * i + 16), 0)) { wt_spawn(ls, P, parts + 32 * i, m, lo, hi, &rng, fresh); want--; }
    nj_sw(ls, 0x6960, rng.a); nj_sw(ls, 0x6964, rng.b);

    wt_look v; wt_mat(ls, P + 0xC0, v.view); wt_mat(ls, P + 0x100, v.was); v.wind = nj_q(ls, P + 0x140); v.up = nj_q(ls, P + 0x50); v.dt = F(nj_w(ls, P + 0x1D4)); v.still = fresh != 0;
    for (int k = 0; k < 8; k++) v.k[k] = nj_w(ls, P + 0x1E8 + 4 * k);
    /* four planes at P+150, side by side */
    __m128 c[4]; for (int k = 0; k < 4; k++) { const u128 q = nj_q(ls, P + 0x150 + 16 * k); memcpy(&c[k], &q, 16); }
    _MM_TRANSPOSE4_PS(c[0], c[1], c[2], c[3]);
    const u128 q0 = nj_q(ls, tint); const uint32_t mirror = spu_fa(q0, wt_r8(q0))._u32[0];
    const __m128 big = _mm_set1_ps(1e18f), sign = _mm_set1_ps(-0.0f);
    int plain = 1; for (int k = 0; k < 4; k++) plain &= _mm_movemask_ps(_mm_cmplt_ps(_mm_andnot_ps(sign, c[k]), big)) == 15;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t p = parts + 32 * i; const u128 st = nj_q(ls, p + 16); if (!nj_gt(st._u32[0], 0)) continue;
        const u128 pos = nj_q(ls, p); __m128 a; memcpy(&a, &pos, 16);
        if (plain && _mm_movemask_ps(_mm_cmplt_ps(_mm_andnot_ps(sign, a), big)) == 15) {
            const __m128 d = _mm_add_ps(_mm_fmadd_ps(VL_SPLAT(a, 2), c[2], _mm_fmadd_ps(VL_SPLAT(a, 1), c[1], _mm_mul_ps(c[0], VL_SPLAT(a, 0)))), c[3]);
            if (_mm_movemask_ps(_mm_cmpgt_ps(VL_SPLAT(a, 3), d)) != 15) continue;
        } else {
            u128 k[4]; for (int j = 0; j < 4; j++) memcpy(&k[j], &c[j], 16);
            const u128 g = spu_fcgt(fx_l(pos, 3), spu_fa(spu_fma(fx_l(pos, 2), k[2], spu_fma(fx_l(pos, 1), k[1], spu_fm(k[0], fx_l(pos, 0)))), k[3]));
            if (!(g._u32[0] & g._u32[1] & g._u32[2] & g._u32[3])) continue;
        }
        nj_sq(ls, out, pos);
        const u128 e = kind == 2 ? wt_rain(&v, pos, st) : kind == 1 ? wt_snow(&v, pos, st) : wt_leaf(m, nj_w(ls, P + 0x14C), st);
        nj_s3(ls, out + 16, e);
        const uint32_t b = spu_fm(fx_l(st, 2), fx_l(e, 3))._u32[0]; if (nj_gt(0x38D1B717u, b)) continue;
        nj_sw(ls, out + 28, b);
        if (i & 1) { nj_sw(ls, out + 32, mirror); nj_sw(ls, out + 36, q0._u32[1]); nj_sw(ls, out + 40, q0._u32[2] ^ 0x80000000u); nj_sw(ls, out + 44, q0._u32[3]); } else nj_sq(ls, out + 32, q0);
        out += 48; count++;
    }
    nj_sw(ls, nj_w(ls, t + 32), 4 * count);
    return 1;
}
#undef ONE
#undef ONEP
#undef HALF
#undef NEG
#undef F
#endif
#endif
