/* Native fill loops for lifted code: all steps but the last, which the lifted loop
 * does itself, so every register ends as it should. A write watch (g_spu_ls_wdiag)
 * leaves the whole loop to the lifted code. */
#ifndef SPU_FILL_H
#define SPU_FILL_H
#include "spu_helpers.h"
#if defined(__AVX2__)
#ifdef SPU_LS_NODIAG
#define SPU_FILL_WATCH 0
#else
#define SPU_FILL_WATCH g_spu_ls_wdiag
#endif
/* job module start-up: clear [r3, r4) + r126, r5 = 0. The world draw module clears
 * most of its local store for every job. */
static inline void spu_fill_clear(spu_context* ctx) {
    const uint32_t a = ctx->gpr[3]._u32[0], e = ctx->gpr[4]._u32[0], at = (a + ctx->gpr[126]._u32[0]) & 0x3FFF0u;
    const u128 z = ctx->gpr[5];
    if (SPU_FILL_WATCH || e <= a || e > 0x40000u || (z._u32[0] | z._u32[1] | z._u32[2] | z._u32[3])) return;
    const uint32_t n = (e - a - 1u) & ~15u;
    if (at + n > 0x40000u) return;
    memset(ctx->ls + at, 0, n);
    for (int k = 0; k < 4; k++) ctx->gpr[3]._u32[k] += n;
}
/* wws_pm's interrupt entry and exit: write the register save / restore stub,
 * r78 bytes down to r76, each quadword r79 less than the one above it. */
static inline void spu_fill_stub(spu_context* ctx) {
    const uint32_t len = ctx->gpr[78]._u32[0], at = ctx->gpr[76]._u32[0];
    if (SPU_FILL_WATCH || len < 48 || len > 0x1000u || ((len | at) & 15u) || at + len > 0x40000u || at + len < len) return;
    const uint32_t n = (len / 16u - 1u) & ~1u;         /* pairs */
    const __m128i s = _mm_loadu_si128((const __m128i*)&ctx->gpr[79]);
    __m128i v = _mm_loadu_si128((const __m128i*)&ctx->gpr[77]);
    const __m128i s2 = _mm_add_epi32(s, s), v1 = _mm_sub_epi32(v, s);
    const __m256i sw = _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)), d = _mm256_broadcastsi128_si256(s2);
    __m256i x = _mm256_set_m128i(v1, _mm_sub_epi32(v1, s));
    uint8_t* p = ctx->ls + at + len;
    for (uint32_t k = 0; k < n; k += 2) { p -= 32; _mm256_storeu_si256((__m256i*)p, _mm256_shuffle_epi8(x, sw)); x = _mm256_sub_epi32(x, d); }
    v = _mm_add_epi32(_mm256_extracti128_si256(x, 1), s);
    _mm_storeu_si128((__m128i*)&ctx->gpr[77], v);
    for (int k = 0; k < 4; k++) ctx->gpr[78]._u32[k] -= 16u * n;
}
/* the particle module seeds its random numbers (Mersenne Twister, 624 words at r42) for
 * every job: word r9 from the one before, up to r11. */
extern SPU_THREAD_LOCAL uint32_t t_dust_seed[2];                /* spu_nj_dust.h */
static inline void spu_fill_seed(spu_context* ctx) {
    const uint32_t i = ctx->gpr[9]._u32[0], n = ctx->gpr[11]._u32[0], at = ctx->gpr[42]._u32[0], m = ctx->gpr[10]._u32[0];
    if (SPU_FILL_WATCH || i != ctx->gpr[28]._u32[0] || i < 1u || n > 1024u || i + 2u > n || (at & 15u) || at + 4u * n > 0x40000u) return;
    if (t_dust_seed[0] && i == 1) { const uint32_t b = __builtin_bswap32(t_dust_seed[1]); memcpy(ctx->ls + at, &b, 4); t_dust_seed[0] = 0; }
    uint8_t* p = ctx->ls + at; uint32_t v; memcpy(&v, p + 4 * (i - 1), 4); v = __builtin_bswap32(v);
    for (uint32_t k = i; k < n; k++) { v = m * (v ^ (v >> 30)) + k; const uint32_t w = __builtin_bswap32(v); memcpy(p + 4 * k, &w, 4); }
    for (int k = 0; k < 4; k++) { ctx->gpr[9]._u32[k] += n - i; ctx->gpr[28]._u32[k] += n - i; }
}
/* wws_pm func 2930: the 256-bit mask r3:r4 of the units [r3, r3 + r4). Its scratch
 * registers r73-r79 are not written: no caller reads them after the call. */
