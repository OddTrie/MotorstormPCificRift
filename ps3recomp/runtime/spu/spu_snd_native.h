/* Host versions of hot FMOD DSP loops in MotorStorm's sound SPU code (SND_NATIVE).
 *
 * Why: FMOD's biquad loop (fmod_dsp_A, inner loop at 0x38998) runs its filter
 * math on whole quadwords where some lanes hold SPU extended-range values
 * (biased exponent 255, inf/NaN to x86). Every multiply-add then misses the
 * single-precision fast path and takes the per-lane fix (spu__xr_fix): about
 * 2.4 million fixes a second in a race (SPU_FIXDIAG=1).
 *
 * How: the loop keeps its float registers as doubles. Each SPU single (extended
 * range included) is exact in double; a product of two is exact; the sum is
 * taken under the SPU's MXCSR (round toward zero), then truncated to 24 bits,
 * saturated above the SPU maximum and flushed below 2^-126 to +0. Truncating a
 * round-toward-zero double result again is the truncation of the exact value,
 * so every lane, normal or extended, gets the SPU's own result (the same math
 * as spu__xe_fix). Integer, shuffle and local-store ops are the lifted ones, in
 * the same order, so the loop leaves registers and local store exactly as the
 * lifted code does.
 *
 * SND_NATIVE: 0 (default; measured no faster) = off, 1 = use it when an input lane is extended-range (where
 * the fix path costs most), 3 = always, 4 = as 1 with call counts, 5 = timing, 2 = verify (run the lifted
 * reference on a copy and compare every register and the touched local store;
 * mismatches are logged). Needs MXCSR in the SPU's RZ mode
 * (g_spu_native_rz_active); otherwise the lifted loop runs. */
#ifndef SPU_SND_NATIVE_H
#define SPU_SND_NATIVE_H

#if defined(SPU_X86_NATIVE_RZ) && defined(__AVX2__) && !defined(SPU_XR_FIX_SCALAR)
#include <stdio.h>
#include <stdlib.h>
#define SPU_SND_NATIVE_OK 1

static inline int snd_native_mode(void) {
    static int m = -1;
    if (m < 0) { const char* e = getenv("SND_NATIVE"); m = (e && *e) ? atoi(e) : 0; }
    return m;
}

