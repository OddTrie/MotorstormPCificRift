/* Native MPEG-1 Layer III decoder for the MP3 HLE (mp3_hle.h), in place of
 * Windows' ACM codec (Wine's l3codeca on the Steam Deck). Written for this
 * project from ISO/IEC 11172-3; the constant tables (mp3_tables.h) were
 * extracted from libmpg123.
 *
 * Scope: MPEG-1 Layer III, mono or stereo, with M/S stereo. Anything else
 * (MPEG-2/2.5, intensity stereo, free format) returns -1 so the caller can
 * fall back to ACM for that stream.
 *
 * Speed: subbands above the last nonzero line are skipped in alias
 * reduction, IMDCT and matrixing. The IMDCT computes the 18 outputs that
 * differ and mirrors the rest; matrixing splits into sums and differences of
 * mirrored subbands (48 instead of 128 8-wide multiply-adds per slot); all
 * sums stay in registers. */
#ifndef MP3_DEC_H
#define MP3_DEC_H

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <immintrin.h>
#ifndef __AVX2__
/* A CPU without AVX2: the same 8-wide operations as two halves of 4, with the same results */
typedef struct { __m128 l, h; } mp3v; typedef struct { __m128i l, h; } mp3vi;
#define MP3V static inline __attribute__((always_inline))
MP3V mp3v mp3v_set(__m128 l, __m128 h) { mp3v r; r.l = l; r.h = h; return r; }
MP3V mp3vi mp3v_seti(__m128i l, __m128i h) { mp3vi r; r.l = l; r.h = h; return r; }
MP3V mp3v mp3v_load(const float* p) { return mp3v_set(_mm_loadu_ps(p), _mm_loadu_ps(p + 4)); }
MP3V void mp3v_store(float* p, mp3v a) { _mm_storeu_ps(p, a.l); _mm_storeu_ps(p + 4, a.h); }
MP3V void mp3v_storei(void* p, mp3vi a) { _mm_storeu_si128((__m128i*)p, a.l); _mm_storeu_si128((__m128i*)p + 1, a.h); }
MP3V mp3v mp3v_all(float f) { const __m128 x = _mm_set1_ps(f); return mp3v_set(x, x); }
#define MP3V_OP(n) MP3V mp3v mp3v_##n(mp3v a, mp3v b) { return mp3v_set(_mm_##n##_ps(a.l, b.l), _mm_##n##_ps(a.h, b.h)); }
MP3V_OP(add) MP3V_OP(sub) MP3V_OP(mul) MP3V_OP(xor) MP3V_OP(min) MP3V_OP(max) MP3V_OP(unpacklo) MP3V_OP(unpackhi)
MP3V mp3v mp3v_perm2(mp3v a, mp3v b, int m) {
    const __m128 s[4] = { a.l, a.h, b.l, b.h }; return mp3v_set(s[m & 3], s[m >> 4 & 3]);
}
MP3V mp3v mp3v_rev8(mp3v a) { return mp3v_set(_mm_shuffle_ps(a.h, a.h, 0x1B), _mm_shuffle_ps(a.l, a.l, 0x1B)); }
/* lanes 0, 7, 6 .. 1: the only order permutevar8x32 is used with here */
MP3V mp3v mp3v_rot(mp3v a) { const mp3v r = mp3v_rev8(a); float t[9]; mp3v_store(t + 1, r); t[0] = t[8]; return mp3v_load(t); }
MP3V mp3vi mp3v_packs(mp3vi a, mp3vi b) { return mp3v_seti(_mm_packs_epi32(a.l, b.l), _mm_packs_epi32(a.h, b.h)); }
/* quarters 0, 2, 1, 3 (0xD8) */
MP3V mp3vi mp3v_quart(mp3vi a) { return mp3v_seti(_mm_unpacklo_epi64(a.l, a.h), _mm_unpackhi_epi64(a.l, a.h)); }
#define __m256 mp3v
#define __m256i mp3vi
#define _mm256_setzero_ps() mp3v_all(0.0f)
#define _mm256_set1_ps(f) mp3v_all(f)
#define _mm256_broadcast_ss(p) mp3v_all(*(p))
#define _mm256_loadu_ps(p) mp3v_load(p)
#define _mm256_storeu_ps(p, a) mp3v_store(p, a)
#define _mm256_storeu_si256(p, a) mp3v_storei(p, a)
#define _mm256_add_ps(a, b) mp3v_add(a, b)
#define _mm256_sub_ps(a, b) mp3v_sub(a, b)
#define _mm256_mul_ps(a, b) mp3v_mul(a, b)
#define _mm256_xor_ps(a, b) mp3v_xor(a, b)
#define _mm256_min_ps(a, b) mp3v_min(a, b)
#define _mm256_max_ps(a, b) mp3v_max(a, b)
#define _mm256_unpacklo_ps(a, b) mp3v_unpacklo(a, b)
#define _mm256_unpackhi_ps(a, b) mp3v_unpackhi(a, b)
#define _mm256_permute2f128_ps(a, b, m) mp3v_perm2(a, b, m)
#define _mm256_shuffle_ps(a, b, m) mp3v_set(_mm_shuffle_ps((a).l, (b).l, m), _mm_shuffle_ps((a).h, (b).h, m))
#define _mm256_blend_ps(a, b, m) mp3v_set(_mm_move_ss((a).l, (b).l), (a).h)          /* m = 1 only */
#define _mm256_permutevar8x32_ps(a, order) ((void)(order), mp3v_rot(a))
#define _mm256_cvtps_epi32(a) mp3v_cvt(a)
#define _mm256_packs_epi32(a, b) mp3v_packs(a, b)
#define _mm256_permute4x64_epi64(a, m) mp3v_quart(a)                                 /* m = 0xD8 only */
MP3V mp3vi mp3v_cvt(mp3v a) { return mp3v_seti(_mm_cvtps_epi32(a.l), _mm_cvtps_epi32(a.h)); }
#endif
#include "mp3_tables.h"

