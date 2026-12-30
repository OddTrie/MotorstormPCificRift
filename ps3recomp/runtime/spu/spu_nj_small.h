/* Native mains of three small job modules: half-float positions (jobmod_c196..), sphere
 * culling with a sort (ef26..) and the visibility octree lookup (9d1c..). */
#ifndef SPU_NJ_SMALL_H
#define SPU_NJ_SMALL_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
/* c196: indexed vertices of 80 bytes through a 4x4 matrix, x y z written as half floats
 * (rounded towards zero, too large = infinity) */
NJ_I uint32_t nj_half(uint32_t v) {
    const uint32_t sign = v >> 16 & 0x8000u, m = v & 0x7FFFFFu; const int e = (int)(v >> 23 & 255);
    if (e == 255) return sign | (m ? 0x7C01u : 0x7C00u);
    if (e > 142) return sign | 0x7C00u;
    if (e > 112) return sign | (uint32_t)(e - 112) << 10 | m >> 13;
    return e > 102 ? sign | (m | 0x800000u) >> (126 - e) : sign;
}
static __attribute__((noinline)) int nj_half_main(uint8_t* ls, uint32_t t) {
    const uint32_t mat = nj_w(ls, t), n = nj_w(ls, t + 0x6C), vtx = nj_w(ls, t + 0x10), idx = nj_w(ls, t + 8);
    uint32_t out = nj_w(ls, t + 24);
    const u128 c0 = nj_q(ls, mat + 0x10), c1 = nj_q(ls, mat + 0x20), c2 = nj_q(ls, mat + 0x30), c3 = nj_q(ls, mat + 0x40), one = nj_splat(0x3F800000u);
    for (uint32_t i = 0; i < n; i++, out += 6) {
        const u128 p = nj_q(ls, vtx + (uint32_t)((int32_t)(int16_t)nj_h(ls, idx + 2 * i) * 80));
        const u128 r = spu_fa(spu_fma(c2, nj_splat(p._u32[2]), spu_fm(c0, nj_splat(p._u32[0]))), spu_fma(c3, one, spu_fm(c1, nj_splat(p._u32[1]))));
        for (int k = 0; k < 3; k++) nj_sh(ls, out + 2 * k, nj_half(r._u32[k]));
    }
    return 1;
}
/* ef26: spheres inside six planes, farthest from the last plane first; writes their
 * addresses (64 bytes apart) and a zero. The list is sorted in place of the spheres. */
static __attribute__((noinline)) int nj_vis_main(uint8_t* ls, uint32_t t) {
    const uint32_t h = nj_w(ls, t), list = nj_w(ls, t + 0x10), n = nj_w(ls, t + 0x6C), out = nj_w(ls, t + 24), room = nj_w(ls, t + 28) >> 10;
    u128 pl[6]; const u128 pat = nj_q(ls, 0x4C70), one = nj_splat(0x3F800000u);
    for (int i = 0; i < 6; i++) pl[i] = nj_q(ls, h + 16 + 16 * i);
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < n; i++) {
        const u128 q = nj_q(ls, list + 16 * i), s = spu_shufb(q, one, pat), y = spu_rotqbyi(s, 4), z = spu_rotqbyi(s, 8);
        u128 d; int k = 0;
        for (; k < 6; k++) {
            d = spu_fa(spu_fma(z, spu_rotqbyi(pl[k], 8), spu_fma(y, spu_rotqbyi(pl[k], 4), spu_fm(pl[k], s))), spu_rotqbyi(pl[k], 12));
            if (nj_gt(d._u32[0], q._u32[3])) break;
        }
        if (k < 6) continue;
        nj_sw(ls, list + 8 * cnt, i); nj_sw(ls, list + 8 * cnt + 4, d._u32[0]); cnt++;
    }
    for (uint32_t gap = cnt, swapped = 1; cnt > 1 && (swapped || gap != 1);) {
        const u128 g = spu_cfltu(spu_fm(spu_cuflt(nj_splat(gap), 155), nj_splat(0x3F44EC4Fu)), 173);
        gap = g._u32[0] == 9 || g._u32[0] == 10 ? 11 : g._u32[0] < 1 ? 1 : g._u32[0];
        swapped = 0;
        for (uint32_t j = 0, a = list, b = list + 8 * gap; j < cnt - gap; j++, a += 8, b += 8) {
            const uint32_t ka = nj_w(ls, a + 4), kb = nj_w(ls, b + 4);
            if (!nj_gt(kb, ka)) continue;
            const uint32_t ia = nj_w(ls, a), ib = nj_w(ls, b);
            nj_sw(ls, a, ib); nj_sw(ls, a + 4, kb); nj_sw(ls, b, ia); nj_sw(ls, b + 4, ka); swapped = 1;
        }
    }
    const uint32_t m = room > cnt ? cnt : room, base = nj_w(ls, h + 116);
    for (uint32_t i = 0; i < m; i++) nj_sw(ls, out + 4 * i, base + (nj_w(ls, list + 8 * i) << 6));
    if (room > m) nj_sw(ls, out + 4 * m, 0);
    return 1;
}
/* 9d1c: which leaf of an octree holds each point, and a copy of that leaf's visibility bits.
 * A node is 8 bytes: child mask, 24 bits leaves below, nodes below. */
