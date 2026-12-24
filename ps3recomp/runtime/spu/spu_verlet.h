/* Native form of the distance-constraint loops of jobmod_8c74aed5f4da (LS 4EF8 and
 * 5048, the same loop over two ranges of the pair list), the hottest code of Colossus.
 *
 * Each step reads a pair of particle numbers (u16, u16; 80-byte particles: position
 * at +0, previous position at +0x20, inverse mass at +68) and moves both along the
 * line between them. Steps depend on each other, so they stay one at a time; the
 * gain is that values stay in registers. The float ops are the ones spu_helpers.h
 * uses under RZ+FTZ+DAZ. They are exact while results stay below FLT_MAX: a step
 * with any larger result, or with both particles the same, is left to the lifted
 * code, and so is the last step, which leaves every SPU register as it should be.
 *
 * SPU_VERLET=0 turns it off. =2 (diagnostic) leaves the work to the lifted code and
 * compares each step with what the native one computes. */
#ifndef SPU_VERLET_H
#define SPU_VERLET_H
#include "spu_helpers.h"
#if defined(__AVX2__) && defined(__FMA__) && defined(SPU_X86_NATIVE_RZ) && !defined(SPU_XR_LEGACY) && !defined(SPU_SCALAR_HELPERS)
#include <immintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VL_I static inline __attribute__((always_inline))

VL_I __m128 vl_sub(__m128 a, __m128 b) { __m128 r; __asm__("vsubps %2, %1, %0" : "=x"(r) : "x"(a), "x"(b)); return r; }
VL_I __m128 vl_nmadd(__m128 a, __m128 b, __m128 c) { __asm__("vfnmadd231ps %2, %1, %0" : "+x"(c) : "x"(a), "x"(b)); return c; }
#define VL_SWAP _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)
VL_I __m128 vl_ld(const uint8_t* ls, uint32_t a) {
    return _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + (a & 0x3FFF0u))), VL_SWAP));
}
VL_I void vl_st(uint8_t* ls, uint32_t a, __m128 v) {
    _mm_storeu_si128((__m128i*)(ls + (a & 0x3FFF0u)), _mm_shuffle_epi8(_mm_castps_si128(v), VL_SWAP));
}
VL_I __m128 vl_word(const uint8_t* ls, uint32_t a) {
    uint32_t w; memcpy(&w, ls + (a & 0x3FFFCu), 4); return _mm_castsi128_ps(_mm_cvtsi32_si128((int)__builtin_bswap32(w)));
}
#define VL_SPLAT(v, i) _mm_shuffle_ps(v, v, (i) * 0x55)
VL_I __m128i vl_abs(__m128i m, __m128 v) { return _mm_max_epu32(m, _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7FFFFFFF))); }
/* reciprocal estimate and interpolation of lane 0 */
VL_I __m128 vl_recip(__m128 x) {
    const uint32_t b = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(x)), e = (b >> 23) & 255u;
    const uint32_t re = e == 0 ? 255u : e >= 253u ? 0u : 253u - e, est = spu_frest_fraction_lut[(b >> 18) & 31u];
    const uint32_t b19 = ((est >> 10) & 0x1FFFu) << 19, sy = (est & 0x3FFu) * (b & 0x7FFFFu), d = b19 - sy, big = b19 >= sy;
    const uint32_t e2 = re - !big;
    const uint32_t r = re == 0 || e2 == 0 ? 0u : (b & 0x80000000u) | (e2 << 23) | ((d >> (8 + big)) & 0x7FFFFFu);
    return _mm_castsi128_ps(_mm_cvtsi32_si128((int)r));
}

