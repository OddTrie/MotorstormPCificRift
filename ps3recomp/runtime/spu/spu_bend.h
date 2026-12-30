/* 8-wide AVX2 ops and the driver for the batched vertex bend loop that
 * installer/common/gen-bend-batch.py generates (jobmod_48b4ef089938 4560).
 *
 * Every value is one 32-bit SPU lane of 8 vertices. The float ops are the x86 ops
 * spu_helpers.h uses under MXCSR = RZ+FTZ+DAZ (asm, so nothing is folded under
 * round-to-nearest). Those are exact while results stay below FLT_MAX; `hi`
 * collects the largest magnitude seen, and a batch that reached it is thrown away
 * and done again in the exact form, which gives each such op to spu_helpers.h (the
 * game leaves stale memory, 7FF50000, in the unused joints of some objects). The _z forms skip the -0 -> +0 step where the
 * generator found that nothing downstream can see the sign of a zero.
 *
 * SPU_BEND_BATCH=0 turns it off. =2 (diagnostic) also runs the lifted loop on
 * every vertex and compares the bytes. */
#ifndef SPU_BEND_H
#define SPU_BEND_H
#include "spu_helpers.h"
#include "spu_njob.h"
extern spu_nat g_nat_bendm;
#if defined(__AVX2__) && defined(__FMA__) && defined(SPU_X86_NATIVE_RZ) && !defined(SPU_XR_LEGACY) && !defined(SPU_SCALAR_HELPERS)
#define SPU_BEND_OK 1
#include <immintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define BEND_I static inline __attribute__((always_inline))
#define B8(x) _mm256_set1_epi32((int)(x))
#define BEND_PS(v) _mm256_castsi256_ps(v)
#define BEND_SI(v) _mm256_castps_si256(v)

BEND_I u128 bend_c(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    u128 r; r._u32[0] = a; r._u32[1] = b; r._u32[2] = c; r._u32[3] = d; return r;
}
BEND_I u128 bend_s(uint32_t a) { return bend_c(a, a, a, a); }

typedef struct { __m256i m; int exact; } bend_acc;   /* exact: a compile-time constant of the batch */
BEND_I void bend_hi(bend_acc* hi, __m256 r) {
    hi->m = _mm256_max_epu32(hi->m, _mm256_and_si256(BEND_SI(r), B8(0x7FFFFFFF)));
}
BEND_I int bend_ok(__m256i hi) {   /* every lane < 0x7F7FFFFF (positive, so a signed compare) */
    return _mm256_movemask_epi8(_mm256_cmpgt_epi32(hi, B8(0x7F7FFFFE))) == 0;
}
BEND_I __m256 bend_xadd(__m256 a, __m256 b) { __m256 r; __asm__("vaddps %2, %1, %0" : "=x"(r) : "x"(a), "x"(b)); return r; }
BEND_I __m256 bend_xsub(__m256 a, __m256 b) { __m256 r; __asm__("vsubps %2, %1, %0" : "=x"(r) : "x"(a), "x"(b)); return r; }
BEND_I __m256 bend_xmul(__m256 a, __m256 b) { __m256 r; __asm__("vmulps %2, %1, %0" : "=x"(r) : "x"(a), "x"(b)); return r; }
BEND_I __m256 bend_xmadd(__m256 a, __m256 b, __m256 c) { __asm__("vfmadd231ps %2, %1, %0" : "+x"(c) : "x"(a), "x"(b)); return c; }
BEND_I __m256 bend_xnmadd(__m256 a, __m256 b, __m256 c) { __asm__("vfnmadd231ps %2, %1, %0" : "+x"(c) : "x"(a), "x"(b)); return c; }
/* One op by the lane-exact helpers: 0 fa, 1 fs, 2 fm, 3 fma, 4 fnms. */
static __attribute__((noinline)) __m256i bend_slow(int op, __m256i a, __m256i b, __m256i c) {
    u128 x[2], y[2], z[2], r[2];
    memcpy(x, &a, 32); memcpy(y, &b, 32); memcpy(z, &c, 32);
    for (int i = 0; i < 2; i++)
        r[i] = op == 0 ? spu_fa(x[i], y[i]) : op == 1 ? spu_fs(x[i], y[i]) : op == 2 ? spu_fm(x[i], y[i]) :
               op == 3 ? spu_fma(x[i], y[i], z[i]) : spu_fnms(x[i], y[i], z[i]);
    __m256i v; memcpy(&v, r, 32); return v;
}
#define BEND_DONE(hi, r, op, a, b, c) \
    if ((hi)->exact) { if (__builtin_expect(!bend_ok(_mm256_and_si256(BEND_SI(r), B8(0x7FFFFFFF))), 0)) return bend_slow(op, a, b, c); } \
    else bend_hi(hi, r); \
    return BEND_SI(r);
