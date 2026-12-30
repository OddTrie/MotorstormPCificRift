/* spu_pm.c -- see spu_pm.h */
#include <stdlib.h>
#include <stdio.h>
#include "spu_context.h"
#include "spu_pm.h"
#ifdef SPU_NJOB_OK
spu_nat g_nat_pm = { "PM", -1 };
SPU_THREAD_LOCAL int g_pm_expect;

enum { SETS = 0xDF0, ENTRIES = 0xEB0, INDEX = 0x11B0, USED = 0x1230, DIRTY = 0x1250, OWNED = 0x1270, TAGS = 0x1290, LOAD_STATE = 0x12A0,
       SLOT_LOAD = 0x12D0, SLOT_RUN = 0x12E0, SLOT_FINISH = 0x12F0, SLOT_DONE = 0x1300, NEXT_ENTRY = 0x13B0, LEFT = 0x13C0, COUNTER = 0x13E0, HEADER = 0x1440 };
#define FREE 0x80000000u
#define KEEP 0x40000000u
#define WRITE 0x20000000u
#define SHARED 0x10000000u
#define FILLED 0x08000000u
#define TAG_OF(s) ((s) >> 22 & 31u)

typedef struct { spu_context* ctx; uint8_t* ls; int dry; uint32_t ndma, lsa, ea, size, tag; } pm;
typedef struct { uint64_t w[4]; } kbmap;                /* KB 0 = the top bit of the first byte */

#define W(a) nj_w(p->ls, (a))
#define SW(a, v) nj_sw(p->ls, (a), (v))

NJ_I kbmap map_get(const uint8_t* ls, uint32_t a) { kbmap m; memcpy(&m, ls + a, 32); for (int i = 0; i < 4; i++) m.w[i] = __builtin_bswap64(m.w[i]); return m; }
NJ_I void map_put(uint8_t* ls, uint32_t a, kbmap m) { for (int i = 0; i < 4; i++) m.w[i] = __builtin_bswap64(m.w[i]); memcpy(ls + a, &m, 32); }
NJ_I uint64_t head_bits(int n) { return n <= 0 ? 0 : n >= 64 ? ~0ull : ~(~0ull >> n); }
NJ_I kbmap map_range(uint32_t at, uint32_t n) {
    kbmap m; for (int i = 0; i < 4; i++) m.w[i] = head_bits((int)(at + n) - 64 * i) & ~head_bits((int)at - 64 * i); return m;
}
NJ_I int map_hits(kbmap a, kbmap b) { return ((a.w[0] & b.w[0]) | (a.w[1] & b.w[1]) | (a.w[2] & b.w[2]) | (a.w[3] & b.w[3])) != 0; }
#define MAP_OP(name, expr) NJ_I void name(uint8_t* ls, uint32_t at, kbmap r) { kbmap m = map_get(ls, at); for (int i = 0; i < 4; i++) { const uint64_t a = m.w[i], b = r.w[i]; m.w[i] = (expr); } map_put(ls, at, m); }
MAP_OP(map_add, a | b)
MAP_OP(map_sub, a & ~b)

/* a set's fields */
#define FIRST(d) ((d) >> 24)
#define EACH(d) ((d) >> 16 & 255u)
#define COUNT(d) ((d) >> 8 & 127u)
#define BASE(d) ((d) & 255u)
#define SET(slot, k) (SETS + 64 * (slot) + 4 * (k))
NJ_I uint32_t mul16(uint32_t a, uint32_t b) { return (uint32_t)((int16_t)a * (int16_t)b); }