/* SPU single bits <-> exact doubles */
static inline __m256d snd_w(u128 v) { return spu__xe_wide(spu__x8_ld(v)); }
static inline u128 snd_p(__m256d d) { return spu__x8_st(spu__xe_pack(d)); }
static inline __m256d snd_canon(__m256d s) {
    const __m256d absm = _mm256_castsi256_pd(_mm256_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
    const __m256d smax = _mm256_set1_pd(16777215.0 * 40564819207303340847894502572032.0); /* (2^24-1)*2^105 */
    __m256d t = _mm256_and_pd(s, _mm256_castsi256_pd(_mm256_set1_epi64x(~0x1FFFFFFFll)));
    const __m256d a = _mm256_and_pd(t, absm);
    t = _mm256_blendv_pd(t, _mm256_or_pd(_mm256_andnot_pd(absm, t), smax), _mm256_cmp_pd(a, smax, _CMP_GT_OQ));
    return _mm256_andnot_pd(_mm256_cmp_pd(a, _mm256_set1_pd(0x1p-126), _CMP_LT_OQ), t);
}
/* spu_fma(a, b, c) = a*b + c on exact doubles */
static inline __m256d snd_fma(__m256d a, __m256d b, __m256d c) {
    return snd_canon(_mm256_add_pd(_mm256_mul_pd(a, b), c));
}

/* ---- fmod_dsp_A 0x38998..0x38A44 (biquad cascade inner loop) ----
 * Returns 0: loop done, continue at 0x38A48; 1: event pending at the loop head
 * (registers written back), leave through 0x38998; 2: not taken, run the lifted loop. */
#define SND_A_REGS(X) X(76) X(43) X(13) X(41) X(69) X(6) X(9) X(36) X(20) X(12) X(73) X(68) X(42) X(37) \
                      X(10) X(17) X(14) X(35) X(3) X(7) X(16) X(79) X(2) X(78) X(77) X(71) X(70)
#define SND_A_FREGS(X) X(40) X(34) X(5) X(74) X(15) X(19) X(75) X(18)

/* the lifted loop body, verbatim (reference for SND_NATIVE=2) */
static inline int snd_fmodA_38998_ref(spu_context* ctx) {
    for (;;) {
        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) return 1;
        ctx->gpr[76] = spu_il(4);
        ctx->gpr[43] = spu_ls_read128(ctx, ctx->gpr[17]._u32[0] + 0x0);
        ctx->gpr[13] = spu_ai(ctx->gpr[16], 4);
        ctx->gpr[41] = spu_ls_read128(ctx, ctx->gpr[16]._u32[0] + 0x0);
        ctx->gpr[69] = spu_il(8);
        ctx->gpr[6] = spu_cwd(ctx->gpr[17], 0);
        ctx->gpr[9] = spu_ai(ctx->gpr[16], 8);
        ctx->gpr[36] = spu_cwd(ctx->gpr[16], 0);
        ctx->gpr[20] = spu_ai(ctx->gpr[20], 4);
        ctx->gpr[12] = spu_cwd(ctx->gpr[16], 4);
        ctx->gpr[73] = spu_cwd(ctx->gpr[16], 8);
        ctx->gpr[68] = spu_cgt(ctx->gpr[23], ctx->gpr[20]);
        ctx->gpr[42] = spu_rotqby(ctx->gpr[43], ctx->gpr[17]);
        ctx->gpr[37] = spu_rotqby(ctx->gpr[41], ctx->gpr[16]);
        ctx->gpr[40] = spu_fma(ctx->gpr[22], ctx->gpr[18], ctx->gpr[42]);
        ctx->gpr[34] = spu_fma(ctx->gpr[21], ctx->gpr[19], ctx->gpr[40]);
        ctx->gpr[5] = spu_fma(ctx->gpr[22], ctx->gpr[34], ctx->gpr[37]);
        ctx->gpr[10] = spu_shufb(ctx->gpr[34], ctx->gpr[43], ctx->gpr[6]);
        spu_ls_write128(ctx, ctx->gpr[17]._u32[0] + 0x0, ctx->gpr[10]);
        ctx->gpr[17] = spu_ai(ctx->gpr[17], 16);
        ctx->gpr[14] = spu_ls_read128(ctx, ctx->gpr[16]._u32[0] + ctx->gpr[76]._u32[0]);
        ctx->gpr[74] = spu_fma(ctx->gpr[21], ctx->gpr[18], ctx->gpr[5]);
        ctx->gpr[35] = spu_ls_read128(ctx, ctx->gpr[16]._u32[0] + 0x0);
        ctx->gpr[3] = spu_rotqby(ctx->gpr[14], ctx->gpr[13]);
        ctx->gpr[7] = spu_shufb(ctx->gpr[74], ctx->gpr[35], ctx->gpr[36]);
        ctx->gpr[15] = spu_fma(ctx->gpr[22], ctx->gpr[74], ctx->gpr[3]);
        spu_ls_write128(ctx, ctx->gpr[16]._u32[0] + 0x0, ctx->gpr[7]);
        ctx->gpr[79] = spu_ls_read128(ctx, ctx->gpr[16]._u32[0] + ctx->gpr[69]._u32[0]);
        ctx->gpr[2] = spu_ls_read128(ctx, ctx->gpr[16]._u32[0] + ctx->gpr[76]._u32[0]);
        ctx->gpr[19] = spu_fma(ctx->gpr[21], ctx->gpr[34], ctx->gpr[15]);
        ctx->gpr[78] = spu_rotqby(ctx->gpr[79], ctx->gpr[9]);
        ctx->gpr[75] = spu_fma(ctx->gpr[22], ctx->gpr[19], ctx->gpr[78]);
        ctx->gpr[77] = spu_shufb(ctx->gpr[19], ctx->gpr[2], ctx->gpr[12]);
        spu_ls_write128(ctx, ctx->gpr[16]._u32[0] + ctx->gpr[76]._u32[0], ctx->gpr[77]);
        ctx->gpr[71] = spu_ls_read128(ctx, ctx->gpr[16]._u32[0] + ctx->gpr[69]._u32[0]);
        ctx->gpr[18] = spu_fma(ctx->gpr[21], ctx->gpr[74], ctx->gpr[75]);
        ctx->gpr[70] = spu_shufb(ctx->gpr[18], ctx->gpr[71], ctx->gpr[73]);
        spu_ls_write128(ctx, ctx->gpr[16]._u32[0] + ctx->gpr[69]._u32[0], ctx->gpr[70]);
        ctx->gpr[16] = spu_ai(ctx->gpr[16], 16);
        if (ctx->gpr[68]._u32[0] == 0) return 0;
    }
}

/* SND_NATIVE=5 (timing): every 16th call runs the lifted loop and the host loop on copies of the
 * same state, times each (rdtsc), keeps the host result, and logs the totals. */