typedef struct { u128 l[256], r[256]; } spu_fill_masks;
static inline const spu_fill_masks* spu_fill_mask_tab(void) {
    static _Alignas(64) spu_fill_masks t; static volatile int ready;     /* built twice at worst, same contents */
    if (__builtin_expect(!__atomic_load_n(&ready, __ATOMIC_ACQUIRE), 0)) {
        const u128 f = spu_fsmbi(0xFFFF);
        for (int x = 0; x < 256; x++) {
            const u128 v = spu_il(x);
            t.l[x] = spu_shlqbi(spu_shlqbybi(f, v), v);
            t.r[x] = spu_rotqmbi(spu_rotqmbybi(f, spu_sfi(v, 7)), spu_sfi(v, 0));
        }
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    return &t;
}
static inline int spu_fill_mask(spu_context* ctx) {
    const spu_fill_masks* t = spu_fill_mask_tab();
    const int32_t s = ctx->gpr[3]._s32[0], e = (int32_t)(ctx->gpr[4]._u32[0] + (uint32_t)s);
    const uint32_t a = e <= 128 ? (uint32_t)(128 - e) : 0u, b = s >= 128 ? (uint32_t)(s - 128) : 0u;
#define SF_LD(u) _mm_loadu_si128((const __m128i*)&(u))
    const __m128i r3 = _mm_and_si128(SF_LD(t->r[(uint32_t)s & 255u]), SF_LD(t->l[a & 255u])),
                  r4 = _mm_and_si128(SF_LD(t->r[b & 255u]), SF_LD(t->l[(uint32_t)(256 - e) & 255u]));
#undef SF_LD
    _mm_storeu_si128((__m128i*)&ctx->gpr[3], r3); _mm_storeu_si128((__m128i*)&ctx->gpr[4], r4);
    return 1;
}
/* The stub spu_fill_stub just wrote at 0x3FEC0: 76 stqa or lqa in a row, the register and the
 * address of each one on from the one before (word + 0x201), then `bi r79` at 0x3FFF0. Runs it as
 * one copy instead of through the generated-code interpreter: ~160k of them a second in a race. */
static inline int spu_fill_run(spu_context* ctx, uint32_t ret) {
    uint32_t w[4], b;
    if (SPU_FILL_WATCH) return 0;
    memcpy(w, ctx->ls + 0x3FEC0, 16); memcpy(&b, ctx->ls + 0x3FFF0, 4);
    const uint32_t w0 = __builtin_bswap32(w[0]), op = w0 >> 23, r = w0 & 127u, a = ((w0 >> 7) & 0xFFFFu) << 2;
    if ((op != 0x41u && op != 0x61u) || __builtin_bswap32(b) != 0x35002780u || r + 76u > 79u || (a & 15u) || a + 76u * 16u > 0x3FEC0u ||
        __builtin_bswap32(w[1]) != w0 + 0x201u || __builtin_bswap32(w[2]) != w0 + 0x402u || __builtin_bswap32(w[3]) != w0 + 0x603u) return 0;
    memcpy(w, ctx->ls + 0x3FEC0 + 288, 16);
    if (__builtin_bswap32(w[0]) != w0 + 72u * 0x201u || __builtin_bswap32(w[3]) != w0 + 75u * 0x201u) return 0;
    const __m256i sw = _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
    const uint8_t* s = op == 0x41u ? (const uint8_t*)&ctx->gpr[r] : ctx->ls + a; uint8_t* d = op == 0x41u ? ctx->ls + a : (uint8_t*)&ctx->gpr[r];
    for (uint32_t k = 0; k < 76u * 16u; k += 32) _mm256_storeu_si256((__m256i*)(d + k), _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)(s + k)), sw));
    ctx->gpr[79] = spu_link(ret); ctx->pc = ret;
    return 1;
}
#define SPU_FILL_RUN(ctx, ret) spu_fill_run(ctx, ret)
#define SPU_FILL_MASK(ctx) spu_fill_mask(ctx)
#define SPU_FILL_CLEAR(ctx) spu_fill_clear(ctx)
#define SPU_FILL_STUB(ctx) spu_fill_stub(ctx)
#define SPU_FILL_SEED(ctx) spu_fill_seed(ctx)
#else
#define SPU_FILL_MASK(ctx) 0
#define SPU_FILL_RUN(ctx, ret) 0
#define SPU_FILL_CLEAR(ctx) ((void)0)
#define SPU_FILL_STUB(ctx) ((void)0)
#define SPU_FILL_SEED(ctx) ((void)0)
#endif
#endif
