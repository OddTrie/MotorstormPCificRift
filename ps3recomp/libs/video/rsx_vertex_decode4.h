#ifndef RSX_VERTEX_DECODE4_H
#define RSX_VERTEX_DECODE4_H

#include <stdint.h>
#include <string.h>
#include <emmintrin.h>

/* All loads cover exactly the source format's
 * bytes; no padded vertex or aligned guest address is required. Half floats
 * use integer expansion to preserve the scalar path's signed-zero, NaN payload
 * and flush-to-zero handling, without requiring F16C. */
static inline __m128i rsx_vertex_expand_half4(__m128i v)
{
    const __m128i zero = _mm_setzero_si128();
    const __m128i h = _mm_unpacklo_epi16(v, zero);
    const __m128i exp = _mm_and_si128(h, _mm_set1_epi32(0x7C00));
    const __m128i sign = _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x8000)), 16);
    const __m128i mant = _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x3FF)), 13);
    const __m128i normal = _mm_or_si128(mant, _mm_add_epi32(_mm_slli_epi32(exp, 13), _mm_set1_epi32(112 << 23)));
    const __m128i special = _mm_or_si128(mant, _mm_set1_epi32(0x7F800000));
    const __m128i special_mask = _mm_cmpeq_epi32(exp, _mm_set1_epi32(0x7C00));
    const __m128i nonzero_mask = _mm_andnot_si128(_mm_cmpeq_epi32(exp, zero), _mm_set1_epi32(-1));
    return _mm_or_si128(sign, _mm_and_si128(nonzero_mask,
        _mm_or_si128(_mm_and_si128(special_mask, special), _mm_andnot_si128(special_mask, normal))));
}

static inline int rsx_vertex_decode4(uint32_t type, const uint8_t* p, float* out)
{
    const __m128i zero = _mm_setzero_si128();
    __m128i v;
    __m128 result;
    switch (type) {
    case 2:
        v = _mm_loadu_si128((const __m128i*)p);
        v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
        v = _mm_or_si128(_mm_slli_epi32(v, 16), _mm_srli_epi32(v, 16));
        _mm_storeu_si128((__m128i*)out, v);
        return 1;
    case 1: case 3: case 5:
        v = _mm_loadl_epi64((const __m128i*)p);
        v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
        if (type == 3) {
            v = rsx_vertex_expand_half4(v);
            _mm_storeu_si128((__m128i*)out, v);
            return 1;
        }
        v = _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16);
        result = _mm_cvtepi32_ps(v);
        if (type == 1) result = _mm_div_ps(result, _mm_set1_ps(32767.0f));
        break;
    case 6: {
        /* Packed signed 11/11/10 normal; RSX writes all four result lanes,
         * including w=1, even though its array size field is normally one. */
        uint32_t w = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
                     (uint32_t)p[2] << 8 | p[3];
        v = _mm_set_epi32(1, (int32_t)w >> 22,
                         (int32_t)(w << 10) >> 21, (int32_t)(w << 21) >> 21);
        result = _mm_div_ps(_mm_cvtepi32_ps(v), _mm_set_ps(1.0f, 511.0f, 1023.0f, 1023.0f));
        break;
    }
    case 4: case 7: {
        int32_t bytes;
        memcpy(&bytes, p, sizeof bytes);
        v = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(bytes), zero), zero);
        result = _mm_cvtepi32_ps(v);
        if (type == 4) result = _mm_div_ps(result, _mm_set1_ps(255.0f));
        break;
    }
    default: return 0;
    }
    _mm_storeu_ps(out, result);
    return 1;
}

/* Two-component positions and UVs keep the remaining constant lanes. */
static inline int rsx_vertex_decode_simd(uint32_t type, const uint8_t* p, uint32_t n, float* out)
{
    if (n == 4 || (type == 6 && n >= 1 && n <= 4)) return rsx_vertex_decode4(type, p, out);
    if (n != 2 || (type != 2 && type != 3)) return 0;
    __m128i v;
    if (type == 2) {
        v = _mm_loadl_epi64((const __m128i*)p);
        v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
        v = _mm_or_si128(_mm_slli_epi32(v, 16), _mm_srli_epi32(v, 16));
    } else {
        int32_t first; memcpy(&first, p, 4);
        v = _mm_cvtsi32_si128(first);
        v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
        v = rsx_vertex_expand_half4(v);
    }
    _mm_storel_epi64((__m128i*)out, v);
    return 1;
}
/* Assemble a complete packed slot before writing upload memory. Three-lane
 * arrays otherwise copy the constants and then overwrite xyz with partial
 * stores. Read the preserved lanes from the fetch plan, never from the
 * write-combined upload heap. */
static inline int rsx_vertex_decode_whole(uint32_t type, const uint8_t* p,
                                         uint32_t n, const float* tail, float* out)
{
    if (n == 4 || (type == 6 && n >= 1 && n <= 4)) return rsx_vertex_decode4(type, p, out);
    if ((n != 2 && n != 3) || (type != 2 && type != 3)) return 0;
    __m128i v;
    if (type == 2) {
        v = _mm_loadl_epi64((const __m128i*)p);
        if (n == 3) { int32_t w; memcpy(&w, p + 8, 4); v = _mm_unpacklo_epi64(v, _mm_cvtsi32_si128(w)); }
        v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
        v = _mm_or_si128(_mm_slli_epi32(v, 16), _mm_srli_epi32(v, 16));
    } else {
        int32_t w; memcpy(&w, p, 4); v = _mm_cvtsi32_si128(w);
        if (n == 3) { uint16_t h; memcpy(&h, p + 4, 2); v = _mm_or_si128(v, _mm_slli_si128(_mm_cvtsi32_si128(h), 4)); }
        v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
        v = rsx_vertex_expand_half4(v);
    }
    const __m128i keep = _mm_loadu_si128((const __m128i*)tail);
    if (n == 2) v = _mm_unpacklo_epi64(v, _mm_srli_si128(keep, 8));
    else {
        const __m128i mask = _mm_set_epi32(-1, 0, 0, 0);
        v = _mm_or_si128(_mm_andnot_si128(mask, v), _mm_and_si128(mask, keep));
    }
    _mm_storeu_si128((__m128i*)out, v);
    return 1;
}
#endif