static int snd_time(spu_context* ctx, int (*ref)(spu_context*), int (*fast)(spu_context*), const char* name) {
    static spu_context *c1, *c2; static uint8_t *l1, *l2; static unsigned long long tr, tf; static long n;
    if (!c1) { c1 = (spu_context*)malloc(sizeof *c1); c2 = (spu_context*)malloc(sizeof *c2);
               l1 = (uint8_t*)malloc(SPU_LS_SIZE + 64); l2 = (uint8_t*)malloc(SPU_LS_SIZE + 64); }
    *c1 = *ctx; *c2 = *ctx; memcpy(l1, ctx->ls, SPU_LS_SIZE); c1->ls = l1;
    uint8_t* keep = ctx->ls; memcpy(l2, keep, SPU_LS_SIZE);
    unsigned long long t0 = __rdtsc(); ref(c1); unsigned long long t1 = __rdtsc();
    c2->ls = keep; const int rf = fast(c2); unsigned long long t2 = __rdtsc();
    *ctx = *c2;
    tr += t1 - t0; tf += t2 - t1; n++;
    if ((n & (n - 1)) == 0 && n >= 256)
        fprintf(stderr, "[snd-native] time %s: %ld calls, lifted %.0f, host %.0f cycles/call (%.2fx)\n",
                name, n, (double)tr / n, (double)tf / n, (double)tr / (double)(tf ? tf : 1));
    return rf;
}

/* SND_NATIVE=4: as 1, and log how often the host loop is taken */
static void snd_stat(const char* name, int taken) {
    static long n, t;   /* one copy per lifted file */
    n++; t += taken;
    if ((n & (n - 1)) == 0 && n >= 1024) fprintf(stderr, "[snd-native] %s: %ld calls, %ld host\n", name, n, t);
}

static inline int snd_ext255(u128 v) {   /* any lane with biased exponent 255 */
    const __m128i e = _mm_and_si128(spu__x8_ld(v), _mm_set1_epi32(0x7F800000));
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(e, _mm_set1_epi32(0x7F800000)))) != 0;
}

static inline int snd_fmodA_38998_fast(spu_context* ctx) {
#define SND_DECL(n) u128 r##n = ctx->gpr[n];
    SND_A_REGS(SND_DECL)
#undef SND_DECL
    const u128 r22 = ctx->gpr[22], r21 = ctx->gpr[21], r23 = ctx->gpr[23];
    const __m256d d22 = snd_w(r22), d21 = snd_w(r21);
    __m256d d18 = snd_w(ctx->gpr[18]), d19 = snd_w(ctx->gpr[19]);
    __m256d d40, d34, d5, d74, d15, d75;   /* all set in the first pass; written back only after one */
    int done = 0, it = 0;
    for (;;) {
        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) break;
        r76 = spu_il(4);
        r43 = spu_ls_read128(ctx, r17._u32[0] + 0x0);
        r13 = spu_ai(r16, 4);
        r41 = spu_ls_read128(ctx, r16._u32[0] + 0x0);
        r69 = spu_il(8);
        r6 = spu_cwd(r17, 0);
        r9 = spu_ai(r16, 8);
        r36 = spu_cwd(r16, 0);
        r20 = spu_ai(r20, 4);
        r12 = spu_cwd(r16, 4);
        r73 = spu_cwd(r16, 8);
        r68 = spu_cgt(r23, r20);
        r42 = spu_rotqby(r43, r17);
        r37 = spu_rotqby(r41, r16);
        d40 = snd_fma(d22, d18, snd_w(r42));
        d34 = snd_fma(d21, d19, d40);
        d5 = snd_fma(d22, d34, snd_w(r37));
        r10 = spu_shufb(snd_p(d34), r43, r6);
        spu_ls_write128(ctx, r17._u32[0] + 0x0, r10);
        r17 = spu_ai(r17, 16);
        r14 = spu_ls_read128(ctx, r16._u32[0] + r76._u32[0]);
        d74 = snd_fma(d21, d18, d5);
        r35 = spu_ls_read128(ctx, r16._u32[0] + 0x0);
        r3 = spu_rotqby(r14, r13);
        r7 = spu_shufb(snd_p(d74), r35, r36);
        d15 = snd_fma(d22, d74, snd_w(r3));
        spu_ls_write128(ctx, r16._u32[0] + 0x0, r7);
        r79 = spu_ls_read128(ctx, r16._u32[0] + r69._u32[0]);
        r2 = spu_ls_read128(ctx, r16._u32[0] + r76._u32[0]);
        d19 = snd_fma(d21, d34, d15);
        r78 = spu_rotqby(r79, r9);
        d75 = snd_fma(d22, d19, snd_w(r78));
        r77 = spu_shufb(snd_p(d19), r2, r12);
        spu_ls_write128(ctx, r16._u32[0] + r76._u32[0], r77);
        r71 = spu_ls_read128(ctx, r16._u32[0] + r69._u32[0]);
        d18 = snd_fma(d21, d74, d75);
        r70 = spu_shufb(snd_p(d18), r71, r73);
        spu_ls_write128(ctx, r16._u32[0] + r69._u32[0], r70);
        r16 = spu_ai(r16, 16);
        it++;
        if (r68._u32[0] == 0) { done = 1; break; }
    }
    if (it) {
#define SND_WB(n) ctx->gpr[n] = r##n;
        SND_A_REGS(SND_WB)
#undef SND_WB
#define SND_WBF(n) ctx->gpr[n] = snd_p(d##n);
        SND_A_FREGS(SND_WBF)
#undef SND_WBF
    }
    return done ? 0 : 1;
}

