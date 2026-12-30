/* Native mains of two small jobs on chains of 4x4 matrices, both on the wrapper NW_RAW (spu_nwrap.h):
 *   jobmod_4d19..  POSE  sets of local matrices, each on top of its parent, made absolute
 *   jobmod_dfab..  AIM   turns single matrices of a skeleton so that they look at a point
 * and the parts that jobmod_d275.. and jobmod_9d1c.. have inside their wrapper. */
#ifndef SPU_NJ_BONES_H
#define SPU_NJ_BONES_H
#include "spu_njob.h"
#include "spu_nj_fx.h"
#include "spu_nj_hide.h"
#include "spu_nwrap.h"
#ifdef SPU_NJOB_OK
extern spu_nat g_nat_pose, g_nat_aim;
#define ONE nj_splat(0x3F800000u)
int nj_pose_main(spu_context* ctx), nj_aim_main(spu_context* ctx);      /* spu_njob.c */
void SPU_FN nj_sort_part(spu_context* ctx);
/* a row times a matrix */
NJ_I u128 bn_mul(const u128* m, u128 p) {
    return spu_fa(spu_fma(m[2], fx_l(p, 2), spu_fm(m[0], fx_l(p, 0))), spu_fma(m[3], fx_l(p, 3), spu_fm(m[1], fx_l(p, 1))));
}
NJ_I void bn_get(const uint8_t* ls, uint32_t at, u128* m) { for (int k = 0; k < 4; k++) m[k] = nj_q(ls, at + 16 * k); }

/* registers: r15 parents, r23 room for the roots, r28 count, r33 results, r35 input, r36 room for the roots' places */
static __attribute__((noinline)) int nj_pose(uint8_t* ls, u128* g) {
    const uint32_t par = g[15]._u32[0], root = g[23]._u32[0], n = g[28]._u32[0], out = g[33]._u32[0], in = g[35]._u32[0], at = g[36]._u32[0];
    const u128 unit = fx_xyz(nj_splat(0), 0x3F800000u);
    for (uint32_t i = 0; i < n; i++) { const uint32_t p = nj_w(ls, par + 4 * i); nj_sw(ls, root + 4 * i, p == i ? p : nj_w(ls, root + 4 * p)); }
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t p = nj_w(ls, par + 4 * i), o = out + 64 * i; u128 m[4]; bn_get(ls, in + 64 * i, m);
        if (p == i) { nj_sq(ls, at + 16 * i, fx_xyz(m[3], 0)); m[3] = unit; }
        else { u128 up[4]; bn_get(ls, out + 64 * p, up); for (int k = 0; k < 4; k++) m[k] = bn_mul(up, m[k]); }
        for (int k = 0; k < 4; k++) nj_sq(ls, o + 16 * k, m[k]);
    }
    for (uint32_t i = 0; i < n; i++) { const uint32_t o = out + 64 * i + 48; nj_sq(ls, o, spu_fa(nj_q(ls, o), nj_q(ls, at + 16 * nj_w(ls, root + 4 * i)))); }
    return 1;
}

/* matrix `b` as the world sees it: its own, then each parent's; row 0 only when asked for */
NJ_I void bn_world(const uint8_t* ls, uint32_t mats, uint32_t par, uint32_t b, u128* w, int first) {
    bn_get(ls, mats + 64 * b, w);
    for (uint32_t p; (p = nj_w(ls, par + 4 * b)) != b; b = p) { u128 m[4]; bn_get(ls, mats + 64 * p, m); for (int k = first; k < 4; k++) w[k] = bn_mul(m, w[k]); }
}
/* One aim, r3: +0 matrix, +30 its place, +40 scales, +60 up, +70 targets {offset, matrix, weight} every 0x20,
 * +F0 number of targets, matrix to turn, which way is up, +FC keep its length. r4 matrices, r5 parents */
