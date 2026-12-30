/* Native main of jobmod_89d0..: what may hide other things. For each convex shape in view, the planes through the
 * eye and its outline, the plane it lies behind, and what it is worth; then all of them, the best first. */
#ifndef SPU_NJ_HIDE_H
#define SPU_NJ_HIDE_H
#include "spu_njob.h"
#include "spu_nj_fx.h"
#include "spu_nj_crowd.h"
#ifdef SPU_NJOB_OK
extern spu_nat g_nat_hide;
#define F(a) nj_splat(nj_w(ls, a))
#define C(x) nj_splat(x)
#define ONE nj_splat(0x3F800000u)
#define ONEP nj_splat(0x3F800001u)
enum { HI_IN = 0x460, HI_OUT = 0x130, HI_MAX = 33 };
/* V: +10 and +50 matrices, +A0 direction, +B0 cone (apex, axis, angle), +F0 six planes, +150 no perspective */
typedef struct { uint8_t* ls; u128 m[8], dir, plane[6]; int flat; } hi_view;
NJ_I u128 hi_mul(const u128* m, u128 p) { return spu_fa(spu_fma(m[2], fx_l(p, 2), spu_fm(m[0], fx_l(p, 0))), spu_fma(m[3], ONE, spu_fm(m[1], fx_l(p, 1)))); }
NJ_I u128 hi_proj(u128 p) { const u128 w = fx_l(p, 3), r = fx_rc(w), q = spu_fm(p, r); return spu_fma(spu_fnms(w, r, ONEP), q, q); }
/* from the eye to a point; returns its depth */
static uint32_t hi_ray(const hi_view* v, u128 p, u128* ray) {
    const u128 a = hi_mul(v->m, p);
    if (v->flat) *ray = v->dir;
    else { u128 q = hi_proj(a); q._u32[2] = spu_fa(q, C(0x447A0000u))._u32[2]; *ray = spu_fs(p, hi_proj(hi_mul(v->m + 4, q))); }
    return a._u32[3];
}
/* is the ball in the cone? */
static int hi_cone(const uint8_t* ls, u128 s, uint32_t c) {
    const u128 r = fx_l(s, 3), apex = nj_q(ls, c), axis = nj_q(ls, c + 16), k = nj_q(ls, c + 32);
    const u128 d = spu_fs(s, spu_fnms(axis, fx_l(spu_fm(r, nj_q(ls, c + 48)), 0), apex)), a = fx_dot(d, axis), e = spu_fs(s, apex);
    if (!nj_gt(a._u32[0], 0) || nj_gt(spu_fm(spu_fm(fx_l(k, 2), fx_l(k, 2)), fx_dot(d, d))._u32[0], spu_fm(a, a)._u32[0])) return 0;
    const u128 ee = fx_dot(e, e), b = spu_xor(fx_dot(e, axis), C(0x80000000u));
    if (!nj_gt(b._u32[0], 0) || nj_gt(spu_fm(spu_fm(fx_l(k, 3), fx_l(k, 3)), ee)._u32[0], spu_fm(b, b)._u32[0])) return 1;
    return !nj_gt(ee._u32[0], spu_fm(r, r)._u32[0]);
}
static int hi_box(const uint8_t* ls, const hi_view* v, uint32_t b) {
    const u128 abs = C(0x7FFFFFFFu), c = nj_q(ls, b); u128 ax[3]; for (int k = 0; k < 3; k++) ax[k] = nj_q(ls, b + 16 + 16 * k);
    for (int i = 0; i < 6; i++) {
        const u128 p = v->plane[i]; u128 r[3]; for (int k = 0; k < 3; k++) r[k] = spu_and(spu_fm(fx_l(ax[k], 3), fx_dot(p, ax[k])), abs);
        if (nj_gt(spu_fa(fx_dot(p, c), fx_l(p, 3))._u32[0], spu_fa(spu_fa(r[0], r[1]), r[2])._u32[0])) return 0;
    }
    return 1;
}
NJ_I u128 hi_yzx(u128 v) { const uint32_t x = v._u32[0]; v._u32[0] = v._u32[1]; v._u32[1] = v._u32[2]; v._u32[2] = x; return v; }
NJ_I u128 hi_zxy(u128 v) { return hi_yzx(hi_yzx(v)); }
NJ_I u128 hi_cross(u128 a, u128 b) { return fx_xyz(spu_fnms(hi_zxy(a), hi_yzx(b), spu_fm(hi_yzx(a), hi_zxy(b))), 0); }
NJ_I void hi_plane(uint8_t* ls, uint32_t at, u128 n, u128 p) { nj_sq(ls, at, fx_xyz(n, fx_dot(n, p)._u32[0] ^ 0x80000000u)); }
/* the outline of shape O seen from the eye into D: 1, 0 nothing, -1 not understood */
static int hi_outline(uint8_t* ls, const hi_view* v, uint32_t O, uint32_t D) {
    const uint32_t faces = nj_w(ls, O), edges = nj_w(ls, O + 4); int solid = 0;
#define VERT(i) nj_q(ls, O + 0x1E0 + 16 * (i))
    if (faces > 16 || edges > HI_MAX) return -1;
    for (uint32_t k = 1; k < faces && !solid; k++) solid = nj_gt(0, fx_dot(nj_q(ls, O + 0x300), nj_q(ls, O + 0x300 + 16 * k))._u32[0]);
    uint8_t on[HI_MAX] = { 0 }; u128 sum = C(0), ray; uint32_t side = 0x3F800000u;
    for (uint32_t f = 0; f < faces; f++) {
        const u128 n = nj_q(ls, O + 0x300 + 16 * f); const uint32_t fe = O + 0xC + 12 * f;
        hi_ray(v, VERT(nj_w(ls, O + 0xCC + 8 * nj_w(ls, fe))), &ray);
        const uint32_t d = fx_dot(ray, n)._u32[0];
        if (solid) { if (!nj_gt(d, 0)) continue; sum = spu_fa(sum, n); }
        else { if (nj_gt(0, d)) side = 0xBF800000u; sum = spu_fa(sum, spu_fm(n, C(side))); }
        for (int k = 0; k < 3; k++) { const uint32_t e = nj_w(ls, fe + 4 * k); if (e >= HI_MAX) return -1; on[e] ^= 1; }
    }
    uint32_t L[HI_MAX], m = 0, from[HI_MAX], to[HI_MAX], c[HI_MAX];
    for (uint32_t e = 0; e < edges; e++) if (on[e]) L[m++] = e;
    if (!m) return 0;
    if (m < 2) return -1;
    c[0] = L[0]; from[L[0]] = nj_w(ls, O + 0xCC + 8 * L[0]); to[L[0]] = nj_w(ls, O + 0xD0 + 8 * L[0]);
    for (uint32_t i = 1; i < m; i++) {
        const uint32_t cur = c[i - 1], end = to[cur]; uint32_t k = 0;
        for (; k < m; k++) {
            const uint32_t e = L[k], a = nj_w(ls, O + 0xCC + 8 * e), b = nj_w(ls, O + 0xD0 + 8 * e);
            if (e == cur || (a != end && b != end)) continue;
            from[e] = end; to[e] = a == end ? b : a; c[i] = e; break;
        }
        if (k == m) return -1;
    }
    const u128 d0 = spu_fs(VERT(to[c[0]]), VERT(from[c[0]])), d1 = spu_fs(VERT(to[c[1]]), VERT(from[c[1]]));
    hi_ray(v, VERT(from[c[0]]), &ray);
    if (nj_gt(0, fx_dot(hi_cross(ray, d0), d1)._u32[0])) {
        for (uint32_t i = 0; i < m; i++) { const uint32_t e = c[i], x = from[e]; from[e] = to[e]; to[e] = x; }
        for (uint32_t i = 0; i < m / 2; i++) { const uint32_t e = c[i]; c[i] = c[m - 1 - i]; c[m - 1 - i] = e; }
    }
    u128 best = C(0); uint32_t deep = 0;
    for (uint32_t i = 0; i < m; i++) {
        const u128 a = VERT(from[c[i]]), d = spu_fs(a, VERT(to[c[i]])); const uint32_t w = hi_ray(v, a, &ray);
        const u128 n = hi_cross(d, ray);
        hi_plane(ls, D + 16 * i, spu_fm(n, fx_isq(fx_dot(n, n))), a);
        if (nj_gt(w, deep)) { deep = w; best = a; }
    }
    hi_plane(ls, D + 16 * m, spu_fm(sum, fx_isq(fx_dot(sum, sum))), best);
    nj_sw(ls, D + 0x120, m + 1);
    return 1;
#undef VERT
}
static __attribute__((noinline)) int nj_hide_main(uint8_t* ls, uint32_t t) {
    const uint32_t V = nj_w(ls, t), in = nj_w(ls, t + 8), out = nj_w(ls, t + 16), n = nj_w(ls, V);
    static SPU_THREAD_LOCAL cr_item s[512]; static SPU_THREAD_LOCAL uint8_t copy[512 * HI_OUT];
    if (n > 512 || (out & 0x3FFFFu) + n * HI_OUT > 0x40000u) return 0;
    hi_view v; v.ls = ls; v.dir = nj_q(ls, V + 0xA0); v.flat = nj_w(ls, V + 0x150) != 0;
    for (int k = 0; k < 8; k++) v.m[k] = nj_q(ls, V + 16 + 16 * k);
    for (int k = 0; k < 6; k++) v.plane[k] = nj_q(ls, V + 0xF0 + 16 * k);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t O = in + HI_IN * i, D = out + HI_OUT * i; const u128 ball = nj_q(ls, O + 0x400); uint32_t worth = 0;
        int ok = hi_cone(ls, ball, V + 0xB0);
        for (int k = 0; k < 6 && ok; k++) ok = !nj_gt(spu_fa(fx_dot(v.plane[k], ball), fx_l(v.plane[k], 3))._u32[0], ball._u32[3]);
        if (ok && hi_box(ls, &v, O + 0x410)) {
            const int r = hi_outline(ls, &v, O, D);
            if (r < 0) return 0;
            if (!r) nj_sw(ls, D + 0x120, 0);
            else {
                const uint32_t z = hi_mul(v.m, ball)._u32[2], planes = nj_w(ls, D + 0x120); const u128 depth = C(nj_gt(z, 0x3F800000u) ? z : 0x3F800000u);
                uint32_t nr = spu_fm(depth, C(0x3A03126Eu))._u32[0], big = fx_div(fx_l(ball, 3), depth)._u32[0];
                if (nj_gt(nr, 0x3F800000u)) nr = 0x3F800000u;
                if (nj_gt(big, 0x3F800000u)) big = 0x3F800000u;
                const u128 face = spu_and(fx_dot(v.dir, nj_q(ls, D + 16 * planes - 16)), C(0x7FFFFFFFu)), few = spu_fma(spu_cuflt(C(planes), 155), C(0xBD70F0F0u), ONE);
                worth = spu_fma(few, F(0xA780), spu_fma(face, spu_fm(F(0xA700), C(big)), spu_fm(spu_fs(ONE, C(nr)), F(0xA790))))._u32[0];
            }
        }
        nj_sw(ls, D + 0x124, worth); nj_sw(ls, D + 0x128, nj_w(ls, O + 0x450)); nj_sq(ls, D + 0x110, ball);
    }
    uint8_t* o = ls + (out & 0x3FFFFu);
    for (uint32_t i = 0; i < n; i++) s[i] = (cr_item){ nj_key(nj_w(ls, out + HI_OUT * i + 0x124)), i, 0, 0 };
    cr_sort(s, s + n, (int)n);
    memcpy(copy, o, n * HI_OUT);
    for (uint32_t i = 0; i < n; i++) if (s[i].i != i) memcpy(o + HI_OUT * i, copy + HI_OUT * s[i].i, HI_OUT - 4);
    return 1;
}
#undef F
#undef C
#undef ONE
#undef ONEP
#endif
#endif