/* run the lifted reference on a copy (registers + whole local store), the host loop on ctx, compare */
static int snd_verify(spu_context* ctx, int (*ref)(spu_context*), int (*fast)(spu_context*), const char* name) {
    static spu_context* c2; static uint8_t* ls2; static long runs, bad;
    if (!c2) { c2 = (spu_context*)malloc(sizeof *c2); ls2 = (uint8_t*)malloc(SPU_LS_SIZE + 64); }
    *c2 = *ctx; memcpy(ls2, ctx->ls, SPU_LS_SIZE); c2->ls = ls2;
    const int rr = ref(c2);
    const int rf = fast(ctx);
    int nbad = rr != rf;
    for (int i = 0; i < 128; i++) if (memcmp(&ctx->gpr[i], &c2->gpr[i], 16)) {
        if (nbad < 4) fprintf(stderr, "[snd-native] r%d %08X %08X %08X %08X vs lifted %08X %08X %08X %08X\n", i,
            ctx->gpr[i]._u32[0], ctx->gpr[i]._u32[1], ctx->gpr[i]._u32[2], ctx->gpr[i]._u32[3],
            c2->gpr[i]._u32[0], c2->gpr[i]._u32[1], c2->gpr[i]._u32[2], c2->gpr[i]._u32[3]);
        nbad++;
    }
    if (memcmp(ctx->ls, ls2, SPU_LS_SIZE)) nbad++;
    runs++; if (nbad) bad++;
    if ((runs & (runs - 1)) == 0 || (nbad && bad < 8))
        fprintf(stderr, "[snd-native] verify %s: %ld runs, %ld mismatched\n", name, runs, bad);
    return rf;
}

/* ---- both biquad loops, one lane (SND_BIQUAD, default on) ----
 * The loops filter one sample at a time: only word 0 of each float register is stored
 * or fed back. The other words hold leftovers whose results leave the single-precision
 * range, so nearly every multiply-add of the lifted loops takes the slow fix. This runs
 * word 0 alone, with the same fused ops (y = b*s2 + (a*s1 + x)), for every pass but the
 * last; the lifted loop does that one, and any pass with a result past FLT_MAX.
 * Words 1..3 of the float registers then differ from the lifted code's; nothing reads
 * them. SND_BIQUAD=0: off. =2: also run the lifted loop on a copy and compare. */
static inline int snd_biquad_mode(void) {
    static int m = -1;
    if (__builtin_expect(m < 0, 0)) { const char* e = getenv("SND_BIQUAD"); m = (e && *e) ? atoi(e) : 1; }
    return m;
}

/* up to n passes of four samples at p; returns the passes done and updates the state */
static __attribute__((noinline)) uint32_t snd_biquad_run(uint8_t* ls, uint32_t p, uint32_t n, uint32_t a_, uint32_t b_, uint32_t* s1_, uint32_t* s2_) {
    const __m128i sw = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12), ab = _mm_set1_epi32(0x7FFFFFFF);
    const __m128 a = _mm_castsi128_ps(_mm_cvtsi32_si128((int)a_)), b = _mm_castsi128_ps(_mm_cvtsi32_si128((int)b_));
    __m128 s1 = _mm_castsi128_ps(_mm_cvtsi32_si128((int)*s1_)), s2 = _mm_castsi128_ps(_mm_cvtsi32_si128((int)*s2_));
    uint32_t k = 0;
