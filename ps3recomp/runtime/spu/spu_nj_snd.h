/* FMOD's five sound effects, native. In the game each is a small SPU program the mixer
 * (spu_0001) loads and calls once per block of samples:
 *   r3 = samples in, r4 = samples out (local store, 512 floats), r5 -> address of the effect's
 *   state in main memory, r6 = room to work in, r7 = the mixer's record of the call: +0 which
 *   instance (-1: the first), +32 / +36 bytes read / written, +40 ramp, +44 samples.
 * The SPU programs copy the state in and out; here it is used where it is. The work room is
 * left alone. SPU_FX: modes as in spu_nat.h. */
#ifndef SPU_NJ_SND_H
#define SPU_NJ_SND_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
enum { SN_EQ, SN_REVERB, SN_RETURN, SN_LEVEL, SN_SEND };
extern spu_nat g_nat_fx;
int spu_snd_fx(spu_context* ctx, int mode, int kind, void (SPU_FN *lifted)(spu_context*));   /* spu_njob.c */
#define SPU_SND_FX(ctx, kind, self) do { const int m_ = SPU_NAT_MODE(g_nat_fx); if (m_ && spu_snd_fx(ctx, m_, kind, self)) SPU_RET(ctx); } while (0)
/* what the mixer asks an effect first: { the function to call before, its main function, 1 } */
#define SPU_SND_WHAT(ctx, before, main) do { if (SPU_NAT_MODE(g_nat_fx)) { const uint32_t to_ = (ctx)->gpr[3]._u32[0]; nj_sw((ctx)->ls, to_, before); nj_sw((ctx)->ls, to_ + 4, main); nj_sw((ctx)->ls, to_ + 8, 1); SPU_RET(ctx); } } while (0)
#else
#define SPU_SND_WHAT(ctx, before, main) ((void)0)
#define SPU_SND_FX(ctx, kind, self) ((void)0)
#endif
#endif
