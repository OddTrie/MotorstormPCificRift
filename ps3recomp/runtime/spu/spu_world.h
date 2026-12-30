/* The world drawing job, written natively (spu_world.c): expands the visible instances into
 * a draw list, sorts it and writes the GPU command buffer for it.
 * SPU_WORLD goes first in the module's main function. SPU_WORLD=0 lifted, 1 native,
 * 2 both compared, 3 both timed. */
#ifndef SPU_WORLD_H
#define SPU_WORLD_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
extern spu_nat g_nat_world;
int  spu_world_run(spu_context* ctx, int mode, void (SPU_FN *lifted)(spu_context*));
void spu_world_record(uint32_t v);
#define SPU_WORLD(ctx, self) do { const int m_ = SPU_NAT_MODE(g_nat_world); if (m_ && spu_world_run(ctx, m_, self)) SPU_RET(ctx); } while (0)
/* for the comparison: the command buffer number the lifted code drew, and zeros
 * in the constant components it leaves uninitialised */
#define SPU_WORLD_REC(ctx) do { if (g_nat_world.mode == 2) spu_world_record((ctx)->gpr[3]._u32[0]); } while (0)
#define SPU_WORLD_ZERO(ctx, at) do { if (g_nat_world.mode == 2) memset((ctx)->ls + (((ctx)->gpr[1]._u32[0] + (at)) & 0x3FFFFu), 0, 12); } while (0)
#else
#define SPU_WORLD(ctx, self) ((void)0)
#define SPU_WORLD_REC(ctx) ((void)0)
#define SPU_WORLD_ZERO(ctx, at) ((void)0)
#endif
#endif
