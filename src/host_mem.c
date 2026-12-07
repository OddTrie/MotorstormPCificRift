/* host_mem.c -- the exe's own memcpy / memmove / memset / memcmp.
 *
 * Why: under Wine/Proton (Steam Deck) these resolve to Wine's builtin
 * vcruntime140/ucrtbase, whose memmove/memcmp/memset are plain C. A Deck race
 * profile (perf, 2026-12-06) had them at ~18% of the RSX FIFO thread, ~12% of
 * the RSX submit thread (memcmp alone ~7%) and a large share of the SPURS lane
 * and SPU job threads. Definitions in an object file of the exe win over the
 * CRT import library, so every caller in the exe (runtime, renderer, lifted
 * code) uses these. On Windows they replace the MS CRT versions; large copies
 * use rep movsb/stosb, which is fast on every CPU with ERMS (Zen 2, Intel).
 *
 * Built without LTO and without builtins (CMake), so the compiler can neither
 * turn these loops back into calls to themselves nor drop them at link time.
 * PORT_HOST_MEM=OFF in CMake leaves the file out. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <emmintrin.h>

#define HM_NB __attribute__((no_builtin))
#define HM_REP_MIN 4096u   /* rep movsb/stosb from this size up */

static inline __attribute__((always_inline)) uint64_t ld8(const void* p) { uint64_t v; __builtin_memcpy(&v, p, 8); return v; }
static inline __attribute__((always_inline)) void st8(void* p, uint64_t v) { __builtin_memcpy(p, &v, 8); }
static inline __attribute__((always_inline)) uint32_t ld4(const void* p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
static inline __attribute__((always_inline)) void st4(void* p, uint32_t v) { __builtin_memcpy(p, &v, 4); }
static inline __attribute__((always_inline)) uint16_t ld2(const void* p) { uint16_t v; __builtin_memcpy(&v, p, 2); return v; }
static inline __attribute__((always_inline)) void st2(void* p, uint16_t v) { __builtin_memcpy(p, &v, 2); }

/* Any n <= 64, any overlap: every load happens before the first store. */
static inline __attribute__((always_inline)) void hm_small(uint8_t* d, const uint8_t* s, size_t n)
{
    if (n > 32) {
        __m128i a = _mm_loadu_si128((const __m128i*)s), b = _mm_loadu_si128((const __m128i*)(s + 16));
        __m128i c = _mm_loadu_si128((const __m128i*)(s + n - 32)), e = _mm_loadu_si128((const __m128i*)(s + n - 16));
        _mm_storeu_si128((__m128i*)d, a); _mm_storeu_si128((__m128i*)(d + 16), b);
        _mm_storeu_si128((__m128i*)(d + n - 32), c); _mm_storeu_si128((__m128i*)(d + n - 16), e);
    } else if (n > 16) {
        __m128i a = _mm_loadu_si128((const __m128i*)s), b = _mm_loadu_si128((const __m128i*)(s + n - 16));
        _mm_storeu_si128((__m128i*)d, a); _mm_storeu_si128((__m128i*)(d + n - 16), b);
    } else if (n >= 8) {
        uint64_t a = ld8(s), b = ld8(s + n - 8); st8(d, a); st8(d + n - 8, b);
    } else if (n >= 4) {
        uint32_t a = ld4(s), b = ld4(s + n - 4); st4(d, a); st4(d + n - 4, b);
    } else if (n >= 2) {
        uint16_t a = ld2(s), b = ld2(s + n - 2); st2(d, a); st2(d + n - 2, b);
    } else if (n) {
        *d = *s;
    }
}

static inline __attribute__((always_inline)) void hm_rep_movsb(void* d, const void* s, size_t n)
{
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
}

/* n > 64. Forward is correct for d < s (each 64-byte block is loaded before it
 * is stored, and a store can only reach source bytes already loaded); the tail
 * block is loaded first so the last store is right even when it overlaps. */
static HM_NB void hm_fwd(uint8_t* d, const uint8_t* s, size_t n)
{
    const __m128i t0 = _mm_loadu_si128((const __m128i*)(s + n - 64)), t1 = _mm_loadu_si128((const __m128i*)(s + n - 48));
    const __m128i t2 = _mm_loadu_si128((const __m128i*)(s + n - 32)), t3 = _mm_loadu_si128((const __m128i*)(s + n - 16));
    uint8_t* const dend = d + n - 64;
    while (d < dend) {
        __m128i a = _mm_loadu_si128((const __m128i*)s), b = _mm_loadu_si128((const __m128i*)(s + 16));
        __m128i c = _mm_loadu_si128((const __m128i*)(s + 32)), e = _mm_loadu_si128((const __m128i*)(s + 48));
        _mm_storeu_si128((__m128i*)d, a); _mm_storeu_si128((__m128i*)(d + 16), b);
        _mm_storeu_si128((__m128i*)(d + 32), c); _mm_storeu_si128((__m128i*)(d + 48), e);
        d += 64; s += 64;
    }
    _mm_storeu_si128((__m128i*)dend, t0); _mm_storeu_si128((__m128i*)(dend + 16), t1);
    _mm_storeu_si128((__m128i*)(dend + 32), t2); _mm_storeu_si128((__m128i*)(dend + 48), t3);
}

/* n > 64, d > s overlapping: backward, head block loaded first. */
static HM_NB void hm_bwd(uint8_t* d, const uint8_t* s, size_t n)
{
    const __m128i h0 = _mm_loadu_si128((const __m128i*)s), h1 = _mm_loadu_si128((const __m128i*)(s + 16));
    const __m128i h2 = _mm_loadu_si128((const __m128i*)(s + 32)), h3 = _mm_loadu_si128((const __m128i*)(s + 48));
    uint8_t* de = d + n; const uint8_t* se = s + n;
    while (de > d + 64) {
        de -= 64; se -= 64;
        __m128i a = _mm_loadu_si128((const __m128i*)se), b = _mm_loadu_si128((const __m128i*)(se + 16));
        __m128i c = _mm_loadu_si128((const __m128i*)(se + 32)), e = _mm_loadu_si128((const __m128i*)(se + 48));
        _mm_storeu_si128((__m128i*)de, a); _mm_storeu_si128((__m128i*)(de + 16), b);
        _mm_storeu_si128((__m128i*)(de + 32), c); _mm_storeu_si128((__m128i*)(de + 48), e);
    }
    _mm_storeu_si128((__m128i*)d, h0); _mm_storeu_si128((__m128i*)(d + 16), h1);
    _mm_storeu_si128((__m128i*)(d + 32), h2); _mm_storeu_si128((__m128i*)(d + 48), h3);
}

HM_NB void* memmove(void* dst, const void* src, size_t n)
{
    uint8_t* d = (uint8_t*)dst; const uint8_t* s = (const uint8_t*)src;
    if (n <= 64) { hm_small(d, s, n); return dst; }
    if ((size_t)(d - s) >= n) {                 /* d < s, or no overlap: forward */
        if (n >= HM_REP_MIN) hm_rep_movsb(d, s, n);
        else hm_fwd(d, s, n);
    } else {
        hm_bwd(d, s, n);
    }
    return dst;
}

HM_NB void* memcpy(void* dst, const void* src, size_t n)
{
    /* Same as memmove: callers that overlap by mistake still get the right bytes. */
    return memmove(dst, src, n);
}

HM_NB void* memset(void* dst, int c, size_t n)
{
    uint8_t* d = (uint8_t*)dst;
    const uint8_t b = (uint8_t)c;
    if (n >= HM_REP_MIN) {
        void* p = d; size_t k = n;
        __asm__ volatile("rep stosb" : "+D"(p), "+c"(k) : "a"(b) : "memory");
        return dst;
    }
    const uint64_t v8 = 0x0101010101010101ull * b;
    if (n <= 16) {
        if (n >= 8) { st8(d, v8); st8(d + n - 8, v8); }
        else if (n >= 4) { st4(d, (uint32_t)v8); st4(d + n - 4, (uint32_t)v8); }
        else if (n >= 2) { st2(d, (uint16_t)v8); st2(d + n - 2, (uint16_t)v8); }
        else if (n) *d = b;
        return dst;
    }
    const __m128i v = _mm_set1_epi8((char)b);
    uint8_t* const end = d + n - 16;
    _mm_storeu_si128((__m128i*)end, v);
    while (d < end) { _mm_storeu_si128((__m128i*)d, v); d += 16; }
    return dst;
}

HM_NB int memcmp(const void* a, const void* b, size_t n)
{
    const uint8_t* p = (const uint8_t*)a; const uint8_t* q = (const uint8_t*)b;
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(p + i)),
                                                                       _mm_loadu_si128((const __m128i*)(q + i))));
        if (m != 0xFFFFu) { const unsigned k = (unsigned)__builtin_ctz(~m); return (int)p[i + k] - (int)q[i + k]; }
    }
    for (; i < n; i++) if (p[i] != q[i]) return (int)p[i] - (int)q[i];
    return 0;
}
