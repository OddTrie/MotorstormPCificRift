/* Native main of jobmod_67757..: which instances of a model are seen (spu_cull.h), at what detail, and the
 * lists of them near to far. */
#ifndef SPU_NJ_SEE_H
#define SPU_NJ_SEE_H
#include "spu_njob.h"
#include "spu_cull.h"
#if defined(SPU_NJOB_OK) && defined(CU_LEAVE)
extern spu_nat g_nat_see;
/* Sorts values by key with merges between the lists and two buffers. Later ones of the same key come first,
 * and up to eight are only sorted in fours, as in the original; the keys are left as the merges leave them. */
static void see_sort(uint8_t* ls, uint32_t keys, uint32_t vals, uint32_t n) {
    static SPU_THREAD_LOCAL uint32_t buf[2][2][CU_MAX + 8];      /* keys, values */
    uint32_t (*s)[CU_MAX + 8] = buf[0], (*d)[CU_MAX + 8] = buf[1];
    if (n < 2) return;
    if (n == 2) {
        if (nj_gt(nj_w(ls, keys), nj_w(ls, keys + 4))) { const uint32_t v = nj_w(ls, vals); nj_sw(ls, vals, nj_w(ls, vals + 4)); nj_sw(ls, vals + 4, v); }
        return;
    }
    for (uint32_t i = 0; i < n; i++) { s[0][i] = nj_w(ls, keys + 4 * i); s[1][i] = nj_w(ls, vals + 4 * i); }
    for (uint32_t i = 0; i + 1 < n; i += 2) if (nj_gt(s[0][i], s[0][i + 1])) for (int k = 0; k < 2; k++) { const uint32_t v = s[k][i]; s[k][i] = s[k][i + 1]; s[k][i + 1] = v; }
    if (n > 4) for (uint32_t w = 4, pass = 0;; pass++) {
        for (uint32_t a = 0, o = 0; a < n; a += w) {
            const uint32_t mid = a + w / 2 < n ? a + w / 2 : n, end = mid + w / 2 < n ? mid + w / 2 : n; uint32_t l = a, r = mid;
            while (l < mid || r < end) { const uint32_t t = r == end || (l < mid && nj_gt(s[0][r], s[0][l])) ? l++ : r++; d[0][o] = s[0][t]; d[1][o++] = s[1][t]; }
        }
        if (!(pass & 1)) for (uint32_t i = 0; i < n; i++) nj_sw(ls, keys + 4 * i, d[0][i]);
        uint32_t (*t)[CU_MAX + 8] = s; s = d; d = t;
        if (n <= (w *= 2)) break;
    }
    for (uint32_t i = 0; i < n; i++) nj_sw(ls, vals + 4 * i, s[1][i]);
}
static __attribute__((noinline)) int nj_see_main(uint8_t* ls, uint32_t t) {
    static SPU_THREAD_LOCAL unsigned turn; static SPU_THREAD_LOCAL uint8_t see[CU_MAX];
    enum { SEE = 0x67F0 };
    const uint32_t M = nj_w(ls, t), n = nj_w(ls, t + 0x6C), sph = nj_w(ls, t + 8), vp = nj_w(ls, t + 32), lod = nj_w(ls, t + 24), view = nj_w(ls, t + 48), o = nj_w(ls, t + 56), counts = nj_w(ls, t + 40);
    const uint32_t k3 = cu_ediv(spu_fm(nj_splat(nj_w(ls, M + 16)), nj_splat(0x40A00000u)), spu_fm(nj_splat(nj_w(ls, M + 28)), nj_splat(0x44200000u)))._u32[0];
    uint32_t a[12] = { M, nj_w(ls, M) ? nj_w(ls, t + 64) : 0, n, sph, nj_w(ls, t + 16), vp, lod, counts, SEE, 0, 0, k3 }, C[8], c[4] = { 0, 0, 0, 0 };
    if (nj_b(ls, M + 0x1E0)) {
        const u128 v = spu_fma(nj_q(ls, M + 0xE0), nj_splat(0xBF800000u), spu_fa(nj_q(ls, M + 0xF0), nj_q(ls, M + 0xD0))), r = cu_ediv(nj_splat(v._u32[3]), nj_splat(v._u32[1]));
        a[9] = spu_fm(r, nj_splat(nj_w(ls, M + 8)))._u32[0]; a[10] = spu_fm(r, nj_splat(nj_w(ls, M + 12)))._u32[0];
    }
    if (!spu_cull_core(ls, a, g_nat_see.mode == 2 && !(++turn & 7) ? 2 : 1, C, see)) return 0;
    for (int k = 0; k < 8; k++) nj_sw(ls, counts + 4 * k, C[k]);
    memcpy(ls + SEE, see, n);
    const uint32_t first = nj_w(ls, o + 0x1C90), kind = nj_b(ls, view + 0x11), low = nj_b(ls, view + 0x12); const u128 pl = nj_q(ls, view);
    for (uint32_t i = 0; i < n; i++) {
        if (see[i] == 0xFF) continue;
        u128 m[4]; for (int k = 0; k < 4; k++) m[k] = nj_q(ls, vp + 64 * i + 16 * k);
        const u128 p = cu_exf(m, nj_q(ls, sph + 16 * i), 0x3F800000u);
        const uint32_t far = spu_fa(spu_fma(nj_splat(p._u32[2]), nj_splat(pl._u32[2]), spu_fma(nj_splat(p._u32[1]), nj_splat(pl._u32[1]), spu_fm(pl, p))), nj_splat(pl._u32[3]))._u32[0];
        const uint32_t w = (first + i) << 8 | see[i] >> 1, sort = nj_b(ls, lod + 48 * i + 0x28) >> 4;
        if (!kind || !sort) { nj_sw(ls, o + 4 * (c[0] + c[1]), w); nj_sw(ls, o + 0xE40 + 4 * c[0]++, far); }
        else {
            nj_sw(ls, o + 0x4C0 + 4 * c[2], w); nj_sw(ls, o + 0x1300 + 4 * c[2]++, far);
            if (sort == 2) { nj_sw(ls, o + 4 * (c[0] + c[1]), w); c[1]++; }
        }
        if (low && (see[i] & 1)) { nj_sw(ls, o + 0x980 + 4 * c[3], w); nj_sw(ls, o + 0x17C0 + 4 * c[3]++, far); }
    }
    for (int k = 0; k < 4; k++) nj_sw(ls, o + 0x1C80 + 4 * k, c[k]);
    see_sort(ls, o + 0xE40, o, c[0]); see_sort(ls, o + 0x1300, o + 0x4C0, c[2]); see_sort(ls, o + 0x17C0, o + 0x980, c[3]);
    return 1;
}
#endif
#endif