/* 0: leave this step to the lifted code. 1: no move (both immovable). 2: moved, *pa and *pb are the new positions. */
VL_I int vl_step(const uint8_t* ls, uint32_t A, uint32_t B, __m128* pa, __m128* pb) {
    if (A == B) return 0;
    const __m128 a = vl_ld(ls, A), b = vl_ld(ls, B), z = _mm_setzero_ps();
    const __m128 old = vl_sub(vl_ld(ls, A + 0x20), vl_ld(ls, B + 0x20));
    const __m128 ma = vl_word(ls, A + 68), mb = vl_word(ls, B + 68);
    const __m128 m = spu__xq_add(ma, mb), d = _mm_blend_ps(vl_sub(b, a), z, 8);
    if ((_mm_cvtsi128_si32(_mm_castps_si128(m)) & 0x7FFFFFFF) >= 0x7F7FFFFF) return 0;
    if (!_mm_ucomigt_ss(m, z)) return 1;
    __m128i hi = vl_abs(_mm_setzero_si128(), d);
    /* squared lengths, in lane 0 */
    __m128 o2 = spu__xq_mul(old, old), d2 = spu__xq_mul(d, d), t = VL_SPLAT(old, 1);
    o2 = spu__xq_madd(t, t, o2); t = VL_SPLAT(d, 1); d2 = spu__xq_madd(t, t, d2);
    t = VL_SPLAT(old, 2); o2 = spu__xq_madd(t, t, o2); t = VL_SPLAT(d, 2); d2 = spu__xq_madd(t, t, d2);
    const __m128 s = spu__xq_add(o2, d2), rs = vl_recip(s), q = spu__xq_mul(o2, rs), e = vl_nmadd(q, s, o2);
    const __m128 k = vl_sub(spu__xq_madd(e, rs, q), _mm_set1_ps(0.5f));
    /* a value past FLT_MAX or a NaN in lane 0 of these reaches k; the reciprocal's own range is checked with it */
    const __m128 rm = vl_recip(m), n = vl_nmadd(m, rm, _mm_castsi128_ps(_mm_set1_epi32(0x3F800001)));
    __m128i lo = vl_abs(vl_abs(vl_abs(_mm_setzero_si128(), s), k), n);
    lo = vl_abs(vl_abs(vl_abs(lo, rs), rm), q);
    hi = _mm_max_epu32(hi, _mm_shuffle_epi32(lo, 0));
    const __m128 f = spu__xq_mul(spu__xq_mul(d, VL_SPLAT(k, 0)), VL_SPLAT(rm, 0)), g = spu__xq_madd(VL_SPLAT(n, 0), f, f);
    const __m128 na = vl_nmadd(g, VL_SPLAT(ma, 0), a), nb = spu__xq_madd(g, VL_SPLAT(mb, 0), b);
    hi = vl_abs(vl_abs(vl_abs(vl_abs(hi, g), f), na), nb);
    if (_mm_movemask_epi8(_mm_cmpgt_epi32(hi, _mm_set1_epi32(0x7F7FFFFE)))) return 0;
    *pa = spu__xq_pz(na); *pb = spu__xq_pz(nb);
    return 2;
}

extern int g_spu_verlet;                      /* spu_drain.c: -1 unread */
int spu_verlet_init(void);
void spu_verlet_note(int kind, uint32_t at);  /* SPU_VERLET=2 counts: 0 step equal, 1 different, 2 left to the lifted code */

/* Called at the head of a step: r13 pair pointer, r19 steps done, `count` steps in all, r80 particles, r85 shuffle mask.
 * Does steps up to the last one or the first it can't do, and leaves that one to the caller. */
static __attribute__((noinline)) void spu_verlet_run(spu_context* ctx, uint32_t count) {
    const uint32_t base = ctx->gpr[80]._u32[0];
    uint32_t p = ctx->gpr[13]._u32[0], i = ctx->gpr[19]._u32[0];
    static _Thread_local struct { int on, moved; uint32_t p, A, B; u128 a, b; } chk;
    uint8_t* const ls = ctx->ls;
    if (__builtin_expect(g_spu_verlet == 2, 0) && chk.on) {
        chk.on = 0;
        if (p == chk.p) {
            u128 a, b; _mm_storeu_ps((float*)&a, vl_ld(ls, chk.A)); _mm_storeu_ps((float*)&b, vl_ld(ls, chk.B));
            spu_verlet_note(memcmp(&a, &chk.a, 16) || memcmp(&b, &chk.b, 16), p);
        }
    }
    if (!g_spu_native_rz_active || (base & 15) || (p & 3) || i >= count ||
        ctx->gpr[85]._u32[0] != 0x10111213u || ctx->gpr[85]._u32[1] != 0x14151617u ||
        ctx->gpr[85]._u32[2] != 0x18191A1Bu || ctx->gpr[85]._u32[3] != 0x00010203u) {
        if (g_spu_verlet == 2) spu_verlet_note(2, p);
        return;
    }
    const uint32_t i0 = i;
    while (i + 1 < count) {
        uint32_t w; memcpy(&w, ls + (p & 0x3FFFCu), 4); w = __builtin_bswap32(w);
        const uint32_t A = base + 80u * (w >> 16), B = base + 80u * (w & 0xFFFFu);
        __m128 a, b;
        const int r = vl_step(ls, A, B, &a, &b);
        if (__builtin_expect(g_spu_verlet == 2, 0)) {
            if (!r) { spu_verlet_note(2, p); return; }
            if (r == 1) { a = vl_ld(ls, A); b = vl_ld(ls, B); }
            chk.on = 1; chk.p = p + 4; chk.A = A; chk.B = B; _mm_storeu_ps((float*)&chk.a, a); _mm_storeu_ps((float*)&chk.b, b);
            return;
        }
        if (!r) break;
        if (r == 2) { vl_st(ls, A, a); vl_st(ls, B, b); }
        p += 4; i++;
    }
    /* as `ai` leaves them: all four words advance */
    for (int k = 0; k < 4; k++) { ctx->gpr[13]._u32[k] += 4u * (i - i0); ctx->gpr[19]._u32[k] += i - i0; }
}
#define SPU_VERLET(ctx, count) do { \
        if (__builtin_expect(g_spu_verlet < 0, 0)) spu_verlet_init(); \
        if (g_spu_verlet) spu_verlet_run(ctx, (ctx)->gpr[count]._u32[0]); \
    } while (0)
#else
#define SPU_VERLET(ctx, count) ((void)0)
#endif
#endif