typedef struct {
    uint8_t  res[4096]; int res_n;     /* main data of recent frames (bit reservoir) */
    float    overlap[2][32][18];
    int      ov_sb[2];                 /* subbands with nonzero overlap */
    float    v[2][1024]; int voff;     /* synthesis V ring, per channel */
} mp3d_state;

/* ---- tables built once ---- */
static float g_mp3d_pow43[2 * 8207];    /* [8207 + v] = sign(v) |v|^(4/3) */
static uint16_t g_mp3d_hlut[32][512];   /* pair code from its first 9 bits: length << 8 | x << 4 | y, 0 = longer */
static float g_mp3d_pow2q[512];         /* 2^(-k/4), k = 0..511 */
static float g_mp3d_gain[256];          /* 2^((global_gain - 210) / 4) */
static float g_mp3d_win[4][36];         /* long block windows by block type (2 unused) */
static float g_mp3d_imdct36[18][36];    /* [k][i] */
static float g_mp3d_win12[12];
static float g_mp3d_imdct12[6][12];
static float g_mp3d_cs[8], g_mp3d_ca[8];
static float g_mp3d_im18[18][24];       /* g_mp3d_imdct36[k][9..32] */
static float g_mp3d_mo[16][16];         /* cos(m (2k+1) pi / 64) for odd m */
static float g_mp3d_me[2][8][8];        /* same for m = 0, 4, .. 28 and m = 2, 6, .. 30; k < 8 */
static float g_mp3d_D[512];
static volatile long g_mp3d_ready;

static void mp3d_init_tables(void) {
    if (g_mp3d_ready) return;
    const double PI = 3.14159265358979323846;
    for (int i = 0; i < 8207; i++) { const float q = (float)pow((double)i, 4.0 / 3.0); g_mp3d_pow43[8207 + i] = q; g_mp3d_pow43[8207 - i] = -q; }
    g_mp3d_pow43[8207] = 0.0f; g_mp3d_pow43[0] = 0.0f;
    for (int t = 1; t < 32; t++) {
        const int16_t* tab = mp3t_huff[t];
        if (t == 4 || t == 14 || !tab) continue;
        for (int c = 0; c < 512; c++) {
            int off = 0, used = 0, e;
            for (;;) {                                  /* 4 bits a step; bits past the 9 read as 0 */
                e = tab[off + (((c << 12 >> (9 + 8 - used)) & 15))];
                if (e >= 0) break;
                used += 4; off -= e;
                if (used > 8) break;
            }
            const int len = e >= 0 ? used + (e >> 8) : 99;
            g_mp3d_hlut[t][c] = (uint16_t)(len <= 9 ? (len << 8) | (e & 0xFF) : 0);
        }
    }
    for (int i = 0; i < 512; i++) g_mp3d_pow2q[i] = (float)pow(2.0, -0.25 * i);
    for (int i = 0; i < 256; i++) g_mp3d_gain[i] = (float)pow(2.0, 0.25 * (i - 210));
    for (int i = 0; i < 36; i++) {
        const double s36 = sin(PI / 36 * (i + 0.5));
        g_mp3d_win[0][i] = (float)s36;
        g_mp3d_win[1][i] = (float)(i < 18 ? s36 : i < 24 ? 1.0 : i < 30 ? sin(PI / 12 * (i - 18 + 0.5)) : 0.0);
        g_mp3d_win[3][i] = (float)(i < 6 ? 0.0 : i < 12 ? sin(PI / 12 * (i - 6 + 0.5)) : i < 18 ? 1.0 : s36);
        g_mp3d_win[2][i] = 0;
        for (int k = 0; k < 18; k++)
            g_mp3d_imdct36[k][i] = (float)cos(PI / 72 * (2 * i + 1 + 18) * (2 * k + 1));
    }
    for (int i = 0; i < 12; i++) {
        g_mp3d_win12[i] = (float)sin(PI / 12 * (i + 0.5));
        for (int k = 0; k < 6; k++)
            g_mp3d_imdct12[k][i] = (float)cos(PI / 24 * (2 * i + 1 + 6) * (2 * k + 1));
    }
    static const double C[8] = {-0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037};
    for (int i = 0; i < 8; i++) {
        const double d = sqrt(1.0 + C[i] * C[i]);
        g_mp3d_cs[i] = (float)(1.0 / d); g_mp3d_ca[i] = (float)(C[i] / d);
    }
    for (int k = 0; k < 18; k++) memcpy(g_mp3d_im18[k], g_mp3d_imdct36[k] + 9, sizeof g_mp3d_im18[k]);
    for (int k = 0; k < 16; k++)
        for (int m = 0; m < 16; m++) g_mp3d_mo[k][m] = (float)cos((2 * m + 1) * (2 * k + 1) * PI / 64);
    for (int k = 0; k < 8; k++)
        for (int m = 0; m < 8; m++) {
            g_mp3d_me[0][k][m] = (float)cos((4 * m) * (2 * k + 1) * PI / 64);
            g_mp3d_me[1][k][m] = (float)cos((4 * m + 2) * (2 * k + 1) * PI / 64);
        }
    /* mp3t_intwin is the smooth prototype; D flips sign every 64 taps */
    for (int i = 0; i < 512; i++) {
        const int j = i <= 256 ? i : 512 - i;
        const double s = ((i >> 6) & 1) ? -1.0 : 1.0;
        g_mp3d_D[i] = (float)(s * mp3t_intwin[j] / 65536.0);
    }
    g_mp3d_ready = 1;
}