static int tag_done(pm* p, uint32_t mask) {
    spu_wrch(p->ctx, MFC_WrTagMask, nj_splat(mask)); spu_wrch(p->ctx, MFC_WrTagUpdate, nj_splat(0));
    return spu_rdch(p->ctx, MFC_RdTagStat)._u32[0] == mask;
}
static void dma(pm* p, uint32_t lsa, uint32_t ea, uint32_t size, uint32_t tag, uint32_t cmd) {
    p->ndma++; p->lsa = lsa; p->ea = ea; p->size = size; p->tag = tag;
    if (p->dry) return;
    spu_context* ctx = p->ctx;
    spu_wrch(ctx, MFC_LSA, nj_splat(lsa)); spu_wrch(ctx, MFC_EAL, nj_splat(ea)); spu_wrch(ctx, MFC_Size, nj_splat(size)); spu_wrch(ctx, MFC_TagID, nj_splat(tag));
    if (cmd == 0x40) spu_wrch(ctx, MFC_Cmd, nj_splat(0x40)); else if (cmd == 0x20) spu_wrch(ctx, MFC_Cmd, nj_splat(0x20)); else spu_wrch(ctx, MFC_Cmd, nj_splat(cmd));
}
/* a list transfer of nothing that only stops and raises the manager's interrupt */
static void signal_tag(pm* p, uint32_t tag) { dma(p, 0, 0x1510, 16, tag, 69); }
static void free_tag(pm* p, uint32_t tag) { SW(TAGS, W(TAGS) & ~(1u << tag)); }

/* Let go of a buffer kept from an earlier job: write it back first if it is dirty (0 = not yet
 * free), wait for its transfer (0 = still running), then forget it. */
static int evict(pm* p, uint32_t each, uint32_t entry, uint32_t kb, uint32_t tag) {
    const uint32_t s = W(entry), addr = W(entry + 4);
    if (s & WRITE) {
        uint32_t lsa = kb << 10, ea = addr & ~15u, left = s >> 4 & 0x3FFF0u;
        do { const uint32_t n = left > 0x4000 ? 0x4000 : left; dma(p, lsa, ea, n, tag, 0x20); left -= n; lsa += n; ea += n; } while (left);
        SW(entry, s & ~WRITE); SW(entry + 4, addr & ~WRITE); return 0;
    }
    if (TAG_OF(s)) { if (!tag_done(p, 1u << TAG_OF(s))) return 0; free_tag(p, TAG_OF(s)); }
    SW(entry, 0); map_sub(p->ls, DIRTY, map_range(kb, each));
    return 1;
}
/* A job is done with buffer n of set d: its KBs are free once the transfer is over */
static int unuse(pm* p, uint32_t d, uint32_t n, uint32_t s) {
    if (TAG_OF(s)) { if (!tag_done(p, 1u << TAG_OF(s))) return 0; if (!(s & KEEP)) free_tag(p, TAG_OF(s)); }
    map_sub(p->ls, USED, map_range(mul16(EACH(d), n) + FIRST(d), EACH(d)));
    return 1;
}