#define BQ_ABS(v) _mm_and_si128(_mm_castps_si128(v), ab)
#define BQ_STEP(y, x, s1, s2) const __m128 t##y = spu__xq_madd(a, s1, x), y = spu__xq_pz(spu__xq_madd(b, s2, t##y)); \
        hi = _mm_max_epu32(hi, _mm_max_epu32(BQ_ABS(t##y), BQ_ABS(y)));
    for (; k < n; k++, p += 16) {
        const __m128i x = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + p)), sw);
        const __m128i z = _mm_setzero_si128(); __m128i hi = z;
        const __m128 x0 = _mm_castsi128_ps(_mm_blend_epi16(z, x, 3)), x1 = _mm_castsi128_ps(_mm_blend_epi16(z, _mm_srli_si128(x, 4), 3));
        const __m128 x2 = _mm_castsi128_ps(_mm_blend_epi16(z, _mm_srli_si128(x, 8), 3)), x3 = _mm_castsi128_ps(_mm_srli_si128(x, 12));
        BQ_STEP(y0, x0, s1, s2)
        BQ_STEP(y1, x1, y0, s1)
        BQ_STEP(y2, x2, y1, y0)
        BQ_STEP(y3, x3, y2, y1)
        if (__builtin_expect((uint32_t)_mm_cvtsi128_si32(hi) >= 0x7F7FFFFFu, 0)) break;
        const __m128i y = _mm_castps_si128(_mm_movelh_ps(_mm_unpacklo_ps(y0, y1), _mm_unpacklo_ps(y2, y3)));
        _mm_storeu_si128((__m128i*)(ls + p), _mm_shuffle_epi8(y, sw));
        s2 = y2; s1 = y3;
    }
#undef BQ_STEP
#undef BQ_ABS
    *s1_ = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(s1)); *s2_ = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(s2));
    return k;
}

/* fmod_dsp_A at 0x38998: samples at r17 (r16 = r17 + 4), r20 counts up to r23. */
static inline void snd_biquad_a(spu_context* ctx) {
    const uint32_t p = ctx->gpr[17]._u32[0];
    const int32_t left = (int32_t)ctx->gpr[23]._u32[0] - (int32_t)ctx->gpr[20]._u32[0];
    if (left <= 4 || left > 0x10000 || (p & 3) || ctx->gpr[16]._u32[0] != p + 4) return;
    const uint32_t n = ((uint32_t)left + 3u) / 4u - 1u;
    if (p >= SPU_LS_SIZE || p + n * 16u > SPU_LS_SIZE || (ctx->int_enable && (ctx->event_status & ctx->event_mask))) return;
    uint32_t s1 = ctx->gpr[18]._u32[0], s2 = ctx->gpr[19]._u32[0];
    const uint32_t k = snd_biquad_run(ctx->ls, p, n, ctx->gpr[22]._u32[0], ctx->gpr[21]._u32[0], &s1, &s2);
    if (!k) return;
    ctx->gpr[18] = spu_zero(); ctx->gpr[18]._u32[0] = s1; ctx->gpr[19] = spu_zero(); ctx->gpr[19]._u32[0] = s2;
    for (int i = 0; i < 4; i++) { ctx->gpr[17]._u32[i] += 16u * k; ctx->gpr[16]._u32[i] += 16u * k; ctx->gpr[20]._u32[i] += 4u * k; }
}

/* fmod_dsp_B at 0x36A40: samples at r12 - 16, a pass follows while r21 > r17. */
static inline void snd_biquad_b(spu_context* ctx) {
    const uint32_t p = ctx->gpr[12]._u32[0] - 16u;
    const int32_t left = (int32_t)ctx->gpr[21]._u32[0] - (int32_t)ctx->gpr[17]._u32[0];
    if (left <= 0 || left > 0x10000 || (p & 3) || ctx->gpr[19]._u32[0] != (uint32_t)-12 ||
        ctx->gpr[20]._u32[0] != (uint32_t)-8 || ctx->gpr[22]._u32[0] != (uint32_t)-4) return;
    const uint32_t n = ((uint32_t)left + 3u) / 4u;
    if (p >= SPU_LS_SIZE || p + n * 16u > SPU_LS_SIZE || (ctx->int_enable && (ctx->event_status & ctx->event_mask))) return;
    uint32_t s1 = ctx->gpr[13]._u32[0], s2 = ctx->gpr[14]._u32[0];
    const uint32_t k = snd_biquad_run(ctx->ls, p, n, ctx->gpr[16]._u32[0], ctx->gpr[15]._u32[0], &s1, &s2);
    if (!k) return;
    ctx->gpr[13] = spu_zero(); ctx->gpr[13]._u32[0] = s1; ctx->gpr[14] = spu_zero(); ctx->gpr[14]._u32[0] = s2;
    for (int i = 0; i < 4; i++) { ctx->gpr[12]._u32[i] += 16u * k; ctx->gpr[17]._u32[i] += 4u * k; }
}

/* SND_BIQUAD=2: every 16th call, both loops to their end from the same state: all of the local
 * store, every register, only word 0 of the float ones. */