BEND_I __m256i bend_pz(__m256 v) { return BEND_SI(bend_xadd(v, _mm256_setzero_ps())); }
#define BEND_OP2(name, op, id) \
    BEND_I __m256i bend_##name##_z(bend_acc* hi, __m256i a, __m256i b) { const __m256 r = op(BEND_PS(a), BEND_PS(b)); BEND_DONE(hi, r, id, a, b, b) } \
    BEND_I __m256i bend_##name(bend_acc* hi, __m256i a, __m256i b) { return bend_pz(BEND_PS(bend_##name##_z(hi, a, b))); }
#define BEND_OP3(name, op, id) \
    BEND_I __m256i bend_##name##_z(bend_acc* hi, __m256i a, __m256i b, __m256i c) { const __m256 r = op(BEND_PS(a), BEND_PS(b), BEND_PS(c)); BEND_DONE(hi, r, id, a, b, c) } \
    BEND_I __m256i bend_##name(bend_acc* hi, __m256i a, __m256i b, __m256i c) { return bend_pz(BEND_PS(bend_##name##_z(hi, a, b, c))); }
BEND_OP2(fa, bend_xadd, 0)
BEND_OP2(fs, bend_xsub, 1)
BEND_OP2(fm, bend_xmul, 2)
BEND_OP3(fma, bend_xmadd, 3)      /* a*b + c */
BEND_OP3(fnms, bend_xnmadd, 4)    /* c - a*b */

BEND_I __m256i bend_and(__m256i a, __m256i b) { return _mm256_and_si256(a, b); }
BEND_I __m256i bend_xor(__m256i a, __m256i b) { return _mm256_xor_si256(a, b); }
BEND_I __m256i bend_add(__m256i a, __m256i b) { return _mm256_add_epi32(a, b); }
BEND_I __m256i bend_shl(__m256i a, int n) { return _mm256_slli_epi32(a, n); }
BEND_I __m256i bend_ceq(__m256i a, __m256i b) { return _mm256_cmpeq_epi32(a, b); }
BEND_I __m256i bend_rotl2(__m256i a, __m256i b, int n) { return _mm256_or_si256(_mm256_slli_epi32(a, n), _mm256_srli_epi32(b, 32 - n)); }
/* selb: b where the mask is set. blend: the mask is a compare result. */
BEND_I __m256i bend_sel(__m256i a, __m256i b, __m256i m) { return _mm256_or_si256(_mm256_andnot_si256(m, a), _mm256_and_si256(b, m)); }
BEND_I __m256i bend_blend(__m256i a, __m256i b, __m256i m) { return BEND_SI(_mm256_blendv_ps(BEND_PS(a), BEND_PS(b), BEND_PS(m))); }
/* fcgt: finite operands (DAZ makes a denormal a zero, as on the SPU), or any operands. */
BEND_I __m256i bend_key(__m256i x) {
    const __m256i neg = _mm256_srai_epi32(x, 31);
    const __m256i den = _mm256_cmpeq_epi32(_mm256_and_si256(x, B8(0x7F800000)), _mm256_setzero_si256());
    return _mm256_sub_epi32(_mm256_xor_si256(_mm256_andnot_si256(den, _mm256_and_si256(x, B8(0x7FFFFFFF))), neg), neg);
}
BEND_I __m256i bend_cgtkey(__m256i a, __m256i b) { return _mm256_cmpgt_epi32(bend_key(a), bend_key(b)); }
BEND_I __m256i bend_cgt(const bend_acc* hi, __m256i a, __m256i b) {
    return hi->exact ? bend_cgtkey(a, b) : BEND_SI(_mm256_cmp_ps(BEND_PS(a), BEND_PS(b), _CMP_GT_OQ));
}
/* csflt 155: truncated by MXCSR RZ. cflts 173: |x| >= 2^31 saturates (exact form) or drops the batch. */
BEND_I __m256i bend_i2f(__m256i a) { __m256 r; __asm__("vcvtdq2ps %1, %0" : "=x"(r) : "x"(a)); return BEND_SI(r); }
BEND_I __m256i bend_f2i(bend_acc* hi, __m256i a) {
    if (hi->exact) {   /* out of range is 80000000 on x86: right for negatives, inverted for positives */
        __m256i r; __asm__("vcvttps2dq %1, %0" : "=x"(r) : "x"(a)); return _mm256_xor_si256(r, _mm256_cmpgt_epi32(a, B8(0x4EFFFFFF)));
    }
    hi->m = _mm256_max_epu32(hi->m, _mm256_srli_epi32(_mm256_cmpgt_epi32(_mm256_and_si256(a, B8(0x7FFFFFFF)), B8(0x4EFFFFFF)), 1));
    __m256i r; __asm__("vcvttps2dq %1, %0" : "=x"(r) : "x"(a)); return r;
}

