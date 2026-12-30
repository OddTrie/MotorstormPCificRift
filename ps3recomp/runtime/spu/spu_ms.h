/* The sound mixer's inner loops (SPU program spu_0001), written natively: voices into
 * 8-channel busses and busses into each other, every connection with its own gain that
 * ramps from last time's value to the new one.
 *
 * Each hook stands at the start of a loop nest of the lifted program and goes on at the
 * lifted code behind it. SPU_MS=0 lifted, 1 native, 2 both compared (one run in 16), 3 both timed. */
#ifndef SPU_MS_H
#define SPU_MS_H
#include "spu_njob.h"
#include "spu_rsmp.h"
#if defined(SPU_NJOB_OK) && defined(RS_SW)
extern spu_nat g_nat_ms;
#define MS_LS(a, n) (((a) & 15u) == 0 && (a) <= 0x40000u - (n))
enum { MS_FRAMES = 0x35800, MS_BUSSES = 0x3BD00 };       /* samples a channel; the bus table's address */

/* dst += src * gain; the gain goes from one value to the other over n samples */
static int ms_gain(uint8_t* ls, u128 to, u128 from, uint32_t src, uint32_t dst, int32_t n) {
    if (!nj_key(to._u32[0]) && !nj_key(from._u32[0])) return 1;
    if (n <= 3) return 1;
    const uint32_t passes = ((uint32_t)(n >> 2) + 7u) / 8u, len = 128u * passes;
    if (passes > 64 || !MS_LS(src, len) || !MS_LS(dst, len) || (src < dst + len && dst < src + len) || !g_spu_native_rz_active) return 0;
    const u128 t = nj_splat(to._u32[0]), f = nj_splat(from._u32[0]), count = spu_csflt(nj_splat((uint32_t)n), 0x9B);
    const u128 r = spu_fi(count, spu_frest(count)), d = spu_fs(t, f), q = spu_fm(d, r), one = spu_fma(spu_fnms(q, count, d), r, q);
    const u128 four = spu_fm(one, nj_splat(0x40800000)), step = spu_fm(four, nj_splat(0x41000000));
    u128 g[8]; g[0] = f; g[0]._u32[1] = spu_fa(f, one)._u32[0]; g[0]._u32[2] = spu_fa(f, spu_fa(one, one))._u32[0]; g[0]._u32[3] = spu_fma(one, nj_splat(0x40400000), f)._u32[0];
    for (int k = 1; k < 8; k++) g[k] = spu_fa(g[k - 1], four);
    __m128 v[8], s; memcpy(v, g, sizeof v); memcpy(&s, &step, 16);
    uint32_t p = cu_over(vl_abs(_mm_setzero_si128(), s), CU_BIG) ? 0 : rs_ramp(ls + src, ls + dst, ls + dst, passes, v, s);
    if (p == passes) return 1;
    for (memcpy(g, v, sizeof g); p < passes; p++) for (int k = 0; k < 8; k++) {       /* values near the end of the range: the exact helpers */
        const uint32_t a = 128u * p + 16u * (uint32_t)k;
        nj_sq(ls, dst + a, spu_fma(g[k], nj_q(ls, src + a), nj_q(ls, dst + a))); g[k] = spu_fa(g[k], step);
    }
    return 1;
}
/* 8 busses in, 8 channels out: gains from the bus table, last time's gains at `last` */
static int ms_matrix(uint8_t* ls, uint32_t gains, uint32_t last, uint32_t src, uint32_t dst, int on) {
    const uint32_t from = nj_w(ls, MS_BUSSES) + gains; const int32_t n = (int32_t)nj_w(ls, MS_FRAMES); const uint32_t size = (uint32_t)(n >> 1) * 8u;
    if (!nj_w(ls, 0x397C0) || nj_w(ls, 0x17530) || n < 4 || n > 2048 || (n & 31) || !MS_LS(src, 8 * size) || !MS_LS(dst, 8 * size) || (src < dst + 8 * size && dst < src + 8 * size) || !g_spu_native_rz_active) return 0;
    for (uint32_t i = 0; i < 8; i++) for (uint32_t j = 0; j < 8; j++) {
        const uint32_t at = 32 * i + 4 * j, to = nj_w(ls, from + at), was = nj_w(ls, last + at);
        nj_sw(ls, last + at, to);
        if (on) ms_gain(ls, nj_splat(to), nj_splat(was), src + i * size, dst + j * size, n);
    }
    return 1;
}
#define G(i) g[i]._u32[0]
static int ms_reg_gain(uint8_t* ls, u128* g) { return ms_gain(ls, g[3], g[4], G(5), G(6), (int32_t)nj_w(ls, MS_FRAMES)); }
static int ms_reg_busa(uint8_t* ls, u128* g) {
    if (!ms_matrix(ls, 0x928, G(89) + 0x200, G(88), G(86), nj_w(ls, G(84) + 0x824) == 0)) return 0;
    g[81] = nj_splat(8); return 1;
}
static int ms_reg_busb(uint8_t* ls, u128* g) {
    if (!ms_matrix(ls, 0x828, G(89) + 0x100, G(87), G(86), nj_w(ls, G(84) + 0x820) == 0)) return 0;
    g[82] = nj_splat(8); g[22] = nj_q(ls, 0x397C0); return 1;
}
/* the channels in a bit mask added up */
static int ms_reg_in(uint8_t* ls, u128* g) {
    const int32_t n = (int32_t)nj_w(ls, MS_FRAMES); const uint32_t to = G(81), len = 128u * (((uint32_t)(n >> 2) + 7u) / 8u), size = (uint32_t)(n >> 1) * 8u;
    if (n < 4 || n > 2048 || !MS_LS(to, len) || !MS_LS(G(87), 8 * size + 128) || (to < G(87) + 8 * size + 128 && G(87) < to + len) || !g_spu_native_rz_active) return 0;
    const uint32_t mask = nj_b(ls, G(6) + 0xB58); int first = 1;
    for (uint32_t j = 0; j < 8; j++) if (mask >> j & 1) {
        const uint8_t* s = ls + G(87) + j * size;
        if (first) memcpy(ls + to, s, len);
        else for (uint32_t a = 0; a < len; a += 16) nj_sq(ls, to + a, spu_fa(nj_q(ls, G(87) + j * size + a), nj_q(ls, to + a)));
        first = 0;
    }
    return 1;
}
/* one channel copied to those in a bit mask */
static int ms_reg_out(uint8_t* ls, u128* g) {
    if (G(16)) return 0;
    const int32_t n = (int32_t)G(18); const uint32_t s = G(97), len = 128u * (((uint32_t)(n >> 2) + 7u) / 8u), size = (uint32_t)(n >> 1) * 8u;
    if (n < 4 || n > 2048 || !MS_LS(s, len) || !MS_LS(G(87), 8 * size + 128) || (s < G(87) + 8 * size + 128 && G(87) < s + len)) return 0;
    const uint32_t mask = nj_b(ls, G(17) + 0xB98);
    for (uint32_t j = 0; j < 8; j++) if (mask >> j & 1) memcpy(ls + G(87) + j * size, ls + s, len);
    g[16] = nj_splat(8); return 1;
}
#undef G
/* voices without anything to do, passed over */
static inline void ms_skip(spu_context* ctx) {
    u128* g = ctx->gpr; const uint32_t end = nj_w(ctx->ls, 0x35930) + 1; uint32_t k = 0;
    while (!nj_b(ctx->ls, g[87]._u32[0] + k) && (int32_t)end > (int32_t)(g[88]._u32[0] + k + 1)) k++;
    if (k) for (int i = 0; i < 4; i++) { g[88]._u32[i] += k; g[87]._u32[i] += k; g[122]._u32[i] += 64 * k; g[84]._u32[i] += 4 * k; }
}
#define SPU_MS_SKIP(ctx) do { if (SPU_NAT_MODE(g_nat_ms)) ms_skip(ctx); } while (0)
#define SPU_MS_GAIN(ctx, self) do { const int m_ = SPU_NAT_MODE(g_nat_ms); \
        if (m_ == 1 ? ms_reg_gain((ctx)->ls, (ctx)->gpr) : m_ > 1 && spu_nreg_call(ctx, &g_nat_ms, m_, ms_reg_gain, self)) SPU_RET(ctx); } while (0)
#define SPU_MS_REG(ctx, fn, PC, FN) do { const int m_ = SPU_NAT_MODE(g_nat_ms); \
        if (m_ == 1 ? fn((ctx)->ls, (ctx)->gpr) : m_ > 1 && spu_nreg_begin(ctx, &g_nat_ms, m_, fn)) SPU_DIRECT(ctx, PC, FN); } while (0)
#define SPU_MS_END(ctx, fn, ...) do { if (g_nat_ms.mode > 1) { static const int r_[] = { __VA_ARGS__ }; spu_nreg_end(ctx, &g_nat_ms, fn, r_, sizeof r_ / sizeof *r_); } } while (0)
#else
#define SPU_MS_SKIP(ctx) ((void)0)
#define SPU_MS_GAIN(ctx, self) ((void)0)
#define SPU_MS_REG(ctx, fn, PC, FN) ((void)0)
#define SPU_MS_END(ctx, fn, ...) ((void)0)
#endif
#endif