/* Work through the loading job's commands at `at`. Returns 1 if all are done, 0 = come back later. */
static uint32_t load_commands(pm* p, uint32_t prev, uint32_t slot, uint32_t at) {
    uint32_t signal = 0, all = 1;
    for (;; at += 8) {
        uint32_t c0; while (!(c0 = W(at))) at += 8;
        const uint32_t c1 = W(at + 4), type = c0 >> 9 & 7;
        if (type == 7) return all;
        const uint32_t set = c0 >> 5 & 15, d_at = SET(slot, set), d = W(d_at), index = (INDEX + BASE(d) + (c0 & 31)) & 0x3FFFFu;
        const uint32_t n0 = p->ls[index], jump = W(0x15B0 + 4 * type);
        if (jump == 0x1BE0) {                           /* a new set of buffers */
            const uint32_t count = c1 >> 8 & 255, each = c1 >> 16 & 255, next = W(NEXT_ENTRY);
            const kbmap m = map_range(c1 >> 24, each * count);
            if (map_hits(m, map_get(p->ls, OWNED))) { all = 0; continue; }
            map_add(p->ls, OWNED, m);
            SW(d_at, (c1 & 0xFFFFFF00u) | 0x8000u | (next & 255)); SW(at, 0); SW(at + 4, 0);
            const uint32_t cnt = count & 127;
            SW(NEXT_ENTRY, next + cnt); SW(LEFT, W(LEFT) - cnt);
            for (uint32_t k = 0; k < cnt; k++) { SW(ENTRIES + 8 * (next + k), FREE); SW(ENTRIES + 8 * (next + k) + 4, set); }
        } else if (jump == 0x1CB8) {                    /* a buffer, filled from memory */
            const uint32_t first = FIRST(d), each = EACH(d), count = COUNT(d), list = ENTRIES + 8 * BASE(d);
            uint32_t n = n0, kb = mul16(each, n0) + first, s, a;
            if (!(c0 & 0x10000)) {
                if (!d) { all = 0; continue; }
                const uint32_t q = W(SET(prev, set)), before = ENTRIES + 8 * BASE(q), same = (d >> 16) == (q >> 16);
                uint32_t k;
                /* the job before may have it already */
                for (k = 0; (c0 & 0x8000) && same && k < count; k++) {
                    const uint32_t o = W(before + 8 * k);
                    if ((o & KEEP) && (W(list + 8 * k) & FREE) && (W(before + 8 * k + 4) ^ c1) <= 15 && (o >> 8 & 0x3FFF) >= (c0 >> 18)) break;
                }
                if ((c0 & 0x8000) && same && k < count) {
                    const uint32_t o = W(before + 8 * k); s = o | FILLED; a = W(before + 8 * k + 4);
                    SW(before + 8 * k, (o & ~0x6FC00000u) | SHARED);
                    n = k; kb = mul16(k, each) + first; goto have;
                }
                /* else the free one that is cheapest to take */
                int32_t best = 0; uint32_t pick = 0; const kbmap used = map_get(p->ls, USED), dirty = map_get(p->ls, DIRTY); const uint32_t now = W(COUNTER);
                for (k = 0; k < count; k++) {
                    const uint32_t t = W(list + 8 * k);
                    if (!(t & FREE)) continue;
                    const kbmap m = map_range(mul16(k, each) + first, each);
                    const int is_dirty = map_hits(m, dirty);
                    if (map_hits(m, used) || (is_dirty && signal)) continue;
                    const uint32_t age = k < COUNT(q) ? (now - t) & 255u : 255u;
                    const int32_t score = (int32_t)(((same ? W(before + 8 * k) & KEEP : 0) ^ (age | SHARED)) | (is_dirty ? 0 : WRITE));
                    if (score > best) { best = score; pick = k; }
                }
                if (!best) { all = 0; continue; }
                n = pick; kb = mul16(each, pick) + first;
                a = count ? W(list + 8 * (count - 1) + 4) : W(list + 8 * n0 + 4);
            } else a = W(list + 8 * n0 + 4);
            {   /* what the job before still keeps there has to go */
                const uint32_t h = W(HEADER + 32 * prev + 4); uint32_t busy = 0, stop = 0;
                if (h & 0xFFFF) for (uint32_t i = 32 * prev; i < h >> 16; i++) {
                    const uint32_t e = ENTRIES + 256 * prev + 8 * (i - 32 * prev), t = W(e), ta = W(e + 4);
                    if (!(t & KEEP)) continue;
                    const uint32_t q = W(SET(prev, ta & 15)), at_kb = mul16(EACH(q), i - BASE(q)) + FIRST(q);
                    const int other = (ta ^ c1) > 15;
                    if ((t & FILLED) && !other) { stop = 1; break; }
                    if (other && !((int32_t)(kb + each) > (int32_t)at_kb && (int32_t)(at_kb + EACH(q)) > (int32_t)kb)) continue;
                    if (!evict(p, EACH(q), e, at_kb, 3)) busy = 1;
                    signal = busy;
                }
                if (stop) { all = 0; continue; }
                if (busy) {                             /* keep the choice for the next time */
                    SW(at, c0 | 0x10000u); SW(list + 8 * n, FILLED); SW(list + 8 * n + 4, a);
                    p->ls[index] = (uint8_t)n; all = 0; continue;
                }
                s = FILLED | (c0 >> 10 & 0x3FFF00u); a = (c1 & ~15u) | (a & 15u);
            }
            if (c0 & 0x8000) {
                if (!tag_done(p, 0x20)) { all = 0; continue; }
                const uint32_t lsa = kb << 10; uint32_t size = s >> 4 & 0x3FFF0u, ea = a & ~15u;
                if (c0 & 0x4000) {                      /* scattered: the list goes to the end of the buffer */
                    const uint32_t l = ((kb + each) << 10) - size - ((c1 & 7) << 4);
                    dma(p, l, ea, size, 1, 0x40); dma(p, lsa, l, size, 1, 0x45);
                } else for (uint32_t to = lsa; ; ) {
                    const uint32_t part = size < 0x4000 ? size : 0x4000;
                    dma(p, to, ea, part, 1, 0x40); to += part; ea += part;
                    if (size < 0x4000) break;
                    size -= 0x4000;
                }
            }
        have:;
            const uint32_t keep = (c0 & 0x3000) << 17;
            if (keep) nj_sh(p->ls, HEADER + 32 * slot + 6, 0xFFFF);
            const kbmap m = map_range(kb, each);
            const uint32_t e = list + 8 * n;
            SW(e, (s & ~0x600000FFu) | keep | (W(COUNTER) & 255u)); SW(e + 4, a);
            p->ls[index] = (uint8_t)n; SW(at, 0); SW(at + 4, 0);
            map_add(p->ls, USED, m); if (keep) map_add(p->ls, DIRTY, m); else map_sub(p->ls, DIRTY, m);
        } else if (jump == 0x21E8) {                    /* give up sets */
            if (!all) continue;
            SW(at, 0); SW(at + 4, 0);
            for (uint32_t left = c1; left; ) {
                const uint32_t k = 31 - __builtin_clz(left), x = W(SET(slot, k)); left &= ~(1u << k);
                SW(SET(slot, k), x & ~0x8000u); map_sub(p->ls, OWNED, map_range(FIRST(x), EACH(x) * COUNT(x)));
            }
        } else if (jump == 0x2288) {                    /* one more thing to signal at the end */
            const uint32_t h = HEADER + 32 * slot, n = W(h + 12);
            SW(at, 0); SW(at + 4, 0); SW(h + 12, n + 1); SW(h + 16 + 4 * (n & 3), c1);
        } else if (jump == 0x22D4) {                    /* the job's code: ready to run */
            if (signal) signal_tag(p, 3);
            if (all) {
                const uint32_t kb = mul16(EACH(d), n0) + FIRST(d);
                nj_sq(p->ls, 0x1310, nj_splat(d_at)); nj_sq(p->ls, 0x1320, nj_splat(kb << 10));
                nj_sq(p->ls, 0x1350, nj_splat((at + 8) + ((at + 8) & 8))); nj_sq(p->ls, 0x13D0, nj_splat(W(0x1420) >> 28));
            }
            return all;
        } else return 2;                                /* unknown: cannot happen with this game's manager */
    }
}