static __attribute__((noinline)) int nj_aim(uint8_t* ls, u128* r) {
    const uint32_t c = r[0]._u32[0], mats = r[1]._u32[0], par = r[2]._u32[0], n = nj_w(ls, c + 0xF0), b = nj_w(ls, c + 0xF4), up_kind = nj_w(ls, c + 0xF8);
    u128 sum = nj_splat(0), weight = nj_splat(0), w[4], P[4], T[4];
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t s = c + 0x20 * i; const u128 k = nj_splat(nj_w(ls, s + 0x84));
        bn_world(ls, mats, par, nj_w(ls, s + 0x80), w, 0);
        weight = spu_fa(weight, k); sum = spu_fma(bn_mul(w, fx_xyz(nj_q(ls, s + 0x70), 0x3F800000u)), k, sum);
    }
    const u128 rw = fx_rc(weight), q = spu_fm(sum, rw), goal = spu_fma(spu_fnms(weight, rw, nj_splat(0x3F800001u)), q, q);
    bn_world(ls, mats, par, b, w, 1);
    const u128 d = spu_fs(goal, w[3]), len = cl_len(fx_dot(d, d)), l0 = fx_l(len, 0), rl = fx_rc(l0), dq = spu_fm(d, rl);
    const u128 dir = fx_xyz(spu_fma(spu_fnms(l0, rl, nj_splat(0x3F800001u)), dq, dq), 0);
    bn_world(ls, mats, par, nj_w(ls, par + 4 * b), P, 0);
    u128 up = nj_splat(0); up._u32[1] = 0x3F800000u;
    if (up_kind == 1 || up_kind == 2) up = P[1];
    else if (up_kind == 3) up = nj_q(ls, c + 0x60);
    else if (up_kind == 4) up = bn_mul(P, nj_q(ls, c + 0x10));
    const u128 size = nj_q(ls, c + 0x40), sx = nj_b(ls, c + 0xFC) ? spu_fm(l0, fx_l(size, 3)) : fx_l(size, 0);
    /* the parent's inverse, taken as a plain turn */
    for (int k = 0; k < 3; k++) for (int j = 0; j < 3; j++) T[k]._u32[j] = P[j]._u32[k];
    for (int k = 0; k < 3; k++) T[k]._u32[3] = 0;
    { const u128 m = spu_xor(P[3], nj_splat(0x80000000u)); T[3] = fx_xyz(spu_fma(T[2], fx_l(m, 2), spu_fma(T[1], fx_l(m, 1), spu_fm(T[0], fx_l(m, 0)))), 0x3F800000u); }
    const u128 side = hi_cross(dir, up), z = fx_xyz(spu_fm(side, fx_isq(fx_dot(side, side))), 0), y = hi_cross(z, dir);
    const uint32_t o = mats + 64 * b;
    nj_sq(ls, o, bn_mul(T, spu_fm(dir, sx))); nj_sq(ls, o + 16, bn_mul(T, spu_fm(y, fx_l(size, 1))));
    nj_sq(ls, o + 32, bn_mul(T, spu_fm(z, fx_l(size, 2)))); nj_sq(ls, o + 48, nj_q(ls, c + 0x30));
    return 1;
}
/* is `idx`, or a parent of it, a parent of `b`? */
NJ_I int bn_above(const uint8_t* ls, uint32_t par, uint32_t idx, uint32_t b) {
#define PAR(i) nj_w(ls, par + 4 * (i))
    for (uint32_t a = PAR(b);;) {
        if (a == idx) return 1;
        uint32_t x = PAR(idx);
        while (PAR(x) != x) { if (a == x) return 1; x = PAR(x); }
        if (a == x) return 1;
        a = PAR(a);
        if (PAR(a) == a) return 0;
    }
#undef PAR
}
/* which aims can work: r11 = r80 the aims, r20 how many, r82 parents. The result goes to +FD of each */
static __attribute__((noinline)) int nj_aim_ok(uint8_t* ls, u128* g) {
    const uint32_t c0 = g[80]._u32[0], n = g[20]._u32[0], par = g[82]._u32[0];
    g[81] = nj_splat(0);                        /* the lifted code counts from here */
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t c = c0 + 0x100 * i, cnt = nj_w(ls, c + 0xF0), b = nj_w(ls, c + 0xF4); int ok = 1;
        for (uint32_t j = 0; j < cnt && ok; j++) {
            const uint32_t idx = nj_w(ls, c + 0x20 * j + 0x80);
            ok = nj_w(ls, par + 4 * idx) != idx;
            for (uint32_t k = 0; k < i && ok; k++) if (nj_w(ls, c0 + 0x100 * k + 0xF4) == idx) ok = nj_b(ls, c0 + 0x100 * k + 0xFD) & 1;
            ok = ok && bn_above(ls, par, idx, b);
        }
        ls[(c + 0xFD) & 0x3FFFFu] = (uint8_t)ok;
    }
    return 1;
}
#define SPU_BN_MAIN(ctx, nat, fn) do { if (SPU_NAT_MODE(nat) == 1 && fn(ctx)) SPU_RET(ctx); } while (0)
#define SPU_BN_REG(ctx, nat, first, fn, PC, FN) do { const int m_ = SPU_NAT_MODE(nat); if (m_ > 1 && (first) && spu_nreg_begin(ctx, &nat, m_, fn)) SPU_DIRECT(ctx, PC, FN); } while (0)
#define SPU_BN_END(ctx, nat, fn) do { if (nat.mode > 1) spu_nreg_end(ctx, &nat, fn, 0, 0); } while (0)
/* jobmod_9d1c..: one of two mains, by a flag of its input */
#define SPU_OCT_PART(name, yes, no) static void SPU_FN name(spu_context* ctx) { \
        const uint32_t t_ = ctx->gpr[3]._u32[0], in_ = nj_w(ctx->ls, t_); nj_sq(ctx->ls, 0x5350, nj_q(ctx->ls, t_)); \
        if (nj_b(ctx->ls, in_)) yes(ctx); else no(ctx); }
#undef ONE
#else
#define SPU_BN_MAIN(ctx, nat, fn) ((void)0)
#define SPU_BN_REG(ctx, nat, first, fn, PC, FN) ((void)0)
#define SPU_BN_END(ctx, nat, fn) ((void)0)
#define SPU_OCT_PART(name, yes, no)
#endif
#endif