static void mp3d_reset(mp3d_state* s) {
    mp3d_init_tables();
    memset(s, 0, sizeof *s);
}

#ifdef __FMA__
#define MP3D_MA(acc, a, b) _mm256_fmadd_ps((a), (b), (acc))
#else
#define MP3D_MA(acc, a, b) _mm256_add_ps((acc), _mm256_mul_ps((a), (b)))
#endif
static inline __m256 mp3d_rev(__m256 v) { v = _mm256_permute2f128_ps(v, v, 1); return _mm256_shuffle_ps(v, v, 0x1B); }

/* Long-block IMDCT, windowed: z[36] from the first n of 18 lines. z[17-i] = -z[i], z[35-i] = z[18+i]. */
static inline void mp3d_imdct_long(const float* X, int n, const float* w, float* z)
{
    __m256 a = _mm256_setzero_ps(), b = a, c = a;
    for (int k = 0; k < n; k++) {
        const __m256 x = _mm256_broadcast_ss(X + k); const float* t = g_mp3d_im18[k];
        a = MP3D_MA(a, x, _mm256_loadu_ps(t)); b = MP3D_MA(b, x, _mm256_loadu_ps(t + 8)); c = MP3D_MA(c, x, _mm256_loadu_ps(t + 16));
    }
    float m[24];                                        /* m[i] = z[9 + i] before the window */
    _mm256_storeu_ps(m, a); _mm256_storeu_ps(m + 8, b); _mm256_storeu_ps(m + 16, c);
    const __m256 sg = _mm256_set1_ps(-0.0f);
    _mm256_storeu_ps(z + 9, _mm256_mul_ps(a, _mm256_loadu_ps(w + 9)));
    _mm256_storeu_ps(z + 17, _mm256_mul_ps(b, _mm256_loadu_ps(w + 17)));
    _mm256_storeu_ps(z + 1, _mm256_mul_ps(_mm256_xor_ps(mp3d_rev(a), sg), _mm256_loadu_ps(w + 1)));   /* z[1..8] = -z[16..9] */
    z[0] = -m[8] * w[0];
    z[25] = m[16] * w[25]; z[26] = m[17] * w[26];
    _mm256_storeu_ps(z + 28, _mm256_mul_ps(mp3d_rev(_mm256_loadu_ps(m + 9)), _mm256_loadu_ps(w + 28)));  /* z[28..35] = z[25..18] */
    z[27] = m[17] * w[27];
}

/* o[18 * subband + slot] -> s[slot][subband] (8x8 blocks; o has room to read 6 past the last subband's 18) */
static inline void mp3d_transpose(const float* o, float s[24][32])
{
    for (int k = 0; k < 32; k += 8)
        for (int t = 0; t < 24; t += 8) {
            __m256 r[8], u[8];
            for (int i = 0; i < 8; i++) r[i] = _mm256_loadu_ps(o + 18 * (k + i) + t);
            for (int i = 0; i < 8; i += 2) { u[i] = _mm256_unpacklo_ps(r[i], r[i + 1]); u[i + 1] = _mm256_unpackhi_ps(r[i], r[i + 1]); }
            for (int i = 0; i < 8; i += 4) {
                r[i] = _mm256_shuffle_ps(u[i], u[i + 2], 0x44); r[i + 1] = _mm256_shuffle_ps(u[i], u[i + 2], 0xEE);
                r[i + 2] = _mm256_shuffle_ps(u[i + 1], u[i + 3], 0x44); r[i + 3] = _mm256_shuffle_ps(u[i + 1], u[i + 3], 0xEE);
            }
            for (int i = 0; i < 4; i++) {
                _mm256_storeu_ps(s[t + i] + k, _mm256_permute2f128_ps(r[i], r[i + 4], 0x20));
                _mm256_storeu_ps(s[t + i + 4] + k, _mm256_permute2f128_ps(r[i], r[i + 4], 0x31));
            }
        }
}

