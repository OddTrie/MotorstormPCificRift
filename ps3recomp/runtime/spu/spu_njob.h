/* Native job modules. Every SPURS job module of the game is one shared wrapper (gets the
 * input, allocates, puts the output) around one main function that only reads and writes
 * local store: r3 = the job's address table. A native main takes the same two things.
 *
 * SPU_NJOB goes first in the lifted main function. Modes as in spu_nat.h; 2 runs both and
 * compares all of local store except the stack. A native main returns 0, with nothing
 * written, to leave a job to the lifted code. */
#ifndef SPU_NJOB_H
#define SPU_NJOB_H
#include <string.h>
#include "spu_helpers.h"
#include "spu_nat.h"
/* the routines need AVX2, FMA and the native float mode; a build without them runs the converted code */
#if defined(__AVX2__) && defined(__FMA__) && defined(SPU_X86_NATIVE_RZ)
#include <immintrin.h>
#define SPU_NJOB_OK 1
typedef int (*spu_njob_fn)(uint8_t* ls, uint32_t table);
/* spu_njob.c: 1 = the job is done, return to the caller */
int spu_njob_run(spu_context* ctx, spu_nat* nat, int mode, spu_njob_fn fn, void (SPU_FN *lifted)(spu_context*));
#define SPU_NJOB(ctx, nat, fn, self) do { const int m_ = SPU_NAT_MODE(nat); if (m_ && spu_njob_run(ctx, &(nat), m_, fn, self)) SPU_RET(ctx); } while (0)

/* The same for a function with other arguments: r[0..9] are r3..r12 on entry, r[0] = r3 on return */
typedef int (*spu_nfunc_fn)(uint8_t* ls, u128* r);
int spu_nfunc_run(spu_context* ctx, spu_nat* nat, int mode, spu_nfunc_fn fn, void (SPU_FN *lifted)(spu_context*), int has_result);
/* The same for one that works on the context (fn may change registers 80 on: they are put back) */
typedef int (*spu_nctx_fn)(spu_context* ctx);
int spu_nctx_run(spu_context* ctx, spu_nat* nat, int mode, spu_nctx_fn fn, void (SPU_FN *lifted)(spu_context*));
#define SPU_NCTX(ctx, nat, fn, self) do { const int m_ = SPU_NAT_MODE(nat); if (m_ && spu_nctx_run(ctx, &(nat), m_, fn, self)) SPU_RET(ctx); } while (0)
/* Regions: a loop nest inside a lifted function, native as fn(ls, registers) -> 1, or 0 with nothing
 * changed. begin: 1 = done, go on behind it. In modes 2 and 3 the lifted code may have to run
 * instead; `end`, behind the region, then compares local store (without the stack) and the
 * registers r, or takes the time. call: the same for a whole function. One in 16 is compared. */
typedef int (*spu_nreg_fn)(uint8_t* ls, u128* gpr);
int  spu_nreg_begin(spu_context* ctx, spu_nat* nat, int mode, spu_nreg_fn fn);
void spu_nreg_end(spu_context* ctx, spu_nat* nat, spu_nreg_fn fn, const int* r, int n);
int  spu_nreg_call(spu_context* ctx, spu_nat* nat, int mode, spu_nreg_fn fn, void (SPU_FN *lifted)(spu_context*));
#define SPU_NFUNC(ctx, nat, fn, self, res) do { const int m_ = SPU_NAT_MODE(nat); if (m_ && spu_nfunc_run(ctx, &(nat), m_, fn, self, res)) SPU_RET(ctx); } while (0)
extern spu_nat g_nat_half, g_nat_vis, g_nat_oct, g_nat_mp3;     /* spu_njob.c */

/* Local store as the SPU sees it: big-endian words, addresses wrap, quads are aligned */
#define NJ_I static inline __attribute__((always_inline))
NJ_I uint32_t nj_w(const uint8_t* ls, uint32_t a) { uint32_t v; memcpy(&v, ls + (a & 0x3FFFCu), 4); return __builtin_bswap32(v); }
NJ_I void nj_sw(uint8_t* ls, uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(ls + (a & 0x3FFFCu), &v, 4); }
NJ_I uint8_t nj_b(const uint8_t* ls, uint32_t a) { return ls[a & 0x3FFFFu]; }
NJ_I void nj_sh(uint8_t* ls, uint32_t a, uint32_t v) { a &= 0x3FFFEu; ls[a] = (uint8_t)(v >> 8); ls[a + 1] = (uint8_t)v; }
NJ_I u128 nj_q(const uint8_t* ls, uint32_t a) {
    const __m128i v = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + (a & 0x3FFF0u))), _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
    u128 r; memcpy(&r, &v, 16); return r;
}
NJ_I void nj_s3(uint8_t* ls, uint32_t a, u128 v) { nj_sw(ls, a, v._u32[0]); nj_sw(ls, a + 4, v._u32[1]); nj_sw(ls, a + 8, v._u32[2]); }
NJ_I u128 nj_splat(uint32_t v) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = v; return r; }
/* a > b as the SPU compares: denormals are zero, no infinities */
NJ_I int32_t nj_key(uint32_t v) { const int32_t m = (int32_t)(v & 0x7FFFFFFFu); return !(v & 0x7F800000u) ? 0 : (int32_t)v < 0 ? -m : m; }
NJ_I int nj_gt(uint32_t a, uint32_t b) { return nj_key(a) > nj_key(b); }
NJ_I uint32_t nj_uw(const uint8_t* ls, uint32_t a) { uint32_t v = 0; for (int i = 0; i < 4; i++) v = v << 8 | ls[(a + i) & 0x3FFFFu]; return v; }
NJ_I uint32_t nj_h(const uint8_t* ls, uint32_t a) { a &= 0x3FFFEu; return (uint32_t)ls[a] << 8 | ls[a + 1]; }
NJ_I void nj_sq(uint8_t* ls, uint32_t a, u128 v) {
    __m128i x; memcpy(&x, &v, 16);
    _mm_storeu_si128((__m128i*)(ls + (a & 0x3FFF0u)), _mm_shuffle_epi8(x, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}
NJ_I u128 nj_sel(u128 a, u128 b, u128 m) { return spu_selb(a, b, m); }
#else
#define SPU_NJOB(ctx, nat, fn, self) ((void)0)
#define SPU_NFUNC(ctx, nat, fn, self, res) ((void)0)
#define SPU_NCTX(ctx, nat, fn, self) ((void)0)
#endif
#endif