/* Where buffer n of a set is: {set, n, DMA tag}, {KB at << 24 | KB << 8}, memory address, size */
static int get_buffer(pm* p, u128* r) {
    const uint32_t set = r[1]._u32[0], n = r[2]._u32[0], slot = W(SLOT_RUN), d = W(SET(slot, set));
    const uint32_t i = p->ls[(INDEX + BASE(d) + n) & 0x3FFFFu]; uint32_t e = ENTRIES + 8 * (BASE(d) + i), s = W(e);
    const uint32_t kb = mul16(EACH(d), i) + FIRST(d), addr = W(e + 4) & ~15u, size = (s >> 8 & 0x3FFF) << 4;
    if (set > 15 || n > 255 || r[1]._u32[1] >> 8) return 0;
    if (s & SHARED) { e = ENTRIES + 8 * (BASE(W(SETS + 64 * W(SLOT_LOAD))) + i); s = W(e); }
    uint32_t tag = TAG_OF(s);
    if (!tag && r[3]._u32[0]) {
        const uint32_t busy = W(TAGS); if (busy == 0xFFFFFFFFu) return 0;      /* waits for one: the lifted code does that */
        tag = 31 - __builtin_clz(~busy); SW(TAGS, busy | 1u << tag);
        SW(e, (s & ~0x07C00000u) | tag << 22);
    }
    r[0]._u32[0] = set << 24 | n << 16 | tag; r[0]._u32[1] = kb << 24 | EACH(d) << 8; r[0]._u32[2] = addr; r[0]._u32[3] = size;
    return 1;
}
static int release_buffer(pm* p, u128* r) {
    const uint32_t slot = W(SLOT_RUN), d = W(SET(slot, r[1]._u32[0])), i = p->ls[(INDEX + BASE(d) + r[2]._u32[0]) & 0x3FFFFu], e = ENTRIES + 8 * (BASE(d) + i), s = W(e);
    if (TAG_OF(s) && !tag_done(p, 1u << TAG_OF(s))) return 0;     /* waits with interrupts on: lifted */
    SW(e, 0); SW(e + 4, 0);
    unuse(p, d, i, s);
    return 1;
}
/* write back / forget what the finished job kept */
static void flush_done(pm* p, u128* r) {
    const uint32_t slot = W(SLOT_DONE), h = W(HEADER + 32 * slot + 4); uint32_t open = 0;
    if (h & 0xFFFF) {
        for (uint32_t k = 0; ; ) {
            const uint32_t e = ENTRIES + 256 * slot + 8 * k, s = W(e);
            if (s & KEEP) { const uint32_t d = W(SET(slot, W(e + 4) & 15)); evict(p, EACH(d), e, mul16(EACH(d), 32 * slot + k - BASE(d)) + FIRST(d), 5); open = 1; }   /* signals even when it is already free, as the original does */
            if (32 * slot + ++k == h >> 16) break;
        }
        if (open) { signal_tag(p, 5); r[0] = nj_splat(69); return; }
    }
    r[0] = nj_splat(0xFFFFFFFFu);
}
/* the job's buffers after it ran: *open = some transfers are still going, *kept = some stay for the next job */
static void finish_buffers(pm* p, uint32_t slot, uint32_t* open, uint32_t* kept) {
    const uint32_t end = W(HEADER + 32 * slot + 4) >> 16; *open = *kept = 0;
    for (uint32_t i = 32 * slot; (int16_t)end > (int16_t)i; i++) {
        const uint32_t e = ENTRIES + 256 * slot + 8 * (i - 32 * slot), s = W(e);
        if (!s) continue;
        if (s & FREE) { SW(e, 0); continue; }
        *kept |= s & KEEP;
        if (s & FILLED) {
            const uint32_t d = W(SET(slot, W(e + 4) & 15));
            if (!unuse(p, d, i - BASE(d), s)) { *open = 1; continue; }
            SW(e, s & ~FILLED);
        }
        if (!(s & KEEP)) SW(e, 0);
    }
}
/* The job that just ended kept buffers: hand its sets to the running job where nothing is in
 * their way, and the entries it still has in the same place */
