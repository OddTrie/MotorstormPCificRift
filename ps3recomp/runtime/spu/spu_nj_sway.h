/* Native main of jobmod_36bf670eaedc: plants that sway and bend away from what drives through them. The vertices are in
 * spu_sway.h; here are the parts' matrices turned round, the points a big body pushes, the table of random numbers, and
 * vertices with numbers outside spu_sway.h's bounds.
 * object: +40 k up to 8 rings (+10 .y .z .w reach, +2C +30 how strong, +34 1: off), +140 body, +180 force, +190 middle, +1A0 1: it
 * pushes points, +1A4 how far, +1A8 how hard, +1B0, +1B8 rings, +1E4 one unit of give, +1F2 1: no points */
#ifndef SPU_NJ_SWAY_H
#define SPU_NJ_SWAY_H
#include "spu_njob.h"
#include "spu_sway.h"
#if defined(SPU_NJOB_OK) && defined(CU_LEAVE)
extern spu_nat g_nat_plant;
#define W1(a) nj_splat(nj_w(ls, a))
#define SX(v, i) nj_splat((v)._u32[i])
#define KF(x) nj_splat(x)
NJ_I u128 pl_w(u128 v, uint32_t w) { v._u32[3] = w; return v; }
NJ_I u128 pl_shf(const uint8_t* ls, u128 a, u128 b, uint32_t k) { return spu_shufb(a, b, nj_q(ls, k)); }
NJ_I u128 pl_div(u128 n, u128 d) { const u128 r = spu_fi(d, spu_frest(d)), q = spu_fm(n, r); return spu_fma(spu_fnms(q, d, n), r, q); }
NJ_I u128 pl_neg(u128 v) { return spu_xor(v, KF(0x80000000u)); }
NJ_I u128 pl_len2(u128 v) { return KF(spu_fma(SX(v, 2), SX(v, 2), spu_fma(SX(v, 1), SX(v, 1), spu_fm(SX(v, 0), SX(v, 0))))._u32[0]); }
NJ_I u128 pl_rot(u128 v, int n) { return spu_rotqbyi(v, n); }
/* the inverse of a 4 x 4 matrix, by its cofactors: what a point is in its place */
static void pl_inverse(const uint8_t* ls, uint32_t m, u128* o) {
    const u128 M0 = nj_q(ls, m), M1 = nj_q(ls, m + 16), M2 = nj_q(ls, m + 32), M3 = nj_q(ls, m + 48);
    const u128 h = pl_shf(ls, M0, M1, 0x5A70), l = pl_shf(ls, M0, M1, 0x5A60), h2 = pl_shf(ls, M2, M3, 0x5A70), l2 = pl_shf(ls, M2, M3, 0x5A60);
    const u128 d = pl_shf(ls, h2, h, 0x5A90), b = pl_shf(ls, l, l2, 0x5A90), c = pl_shf(ls, h2, h, 0x5A80), a = pl_shf(ls, l, l2, 0x5A80), K = nj_q(ls, 0x5AA0);
#define PL_S(x) ({ const u128 x_ = (x); spu_shufb(x_, x_, K); })
    const u128 bb = pl_rot(b, 8), cc = pl_rot(c, 8), bd = PL_S(spu_fm(b, d)), cb = PL_S(spu_fm(c, b)), ad = PL_S(spu_fm(a, d)), ac = PL_S(spu_fm(a, c)), ab = PL_S(spu_fm(a, bb)), dc = PL_S(spu_fm(d, cc));
    const u128 t1 = spu_fma(d, cb, spu_fms(c, pl_rot(bd, 8), spu_fm(c, bd))), t2 = pl_rot(spu_fms(a, pl_rot(bd, 8), spu_fm(a, bd)), 8);
    const u128 t3 = pl_rot(spu_fms(a, pl_rot(cb, 8), spu_fm(a, cb)), 8), t4 = pl_rot(spu_fms(a, pl_rot(dc, 8), spu_fm(a, dc)), 8);
    const u128 r0 = spu_fnms(bb, pl_rot(dc, 8), spu_fma(bb, dc, spu_fnms(d, pl_rot(cb, 8), t1)));
    const u128 r1 = spu_fnms(d, pl_rot(ab, 8), spu_fma(d, ab, spu_fma(bb, pl_rot(ad, 8), spu_fnms(bb, ad, t2))));
    const u128 r2 = spu_fnms(c, pl_rot(ad, 8), spu_fma(c, ad, spu_fms(d, pl_rot(ac, 8), spu_fma(d, ac, t4))));
    const u128 r3 = spu_fma(c, pl_rot(ab, 8), spu_fnms(c, ab, spu_fnms(bb, pl_rot(ac, 8), spu_fms(bb, ac, t3))));
#undef PL_S
    const u128 p = spu_fm(a, r0), det = spu_fa(spu_fa(p, pl_rot(p, 4)), spu_fa(pl_rot(p, 12), pl_rot(p, 8))), e = spu_fi(det, spu_frest(det)), k = spu_fma(spu_fnms(det, e, KF(0x3F800001u)), e, e);
    o[0] = spu_fm(r0, k); o[1] = spu_fm(r1, k); o[2] = spu_fm(r2, k); o[3] = spu_fm(r3, k);
}
NJ_I u128 pl_turn(const u128* m, u128 v) { return spu_fma(m[2], SX(v, 2), spu_fma(m[1], SX(v, 1), spu_fm(m[0], SX(v, 0)))); }
NJ_I u128 pl_point(const u128* m, u128 v) { v._u32[3] = 0x3F800000u; return spu_fa(spu_fma(m[2], SX(v, 2), spu_fm(m[0], SX(v, 0))), spu_fma(m[3], SX(v, 3), spu_fm(m[1], SX(v, 1)))); }
/* 041B0: each part's force, middle and rings, in its own space */
static void pl_parts(uint8_t* ls, uint32_t O, uint32_t from, uint32_t n, uint32_t to) {
    const u128 force = nj_q(ls, O + 0x180), mid = nj_q(ls, O + 0x190); const int32_t rings = (int32_t)nj_w(ls, O + 0x1B8);
    for (uint32_t i = 0; i < n; i++, from += 64, to += 112) {
        u128 m[4]; pl_inverse(ls, from, m); nj_sq(ls, to + 16, pl_point(m, mid)); nj_sq(ls, to, pl_w(pl_turn(m, force), 0));
        for (int32_t k = 0; k < rings; k++) nj_sq(ls, to + 32 + 16 * (uint32_t)k, pl_w(pl_turn(m, nj_q(ls, O + 64 * (uint32_t)k)), 0));
    }
}
/* 04440: points, four to 48 bytes, that the body itself pushes away */
static void pl_points(uint8_t* ls, uint32_t O, uint32_t to, uint32_t n) {
    u128 m[4], v[4]; pl_inverse(ls, O + 0x140, m);
    const u128 mid = pl_point(m, nj_q(ls, O + 0x190)), dir = pl_w(pl_turn(m, nj_q(ls, O + 0x180)), 0), far_ = W1(O + 0x1A4); u128 hard = W1(O + 0x1A8);
    const u128 k = KF(nj_gt(0xBF333333u, dir._u32[1]) ? 0x3ECCCCCCu : 0x3F800000u), least = spu_fm(hard, KF(0x3F000000u)), reach = spu_fm(far_, KF(0x3F999999u));
    for (uint32_t i = 0; i < n; i++, to += 48) {
        const u128 a = nj_q(ls, to), b = nj_q(ls, to + 16), c = nj_q(ls, to + 32), h = pl_shf(ls, a, c, 0x5AC0), l = pl_shf(ls, a, c, 0x5AB0);
        v[0] = pl_shf(ls, l, b, 0x5AB0); v[1] = pl_shf(ls, l, b, 0x5AD0); v[2] = pl_shf(ls, h, b, 0x5AE0); v[3] = pl_shf(ls, h, b, 0x5AF0);
        for (int j = 0; j < 4; j++) {
            const u128 p = pl_w(v[j], 0), d2 = pl_len2(spu_fs(p, mid)); if (nj_gt(d2._u32[0], reach._u32[0])) continue;
            u128 f = spu_fm(k, spu_fm(spu_fma(d2, KF(0xBE4CCCCCu), far_), spu_fm(hard, W1(O + 0x1B0)))); if (nj_gt(least._u32[0], f._u32[0])) f = least;
            hard = f;                                       /* the next one starts from this: so it is in the game */
            v[j] = pl_w(spu_fma(dir, KF(f._u32[0]), p), v[j]._u32[3]);
            const u128 x = pl_shf(ls, v[0], v[2], 0x5AB0), y = pl_shf(ls, v[1], v[3], 0x5AB0), z = pl_shf(ls, v[0], v[2], 0x5AC0), w = pl_shf(ls, v[1], v[3], 0x5AC0);
            nj_sq(ls, to + 16, pl_shf(ls, x, y, 0x5AC0)); nj_sq(ls, to, pl_shf(ls, x, y, 0x5AB0)); nj_sq(ls, to + 32, pl_shf(ls, z, w, 0x5AB0));
        }
    }
}
NJ_I u128 pl_least0(u128 v) { return nj_gt(0, v._u32[0]) ? KF(0) : v; }
/* 04DD0 and 04800: one vertex, whatever its numbers are */
static void pl_vertex(uint8_t* ls, const sway_in* s, u128 g, uint32_t i) {
    const uint32_t P = s->P + 4 * i, C = s->C + 4 * i, O = s->obj, which = nj_b(ls, P + 3), idx = which < s->count ? which : 0, E = s->E + 32 * idx, A = 0x6410u + 112 * idx, acc = s->acc + 4 * idx;
    u128 p = KF(0), c; for (uint32_t k = 0; k < 3; k++) p._u32[k] = (uint32_t)(int32_t)(int8_t)nj_b(ls, P + k); for (uint32_t k = 0; k < 4; k++) c._u32[k] = nj_b(ls, C + k);
    p = spu_csflt(p, 155); p._u32[3] = 0;
    const u128 q = spu_fms(spu_fm(spu_cuflt(c, 155), KF(0x3B808080u)), nj_q(ls, 0x5B10), nj_q(ls, 0x5B20)), org = spu_fma(spu_fm(p, KF(0x3C010204u)), nj_q(ls, E + 16), nj_q(ls, E));
    const u128 give = KF(spu_fm(SX(q, 3), W1(O + 484))._u32[0]); u128 pos = pl_w(spu_fa(q, org), 0x3F800000u);
    if (nj_gt(give._u32[0], 0)) {
        const u128 d2 = pl_len2(spu_fs(pos, nj_q(ls, A + 16))), F = nj_q(ls, A), R = W1(O + 0x1AC); const uint32_t rings = nj_w(ls, O + 0x1B8);
        if (!nj_b(ls, O + 0x1F0) && nj_gt(R._u32[0], d2._u32[0])) {
            const u128 e = W1(O + 0x1E0), f = pl_least0(spu_fma(d2, pl_div(pl_neg(e), R), e)); pos = spu_fma(F, KF(spu_fm(f, spu_fm(g, W1(O + 0x1E8)))._u32[0]), pos);
        }
        if (!nj_b(ls, O + 0x25) || rings) for (uint32_t k = nj_b(ls, O + 0x25) ? rings - 1 : 0; k < rings; k++) {
            const uint32_t L = O + 64 * k; const u128 a = nj_q(ls, L + 16); if (nj_b(ls, L + 52) || !nj_gt(d2._u32[0], a._u32[2]) || !nj_gt(a._u32[3], d2._u32[0])) continue;
            const u128 c0 = pl_neg(W1(O + 0x1C0)); u128 f = spu_fa(pl_div(spu_andc(spu_fs(SX(a, 1), d2), KF(0x80000000u)), c0), KF(0x3F800000u)); if (nj_gt(f._u32[0], 0x3F800000u)) f = KF(0x3F800000u);
            pos = spu_fma(nj_q(ls, A + 32 + 16 * k), KF(spu_fm(spu_fm(g, W1(L + 0x2C)), spu_fm(pl_least0(f), W1(L + 0x30)))._u32[0]), pos);
        }
        if (rings) {
            const u128 z = spu_fm(spu_fm(W1(O + 0x1B4), KF(0x41F03D81u)), W1(0x5B80)); pos = spu_fma(F, KF(spu_fm(pl_least0(spu_fma(d2, pl_div(pl_neg(z), W1(O + 64 * rings - 36)), z)), g)._u32[0]), pos);
        }
        const u128 one = KF(0x3F800001u), half = KF(0x3F000000u), d = spu_fs(org, pos), l2 = pl_len2(d), r = spu_fi(l2, spu_frsqest(l2)), x = spu_fm(r, l2); u128 len = spu_fma(spu_fnms(r, x, one), spu_fm(x, half), x);
        if (nj_gt(len._u32[0], give._u32[0])) {
            const u128 more = spu_fs(len, give), back = spu_fma(spu_fnms(r, x, one), spu_fm(r, half), r); pos = spu_fma(pl_shf(ls, spu_fm(d, back), pl_rot(d, 12), 0x5B00), KF(more._u32[0]), pos); len = spu_fs(len, more);
        }
        nj_sw(ls, acc, spu_fa(W1(acc), pl_div(len, give))._u32[0]);
    }
    u128 o = KF(0x43000000u); o._u32[3] = 0; o = spu_cfltu(spu_fma(pl_w(spu_fs(pos, org), q._u32[3]), nj_q(ls, 0x5B30), o), 173);
    for (uint32_t k = 0; k < 4; k++) ls[(C + k) & 0x3FFFFu] = (uint8_t)o._u32[k];
}
static __attribute__((noinline)) int pl_main(uint8_t* ls, uint32_t t) {       /* 04B80 */
    const uint32_t H = nj_w(ls, t), parts = H ? nj_w(ls, t + 12) >> 14 : 0, n = nj_w(ls, t + 108), O = nj_w(ls, t + 32); if (!H || parts > 256) return 0;
    pl_parts(ls, O, nj_w(ls, t + 8), parts, 0x6410);
    const uint32_t many = nj_h(ls, t + 102) ? 0 : nj_h(ls, t + 100), points = many ? nj_w(ls, t + 56) : 0;
    if (points && nj_b(ls, O + 498) != 1 && nj_b(ls, O + 0x1A0) == 1) pl_points(ls, O, points, many);
    const u128 g = W1(H + 16); sway_in s = { nj_w(ls, t + 16), nj_w(ls, t + 24), nj_w(ls, t + 40), nj_w(ls, t + 48), O, parts, _mm_castsi128_ps(_mm_set1_epi32((int)g._u32[0])) };
    const int fast = g_spu_native_rz_active && !((s.P | s.C | s.acc) & 3) && !((s.E | O) & 15) && n < 0x10000u && s.P + 4 * n <= 0x40000u && s.C + 4 * n <= 0x40000u && s.acc <= 0x3FC00u && O <= 0x3F000u;
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++) { if (fast) i = spu_sway_calc(ls, &s, i, n); if (i < n && nj_b(ls, s.P + 4 * i + 3) != 0xFF) pl_vertex(ls, &s, g, i); }
    return 1;
}
/* 05740: what is set up before the main function runs: numbers, and 512 random ones, always the same */
static int pl_made(uint8_t* ls, u128* r) {
    static uint32_t made[512], last[2]; static volatile int done; (void)r;
    if (!done) {
        uint32_t a = 16, b = 1, c = 0, d = 1, m[512];
        for (int i = 0; i < 512; i++) {
            const uint32_t x = d + ((a + 0x61CA272Bu) ^ (b + 0x9E3779B9u) ^ (c + 0x974B10E5u)), y = b + (((x << 4) + 0x1C281893u) ^ (x + 0x9E3779B9u) ^ ((x >> 5) + 0x449BEED9u));
            b = x + (((y << 4) + 0x61CA272Bu) ^ (y + 0x3C6EF372u) ^ ((y >> 5) + 0x974B10E5u)); a = b << 4; c = b >> 5;
            d = y + ((a + 0x1C281893u) ^ (b + 0x3C6EF372u) ^ (c + 0x449BEED9u)); m[i] = __builtin_bswap32(spu_fm(spu_cuflt(KF(d & 0xFFFFFFFu), 155), KF(0x31800000u))._u32[0]);
        }
        memcpy(made, m, sizeof m); last[0] = d; last[1] = b; __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    }
    memcpy(ls + 0x5C10, made, sizeof made); nj_sw(ls, 0xD420, last[0]); nj_sw(ls, 0xD424, last[1]); nj_sq(ls, 0xD410, KF(0)); nj_sq(ls, 0x5BE0, nj_q(ls, 0x5B50));
    nj_sw(ls, 0x5C00, 0x432D0000u); nj_sw(ls, 0x5C04, 0x43838000u); nj_sw(ls, 0x5C08, 0x43A88000u); nj_sw(ls, 0x5C0C, 0x3E2C1114u); return 1;
}
static int pl_gone(uint8_t* ls, u128* r) { (void)ls; (void)r; return 1; }
#undef W1
#undef SX
#undef KF
#endif
#endif
