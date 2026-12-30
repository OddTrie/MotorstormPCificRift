/* Native form of the vertex constant upload of jobmod_db10221fa1e7 (loop at LS 75A8).
 *
 * r85 constants from r80 on, first index r82: one that differs from the copy of what
 * was last sent (state r83 + 15680) is stored there and written to the command buffer
 * as a 24-byte packet (cursor r83 + 28, end r83 + 24). The last constant, and one that
 * needs a new command buffer, are left to the lifted loop.
 * SPU_VPC: see spu_nat.h. */
#ifndef SPU_VPC_H
#define SPU_VPC_H
#include "spu_helpers.h"
#include "spu_nat.h"
#if defined(__AVX2__)
#include <immintrin.h>
static inline uint32_t vc_w(const uint8_t* p) { uint32_t w; memcpy(&w, p, 4); return __builtin_bswap32(w); }
/* returns the constants done, moves the cursor */
static __attribute__((noinline)) uint32_t spu_vpc_calc(uint8_t* cache, const uint8_t* src, uint32_t idx, uint32_t n, uint8_t* ls, uint32_t* cur, uint32_t end) {
    const __m128i sw = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12), mag = _mm_set1_epi32(0x7FFFFFFF), den = _mm_set1_epi32(0x00800000);
    uint32_t c = *cur, i = 0;
    for (; i < n; i++) {
        const __m128i v = _mm_loadu_si128((const __m128i*)(src + 16 * i)), o = _mm_loadu_si128((const __m128i*)(cache + 16 * i));
        __m128i eq = _mm_cmpeq_epi32(v, o);
        if (_mm_movemask_epi8(eq) != 0xFFFF) {     /* the SPU calls all zeros and denormals equal */
            const __m128i a = _mm_and_si128(_mm_shuffle_epi8(v, sw), mag), b = _mm_and_si128(_mm_shuffle_epi8(o, sw), mag);
            eq = _mm_or_si128(eq, _mm_and_si128(_mm_cmpgt_epi32(den, a), _mm_cmpgt_epi32(den, b)));
            if (_mm_movemask_epi8(eq) != 0xFFFF) {
                if (c + 24u > end) break;
                const uint32_t h[2] = { 0xFC1E1400u, __builtin_bswap32(idx + i) };   /* 00141EFC, index */
                _mm_storeu_si128((__m128i*)(cache + 16 * i), v);
                memcpy(ls + c, h, 8); _mm_storeu_si128((__m128i*)(ls + c + 8), v);
                c += 24;
            }
        }
    }
    *cur = c; return i;
}
#define VC_MAX 512u
static _Thread_local struct { int on; uint32_t at, n, cache, c0, c1; uint64_t t0; uint8_t b[16 * VC_MAX], p[24 * VC_MAX]; } t_vpc;
static __attribute__((noinline)) void spu_vpc_run(spu_context* ctx, int mode) {
    static _Thread_local unsigned turn;
    uint8_t* ls = ctx->ls;
    const uint32_t i = ctx->gpr[84]._u32[0], S = ctx->gpr[83]._u32[0], src = ctx->gpr[80]._u32[0], idx = ctx->gpr[82]._u32[0];
    uint32_t n = ctx->gpr[85]._u32[0] - i - 1u;
    if (mode > 1 && t_vpc.on) {                    /* the lifted loop is at work */
        if (i != t_vpc.at) return;
        if (t_vpc.on == 2)
            spu_nat_note(&g_nat_vpc, (memcmp(ls + t_vpc.cache, t_vpc.b, 16 * t_vpc.n) != 0) + 2 * (memcmp(ls + t_vpc.c0, t_vpc.p, t_vpc.c1 - t_vpc.c0) != 0) + 4 * (vc_w(ls + S + 28) != t_vpc.c1), 0, t_vpc.n);
        else spu_nat_time(&g_nat_vpc, 0, t_vpc.n, __rdtsc() - t_vpc.t0);
        t_vpc.on = 0; return;
    }
    if (n > VC_MAX) return;
    const uint32_t cache = S + 15680u + 16u * idx, c0 = S < 0x3FF00u ? vc_w(ls + S + 28) : ~0u, end = S < 0x3FF00u ? vc_w(ls + S + 24) : 0;
    if (((S | cache) & 15) || ((src | c0) & 3) || cache + 16 * n > 0x40000u || src + 16 * n > 0x40000u || c0 >= 0x40000u || end > 0x40000u) {
        if (mode > 1) spu_nat_note(&g_nat_vpc, 0, __LINE__, n);
        return;
    }
    uint32_t c = c0;
    if (mode == 2) {                               /* do it, keep the result, take it back */
        uint8_t kb[16 * VC_MAX], kp[24 * VC_MAX]; const uint32_t room = 24 * n < 0x40000u - c0 ? 24 * n : 0x40000u - c0;
        memcpy(kb, ls + cache, 16 * n); memcpy(kp, ls + c0, room);
        const uint32_t d = spu_vpc_calc(ls + cache, ls + src, idx, n, ls, &c, end);
        memcpy(t_vpc.b, ls + cache, 16 * n); memcpy(t_vpc.p, ls + c0, room); memcpy(ls + cache, kb, 16 * n); memcpy(ls + c0, kp, room);
        if (d) { t_vpc.on = 2; t_vpc.at = i + d; t_vpc.n = d; t_vpc.cache = cache; t_vpc.c0 = c0; t_vpc.c1 = c; }
        return;
    }
    if (mode == 3 && (++turn & 1)) { t_vpc.on = 3; t_vpc.at = i + n; t_vpc.n = n; t_vpc.t0 = __rdtsc(); return; }
    const uint64_t t0 = mode == 3 ? __rdtsc() : 0;
    const uint32_t d = spu_vpc_calc(ls + cache, ls + src, idx, n, ls, &c, end), cb = __builtin_bswap32(c);
    memcpy(ls + S + 28, &cb, 4);
    for (int k = 0; k < 4; k++) { ctx->gpr[84]._u32[k] += d; ctx->gpr[82]._u32[k] += d; ctx->gpr[80]._u32[k] += 16 * d; }
    if (mode == 3) spu_nat_time(&g_nat_vpc, 1, d, __rdtsc() - t0);
}
/* once per constant */
#define SPU_VPC(ctx) do { if ((ctx)->gpr[85]._u32[0] - (ctx)->gpr[84]._u32[0] >= 2u || g_nat_vpc.mode > 1) { \
        const int m_ = SPU_NAT_MODE(g_nat_vpc); if (m_) spu_vpc_run(ctx, m_); } } while (0)
#else
#define SPU_VPC(ctx) ((void)0)
#endif
#endif
