/* FMOD's sound mixer (SPU program spu_0001), native, function by function: a hook first thing
 * in each lifted function runs the native one instead. Sound effects and stream decoders stay
 * small programs of their own that are loaded and called through local store.
 * SPU_MIXER: modes as in spu_nat.h; 2 compares local store (without the stack) and everything
 * written to main memory. */
#ifndef SPU_NJ_MIXER_H
#define SPU_NJ_MIXER_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
enum { MX_FRAMES, MX_FETCH, MX_DECODE, MX_ENVELOPE, MX_APPLY, MX_EFFECTS, MX_VOICE, MX_STREAMING, MX_BUSSES, MX_OUT, MX_START, MX_BLOCK, MX_KINDS };
extern spu_nat g_nat_mixer;
int spu_mixer(spu_context* ctx, int mode, int kind, void (SPU_FN *lifted)(spu_context*));   /* spu_njob.c */
#define SPU_MIXER(ctx, kind, self) do { const int m_ = SPU_NAT_MODE(g_nat_mixer); if (m_ && spu_mixer(ctx, m_, kind, self)) SPU_RET(ctx); } while (0)
int spu_mixer_block(spu_context* ctx, int mode); void spu_mixer_block_end(spu_context* ctx);
/* the whole block, from one place in the main function to another */
#define SPU_MIXER_BLOCK(ctx, PC, FN) do { const int m_ = SPU_NAT_MODE(g_nat_mixer); if (m_ && spu_mixer_block(ctx, m_)) SPU_DIRECT(ctx, PC, FN); } while (0)
#define SPU_MIXER_END(ctx) do { if (g_nat_mixer.mode > 1) spu_mixer_block_end(ctx); } while (0)
#else
#define SPU_MIXER(ctx, kind, self) ((void)0)
#define SPU_MIXER_BLOCK(ctx, PC, FN) ((void)0)
#define SPU_MIXER_END(ctx) ((void)0)
#endif
#endif