typedef struct { const uint8_t* ls; u128 p, sign[8]; uint32_t nodes, node, leaf; } nj_oct;
static int nj_oct_find(nj_oct* o, u128 mid, u128 half) {
    const uint32_t mask = nj_b(o->ls, o->nodes + 8 * o->node++);
    half = spu_fm(half, nj_splat(0x3F000000u));
    for (int k = 0; k < 8; k++) {
        const u128 c = spu_fma(half, o->sign[k], mid), lo = spu_fcgt(spu_fs(c, half), o->p), hi = spu_fcgt(o->p, spu_fa(c, half));
        const int is_leaf = mask >> k & 1;
        if (!(lo._u32[0] | lo._u32[1] | lo._u32[2] | hi._u32[0] | hi._u32[1] | hi._u32[2])) return is_leaf ? (int)o->leaf : nj_oct_find(o, c, half);
        if (is_leaf) o->leaf++;
        else { const uint32_t a = o->nodes + 8 * o->node; o->node += nj_w(o->ls, a + 4); o->leaf += nj_w(o->ls, a) & 0xFFFFFFu; }
    }
    return -1;
}
static __attribute__((noinline)) int nj_oct_main(uint8_t* ls, uint32_t t) {
    const uint32_t k = nj_w(ls, 0x5350), n = nj_w(ls, k + 4), size = nj_w(ls, k + 0x30);
    uint32_t pts = nj_w(ls, t + 24), out = nj_w(ls, t + 0x20), bits = nj_w(ls, t + 40);
    const u128 at = nj_q(ls, k + 0x40);
    u128 a = nj_splat(t + 8), b = nj_splat(t);
    a = spu_a(at, spu_rotqby(nj_q(ls, t + 8), a)); b = spu_a(spu_rotqbyi(at, 4), spu_rotqby(nj_q(ls, t + 0x10), b));
    nj_sq(ls, 0x5370, b); nj_sq(ls, 0x5360, a);
    const u128 mid = nj_q(ls, k + 0x10), half = nj_q(ls, k + 0x20), top = spu_fa(mid, half), low = spu_fs(mid, half);
    nj_oct o; o.ls = ls; o.nodes = a._u32[0];
    for (int i = 0; i < 8; i++) o.sign[i] = nj_q(ls, 0x5390 + 16 * i);
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++, pts += 16) {
        o.p = nj_q(ls, pts);
        const u128 x = spu_fcgt(low, o.p), y = spu_fcgt(o.p, top);
        if (x._u32[0] | x._u32[1] | x._u32[2] | y._u32[0] | y._u32[1] | y._u32[2]) continue;
        o.node = o.leaf = 0;
        const int leaf = nj_oct_find(&o, mid, half);
        if (leaf == -1) continue;
        nj_sh(ls, out, i); out += 2;
        const uint32_t from = (b._u32[0] + size * (uint32_t)leaf) & 0x3FFFFu, to = bits & 0x3FFFFu;
        if (from + size > 0x40000 || to + size > 0x40000) return 0;
        memmove(ls + to, ls + from, size); bits += size;
    }
    nj_sh(ls, out, (uint32_t)-666);
    return 1;
}
/* 040D0: the same when it is one leaf for all of them: which points lie in the box, and the leaf's bits for each */
static __attribute__((noinline)) int nj_oct_one(uint8_t* ls, uint32_t t) {
    const uint32_t k = nj_w(ls, 0x5350), n = nj_w(ls, k + 4), size = nj_w(ls, k + 0x30), from = (nj_w(ls, k + 0x34) * size + nj_w(ls, 0x5370)) & 0x3FFFFu;
    uint32_t pts = nj_w(ls, t + 8), out = nj_w(ls, t + 0x10), bits = nj_w(ls, t + 24); const u128 mid = nj_q(ls, k + 0x10), half = nj_q(ls, k + 0x20), top = spu_fa(mid, half), low = spu_fs(mid, half);
    if ((int32_t)n > 0 && (from + size > 0x40000u || (bits & 0x3FFFFu) + (uint64_t)size * n > 0x40000u)) return 0;
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++, pts += 16) {
        const u128 p = nj_q(ls, pts), x = spu_fcgt(low, p), y = spu_fcgt(p, top); if (x._u32[0] | x._u32[1] | x._u32[2] | y._u32[0] | y._u32[1] | y._u32[2]) continue;
        nj_sh(ls, out, i); out += 2; memmove(ls + (bits & 0x3FFFFu), ls + from, size); bits += size;
    }
    nj_sh(ls, out, (uint32_t)-666); return 1;
}
#endif
#endif
