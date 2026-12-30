/* The game's SPURS job manager (spu/wws_pm), its data structures and hot functions
 * written natively. Local store, all big-endian:
 *
 *   0x0DF0 + 64 slot  16 buffer sets: first KB << 24 | KB each << 16 | mine << 15 | count << 8 | first entry
 *   0x0EB0 + 256 slot 32 buffer entries of 8 bytes: {state, address | set}
 *                     state: 31 free, 30 keep, 29 write back, 28 shared with the slot before, 27 filled,
 *                     26-22 DMA tag, 21-8 size / 16, 7-0 last use
 *   0x11B0 + 32 slot  which entry a job's buffer n is
 *   0x1230 / 0x1250 / 0x1270   KB maps (256 bits each): in use / dirty / owned by a set
 *   0x1290 DMA tags in use   0x12A0 load state   0x12D0 / 0x12E0 / 0x12F0 / 0x1300 slot loading / running / finishing / done
 *   0x13B0 / 0x13C0 next free entry / entries left   0x13E0 job counter
 *   0x1440 + 32 slot  job header: +4 end entry, +6 has kept buffers, +12 dependency count, +16 dependencies
 *
 * SPU_PM = 0 lifted, 1 native, 2 the native result compared (on a copy, its DMA only noted). */
#ifndef SPU_PM_H
#define SPU_PM_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
extern spu_nat g_nat_pm;
int spu_pm_run(spu_context* ctx, int which, void (SPU_FN *lifted)(spu_context*));   /* spu_pm.c: 1 = done */
void spu_pm_part_end(spu_context* ctx);
enum { PM_LOAD, PM_GET, PM_RELEASE, PM_FLUSH, PM_FINISH, PM_REUSE, PM_DISOWN, PM_GRAB, PM_DONE };
void spu_pm_go(spu_context* ctx, int what); void spu_pm_fresh(void);
enum { PG_START, PG_MORE, PG_GET, PG_GETS, PG_TAG, PG_UNTAG, PG_COMMIT, PG_RELEASE, PG_RELEASES, PG_TRACE };   /* the start, and what jobs call */
#define SPU_PM_GO(ctx, what) do { const int m_ = SPU_NAT_MODE(g_nat_pm); if (m_ && m_ != 2) { spu_pm_go(ctx, what); g_spu_trampoline_fn = spu_indirect_branch; return; } \
    if (m_ == 2 && what == PG_START) spu_pm_fresh(); } while (0)
extern SPU_THREAD_LOCAL int g_pm_expect;
/* returns through register n */
#define SPU_PM(ctx, which, self, n) do { if (SPU_NAT_MODE(g_nat_pm) && spu_pm_run(ctx, which, self)) { \
        (ctx)->pc = (ctx)->gpr[n]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return; } } while (0)
/* a stretch of a function: goes on at PC */
#define SPU_PM_PART(ctx, which, PC, fn) do { if (SPU_NAT_MODE(g_nat_pm) && spu_pm_run(ctx, which, 0)) SPU_DIRECT(ctx, PC, fn); } while (0)
#define SPU_PM_PART_END(ctx) do { if (__builtin_expect(g_pm_expect, 0)) spu_pm_part_end(ctx); } while (0)
#else
#define SPU_PM(ctx, which, self, n) ((void)0)
#define SPU_PM_PART(ctx, which, PC, fn) ((void)0)
#define SPU_PM_PART_END(ctx) ((void)0)
#define SPU_PM_GO(ctx, what) ((void)0)
#endif
#endif