/* One synthesis slot: 32 subband samples (0 from kn on) into the 64 new V values. */
static inline void mp3d_matrix(const float* s, int kn, float* V)
{
    float e[16], d[16];
    int n = 16;
    if (kn <= 16) {
        n = kn;
        const __m256 l0 = _mm256_loadu_ps(s), l1 = _mm256_loadu_ps(s + 8);
        _mm256_storeu_ps(e, l0); _mm256_storeu_ps(e + 8, l1); _mm256_storeu_ps(d, l0); _mm256_storeu_ps(d + 8, l1);
    }
    else {
        const __m256 l0 = _mm256_loadu_ps(s), l1 = _mm256_loadu_ps(s + 8);
        const __m256 h0 = mp3d_rev(_mm256_loadu_ps(s + 24)), h1 = mp3d_rev(_mm256_loadu_ps(s + 16));
        _mm256_storeu_ps(e, _mm256_add_ps(l0, h0)); _mm256_storeu_ps(e + 8, _mm256_add_ps(l1, h1));
        _mm256_storeu_ps(d, _mm256_sub_ps(l0, h0)); _mm256_storeu_ps(d + 8, _mm256_sub_ps(l1, h1));
    }
    __m256 o0 = _mm256_setzero_ps(), o1 = o0, e0 = o0, e2 = o0;
    for (int k = 0; k < n; k++) {
        const __m256 x = _mm256_broadcast_ss(d + k);
        o0 = MP3D_MA(o0, x, _mm256_loadu_ps(g_mp3d_mo[k])); o1 = MP3D_MA(o1, x, _mm256_loadu_ps(g_mp3d_mo[k] + 8));
    }
    float ee[8], ed[8];
    { const __m256 a = _mm256_loadu_ps(e), b = mp3d_rev(_mm256_loadu_ps(e + 8));
      _mm256_storeu_ps(ee, _mm256_add_ps(a, b)); _mm256_storeu_ps(ed, _mm256_sub_ps(a, b)); }
    for (int k = 0; k < 8; k++) {
        e0 = MP3D_MA(e0, _mm256_broadcast_ss(ee + k), _mm256_loadu_ps(g_mp3d_me[0][k]));
        e2 = MP3D_MA(e2, _mm256_broadcast_ss(ed + k), _mm256_loadu_ps(g_mp3d_me[1][k]));
    }
    /* interleave: even m = e0[0] e2[0] e0[1] .., then with the odd ones */
    #define MP3D_ZIP(lo, hi, a, b) do { const __m256 l_ = _mm256_unpacklo_ps(a, b), h_ = _mm256_unpackhi_ps(a, b); \
        lo = _mm256_permute2f128_ps(l_, h_, 0x20); hi = _mm256_permute2f128_ps(l_, h_, 0x31); } while (0)
    __m256 ev0, ev1, x0, x1, x2, x3;
    MP3D_ZIP(ev0, ev1, e0, e2); MP3D_ZIP(x0, x1, ev0, o0); MP3D_ZIP(x2, x3, ev1, o1);
    #undef MP3D_ZIP
    /* V[0..15] = X[16..31], V[16] = 0, V[17..47] = -X[31..1], V[48..63] = -X[0..15] */
    const __m256 sg = _mm256_set1_ps(-0.0f);
    x0 = _mm256_xor_ps(x0, sg); x1 = _mm256_xor_ps(x1, sg);
    _mm256_storeu_ps(V, x2); _mm256_storeu_ps(V + 8, x3);
    x2 = _mm256_xor_ps(x2, sg); x3 = _mm256_xor_ps(x3, sg);
    /* stored in the 8-value blocks the window reads, so its loads forward from these stores */
#ifdef __AVX2__
    const __m256i rr = _mm256_setr_epi32(0, 7, 6, 5, 4, 3, 2, 1);
#else
    const int rr = 0;
#endif
    const __m256 r3 = _mm256_permutevar8x32_ps(x3, rr), r2 = _mm256_permutevar8x32_ps(x2, rr);
    const __m256 r1 = _mm256_permutevar8x32_ps(x1, rr), r0 = _mm256_permutevar8x32_ps(x0, rr);
    _mm256_storeu_ps(V + 16, _mm256_blend_ps(r3, _mm256_setzero_ps(), 1)); _mm256_storeu_ps(V + 24, _mm256_blend_ps(r2, r3, 1));
    _mm256_storeu_ps(V + 32, _mm256_blend_ps(r1, r2, 1)); _mm256_storeu_ps(V + 40, _mm256_blend_ps(r0, r1, 1));
    _mm256_storeu_ps(V + 48, x0); _mm256_storeu_ps(V + 56, x1);
}