static void snd_biquad_check(spu_context* ctx, int (*ref)(spu_context*), void (*fast)(spu_context*), const int* fr, const char* name) {
    static _Thread_local spu_context *c1, *c2; static _Thread_local uint8_t *l1, *l2; static _Thread_local unsigned calls;
    static _Thread_local long runs, bad, passes;
    if (calls++ & 15) return;
    if (!c1) { c1 = (spu_context*)malloc(sizeof *c1); c2 = (spu_context*)malloc(sizeof *c2);
               l1 = (uint8_t*)malloc(SPU_LS_SIZE + 64); l2 = (uint8_t*)malloc(SPU_LS_SIZE + 64); }
    *c1 = *ctx; *c2 = *ctx; memcpy(l1, ctx->ls, SPU_LS_SIZE); memcpy(l2, ctx->ls, SPU_LS_SIZE); c1->ls = l1; c2->ls = l2;
    const uint32_t w0 = ctx->gpr[17]._u32[0];
    const int r1 = ref(c1); fast(c2); passes += c2->gpr[17]._u32[0] != w0; const int r2 = ref(c2);
    int nb = r1 != r2 || memcmp(l1, l2, SPU_LS_SIZE);
    for (int i = 0; i < 128; i++) {
        int f = 0; for (int j = 0; j < 8; j++) f |= fr[j] == i;
        if (memcmp(&c1->gpr[i], &c2->gpr[i], f ? 4 : 16)) nb++;
    }
    runs++; bad += nb != 0;
    if ((runs & (runs - 1)) == 0 || (nb && bad < 8))
        fprintf(stderr, "[snd-biquad] %s: %ld runs compared, %ld different, %ld took the short loop\n", name, runs, bad, passes);
}

static inline int snd_fmodA_38998(spu_context* ctx) {
    const int m = snd_native_mode();
    const int bq = snd_biquad_mode();
    if (bq && !m && g_spu_native_rz_active) {
        if (bq == 2) { static const int fr[8] = { 40, 34, 5, 74, 15, 19, 75, 18 }; snd_biquad_check(ctx, snd_fmodA_38998_ref, snd_biquad_a, fr, "fmodA_38998"); }
        snd_biquad_a(ctx);
        return 2;
    }
    if (!m || !g_spu_native_rz_active) return 2;
    if (m == 5) { static unsigned n5; if ((n5++ & 15) == 0) return snd_time(ctx, snd_fmodA_38998_ref, snd_fmodA_38998_fast, "fmodA_38998"); return snd_fmodA_38998_fast(ctx); }
    if (m == 2) { static unsigned n; if ((n++ & 15) == 0) return snd_verify(ctx, snd_fmodA_38998_ref, snd_fmodA_38998_fast, "fmod_dsp_A 38998"); return snd_fmodA_38998_fast(ctx); }
    const int ext = (snd_ext255(ctx->gpr[18]) | snd_ext255(ctx->gpr[19]) |
                    snd_ext255(ctx->gpr[21]) | snd_ext255(ctx->gpr[22]));
    if (m == 4) snd_stat("fmodA_38998", ext);
    if ((m == 1 || m == 4) && !ext) return 2;
    return snd_fmodA_38998_fast(ctx);
}

/* ---- fmod_dsp_B 0x36A40..0x36AE4 (biquad cascade loop, its check at 0x36ACC) ----
 * Returns 0: loop done, continue after the back branch; 1: event pending at 0x36A40;
 * 3: event pending at 0x36ACC; 2: not taken, run the lifted loop. */
#define SND_B_REGS(X) X(78) X(11) X(66) X(75) X(57) X(77) X(69) X(60) X(79) X(51) X(72) X(71) X(65) X(67) \
                      X(64) X(63) X(56) X(58) X(55) X(54) X(49) X(24) X(10) X(19) X(20) X(22) X(17) X(12)
#define SND_B_FREGS(X) X(76) X(61) X(70) X(52) X(62) X(14) X(53) X(13)

