/* The wrapper every SPURS job module starts with, written once: it gets the job's input
 * and buffers from the job manager, runs the module's main function on a table of their
 * addresses, writes the results back and releases everything.
 *
 * Job header (big-endian, in local store):  +0 entries {ea, size << 8 | flags} (at most 12),
 *   +96 entry count, +100/+102 two halfwords and +108 a word handed to main, +113 flags.
 * Entry flags: 2 = output, written back after main. Header flag 4 = the job may let the
 *   next one start once its output is on its way.
 * Table for main: +0 entries {ls address, size << 8 | flags}, +96 highest entry in use,
 *   +100/+102/+108 from the header, +112 zero.
 * The manager's services are a table of function pointers at LS [ctx].
 *
 * SPU_NWRAP goes first in the module's start function. SPU_WRAP=0 runs the lifted code.
 *
 * Some modules have their main compiled into the wrapper: the code behind it then lies
 * end / next bytes further on, and two registers may have changed places (NW_SWAP). `job`
 * is that part, written for it (spu_nj_bones.h). NW_RAW: a second, smaller wrapper, for jobs
 * that fetch their input themselves. Its table: +0 two DMA tags, +8 a number of the module
 * (pack), +128 the 16 bytes the job's parameter points at, +144 room for an allocator. */
#ifndef SPU_NWRAP_H
#define SPU_NWRAP_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
typedef struct { uint32_t base, ctx, bss, bss_end, ctors, dtors, pack, tag, init, fini,
        kind, entry, end, next, from, to, len; } spu_nwrap_mod;   /* base: LS of the wrapper's main */
int spu_nwrap_run(spu_context* ctx, const spu_nwrap_mod* m, void (SPU_FN *job)(spu_context*));   /* spu_njob.c */
enum { NW_SWAP = 1, NW_RAW = 2, NW_NOCTORS = 4 };
extern spu_nat g_nat_wrap;
/* A constructor of the compiler's: 1 and 0xFFFF make it clear one quad (and note the 1 in another). `sure`: the one that passes them. */
#define SPU_NCTOR(ctx, quad, note, sure) do { if (SPU_NAT_MODE(g_nat_wrap)) { \
        if (sure || ((ctx)->gpr[3]._u32[0] == 1 && (ctx)->gpr[4]._u32[0] == 0xFFFF)) { nj_sq((ctx)->ls, quad, nj_splat(0)); if (note) { nj_sw((ctx)->ls, note, 1); nj_sw((ctx)->ls, (note) + 4, 1); } } \
        SPU_RET(ctx); } } while (0)
#define SPU_NWRAP(ctx, job, ...) do { static const spu_nwrap_mod m_ = { __VA_ARGS__ }; \
        if (SPU_NAT_MODE(g_nat_wrap) && spu_nwrap_run(ctx, &m_, job)) { (ctx)->int_enable = 0; SPU_RET(ctx); } } while (0)
/* the same for a main that is part of the wrapper: only while its native form is on */
#define SPU_NWRAPI(ctx, nat, job, ...) do { if (SPU_NAT_MODE(nat) == 1) SPU_NWRAP(ctx, job, __VA_ARGS__); } while (0)
#else
#define SPU_NWRAPI(ctx, nat, job, ...) ((void)0)
#define SPU_NWRAP(ctx, job, ...) ((void)0)
#define SPU_NCTOR(ctx, quad, note, sure) ((void)0)
#endif
#endif
