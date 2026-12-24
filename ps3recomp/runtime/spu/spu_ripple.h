/* Batch form of the ripple loop of jobmod_bca5fcb9f4ce (LS 4258..43AC), the hottest
 * job code of Riptide: each grid point adds up five samples of a falloff around one
 * centre. The points don't depend on each other, so four are done at once, with the
 * same spu_helpers.h ops the lifted code uses and one point per lane: same bits.
 *
 * The last points and anything unusual (inputs overlapping the output, a sum already
 * begun) are left to the lifted code, which also leaves the registers as they should be.
 * SPU_RIPPLE=0 turns it off. =2 (diagnostic) leaves all of it to the lifted code and
 * compares each point with what this computes. */
#ifndef SPU_RIPPLE_H
#define SPU_RIPPLE_H
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int g_spu_ripple;                      /* spu_drain.c: -1 unread */
int spu_ripple_init(void);
void spu_ripple_note(int kind, uint32_t at);  /* SPU_RIPPLE=2 counts: 0 equal, 1 different, 2 left to the lifted code */

static inline __attribute__((always_inline)) u128 rp_lane(u128 v, int k) { return spu_splat_u32(v._u32[k]); }

/* What points i..i+3 add to their output words: sum[k] for lane k. */
static inline __attribute__((always_inline)) u128 rp_sum4(u128 dir[3], u128 org[3], u128 step[3], u128 c[3], u128 r2,
                                                          u128 rad, u128 inner, u128 amp, u128 rcp, u128 i4)
{
    const u128 one = spu_splat_u32(0x3F800001u), half = spu_splat_u32(0x3F000000u), fifth = spu_splat_u32(0x3E4CCCCCu);
    const u128 zero = spu_splat_u32(0), fi4 = spu_cuflt(i4, 155);
    u128 p[3], sum = zero;
    for (int k = 0; k < 3; k++) p[k] = spu_fma(dir[k], fi4, org[k]);
    for (uint32_t j = 0; j < 5; j++) {
        const u128 fj = spu_cuflt(spu_splat_u32(j), 155);
        const u128 x = spu_fs(spu_fma(step[0], fj, p[0]), c[0]);
        const u128 y = spu_fs(spu_fma(step[1], fj, p[1]), c[1]);
        const u128 z = spu_fs(spu_fma(step[2], fj, p[2]), c[2]);
        const u128 d2 = spu_fma(z, z, spu_fma(y, y, spu_fm(x, x)));
        const u128 in = spu_fcgt(r2, d2);
        if (!(in._u64[0] | in._u64[1])) continue;
        const u128 e = spu_fi(d2, spu_frsqest(d2)), q = spu_fm(e, d2);
        const u128 dist = spu_fma(spu_fnms(e, q, one), spu_fm(q, half), q);
        const u128 h = spu_fs(rad, dist);
        const u128 t = spu_fm(spu_fm(spu_selb(h, inner, spu_fcgt(h, inner)), amp), fifth);
        const u128 g = spu_fm(t, rcp), v = spu_fma(spu_fnms(g, inner, t), rcp, g);
        const u128 w = spu_selb(v, zero, spu_ceqi(spu_fcgt(h, zero), 0));
        sum = spu_selb(sum, spu_fa(sum, w), in);
    }
    return sum;
}

/* Called at the head of a point: r23 its number, r24 the count, r14 its output word. */
static __attribute__((noinline)) void spu_ripple_run(spu_context* ctx)
{
    static _Thread_local struct { int n; uint32_t at; uint32_t w[4]; } chk;
    const uint32_t i = ctx->gpr[23]._u32[0], n = ctx->gpr[24]._u32[0];
    const uint32_t out = ctx->gpr[14]._u32[0] & SPU_LS_MASK, src = ctx->gpr[7]._u32[0], orgp = ctx->gpr[25]._u32[0] & 0x3FFF0u;
    const int check = g_spu_ripple == 2;
    if (__builtin_expect(check, 0) && chk.n > 0) {
        const int k = 4 - chk.n;
        if (out == chk.at + 4u * (uint32_t)(k + 1)) {
            spu_ripple_note(spu_ls_read32(ctx, out - 4) != chk.w[k], out - 4);
            if (--chk.n) return;
        } else chk.n = 0;
    }
    if (i >= n || n - i < 5 || n - i > 0x4000u) return;
    const uint32_t cnt = (n - i - 1) & ~3u, bytes = cnt * 4, s1 = (src + 0x10) & 0x3FFF0u, s2 = (src + 0x20) & 0x3FFF0u;
    const u128 c = spu_ls_read128(ctx, s1), par = spu_ls_read128(ctx, s2), org = spu_ls_read128(ctx, orgp);
#define RP_HITS(a) ((a) + 16u > out && (a) < out + bytes)
    if ((out & 3) || out + bytes > SPU_LS_SIZE || RP_HITS(s1) || RP_HITS(s2) || RP_HITS(orgp) || RP_HITS(0x55E0u) ||
        memcmp(&c, &ctx->gpr[5], 16) || memcmp(&org, &ctx->gpr[9], 16) ||
        (ctx->gpr[17]._u64[0] | ctx->gpr[17]._u64[1])) {
        if (check) spu_ripple_note(2, out);
        return;
    }
#undef RP_HITS
    u128 dir[3], o[3], step[3], cc[3];
    for (int k = 0; k < 3; k++) {
        dir[k] = rp_lane(ctx->gpr[8], k); o[k] = rp_lane(org, k); step[k] = rp_lane(ctx->gpr[21], k); cc[k] = rp_lane(c, k);
    }
    const u128 r2 = rp_lane(ctx->gpr[22], 0), rad = rp_lane(c, 3), amp = rp_lane(par, 1), scale = rp_lane(par, 2);
    const u128 inner = spu_fs(rad, rp_lane(par, 0)), rcp = spu_fi(inner, spu_frest(inner));
    for (uint32_t d = 0; d < cnt; d += 4) {
        u128 i4, old;
        for (uint32_t k = 0; k < 4; k++) { i4._u32[k] = i + d + k; old._u32[k] = spu_ls_read32(ctx, out + (d + k) * 4); }
        const u128 r = spu_fma(scale, rp_sum4(dir, o, step, cc, r2, rad, inner, amp, rcp, i4), old);
        if (__builtin_expect(check, 0)) {
            chk.n = 4; chk.at = out; memcpy(chk.w, &r, 16);
            return;
        }
        for (uint32_t k = 0; k < 4; k++) {
            const uint32_t w = __builtin_bswap32(r._u32[k]);
            memcpy(ctx->ls + out + (d + k) * 4, &w, 4);
        }
    }
    for (int k = 0; k < 4; k++) { ctx->gpr[23]._u32[k] += cnt; ctx->gpr[14]._u32[k] += bytes; }
}
#define SPU_RIPPLE(ctx) do { \
        if (__builtin_expect(g_spu_ripple < 0, 0)) spu_ripple_init(); \
        if (g_spu_ripple) spu_ripple_run(ctx); \
    } while (0)
#endif