static inline int snd_fmodB_36A40_ref(spu_context* ctx) {
    for (;;) {
        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) return 1;
        ctx->gpr[78] = spu_ai(ctx->gpr[12], -12);
        ctx->gpr[11] = spu_ls_read128(ctx, ctx->gpr[12]._u32[0] + -0x10);
        ctx->gpr[66] = spu_ai(ctx->gpr[12], -8);
        ctx->gpr[75] = spu_cwd(ctx->gpr[12], 0);
        ctx->gpr[57] = spu_ai(ctx->gpr[12], -4);
        ctx->gpr[77] = spu_ls_read128(ctx, ctx->gpr[78]._u32[0] + 0x0);
        ctx->gpr[69] = spu_cwd(ctx->gpr[12], 4);
        ctx->gpr[60] = spu_cwd(ctx->gpr[12], 8);
        ctx->gpr[79] = spu_rotqby(ctx->gpr[11], ctx->gpr[12]);
        ctx->gpr[51] = spu_cwd(ctx->gpr[12], 12);
        ctx->gpr[72] = spu_rotqby(ctx->gpr[77], ctx->gpr[78]);
        ctx->gpr[76] = spu_fma(ctx->gpr[16], ctx->gpr[13], ctx->gpr[79]);
        ctx->gpr[61] = spu_fma(ctx->gpr[15], ctx->gpr[14], ctx->gpr[76]);
        ctx->gpr[70] = spu_fma(ctx->gpr[16], ctx->gpr[61], ctx->gpr[72]);
        ctx->gpr[71] = spu_shufb(ctx->gpr[61], ctx->gpr[11], ctx->gpr[75]);
        spu_ls_write128(ctx, ctx->gpr[12]._u32[0] + -0x10, ctx->gpr[71]);
        ctx->gpr[65] = spu_ls_read128(ctx, ctx->gpr[66]._u32[0] + 0x0);
        ctx->gpr[52] = spu_fma(ctx->gpr[15], ctx->gpr[13], ctx->gpr[70]);
        ctx->gpr[67] = spu_ls_read128(ctx, ctx->gpr[12]._u32[0] + ctx->gpr[19]._u32[0]);
        ctx->gpr[64] = spu_rotqby(ctx->gpr[65], ctx->gpr[66]);
        ctx->gpr[63] = spu_shufb(ctx->gpr[52], ctx->gpr[67], ctx->gpr[69]);
        ctx->gpr[62] = spu_fma(ctx->gpr[16], ctx->gpr[52], ctx->gpr[64]);
        spu_ls_write128(ctx, ctx->gpr[12]._u32[0] + ctx->gpr[19]._u32[0], ctx->gpr[63]);
        ctx->gpr[56] = spu_ls_read128(ctx, ctx->gpr[57]._u32[0] + 0x0);
        ctx->gpr[58] = spu_ls_read128(ctx, ctx->gpr[12]._u32[0] + ctx->gpr[20]._u32[0]);
        ctx->gpr[14] = spu_fma(ctx->gpr[15], ctx->gpr[61], ctx->gpr[62]);
        ctx->gpr[55] = spu_rotqby(ctx->gpr[56], ctx->gpr[57]);
        ctx->gpr[53] = spu_fma(ctx->gpr[16], ctx->gpr[14], ctx->gpr[55]);
        ctx->gpr[54] = spu_shufb(ctx->gpr[14], ctx->gpr[58], ctx->gpr[60]);
        spu_ls_write128(ctx, ctx->gpr[12]._u32[0] + ctx->gpr[20]._u32[0], ctx->gpr[54]);
        ctx->gpr[49] = spu_ls_read128(ctx, ctx->gpr[12]._u32[0] + ctx->gpr[22]._u32[0]);
        ctx->gpr[13] = spu_fma(ctx->gpr[15], ctx->gpr[52], ctx->gpr[53]);
        ctx->gpr[24] = spu_shufb(ctx->gpr[13], ctx->gpr[49], ctx->gpr[51]);
        spu_ls_write128(ctx, ctx->gpr[12]._u32[0] + ctx->gpr[22]._u32[0], ctx->gpr[24]);
        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) return 3;
        ctx->gpr[10] = spu_cgt(ctx->gpr[21], ctx->gpr[17]);
        ctx->gpr[19] = spu_il(-12);
        ctx->gpr[20] = spu_il(-8);
        ctx->gpr[22] = spu_il(-4);
        ctx->gpr[17] = spu_ai(ctx->gpr[17], 4);
        ctx->gpr[12] = spu_ai(ctx->gpr[12], 16);
        if (ctx->gpr[10]._u32[0] == 0) return 0;
    }
}