/* fi, frest, frsqest: the integer forms of spu_helpers.h, 8 lanes at a time. */
BEND_I __m256i bend_fi(__m256i a, __m256i est) {
    const __m256i y = _mm256_and_si256(a, B8(0x7FFFF)), exp = _mm256_and_si256(_mm256_srli_epi32(est, 23), B8(0xFF));
    const __m256i b19 = _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(est, 10), B8(0x1FFF)), 19);
    const __m256i sy = _mm256_mullo_epi32(_mm256_and_si256(est, B8(0x3FF)), y);
    const __m256i big = _mm256_cmpeq_epi32(_mm256_max_epu32(b19, sy), b19), d = _mm256_sub_epi32(b19, sy);
    const __m256i frac = _mm256_and_si256(_mm256_blendv_epi8(_mm256_srli_epi32(d, 8), _mm256_srli_epi32(d, 9), big), B8(0x7FFFFF));
    const __m256i e2 = _mm256_sub_epi32(exp, _mm256_andnot_si256(big, B8(1)));
    const __m256i r = _mm256_or_si256(_mm256_or_si256(_mm256_and_si256(est, B8(0x80000000u)), _mm256_slli_epi32(e2, 23)), frac);
    const __m256i zero = _mm256_or_si256(_mm256_cmpeq_epi32(exp, _mm256_setzero_si256()), _mm256_cmpeq_epi32(e2, _mm256_setzero_si256()));
    return _mm256_andnot_si256(zero, r);
}
#define BEND_ROW(t, k, i) BEND_PS(_mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i*)((t) + 8 * (k))), i))
BEND_I __m256 bend_lut4(const uint32_t* t, __m256i i) {
    const __m256 b3 = BEND_PS(_mm256_slli_epi32(i, 28)), b4 = BEND_PS(_mm256_slli_epi32(i, 27));
    return _mm256_blendv_ps(_mm256_blendv_ps(BEND_ROW(t, 0, i), BEND_ROW(t, 1, i), b3),
                            _mm256_blendv_ps(BEND_ROW(t, 2, i), BEND_ROW(t, 3, i), b3), b4);
}
BEND_I __m256i bend_frest(__m256i x) {
    const __m256i exp = _mm256_and_si256(_mm256_srli_epi32(x, 23), B8(0xFF));
    const __m256i frac = _mm256_and_si256(BEND_SI(bend_lut4(spu_frest_fraction_lut, _mm256_and_si256(_mm256_srli_epi32(x, 18), B8(0x1F)))), B8(0x7FFFFF));
    __m256i e = _mm256_andnot_si256(_mm256_cmpgt_epi32(exp, B8(252)), _mm256_sub_epi32(B8(253), exp));
    e = _mm256_blendv_epi8(e, B8(255), _mm256_cmpeq_epi32(exp, _mm256_setzero_si256()));
    return _mm256_or_si256(_mm256_or_si256(_mm256_and_si256(x, B8(0x80000000u)), _mm256_slli_epi32(e, 23)), frac);
}
BEND_I __m256i bend_frsqest(__m256i x) {
    const __m256i exp = _mm256_and_si256(_mm256_srli_epi32(x, 23), B8(0xFF)), i = _mm256_and_si256(_mm256_srli_epi32(x, 18), B8(0x3F));
    const __m256 f = _mm256_blendv_ps(bend_lut4(spu_frsqest_fraction_lut, i), bend_lut4(spu_frsqest_fraction_lut + 32, i), BEND_PS(_mm256_slli_epi32(i, 26)));
    __m256i e = _mm256_sub_epi32(B8(190), _mm256_srli_epi32(_mm256_add_epi32(exp, B8(1)), 1));
    e = _mm256_blendv_epi8(e, B8(255), _mm256_cmpeq_epi32(exp, _mm256_setzero_si256()));
    return _mm256_or_si256(_mm256_slli_epi32(e, 23), _mm256_and_si256(BEND_SI(f), B8(0x7FFFFF)));
}