/* ---- bit reader (MSB first); callers keep 4+ zero bytes after the end ---- */
typedef struct { const uint8_t* p; int pos; int end; } mp3d_br;
static inline uint32_t mp3d_peek(const mp3d_br* b, int n) {
    const uint8_t* q = b->p + (b->pos >> 3);
    uint32_t w = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
    return (w << (b->pos & 7)) >> (32 - n);
}
static inline uint32_t mp3d_get(mp3d_br* b, int n) {
    if (!n) return 0;
    uint32_t v = mp3d_peek(b, n); b->pos += n; return v;
}

typedef struct {
    int part23, big_values, global_gain, sf_compress, wsf, block_type, mixed;
    int table[3], subgain[3], region0, region1, preflag, sf_scale, c1table;
} mp3d_gr;

static const uint8_t mp3d_slen1[16] = {0,0,0,0,3,1,1,1,2,2,2,3,3,3,4,4};
static const uint8_t mp3d_slen2[16] = {0,1,2,3,0,1,2,3,1,2,3,1,2,3,2,3};
static const uint8_t mp3d_pretab[22] = {0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,3,3,3,2,0};

/* Huffman-decode one granule/channel into is[576]; returns lines decoded (rest zero). */
static int mp3d_huffman(mp3d_br* b, const mp3d_gr* g, int part23_end, const uint16_t* sfbl, int* is) {
    int r1, r2;
    if (g->wsf) { r1 = 36; r2 = 576; }
    else {
        r1 = sfbl[g->region0 + 1];
        const int k = g->region0 + g->region1 + 2;
        r2 = k < 23 ? sfbl[k] : 576;
    }
    const int bv = g->big_values * 2;
    if (r1 > bv) r1 = bv;
    if (r2 > bv) r2 = bv;
    int i = 0;
    for (int reg = 0; reg < 3; reg++) {
        const int end = reg == 0 ? r1 : reg == 1 ? r2 : bv;
        const int t = g->table[reg];
        if (t == 0 || t == 4 || t == 14) { for (; i < end; i++) is[i] = 0; continue; }
        const int16_t* tab = mp3t_huff[t]; const int lb = mp3t_linbits[t]; const uint16_t* lut = g_mp3d_hlut[t];
        for (; i < end; i += 2) {
            /* one 57-bit window per pair: a code is at most 19 bits, linbits 2 x 13, signs 2 */
            uint64_t w; memcpy(&w, b->p + (b->pos >> 3), 8);
            w = __builtin_bswap64(w) << (b->pos & 7);
            int e = lut[w >> 55], n = e >> 8;
            if (!e) {
                int off = 0; uint64_t u = w; n = 0;
                for (;;) {
                    e = tab[off + (int)(u >> 60)];
                    if (e >= 0) break;
                    n += 4; u <<= 4; off -= e;
                }
                n += e >> 8;
            }
            w <<= n;
            int x = (e >> 4) & 15, y = e & 15;
            if (lb && x == 15) { x += (int)(w >> (64 - lb)); w <<= lb; n += lb; }
            { const int nz = x != 0, sg = -(int)(w >> 63) & -nz; x = (x ^ sg) - sg; w <<= nz; n += nz; }
            if (lb && y == 15) { y += (int)(w >> (64 - lb)); w <<= lb; n += lb; }
            { const int nz = y != 0, sg = -(int)(w >> 63) & -nz; y = (y ^ sg) - sg; n += nz; }
            b->pos += n;
            is[i] = x; is[i + 1] = y;
        }
    }
    /* count1 region: quadruples until the granule's bits run out */
    const int16_t* c1 = g->c1table ? mp3t_c1b : mp3t_c1a;
    while (i + 4 <= 576 && b->pos < part23_end) {
        const int start = b->pos;
        const int16_t* v = c1; int y = *v++;
        while (y < 0) { if (mp3d_get(b, 1)) v -= y; y = *v++; }
        int q[4] = { (y >> 3) & 1, (y >> 2) & 1, (y >> 1) & 1, y & 1 };
        for (int k = 0; k < 4; k++) if (q[k] && mp3d_get(b, 1)) q[k] = -q[k];
        if (b->pos > part23_end) { b->pos = start; break; }   /* overran: drop this quad */
        is[i] = q[0]; is[i + 1] = q[1]; is[i + 2] = q[2]; is[i + 3] = q[3]; i += 4;
    }
    const int n = i;
    for (; i < 576; i++) is[i] = 0;
    b->pos = part23_end;
    return n;
}

/* Decode one frame. pcm gets 1152 * channels interleaved samples.
 * Returns 1152 (samples per channel), 0 (not enough reservoir yet: pcm is silence),
 * or -1 (unsupported or broken frame). */
