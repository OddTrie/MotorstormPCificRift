/* Native main of the particle vertex jobs (jobmod_c73e.., cfa6.., 6fdd.., 6da5.., c2fa..).
 *
 * In: particles of 128 bytes  +30 position, w  +40 direction  +50 colour 0-255 rgba  +60 u, v, w (u is also the radius)
 * Header  +00 +10 axis / eye  +20 six planes  +80 fade  +94.. output offsets  +99 stride in words  +9A bytes written  +A0 axis index  +B0 +B4 depth range
 * A particle whose sphere is inside the planes becomes one vertex; its colour fades with the
 * size it has on screen. */
#ifndef SPU_NJ_PART_H
#define SPU_NJ_PART_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
enum { NP_POS, NP_DIR_AXIS_OWN, NP_DIR_AXIS, NP_AT_EYE_UP, NP_AT_EYE_AXIS };
#define NP_ONE 0x3F800000u
/* Planes in columns: x of the four in one vector, and so on */
typedef struct { u128 x[2], y[2], z[2], d[2], fade; } np_view;
NJ_I np_view np_planes(const uint8_t* ls, uint32_t p) {
    static const uint8_t at[8] = { 0x00, 0x10, 0x20, 0x30, 0x40, 0x50, 0x40, 0x50 };
    np_view v;
    for (int i = 0; i < 8; i++) {
        const u128 q = nj_q(ls, p + at[i]);
        v.x[i >> 2]._u32[i & 3] = q._u32[0]; v.y[i >> 2]._u32[i & 3] = q._u32[1]; v.z[i >> 2]._u32[i & 3] = q._u32[2]; v.d[i >> 2]._u32[i & 3] = q._u32[3];
    }
    v.fade = nj_q(ls, p + 0x60);
    return v;
}
/* a / b the way the game does it: estimate and one step */
NJ_I u128 np_div(u128 a, u128 b) {
    const u128 e = spu_fi(b, spu_frest(b)), q = spu_fm(a, e);
    return spu_fma(spu_fnms(q, b, a), e, q);
}
/* 0 or -1 = not visible, else the strength 0..1 (word 0). Widens the depth range at lo, lo + 4. */
NJ_I u128 np_visible(uint8_t* ls, uint32_t lo, const np_view* v, u128 pos, uint32_t radius) {
    const u128 none = nj_splat(0xBF800000u), one = nj_splat(NP_ONE), zero = nj_splat(0), r = nj_splat(radius);
    const u128 x = nj_splat(pos._u32[0]), y = nj_splat(pos._u32[1]), z = nj_splat(pos._u32[2]);
    u128 d[2];
    for (int k = 0; k < 2; k++) {
        d[k] = spu_fa(spu_fma(z, v->z[k], spu_fma(y, v->y[k], spu_fm(v->x[k], x))), v->d[k]);
        const u128 in = spu_fcgt(zero, spu_fs(d[k], r));
        if ((in._u32[0] & in._u32[1] & in._u32[2] & in._u32[3]) != 0xFFFFFFFFu) return none;
    }
    const u128 depth = nj_splat(d[1]._u32[0]), nearest = spu_fs(depth, r), farthest = spu_fa(depth, r);
    const u128 a = nj_splat(nj_w(ls, lo)), b = nj_splat(nj_w(ls, lo + 4));
    nj_sw(ls, lo, nj_sel(nearest, a, spu_fcgt(nearest, a))._u32[0]);
    nj_sw(ls, lo + 4, nj_sel(farthest, b, spu_fcgt(b, farthest))._u32[0]);
    const u128 f0 = nj_splat(v->fade._u32[0]), f1 = nj_splat(v->fade._u32[1]);
    u128 size = np_div(spu_fm(r, nj_splat(v->fade._u32[2])), depth);
    for (int i = 0; i < 4; i++) size._u32[i] ^= 0x80000000u;
    if (!spu_fcgt(size, f0)._u32[0]) return one;
    if (!spu_fcgt(size, f1)._u32[0]) return spu_fa(np_div(spu_fs(size, f0), spu_fs(f0, f1)), one);
    return none;
}
NJ_I u128 np_normalize(u128 v) {
    const u128 y = spu_rotqbyi(v, 4), z = spu_rotqbyi(v, 8);
    const u128 l = nj_splat(spu_fma(z, z, spu_fma(y, y, spu_fm(v, v)))._u32[0]);
    const u128 e = spu_fi(l, spu_frsqest(l));
    return spu_fm(v, spu_fma(spu_fnms(e, spu_fm(e, l), nj_splat(0x3F800001u)), spu_fm(e, nj_splat(0x3F000000u)), e));
}
/* a x b with the game's own two word orders */
NJ_I u128 np_cross(u128 a, u128 b, u128 o1, u128 o2) { return spu_fnms(spu_shufb(a, a, o2), spu_shufb(b, b, o1), spu_fm(spu_shufb(a, a, o1), spu_shufb(b, b, o2))); }