/* Local store, one word per vertex. lda: vertex i at base + 16 * i (a lane past n repeats the last). */
BEND_I uint32_t bend_w(const spu_context* ctx, uint32_t a) { uint32_t v; memcpy(&v, ctx->ls + (a & 0x3FFFCu), 4); return __builtin_bswap32(v); }
BEND_I __m256i bend_lda(const spu_context* ctx, uint32_t base, int lane, int n) {
    uint32_t t[8];
    for (int i = 0; i < 8; i++) t[i] = bend_w(ctx, base + 16u * (uint32_t)(i < n ? i : n - 1) + 4u * (uint32_t)lane);
    return _mm256_loadu_si256((const __m256i*)t);
}
BEND_I __m256i bend_ldv(const spu_context* ctx, __m256i at, uint32_t off, int lane) {
    uint32_t t[8]; _mm256_storeu_si256((__m256i*)t, at);
    for (int i = 0; i < 8; i++) t[i] = bend_w(ctx, t[i] + off + 4u * (uint32_t)lane);
    return _mm256_loadu_si256((const __m256i*)t);
}
BEND_I void bend_st(spu_context* ctx, uint32_t base, int n, __m256i a, __m256i b, __m256i c, __m256i d) {
    uint32_t t[4][8];
    _mm256_storeu_si256((__m256i*)t[0], a); _mm256_storeu_si256((__m256i*)t[1], b);
    _mm256_storeu_si256((__m256i*)t[2], c); _mm256_storeu_si256((__m256i*)t[3], d);
    for (int i = 0; i < n; i++) spu_ls_write128(ctx, base + 16u * (uint32_t)i, bend_c(t[0][i], t[1][i], t[2][i], t[3][i]));
}