/* fpcm: samples as big-endian floats (full scale 1) instead, pcm unused */
static int mp3d_decode_to(mp3d_state* st, const uint8_t* f, int fsize, int16_t* pcm, uint32_t* fpcm, int* out_ch) {
    if (fsize < 4 || f[0] != 0xFF || (f[1] & 0xFE) != 0xFA) return -1;    /* MPEG-1 Layer III */
    const int prot = !(f[1] & 1);
    const int sri = (f[2] >> 2) & 3; if (sri == 3 || (f[2] >> 4) == 0 || (f[2] >> 4) == 15) return -1;
    const int mode = f[3] >> 6, mode_ext = (f[3] >> 4) & 3;
    const int nch = mode == 3 ? 1 : 2;
    const int ms = mode == 1 && (mode_ext & 2);
    if (mode == 1 && (mode_ext & 1)) return -1;                           /* intensity stereo: not here */
    const int si_len = nch == 1 ? 17 : 32;
    const int hdr = 4 + (prot ? 2 : 0);
    if (fsize < hdr + si_len) return -1;
    *out_ch = nch;

    mp3d_br b = { f + hdr, 0, si_len * 8 };
    uint8_t sibuf[40]; memcpy(sibuf, f + hdr, si_len); memset(sibuf + si_len, 0, 8); b.p = sibuf;
    const int mdb = (int)mp3d_get(&b, 9);
    mp3d_get(&b, nch == 1 ? 5 : 3);
    int scfsi[2][4];
    for (int c = 0; c < nch; c++) for (int k = 0; k < 4; k++) scfsi[c][k] = (int)mp3d_get(&b, 1);
    mp3d_gr gr[2][2];
    for (int g = 0; g < 2; g++) for (int c = 0; c < nch; c++) {
        mp3d_gr* x = &gr[g][c];
        x->part23 = (int)mp3d_get(&b, 12); x->big_values = (int)mp3d_get(&b, 9);
        x->global_gain = (int)mp3d_get(&b, 8); x->sf_compress = (int)mp3d_get(&b, 4);
        x->wsf = (int)mp3d_get(&b, 1);
        if (x->wsf) {
            x->block_type = (int)mp3d_get(&b, 2); x->mixed = (int)mp3d_get(&b, 1);
            x->table[0] = (int)mp3d_get(&b, 5); x->table[1] = (int)mp3d_get(&b, 5); x->table[2] = 0;
            for (int w = 0; w < 3; w++) x->subgain[w] = (int)mp3d_get(&b, 3);
            if (x->block_type == 0) return -1;
            x->region0 = (x->block_type == 2 && !x->mixed) ? 8 : 7; x->region1 = 36;
        } else {
            x->block_type = 0; x->mixed = 0;
            for (int r = 0; r < 3; r++) x->table[r] = (int)mp3d_get(&b, 5);
            x->subgain[0] = x->subgain[1] = x->subgain[2] = 0;
            x->region0 = (int)mp3d_get(&b, 4); x->region1 = (int)mp3d_get(&b, 3);
        }
        x->preflag = (int)mp3d_get(&b, 1); x->sf_scale = (int)mp3d_get(&b, 1); x->c1table = (int)mp3d_get(&b, 1);
        if (x->big_values > 288) return -1;
    }

    /* bit reservoir: this frame's main data goes after what earlier frames left */
    const int md_len = fsize - hdr - si_len;
    const int have = st->res_n;
    if (have + md_len + 8 > (int)sizeof st->res) {          /* keep the last 511 bytes */
        const int keep = have < 511 ? have : 511;
        memmove(st->res, st->res + have - keep, keep); st->res_n = keep;
    }
    const int prev = st->res_n;
    memcpy(st->res + st->res_n, f + hdr + si_len, md_len); st->res_n += md_len;
    memset(st->res + st->res_n, 0, 8);
    int ok = mdb <= prev;
    mp3d_br m = { st->res, (prev - mdb) * 8, st->res_n * 8 };

    const int srate_idx = sri;                                /* MPEG-1: 44.1, 48, 32 */
    const uint16_t* sfbl = mp3t_sfb_long[srate_idx];
    const uint16_t* sfbs3 = mp3t_sfb_short[srate_idx];       /* x3 */

    static const float SQ = 0.70710678118654752f;
    int16_t* out = pcm;
    int sf_l[2][22]; int sf_s[2][13][3];
    memset(sf_l, 0, sizeof sf_l); memset(sf_s, 0, sizeof sf_s);
    for (int g = 0; g < 2; g++) {
        float xr[2][576 + 8]; int nz[2] = {0, 0}; int sbu[2] = {0, 0};
        for (int c = 0; c < nch; c++) {
            const mp3d_gr* x = &gr[g][c];
            if (!ok) { memset(xr[c], 0, sizeof xr[c]); continue; }
            const int p23_end = m.pos + x->part23;
            if (p23_end > m.end) { ok = 0; memset(xr[c], 0, sizeof xr[c]); continue; }
            /* scalefactors */
            const int s1 = mp3d_slen1[x->sf_compress], s2 = mp3d_slen2[x->sf_compress];
            if (x->block_type == 2) {
                int sfb = 0;
                if (x->mixed) { for (; sfb < 8; sfb++) sf_l[c][sfb] = (int)mp3d_get(&m, s1); sfb = 3; }
                for (; sfb < 12; sfb++) {
                    const int sl = sfb < 6 ? s1 : s2;
                    for (int w = 0; w < 3; w++) sf_s[c][sfb][w] = (int)mp3d_get(&m, sl);
                }
                for (int w = 0; w < 3; w++) sf_s[c][12][w] = 0;
            } else {
                static const int lo[5] = {0, 6, 11, 16, 21};
                for (int k = 0; k < 4; k++) {
                    if (g == 1 && scfsi[c][k]) continue;          /* keep granule 0's */
                    const int sl = k < 2 ? s1 : s2;
                    for (int sfb = lo[k]; sfb < lo[k + 1]; sfb++) sf_l[c][sfb] = (int)mp3d_get(&m, sl);
                }
                sf_l[c][21] = 0;
            }
            int is[576];
            const int n = mp3d_huffman(&m, x, p23_end, sfbl, is);
            /* requantize */
            const int mult = x->sf_scale ? 2 : 1;                /* in quarter-power-of-two steps x2 */
            float* o = xr[c];
            int last = 0;
            for (int i = n; i > 0; i--) if (is[i - 1]) { last = i; break; }
            const float gain = g_mp3d_gain[x->global_gain];
            if (x->block_type != 2 || x->mixed) {
                const int lend = x->block_type == 2 ? 36 : 576;
                for (int sfb = 0, i = 0; sfb < 22 && i < lend; sfb++) {
                    const int e = sfbl[sfb + 1] < lend ? sfbl[sfb + 1] : lend;
                    const int sh = 2 * mult * (sf_l[c][sfb] + (x->preflag ? mp3d_pretab[sfb] : 0));
                    const float f2 = gain * (sh < 512 ? g_mp3d_pow2q[sh] : 0.0f);
                    const int e2 = e < n ? e : n;
                    for (; i < e2; i++) o[i] = g_mp3d_pow43[8207 + is[i]] * f2;
                    if (e2 < e) { memset(o + i, 0, (e - i) * sizeof(float)); i = e; }
                }
            }
            if (x->block_type == 2) {
                float tmp[576];
                const int sfb0 = x->mixed ? 3 : 0;
                for (int sfb = sfb0; sfb < 13; sfb++) {
                    const int start = sfbs3[sfb], width = (sfbs3[sfb + 1] - sfbs3[sfb]) / 3;
                    for (int w = 0; w < 3; w++) {
                        const int sh = 2 * mult * sf_s[c][sfb][w] + 8 * x->subgain[w];
                        const float f2 = gain * (sh < 512 ? g_mp3d_pow2q[sh] : 0.0f);
                        for (int j = 0; j < width; j++) {
                            tmp[start + 3 * j + w] = g_mp3d_pow43[8207 + is[start + w * width + j]] * f2;
                        }
                    }
                }
                const int from = x->mixed ? 36 : 0;
                memcpy(o + from, tmp + from, (576 - from) * sizeof(float));
                if (last) last = 576;                             /* reorder spreads lines */
            }
            nz[c] = last;
        }
        if (ms && nch == 2) {
            const int e = nz[0] > nz[1] ? nz[0] : nz[1];
            const __m256 sq = _mm256_set1_ps(SQ);
            for (int i = 0; i < e; i += 8) {            /* 576 lines, a multiple of 8; past e both are 0 */
                const __m256 a = _mm256_loadu_ps(xr[0] + i), d = _mm256_loadu_ps(xr[1] + i);
                _mm256_storeu_ps(xr[0] + i, _mm256_mul_ps(_mm256_add_ps(a, d), sq));
                _mm256_storeu_ps(xr[1] + i, _mm256_mul_ps(_mm256_sub_ps(a, d), sq));
            }
            nz[0] = nz[1] = e;
        }
        for (int c = 0; c < nch; c++) {
            const mp3d_gr* x = &gr[g][c];
            float* o = xr[c];
            int sbn = (nz[c] + 17) / 18;                          /* subbands with data */
            /* alias reduction */
            if (!(x->block_type == 2 && !x->mixed)) {
                const int sbl = x->block_type == 2 ? 2 : (sbn < 32 ? sbn + 1 : 32);
                const __m256 cs = _mm256_loadu_ps(g_mp3d_cs), ca = _mm256_loadu_ps(g_mp3d_ca);
                for (int sb = 1; sb < sbl; sb++) {
                    const __m256 a = mp3d_rev(_mm256_loadu_ps(o + 18 * sb - 8)), d = _mm256_loadu_ps(o + 18 * sb);
                    _mm256_storeu_ps(o + 18 * sb - 8, mp3d_rev(_mm256_sub_ps(_mm256_mul_ps(a, cs), _mm256_mul_ps(d, ca))));
                    _mm256_storeu_ps(o + 18 * sb, _mm256_add_ps(_mm256_mul_ps(d, cs), _mm256_mul_ps(a, ca)));
                }
                if (sbn < sbl) sbn = sbl;
            }
            /* IMDCT + overlap; output in place: o[18*sb + t] = time sample t of subband sb */
            const int sbr = sbn > st->ov_sb[c] ? sbn : st->ov_sb[c];
            int new_ov = 0;
            for (int sb = 0; sb < sbr; sb++) {
                float* X = o + 18 * sb; float* ov = st->overlap[c][sb];
                float z[36];
                const int bt = (x->block_type == 2 && x->mixed && sb < 2) ? 0 : x->block_type;
                if (sb >= sbn) { memset(z, 0, sizeof z); }
                else if (bt != 2) {
                    int kn = 18; while (kn > 0 && X[kn - 1] == 0.0f) kn--;
                    mp3d_imdct_long(X, kn, g_mp3d_win[bt], z);
                } else {
                    for (int i = 0; i < 36; i++) z[i] = 0;
                    for (int w = 0; w < 3; w++) {
                        float y[12] = {0};
                        for (int k = 0; k < 6; k++) {
                            const float xk = X[3 * k + w]; if (xk == 0.0f) continue;
                            for (int i = 0; i < 12; i++) y[i] += xk * g_mp3d_imdct12[k][i];
                        }
                        for (int i = 0; i < 12; i++) z[6 + 6 * w + i] += y[i] * g_mp3d_win12[i];
                    }
                }
                int nzo = 0;
                for (int i = 0; i < 18; i++) { X[i] = z[i] + ov[i]; ov[i] = z[18 + i]; nzo |= ov[i] != 0.0f; }
                if (nzo) new_ov = sb + 1;
                if (sb & 1) for (int i = 1; i < 18; i += 2) X[i] = -X[i];
            }
            for (int sb = sbr; sb < 32; sb++) memset(o + 18 * sb, 0, 18 * sizeof(float));
            st->ov_sb[c] = new_ov;
            sbu[c] = sbr;                                         /* subbands with output samples */
        }
        /* polyphase synthesis: 18 slots of 32 samples */
        float slot[2][24][32];
        for (int c = 0; c < nch; c++) mp3d_transpose(xr[c], slot[c]);
        for (int t = 0; t < 18; t++) {
            st->voff = (st->voff - 64) & 1023;
            const int vo = st->voff;
            for (int c = 0; c < nch; c++) {
                mp3d_matrix(slot[c][t], sbu[c], st->v[c] + vo);
                float acc[32];
                const float* vb = st->v[c];
                for (int j = 0; j < 32; j += 16) {
                    __m256 a0 = _mm256_setzero_ps(), a1 = a0;
                    for (int i = 0; i < 8; i++) {
                        const float* v1 = vb + ((vo + 128 * i) & 1023) + j;
                        const float* v2 = vb + ((vo + 128 * i + 64) & 1023) + 32 + j;
                        const float* d1 = g_mp3d_D + 64 * i + j;
                        a0 = MP3D_MA(a0, _mm256_loadu_ps(v1), _mm256_loadu_ps(d1));
                        a1 = MP3D_MA(a1, _mm256_loadu_ps(v1 + 8), _mm256_loadu_ps(d1 + 8));
                        a0 = MP3D_MA(a0, _mm256_loadu_ps(v2), _mm256_loadu_ps(d1 + 32));
                        a1 = MP3D_MA(a1, _mm256_loadu_ps(v2 + 8), _mm256_loadu_ps(d1 + 40));
                    }
                    _mm256_storeu_ps(acc + j, a0); _mm256_storeu_ps(acc + j + 8, a1);
                }
                if (fpcm) {
                    uint32_t* fo = fpcm + (g * 576 + t * 32) * nch + c;
                    for (int j = 0; j < 32; j++) { uint32_t w; memcpy(&w, &acc[j], 4); fo[j * nch] = __builtin_bswap32(w); }
                    continue;
                }
                int16_t* po = out + (g * 576 + t * 32) * nch + c;
                int16_t q16[32];
                const __m256 sc = _mm256_set1_ps(32768.0f), hi = _mm256_set1_ps(40000.0f), lo = _mm256_set1_ps(-40000.0f);
                for (int j = 0; j < 32; j += 16) {   /* round to nearest even, saturate */
                    __m256i a = _mm256_cvtps_epi32(_mm256_max_ps(_mm256_min_ps(_mm256_mul_ps(_mm256_loadu_ps(acc + j), sc), hi), lo));
                    __m256i b = _mm256_cvtps_epi32(_mm256_max_ps(_mm256_min_ps(_mm256_mul_ps(_mm256_loadu_ps(acc + j + 8), sc), hi), lo));
                    __m256i pk = _mm256_permute4x64_epi64(_mm256_packs_epi32(a, b), 0xD8);
                    _mm256_storeu_si256((__m256i*)(q16 + j), pk);
                }
                if (nch == 1) memcpy(po, q16, sizeof q16);
                else for (int j = 0; j < 32; j++) po[j * 2] = q16[j];
            }
        }
    }
    /* keep the reservoir bounded */
    if (st->res_n > 2048) {
        const int keep = 511 < st->res_n ? 511 : st->res_n;
        memmove(st->res, st->res + st->res_n - keep, keep); st->res_n = keep;
    }
    return ok ? 1152 : 0;
}
static inline int mp3d_decode(mp3d_state* st, const uint8_t* f, int fsize, int16_t* pcm, int* out_ch) { return mp3d_decode_to(st, f, fsize, pcm, 0, out_ch); }

#endif /* MP3_DEC_H */
