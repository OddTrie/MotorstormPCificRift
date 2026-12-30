/* Shared switches and counters of the hand-written native SPU routines.
 * SPU_<NAME>=0 runs the lifted code, 1 the native one (default), 2 the lifted one
 * with the native result compared, 3 takes turns and times both.
 * SPU_NATIVE=n sets all of them. */
#ifndef SPU_NAT_H
#define SPU_NAT_H
#include <stdint.h>
typedef struct spu_nat {
    const char* name; int mode;                     /* -1 unread */
    volatile long long calls, items, diff, left, cyc[2], in[2], c[2];
} spu_nat;
int  spu_nat_init(spu_nat* r);                      /* spu_drain.c */
void spu_nat_note(spu_nat* r, int bad, int left, uint32_t n);   /* left: source line that gave up, 0 = done */
void spu_nat_time(spu_nat* r, int native, uint32_t n, uint64_t cycles);
extern spu_nat g_nat_cull, g_nat_rain, g_nat_bsort, g_nat_vpc, g_nat_leaf, g_nat_sway, g_nat_mix, g_nat_rsmp, g_nat_part;
#define SPU_NAT_MODE(r) (__builtin_expect((r).mode < 0, 0) ? spu_nat_init(&(r)) : (r).mode)
#endif