static inline int snd_fmodB_36A40_fast(spu_context* ctx) {
#define SND_DECL(n) u128 r##n = ctx->gpr[n];
    SND_B_REGS(SND_DECL)
#undef SND_DECL
    const u128 r21 = ctx->gpr[21];
    const __m256d d16 = snd_w(ctx->gpr[16]), d15 = snd_w(ctx->gpr[15]);
    __m256d d13 = snd_w(ctx->gpr[13]), d14 = snd_w(ctx->gpr[14]);
    __m256d d76, d61, d70, d52, d62, d53;
    int ret, it = 0, wbf = 0;   /* wbf: the float registers were set (a body ran) */
    for (;;) {
        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { ret = 1; break; }
        r78 = spu_ai(r12, -12);
        r11 = spu_ls_read128(ctx, r12._u32[0] + -0x10);
        r66 = spu_ai(r12, -8);
        r75 = spu_cwd(r12, 0);
        r57 = spu_ai(r12, -4);
        r77 = spu_ls_read128(ctx, r78._u32[0] + 0x0);
        r69 = spu_cwd(r12, 4);
        r60 = spu_cwd(r12, 8);
        r79 = spu_rotqby(r11, r12);
        r51 = spu_cwd(r12, 12);
        r72 = spu_rotqby(r77, r78);
        d76 = snd_fma(d16, d13, snd_w(r79));
        d61 = snd_fma(d15, d14, d76);
        d70 = snd_fma(d16, d61, snd_w(r72));
        r71 = spu_shufb(snd_p(d61), r11, r75);
        spu_ls_write128(ctx, r12._u32[0] + -0x10, r71);
        r65 = spu_ls_read128(ctx, r66._u32[0] + 0x0);
        d52 = snd_fma(d15, d13, d70);
        r67 = spu_ls_read128(ctx, r12._u32[0] + r19._u32[0]);
        r64 = spu_rotqby(r65, r66);
        r63 = spu_shufb(snd_p(d52), r67, r69);
        d62 = snd_fma(d16, d52, snd_w(r64));
        spu_ls_write128(ctx, r12._u32[0] + r19._u32[0], r63);
        r56 = spu_ls_read128(ctx, r57._u32[0] + 0x0);
        r58 = spu_ls_read128(ctx, r12._u32[0] + r20._u32[0]);
        d14 = snd_fma(d15, d61, d62);
        r55 = spu_rotqby(r56, r57);
        d53 = snd_fma(d16, d14, snd_w(r55));
        r54 = spu_shufb(snd_p(d14), r58, r60);
        spu_ls_write128(ctx, r12._u32[0] + r20._u32[0], r54);
        r49 = spu_ls_read128(ctx, r12._u32[0] + r22._u32[0]);
        d13 = snd_fma(d15, d52, d53);
        r24 = spu_shufb(snd_p(d13), r49, r51);
        spu_ls_write128(ctx, r12._u32[0] + r22._u32[0], r24);
        it++; wbf = 1;
        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { ret = 3; break; }
        r10 = spu_cgt(r21, r17);
        r19 = spu_il(-12);
        r20 = spu_il(-8);
        r22 = spu_il(-4);
        r17 = spu_ai(r17, 4);
        r12 = spu_ai(r12, 16);
        if (r10._u32[0] == 0) { ret = 0; break; }
    }
    if (it) {
#define SND_WB(n) ctx->gpr[n] = r##n;
        SND_B_REGS(SND_WB)
#undef SND_WB
    }
    if (wbf) {
#define SND_WBF(n) ctx->gpr[n] = snd_p(d##n);
        SND_B_FREGS(SND_WBF)
#undef SND_WBF
    }
    return ret;
}

static inline int snd_fmodB_36A40(spu_context* ctx) {
    const int m = snd_native_mode();
    const int bq = snd_biquad_mode();
    if (bq && !m && g_spu_native_rz_active) {
        if (bq == 2) { static const int fr[8] = { 76, 61, 70, 52, 62, 14, 53, 13 }; snd_biquad_check(ctx, snd_fmodB_36A40_ref, snd_biquad_b, fr, "fmodB_36A40"); }
        snd_biquad_b(ctx);
        return 2;
    }
    if (!m || !g_spu_native_rz_active) return 2;
    if (m == 5) { static unsigned n5; if ((n5++ & 15) == 0) return snd_time(ctx, snd_fmodB_36A40_ref, snd_fmodB_36A40_fast, "fmodB_36A40"); return snd_fmodB_36A40_fast(ctx); }
    if (m == 2) { static unsigned n; if ((n++ & 15) == 0) return snd_verify(ctx, snd_fmodB_36A40_ref, snd_fmodB_36A40_fast, "fmod_dsp_B 36A40"); return snd_fmodB_36A40_fast(ctx); }
    const int ext = (snd_ext255(ctx->gpr[13]) | snd_ext255(ctx->gpr[14]) |
                    snd_ext255(ctx->gpr[15]) | snd_ext255(ctx->gpr[16]));
    if (m == 4) snd_stat("fmodB_36A40", ext);
    if ((m == 1 || m == 4) && !ext) return 2;
    return snd_fmodB_36A40_fast(ctx);
}
#endif
#endif /* SPU_SND_NATIVE_H */