static void reuse_kept(pm* p) {
    const uint32_t run = W(SLOT_RUN), done = W(SLOT_DONE); kbmap mine = {{0}};
    /* only every fourth set is looked at: the original forgets to rotate the word it loads */
    for (uint32_t k = 0; k < 16; k += 4) { const uint32_t d = W(SET(run, k)); const kbmap m = map_range(FIRST(d), mul16(COUNT(d), EACH(d))); for (int i = 0; i < 4; i++) mine.w[i] |= m.w[i]; }
    uint32_t next = W(NEXT_ENTRY);
    for (uint32_t k = 0; k < 16; k++) {
        const uint32_t d = W(SET(done, k)), left = W(LEFT);
        if (!d || W(SET(run, k)) || COUNT(d) > left) continue;
        const uint32_t at = next; next += COUNT(d);
        if (map_hits(map_range(FIRST(d), mul16(EACH(d), COUNT(d))), mine)) continue;
        nj_sh(p->ls, HEADER + 32 * run + 6, 0xFFFF); SW(LEFT, left - COUNT(d)); SW(NEXT_ENTRY, next);
        SW(SET(run, k), (d & ~255u) | (at & 255u));
        for (uint32_t j = 0; j < COUNT(d); j++) { SW(ENTRIES + 8 * (at + j), FREE); SW(ENTRIES + 8 * (at + j) + 4, k); }
    }
    const uint32_t end = W(NEXT_ENTRY);
    for (uint32_t i = 32 * run; i != end; i++) {
        const uint32_t e = ENTRIES + 256 * run + 8 * (i - 32 * run), set = W(e + 4) & 15;
        if (!(W(e) & FREE)) continue;
        const uint32_t d = W(SET(run, set)), q = W(SET(done, set)), o = ENTRIES + 8 * (BASE(q) + i - BASE(d)), t = W(o), ta = W(o + 4);
        if ((d >> 16) != (q >> 16) || !(t & KEEP)) continue;
        SW(e, t & ~FILLED); SW(e + 4, ta);
        SW(o, t & FILLED ? t & ~0x67C00000u : 0);
    }
}
/* the ended job's KBs no longer belong to it */
static void disown(pm* p, uint32_t slot) {
    for (uint32_t k = 0; k < 16; k++) {
        const uint32_t d = W(SET(slot, k));
        if (d & 0x8000u) { SW(SET(slot, k), d & ~0x8000u); map_sub(p->ls, OWNED, map_range(FIRST(d), mul16(EACH(d), COUNT(d)))); }
    }
}