NJ_I int np_main(uint8_t* ls, uint32_t t, const int kind) {
    const uint32_t h = nj_w(ls, t), n = nj_w(ls, t + 0x6C), out = nj_w(ls, t + 0x10), stride = 4u * nj_b(ls, h + 0x99);
    uint32_t p = nj_w(ls, t + 8);
    if ((h & 15) || !stride) return 0;
    uint32_t pos = out + nj_b(ls, h + 0x94), col = out + nj_b(ls, h + 0x95), tex = out + nj_b(ls, h + 0x96), dir = out + nj_b(ls, h + 0x97), nrm = out + nj_b(ls, h + 0x98);
    const np_view v = np_planes(ls, h + 0x20);
    const u128 axis = nj_q(ls, h), eye = nj_q(ls, h + 0x10), full = nj_splat(0x437F0000u);
    const uint32_t own = nj_w(ls, h + 0xA0) << 4;
    /* where each module keeps its constants */
    const uint32_t k = kind == NP_AT_EYE_UP ? 0x5010u : kind == NP_AT_EYE_AXIS ? 0x5000u : 0x4FD0u;
    const u128 o1 = nj_q(ls, k), o2 = nj_q(ls, k + 0x10);
    for (uint32_t i = 0; i < n; i++, p += 128) {
        const u128 q = nj_q(ls, p + 0x30), uv = nj_q(ls, p + 0x60);
        const u128 a = spu_fm(np_visible(ls, h + 0xB0, &v, q, uv._u32[0]), full);
        if (!spu_fcgt(a, nj_splat(0))._u32[0]) continue;
        nj_s3(ls, pos, q);
        nj_sw(ls, pos + 12, q._u32[3]);
        nj_s3(ls, tex, uv);
        const u128 c = spu_cfltu(spu_fm(nj_q(ls, p + 0x50), nj_splat(a._u32[0])), 173);
        nj_sw(ls, col, c._u32[0] << 24 | (c._u32[1] & 255) << 16 | (c._u32[2] & 255) << 8 | (c._u32[3] & 255));
        pos += stride; tex += stride; col += stride;
        if (kind == NP_POS) continue;
        u128 d = nj_q(ls, p + 0x40), s;
        if (kind == NP_DIR_AXIS_OWN || kind == NP_DIR_AXIS) {
            const u128 ax = kind == NP_DIR_AXIS ? axis : nj_q(ls, p + own);
            d = np_normalize(d);
            s = kind == NP_DIR_AXIS ? np_cross(ax, d, o1, o2) : np_cross(d, ax, o1, o2);
        } else {
            const u128 one = nj_splat(NP_ONE), w = nj_splat(uv._u32[1]), e = spu_fi(w, spu_frest(w)), q1 = spu_fm(one, e);
            d = spu_fnms(eye, spu_fma(spu_fnms(q1, w, one), e, q1), d);          /* direction - eye / v */
            const u128 u = np_normalize(d);
            if (kind == NP_AT_EYE_AXIS) s = np_cross(axis, u, o1, o2);
            else {
                s = spu_fnms(nj_q(ls, 0x5040), spu_shufb(u, u, o1), spu_fm(o2, spu_shufb(u, u, nj_q(ls, 0x5030))));
                for (int j = 0; j < 4; j++) s._u32[j] ^= 0x80000000u;
            }
        }
        nj_s3(ls, dir, d); nj_s3(ls, nrm, s);
        dir += stride; nrm += stride;
    }
    nj_sh(ls, h + 0x9A, (uint32_t)(((int32_t)(pos - out) >> 2) / (int32_t)(stride >> 2)) << 2);
    return 1;
}
static __attribute__((noinline)) int nj_part_pos(uint8_t* ls, uint32_t t)      { return np_main(ls, t, NP_POS); }
static __attribute__((noinline)) int nj_part_dir_own(uint8_t* ls, uint32_t t)  { return np_main(ls, t, NP_DIR_AXIS_OWN); }
static __attribute__((noinline)) int nj_part_dir(uint8_t* ls, uint32_t t)      { return np_main(ls, t, NP_DIR_AXIS); }
static __attribute__((noinline)) int nj_part_eye_up(uint8_t* ls, uint32_t t)   { return np_main(ls, t, NP_AT_EYE_UP); }
static __attribute__((noinline)) int nj_part_eye(uint8_t* ls, uint32_t t)      { return np_main(ls, t, NP_AT_EYE_AXIS); }
#endif
#endif