/* [a, a+an) and [b, b+bn) do not touch */
BEND_I int bend_apart(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) { return a + an <= b || b + bn <= a; }
BEND_I int bend_eq(u128 a, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    return a._u32[0] == w0 && a._u32[1] == w1 && a._u32[2] == w2 && a._u32[3] == w3;
}
/* The conditions the generator assumed; they hold for a whole call of 4560. */
static __attribute__((noinline)) int bend_can(const spu_context* ctx) {
    const u128* g = ctx->gpr;
    const uint32_t sp = g[1]._u32[0], in = g[80]._u32[0], out = g[81]._u32[0], joints = g[87]._u32[0];
    const uint32_t n = g[86]._u32[0] - g[82]._u32[0];
    if (!SPU__X8_RZ_ACTIVE() || n - 1u > 0x3FFFu || joints - 1u > 0x1FFFu || ((sp | in | out) & 15u)) return 0;
    if (sp > 0x3FF00u || in > 0x40000u - 16u * n || out > 0x40000u - 16u * n || g[91]._u32[0] != sp + 0x60u) return 0;
    if (!bend_eq(g[92], 0x10111213u, 0x14151617u, 0x00010203u, 0x1C1D1E1Fu) || !bend_eq(g[93], 0x00010203u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu) ||
        !bend_eq(g[94], 0x10111213u, 0x00010203u, 0x18191A1Bu, 0x1C1D1E1Fu) ||
        !bend_eq(spu_ls_read128(ctx, 0x4EC0), 0x00010203u, 0x04050607u, 0x08090A0Bu, 0x10111213u)) return 0;
    const uint32_t table = spu_ls_read128(ctx, sp + 0x40u)._u32[0], chain = spu_ls_read128(ctx, sp + 0x30u)._u32[0];
    const uint32_t desc = spu_ls_read128(ctx, sp + 0x20u)._u32[0];
    if ((table & 15u) || table > 0x40000u || chain > 0x40000u - 32u * joints - 32u || desc > 0x3FFE0u) return 0;
    uint32_t top = 0;   /* highest table entry the vertices use */
    for (uint32_t i = 0; i < n; i++) { const uint32_t t = ctx->ls[in + 16u * i + 11u]; if (t > top) top = t; }
    if (table + 32u * top + 32u > 0x40000u) return 0;
    const uint32_t on = 16u * n;
    return (in == out || bend_apart(out, on, in, on)) && bend_apart(out, on, table, 32u * top + 32u) &&
           bend_apart(out, on, chain & ~15u, 32u * joints + 48u) && bend_apart(out, on, sp, 0x70u) &&
           bend_apart(out, on, desc & ~15u, 48u) && bend_apart(out, on, 0x4EC0u, 16u);
}
#define BEND_COUNT(v, n) __atomic_add_fetch(&(v), (n), __ATOMIC_RELAXED)
/* bend_run(ctx, &state): called before each vertex of the lifted loop. Does the rest
 * of the vertices in batches and returns 1 when none are left (the loop then goes
 * straight to its exit). The scratch registers of the last vertex are not written:
 * after 4560 the module reads only registers that 4654 restores.
 * state: vertices the lifted loop still has to do before the next try. */
typedef struct { int left, n, exact; uint32_t at; uint8_t want[128]; } bend_state;
static int bend_run(spu_context* ctx, bend_state* s);
/* The job's main: moves the vertices of an object (4-byte position, joint, two weights each) and turns
 * their normals along a chain of joints. t: joints' data, vertices, normals, chain, count. */