#include "spu_pm_kernel.h"
static int run(pm* p, int which, u128* r) {
    uint32_t open, kept;
    switch (which) {
    case PM_LOAD: { const uint32_t v = load_commands(p, r[0]._u32[0], r[1]._u32[0], r[2]._u32[0]); r[0] = nj_splat(v ? ~0u >> 31 : 0); return 1; }
    case PM_GET: return get_buffer(p, r);
    case PM_RELEASE: return release_buffer(p, r);
    case PM_FLUSH: flush_done(p, r); return 1;
    case PM_FINISH: finish_buffers(p, W(SLOT_FINISH), &open, &kept); r[8] = nj_splat(open ? ~0u : 0); r[9] = nj_splat(kept); return 1;
    case PM_REUSE: reuse_kept(p); r[0] = nj_q(p->ls, NEXT_ENTRY); return 1;
    case PM_DISOWN: disown(p, W(SLOT_DONE)); return 1;
    case PM_GRAB: job_grab(p); return 1;
    case PM_DONE: r[0] = nj_splat(job_finish(p) ? ~0u : 0); return 1;
    }
    return 0;
}

static SPU_THREAD_LOCAL uint8_t* t_copy;
static SPU_THREAD_LOCAL int t_busy;
static SPU_THREAD_LOCAL u128 t_r[10];
/* only the first word of these means anything */
static int word_only(uint32_t a) { a &= ~15u; return a == TAGS || (a >= SLOT_NEXT && a <= SLOT_DONE) || a == COUNTER || a == CMDS_AT || a == SYNC_AT || a == POLL_AT || a == NEXT_ENTRY || a == LEFT || a == 0x1310 || a == 0x1320 || a == 0x1350 || a == 0x13D0; }
static void compare(spu_context* ctx, int which, int bad) {
    static volatile long shown; uint32_t n = 0, first = 0;
    for (uint32_t a = SETS; a < 0x1600; a += 4) if (memcmp(t_copy + a, ctx->ls + a, 4) && !((a & 15) && word_only(a)) && !(a >= 0x14E0 && a < 0x1510) && !(a >= 0x1570 && a < 0x15B0)) { if (!n++) first = a; }
    if ((n || bad) && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 40)
        fprintf(stderr, "[pm] %d: %u words differ, first %04X lifted %08X native %08X%s\n", which, n, first, nj_w(ctx->ls, first), nj_w(t_copy, first), bad ? ", result or DMA differs" : "");
    spu_nat_note(&g_nat_pm, n || bad, 0, 1);
}
void spu_pm_part_end(spu_context* ctx) {
    const int which = g_pm_expect - 1; g_pm_expect = 0;
    compare(ctx, which, which == PM_FINISH && (!!t_r[8]._u32[0] != !!ctx->gpr[11]._u32[0] || !!t_r[9]._u32[0] != !!ctx->gpr[12]._u32[0]));
}
/* a manager polling an empty queue is stopped in the middle (spu_dma.h) and started again */
void spu_pm_fresh(void) { t_busy = g_pm_expect = g_pm_rec = 0; }
int spu_pm_run(spu_context* ctx, int which, void (SPU_FN *lifted)(spu_context*)) {
    if (t_busy || g_pm_expect) return 0;
    u128 r[10]; memcpy(r, &ctx->gpr[3], sizeof r);
    pm p = { ctx, ctx->ls, 0, 0, 0, 0, 0, 0 };
    if (SPU_NAT_MODE(g_nat_pm) != 2) {
        if (!run(&p, which, r)) return 0;
        ctx->gpr[3] = r[0];
        if (which == PM_FINISH) { ctx->gpr[11] = r[8]; ctx->gpr[12] = r[9]; }
        return 1;
    }
    if (!t_copy && !(t_copy = (uint8_t*)malloc(0x40000))) return 0;
    memcpy(t_copy, ctx->ls, 0x40000); p.ls = t_copy; p.dry = 1;
    if (which == PM_GRAB || which == PM_DONE) {                     /* the original first: the native code runs on what its lock lines held */
        const uint32_t back = ctx->gpr[0]._u32[0]; const int ie = ctx->int_enable;
        { extern int g_dma_src_on; g_dma_src_on = 1; } t_got.n = t_got.at = t_saw.n = t_saw.at = t_saw.bad = 0; ctx->int_enable = 0; t_busy = 1; g_pm_rec = 1; ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, back); ctx->host_depth--; g_pm_rec = 0; t_busy = 0; ctx->int_enable = ie;
        if (t_saw.bad) { spu_nat_note(&g_nat_pm, 0, __LINE__, 1); return 1; }
        run(&p, which, r); int bad = t_saw.bad || t_saw.at != t_saw.n;
        if (which == PM_DONE && !!r[0]._u32[0] != !!ctx->gpr[3]._u32[0]) bad = 1;
        if (memcmp(t_copy + 0x80, ctx->ls + 0x80, 0x100) || memcmp(t_copy + 0xC00, ctx->ls + 0xC00, 0x180)) bad = 1;
        compare(ctx, which, bad); return 1;
    }
    if (!run(&p, which, r)) { spu_nat_note(&g_nat_pm, 0, __LINE__, 1); return 0; }
    if (!lifted) { memcpy(t_r, r, sizeof t_r); g_pm_expect = which + 1; return 0; }
    const uint32_t ret = which == PM_FLUSH ? ctx->gpr[4]._u32[0] : ctx->gpr[0]._u32[0];
    t_busy = 1; ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, ret); ctx->host_depth--; t_busy = 0;
    int bad = 0;
    if (which == PM_LOAD || which == PM_FLUSH) bad = r[0]._u32[0] != ctx->gpr[3]._u32[0];
    if (which == PM_GET) bad = memcmp(r, &ctx->gpr[3], 16) != 0;
    if (p.ndma && (p.ea != ctx->mfc_eal || p.size != ctx->mfc_size || p.tag != ctx->mfc_tag)) bad = 1;
    compare(ctx, which, bad);
    return 1;
}
#else       /* the converted job manager runs; nothing to record or take over */
SPU_THREAD_LOCAL int g_pm_rec;
void spu_pm_got(uint32_t ea, uint32_t size) { (void)ea; (void)size; }
void spu_pm_saw(spu_context* ctx, uint32_t v) { (void)ctx; (void)v; }
int spu_pm_takes(spu_context* ctx, uint32_t pc) { (void)ctx; (void)pc; return 0; }
#endif