static int bend_main(spu_context* ctx) {
    const uint32_t t = ctx->gpr[3]._u32[0], sp = ctx->gpr[1]._u32[0] - 352, head = bend_w(ctx, t), box = bend_w(ctx, t + 8), n = bend_w(ctx, t + 0x6C), joints = bend_w(ctx, t + 0x2C) >> 13, out = bend_w(ctx, t + 0x20);
    if (!n) return 1;
    if (!joints) {      /* only makes the normals one long */
        for (uint32_t i = 0; i < n; i++) {
            const u128 v = spu_ls_read128(ctx, out + 16 * i), y = bend_s(v._u32[1]), z = bend_s(v._u32[2]), d = bend_s(spu_fma(z, z, spu_fma(y, y, spu_fm(v, v)))._u32[0]), e = spu_fi(d, spu_frsqest(d));
            const u128 r = spu_fm(v, spu_fma(spu_fnms(e, spu_fm(e, d), bend_s(0x3F800001u)), spu_fm(e, bend_s(0x3F000000u)), e)); spu_ls_write128(ctx, out + 16 * i, bend_c(r._u32[0], r._u32[1], r._u32[2], v._u32[3]));
        }
        return 1;
    }
    const u128 a = spu_ls_read128(ctx, head), b = spu_ls_read128(ctx, box + 16); u128* g = ctx->gpr; const u128 r1 = g[1]; g[1] = bend_s(sp);
    spu_ls_write128(ctx, sp + 0x20, bend_s(head)); spu_ls_write128(ctx, sp + 0x30, bend_s(bend_w(ctx, t + 0x28))); spu_ls_write128(ctx, sp + 0x40, bend_s(bend_w(ctx, t + 0x10))); spu_ls_write128(ctx, sp + 0x50, bend_s(box));
    g[80] = bend_s(bend_w(ctx, t + 0x18)); g[81] = bend_s(out); g[82] = bend_s(0); g[83] = bend_s(0x3B808080u); g[84] = bend_c(b._u32[2], b._u32[3], b._u32[0], b._u32[1]); g[85] = bend_c(a._u32[2], a._u32[3], a._u32[0], a._u32[1]);
    g[86] = bend_s(n); g[87] = bend_s(joints); g[88] = b; g[89] = a; g[90] = bend_s(0x3F800000u); g[91] = bend_s(sp + 0x60);
    g[92] = bend_c(0x10111213u, 0x14151617u, 0x00010203u, 0x1C1D1E1Fu); g[93] = bend_c(0x00010203u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu); g[94] = bend_c(0x10111213u, 0x00010203u, 0x18191A1Bu, 0x1C1D1E1Fu);
    bend_state s = {0}; const int ok = bend_can(ctx) && bend_run(ctx, &s); g[1] = r1; return ok;
}
/* bend_run writes nothing when it is off or cannot: the translated main then does the job */
#define SPU_BEND_DRIVER(batch) \
static __attribute__((noinline)) int bend_run(spu_context* ctx, bend_state* s) { \
    static int s_on = -1; \
    static unsigned long long s_batch, s_drop, s_refuse, s_bad; \
    if (s_on < 0) { const char* e = getenv("SPU_BEND_BATCH"); s_on = e && *e ? atoi(e) : 1; } \
    if (s->n) {   /* =2: the lifted loop has done the same vertices now */ \
        if (memcmp(ctx->ls + s->at, s->want, 16u * (unsigned)s->n) && BEND_COUNT(s_bad, 1) <= 20) \
            fprintf(stderr, "[bend] MISMATCH out=%05X n=%d\n", s->at, s->n); \
        s->n = 0; \
    } \
    if (!s_on) { s->left = 0x7FFFFFFF; return 0; } \
    if (!bend_can(ctx)) { s->left = 0x7FFFFFFF; if (s_on == 2) BEND_COUNT(s_refuse, 1); return 0; } \
    for (;;) { \
        const int rest = (int)(ctx->gpr[86]._u32[0] - ctx->gpr[82]._u32[0]) - (s_on == 2), k = rest < 8 ? rest : 8; \
        if (k < 1) { s->left = 0x7FFFFFFF; return s_on != 2; } \
        if (s_on == 2) { \
            uint8_t old[128]; s->at = ctx->gpr[81]._u32[0]; memcpy(old, ctx->ls + s->at, 16u * (unsigned)k); \
            const int ok = (!s->exact && batch(ctx, k)) || (s->exact = 1, BEND_COUNT(s_drop, 1), batch##_exact(ctx, k)); \
            memcpy(s->want, ctx->ls + s->at, sizeof s->want); memcpy(ctx->ls + s->at, old, 16u * (unsigned)k); \
            s->n = ok ? k : 0; s->left = k; \
            const unsigned long long b = BEND_COUNT(s_batch, 1); \
            if (!(b & 0x3FFF)) fprintf(stderr, "[bend] %llu batches, %llu in the exact form, %llu calls refused, %llu MISMATCHED\n", b, s_drop, s_refuse, s_bad); \
            return 0; \
        } \
        if (s->exact || !batch(ctx, k)) { s->exact = 1; batch##_exact(ctx, k); } \
        ctx->gpr[80] = spu_ai(ctx->gpr[80], 16 * k); ctx->gpr[81] = spu_ai(ctx->gpr[81], 16 * k); ctx->gpr[82] = spu_ai(ctx->gpr[82], k); \
    } \
}
#define SPU_BEND_MAIN(ctx, self) SPU_NCTX(ctx, g_nat_bendm, bend_main, self)
#define SPU_BEND_STEP(ctx, s) (((s).left <= 0 && bend_run(ctx, &(s))) || ((s).left--, 0))
#else
#define SPU_BEND_OK 0
#define SPU_BEND_MAIN(ctx, self) ((void)0)
#endif
#endif
