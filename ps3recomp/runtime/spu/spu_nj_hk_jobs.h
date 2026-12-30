/* The collision task's contacts, heap, locks and job queue (07318..09958, 0FC20..107C0, 11300..12B50): everything it shares
 * with the other tasks. Included by spu_nj_hk_impl.h after spu_nj_hk_events.h.
 * The contacts of a pair (266A0): +2 bytes in main memory, +4 how many, +6 room, +8/+9 extra words of each body, +A bytes of
 * an extra, +C the most there may be, +10 what changed; +30 points { place, normal } of 32 bytes, behind them the extras.
 * Which contact has which name: 26760 { how many names, .., +20 a byte for each: the contact, or FF }. */

/* the queue is the same code in each task: where this one has its clock, the line of a semaphore, its memory, and the calls of finish and pop */
typedef struct { uint32_t clock, line, mem, done, pop; } hk_own;
static const hk_own* hk_mine(const spu_context* ctx) {
    static const hk_own own[4] = { { 0x27830, 0x29980, 0x27800, 0x11A24, 0x11B94 }, { 0x194C0, 0x1B600, 0x19490, 0x169EC, 0x16B5C }, { 0x25120, 0x27280, 0x250F0, 0x12C5C, 0x12DCC }, { 0x15740, 0x17880, 0x15710, 0x1040C, 0x1057C } };
    return &own[ctx->image_id == 5 ? 1 : ctx->image_id == 7 ? 2 : ctx->image_id == 8 ? 3 : 0];
}

/* --- main memory by the word --- */
static uint32_t hk_fence(spu_context* ctx, uint32_t tag) { spu_wrch(ctx, MFC_WrTagMask, nj_splat(1u << tag)); return 1u << tag; }
static int hk_give(spu_context* ctx, uint32_t v) { ctx->gpr[3] = nj_splat(v); return 1; }
int hk_fetch_wait(spu_context* ctx) { const uint32_t tag = HR(7); hk_dma(ctx, HR(3), HR(4) & ~15u, HR(5), 0x40); return hk_give(ctx, hk_fence(ctx, tag)); }       /* 11300 */
int hk_store_wait(spu_context* ctx) { const uint32_t tag = HR(7); hk_dma(ctx, HR(4), HR(3) & ~15u, HR(5), 0x20); return hk_give(ctx, hk_fence(ctx, tag)); }       /* 11350, 113A0 */
static uint32_t hk_word_at(spu_context* ctx, uint32_t ea) { const uint32_t t = HR(1) - 16 + (ea & 15); hk_dma(ctx, t, ea, 4, 0x40); return nj_w(ctx->ls, t); }
static void hk_word_to(spu_context* ctx, uint32_t ea, uint32_t v) { const uint32_t t = HR(1) - 16 + (ea & 15); nj_sw(ctx->ls, t, v); hk_dma(ctx, t, ea, 4, 0x20); }
int hk_word_add(spu_context* ctx) {                             /* 11478: not atomic */
    const uint32_t ea = HR(3), tag = HR(5), v = hk_word_at(ctx, ea) + HR(4); hk_word_to(ctx, ea, v); hk_fence(ctx, tag); return hk_give(ctx, v);
}
int hk_word_read(spu_context* ctx) { const uint32_t tag = HR(4), v = hk_word_at(ctx, HR(3)); hk_fence(ctx, tag); return hk_give(ctx, v); }     /* 115C8 */
int hk_word_write(spu_context* ctx) { const uint32_t tag = HR(5); hk_word_to(ctx, HR(3), HR(4)); return hk_give(ctx, hk_fence(ctx, tag)); }   /* 113F0 */
int hk_byte_write(spu_context* ctx) {                           /* 11540 */
    const uint32_t ea = HR(3), tag = HR(5), t = HR(1) - 16 + (ea & 15); ctx->ls[t & 0x3FFFF] = (uint8_t)HR(4); hk_dma(ctx, t, ea, 1, 0x20); return hk_give(ctx, hk_fence(ctx, tag));
}

uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel);
/* --- waiting for a line to change, and waking those who wait. While comparing nobody waits: the lines are the recorded ones. --- */
#define HK_LOST (g_hk_rec == 2 && t_line.bad)
static uint32_t hk_watch(spu_context* ctx) {
    if (g_hk_rec == 2) return 0;
    const uint32_t was = spu_rdch(ctx, SPU_RdEventMask)._u32[0]; spu_wrch(ctx, SPU_WrEventMask, nj_splat(0));
    if (spu_rchcnt(ctx, SPU_RdEventStat)) spu_wrch(ctx, SPU_WrEventAck, spu_rdch(ctx, SPU_RdEventStat));
    spu_wrch(ctx, SPU_WrEventMask, nj_splat(0x400)); return was;
}
static void hk_changed(spu_context* ctx) { if (g_hk_rec != 2) spu_wrch(ctx, SPU_WrEventAck, spu_rdch(ctx, SPU_RdEventStat)); }
static void hk_unwatch(spu_context* ctx, uint32_t was) { if (g_hk_rec != 2) spu_wrch(ctx, SPU_WrEventMask, nj_splat(was)); }
static uint32_t hk_event(spu_context* ctx, uint32_t port, uint32_t a, uint32_t b) {            /* 25A10: an event for the PPU */
    if ((port & 255) > 63) return 0x80010002u;
    if (g_hk_rec == 2) return 0;
    if (spu_rchcnt(ctx, SPU_RdInMbox)) return 0x8001000Au;
    spu_wrch(ctx, SPU_WrOutMbox, nj_splat(b)); spu_wrch(ctx, SPU_WrOutIntrMbox, nj_splat(port << 24 | (a & 0xFFFFFF))); return spu_rdch(ctx, SPU_RdInMbox)._u32[0];
}
int hk_event_out(spu_context* ctx) { return hk_give(ctx, hk_event(ctx, HR(3), HR(4), HR(5))); }
int hk_add_to(spu_context* ctx) {                               /* 127B0: r3 the line's buffer */
    uint8_t* const ls = ctx->ls; const uint32_t buf = HR(3), ea = ctx->gpr[4]._u32[1], n = HR(5), at = buf + (ea & 124); uint32_t was; if (buf & 127) return 0;
    do { hk_atomic(ctx, HL_GET, buf, ea); was = HW(at); HSW(at, was + n); } while (hk_atomic(ctx, HL_PUT, buf, ea)); return hk_give(ctx, was);
}
/* a semaphore { port, how many wait, count } : 12498 up, 12610 down */
static void hk_sem_up(spu_context* ctx, uint32_t ea, uint32_t n) {
    uint8_t* const ls = ctx->ls; const uint32_t L = hk_mine(ctx)->line, at = L + (ea & 124); uint32_t w, k;
    do { hk_atomic(ctx, HL_GET, L, ea); w = HW(at); k = w >> 16 & 255; if ((int32_t)k > (int32_t)n) k = n; HSW(at, w + n - (k << 16)); } while (hk_atomic(ctx, HL_PUT, L, ea));
    while (k--) hk_event(ctx, w >> 24, w >> 24, 0);
}
static void hk_sem_down(spu_context* ctx, uint32_t ea) {
    uint8_t* const ls = ctx->ls; const uint32_t L = hk_mine(ctx)->line, at = L + (ea & 124), was = hk_watch(ctx);
    for (;;) {
        hk_atomic(ctx, HL_GET, L, ea); const uint32_t w = HW(at);
        if (!(w & 0xFFFF)) { if (HK_LOST) break; hk_changed(ctx); continue; }
        HSW(at, w - 1); if (!hk_atomic(ctx, HL_PUT, L, ea)) break;
    }
    hk_unwatch(ctx, was);
}
int hk_up(spu_context* ctx) { hk_sem_up(ctx, HR(3), HR(4)); return 1; }
int hk_down(spu_context* ctx) { hk_sem_down(ctx, HR(3)); return 1; }
/* a lock of two halfwords: whose turn it is, and the next number to draw */
static uint32_t hk_line_room(spu_context* ctx) { return (HR(1) - 480) & 0x3FF80u; }
static void hk_lock(spu_context* ctx, uint32_t ea) {
    uint8_t* const ls = ctx->ls; const uint32_t b = hk_line_room(ctx), at = b + (ea & 124); uint32_t mine;
    do { hk_atomic(ctx, HL_GET, b, ea); mine = nj_h(ls, at + 2); HSH(at + 2, mine + 1); } while (hk_atomic(ctx, HL_PUT, b, ea));
    do hk_atomic(ctx, HL_GET, b, ea); while (nj_h(ls, at) != mine && !HK_LOST);
    hk_atomic(ctx, HL_PUT, b, ea);
}
static void hk_unlock(spu_context* ctx, uint32_t ea) {
    uint8_t* const ls = ctx->ls; const uint32_t b = hk_line_room(ctx), at = b + (ea & 124);
    do { hk_atomic(ctx, HL_GET, b, ea); HSH(at, nj_h(ls, at) + 1); } while (hk_atomic(ctx, HL_PUT, b, ea));
}
int hk_lock_it(spu_context* ctx) { const uint32_t ea = ctx->gpr[3]._u32[1]; if (!ea || (ea & 3)) return 0; hk_lock(ctx, ea); return hk_give(ctx, 0); }
int hk_unlock_it(spu_context* ctx) { const uint32_t ea = ctx->gpr[3]._u32[1]; if (!ea || (ea & 3)) return 0; hk_unlock(ctx, ea); return hk_give(ctx, 0); }

/* --- the heap in main memory, 17 lists by size. Here: +50 + 48 * list { 8 blocks, +20 how many }, +24 how many to keep. There:
 * 256 bytes a list: a line { word: slots taken 0..14 (of 4 blocks each), 30 someone waits, 31 locked; +10 slots 8..14 }, slots 0..7. --- */
static int hk_high(uint32_t v) { return 31 - (int)__builtin_clz(v); }
static void hk_heap_flush_(spu_context* ctx, uint32_t h, uint32_t list, uint32_t also) {
    uint8_t* const ls = ctx->ls; const uint32_t L = h + 48 + 48 * list, ea = HW(h) + 256 * list, out = (HR(1) - 640) & 0x3FFF0u, b = hk_line_room(ctx);
    uint32_t k = HW(L + 32), n = 0;
    for (uint32_t i = 0; i < 8; i++) HSW(out + 4 * i, 0);
    while (k) { const uint32_t p = HW(L + 4 * --k); if (!p) break; HSW(out + 4 * n++, p); }
    HSQ(L + 32, nj_splat(k)); const uint32_t was = hk_watch(ctx);
    for (uint32_t g = (n + 3) >> 2; g && !HK_LOST;) {
        hk_atomic(ctx, HL_GET, b, ea); const uint32_t w = HW(b), free = 0x7FFF & ~w, lock = w & 0x80000000u; const int top = free ? hk_high(free) : -1;
        if (top > 7) { HSW(b, w ^ 1u << top); HSQ(b + 16 * top - 112, HQ(out + 16 * (g - 1))); if (!(hk_atomic(ctx, HL_PUT, b, ea) & 1)) g--; }
        else if (top >= 0 && !lock) {
            HSW(b, w ^ 0x80000000u); if (hk_atomic(ctx, HL_PUT, b, ea) & 1) continue;
            g--; hk_dma(ctx, out + 16 * g, ea + 128 + 16 * top, 16, 0x20); hk_fence(ctx, 9);
            do { hk_atomic(ctx, HL_GET, b, ea); HSW(b, HW(b) ^ (0x80000000u | 1u << top)); } while (hk_atomic(ctx, HL_PUT, b, ea) & 1);
        } else if (!(lock | (w & 0x40000000u))) { HSW(b, w | 0x40000000u); if (!(hk_atomic(ctx, HL_PUT, b, ea) & 1)) hk_event(ctx, 10, list, HW(h + 0x360 + 4 * list)); }
        else hk_changed(ctx);
    }
    hk_unwatch(ctx, was);
    if (also) { k = HW(L + 32); HSW(L + 4 * k, also); HSQ(L + 32, nj_splat(k + 1)); }
}
static u128 hk_heap_four(spu_context* ctx, uint32_t h, uint32_t list) {                       /* 4 blocks from main memory */
    uint8_t* const ls = ctx->ls; const uint32_t ea = HW(h) + 256 * list, b = hk_line_room(ctx), was = hk_watch(ctx); u128 four = nj_splat(0);
    while (!HK_LOST) {
        hk_atomic(ctx, HL_GET, b, ea); const uint32_t w = HW(b), used = w & 0x7FFF, lock = w & 0x80000000u; const int top = used ? hk_high(used) : -1;
        if (top > 7) { HSW(b, w ^ 1u << top); four = HQ(b + 16 * top - 112); if (!(hk_atomic(ctx, HL_PUT, b, ea) & 1)) break; }
        else if (top >= 0 && !lock) {
            HSW(b, w | 0x80000000u); if (hk_atomic(ctx, HL_PUT, b, ea) & 1) continue;
            hk_dma(ctx, HA(0x277F0), ea + 128 + 16 * top, 16, 0x40); hk_fence(ctx, 9); four = HQ(HA(0x277F0));
            do { hk_atomic(ctx, HL_GET, b, ea); HSW(b, HW(b) ^ (0x80000000u | 1u << top)); } while (hk_atomic(ctx, HL_PUT, b, ea) & 1);
            break;
        } else if (!(lock | (w & 0x40000000u))) { HSW(b, w | 0x40000000u); if (!(hk_atomic(ctx, HL_PUT, b, ea) & 1)) hk_event(ctx, 10, list, HW(h + 0x360 + 4 * list)); }
        else hk_changed(ctx);
    }
    hk_unwatch(ctx, was); return four;
}
static uint32_t hk_heap_fill(spu_context* ctx, uint32_t h, uint32_t list) {
    uint8_t* const ls = ctx->ls; const uint32_t L = h + 48 + 48 * list; const u128 four = hk_heap_four(ctx, h, list);
    for (int i = 1; i < 4; i++) if (four._u32[i]) { const uint32_t k = HW(L + 32); HSW(L + 4 * k, four._u32[i]); HSQ(L + 32, nj_splat(k + 1)); }
    return four._u32[0];
}
static uint32_t hk_heap_list(const uint8_t* ls, uint32_t h, uint32_t size) { return size > 512 ? HW(h + 0x5A8 + 4 * ((size - 1) >> 10)) : HB(h + 0x3A4 + size); }
static void hk_heap_free_(spu_context* ctx, uint32_t h, uint32_t p, uint32_t size) {
    uint8_t* const ls = ctx->ls; if (!p) return;
    const uint32_t list = hk_heap_list(ls, h, size), L = h + 48 + 48 * list, k = HW(L + 32);
    if ((int32_t)HW(h + 0x24) > (int32_t)k) { HSW(L + 4 * k, p); HSQ(L + 32, nj_splat(k + 1)); } else hk_heap_flush_(ctx, h, list, p);
}
static uint32_t hk_heap_alloc_(spu_context* ctx, uint32_t h, uint32_t size) {
    uint8_t* const ls = ctx->ls; const uint32_t list = hk_heap_list(ls, h, size), L = h + 48 + 48 * list, k = HW(L + 32);
    if (k) { HSQ(L + 32, nj_splat(k - 1)); const uint32_t p = HW(L + 4 * (k - 1)); if (p) return p; }
    return hk_heap_fill(ctx, h, list);
}
int hk_heap_flush(spu_context* ctx) { hk_heap_flush_(ctx, HR(3), HR(4), HR(5)); return 1; }
int hk_heap_flush_all(spu_context* ctx) { const uint32_t h = HR(3); for (int i = 16; i >= 0; i--) if (nj_w(ctx->ls, h + 0x50 + 48 * i)) hk_heap_flush_(ctx, h, (uint32_t)i, 0); return 1; }
int hk_heap_free(spu_context* ctx) { if ((int32_t)HR(5) > 8192) return 0; hk_heap_free_(ctx, HR(3), HR(4), HR(5)); return 1; }
int hk_heap_more(spu_context* ctx) { return hk_give(ctx, hk_heap_fill(ctx, HR(3), HR(4))); }
int hk_heap_alloc(spu_context* ctx) { if ((int32_t)HR(4) > 8192) return 0; return hk_give(ctx, hk_heap_alloc_(ctx, HR(3), HR(4))); }

/* --- contacts --- */
#define HK_EXTRA(A, i) ((A) + 48 + 32 * nj_h(ls, (A) + 6) + (i) * HB((A) + 10))
static u128 hk_less(u128 a, uint32_t n) { for (int i = 0; i < 4; i++) a._u32[i] -= n; return a; }
/* what a pair with this many contacts costs the solver: a second contact makes a pair of them, and the first pair needs a head */
static void hk_cost(uint8_t* ls, uint32_t info, uint32_t p, uint32_t bytes, uint32_t one, int sign) {
    HSQ(info + 32, hk_less(HQ(info + 32), 0u - sign * bytes)); HSQ(info + 48, hk_less(HQ(info + 48), 0u - sign * one)); HSQ(info + 64, hk_less(HQ(info + 64), 0u - sign * one));
    HSH(p + 20, nj_h(ls, p + 20) + sign * bytes); HSH(p + 22, nj_h(ls, p + 22) + sign * one); HSH(p + 24, nj_h(ls, p + 24) + sign * one);
}
/* 09600: the list of a pair has moved: whoever points at it, here or in main memory */
static void hk_list_moved(spu_context* ctx, uint32_t m, uint32_t from, uint32_t to, uint32_t size) {
    uint8_t* const ls = ctx->ls; const uint32_t p = HW(m + 40), t = HR(1) - 64; uint32_t at = HW(m + 16);
    if (at == from) HSW(m + 16, to);
    else if (at) for (;;) {
        hk_dma(ctx, t, at & ~15u, 32, 0x40); hk_fence(ctx, 14); const uint32_t next = HW(t + 20); if (next != from) { at = next; continue; }
        HSW(t + 20, to); HSH(t + 18, size); hk_dma(ctx, t, at & ~15u, 32, 0x20); hk_fence(ctx, 14); return;
    }
    if (p) { HSW(p + 12, to); HSH(p + 16, size); }
}
/* 09730: room for one more, in a block twice the size if need be */
static uint32_t hk_one_more(spu_context* ctx, uint32_t list, int* moved) {
    uint8_t* const ls = ctx->ls; const uint32_t A = HW(0x266A0), n = nj_h(ls, A + 4), bytes = HB(A + 10);
    if (nj_h(ls, A + 6) <= n) {
        uint32_t room = 2 * (n > 1 ? n : 2); if (room > nj_h(ls, A + 12)) room = nj_h(ls, A + 12);
        hk_heap_free_(ctx, HW(0x277E0), list, nj_h(ls, A + 2));
        const uint32_t from = HK_EXTRA(A, 0); HSH(A + 6, room); const uint32_t to = HK_EXTRA(A, 0);
        for (int32_t i = (int32_t)n - 1; i >= 0; i--) for (uint32_t k = 0; k < bytes >> 2; k++) HSW(to + i * bytes + 4 * k, HW(from + i * bytes + 4 * k));
        const uint32_t size = (room * (4 * (HB(A + 8) + HB(A + 9)) + 52) + 63) & ~15u; list = hk_heap_alloc_(ctx, HW(0x277E0), size);
        HSH(A + 2, size); HSH(A + 6, room); *moved = 1;
    }
    HSH(A + 4, n + 1); const uint32_t x = HK_EXTRA(A, n); for (uint32_t k = 0; k < bytes >> 2; k++) HSW(x + 4 * k, 0);
    return list;
}
/* 08090: a new contact's name; its point and its extra */
static uint32_t hk_slot(spu_context* ctx, uint32_t m, uint32_t info, uint32_t* point, uint32_t* extra) {
    uint8_t* const ls = ctx->ls; const uint32_t A = HW(0x266A0), n = nj_h(ls, A + 4), old = HW(m + 40); int moved = 0;
    HSH(A + 16, nj_h(ls, A + 16) | 4); HSW(m + 40, hk_one_more(ctx, old, &moved));
    const uint32_t x = HK_EXTRA(A, n), last = x - HB(A + 10); HSW(x, 0); HSW(x + 4, 0); HB(x + 15) = n && !(HB(last + 15) & 2) && !HB(last + 14) ? 3 : 1;
    *point = A + 48 + 32 * n; *extra = x;
    const uint32_t bytes = (n == 1 ? 32 : 0) + ((n + 1) & 1 ? 48 : 64), one = n == 1 ? 2 : 1, p = HW(HW(m + 36) + 40);
    if (p) {
        hk_cost(ls, info, p, bytes, one, 1);
        int32_t most = (int32_t)(112 * ((n + 1) >> 1) + 160 + 48 * ((n + 1) & 1)); const int32_t was = (int32_t)HW(info + 16), all = (int32_t)nj_h(ls, p + 20);
        if (was > most) most = was; if ((int32_t)bytes > most) most = (int32_t)bytes; if (all > most) most = all; HS1(info + 16, (uint32_t)most);
    }
    if (moved) { const uint32_t size = nj_h(ls, A + 2); hk_list_moved(ctx, HW(m + 36), old, HW(m + 40), size); HSW(m + 44, size); }
    const uint32_t M = HW(0x26760), map = HW(M + 32), names = HW(M);
    for (int32_t i = (int32_t)names - 1; i >= 0; i--) if (HB(map + i) == 255) { HB(map + i) = (uint8_t)n; return (uint32_t)i & 0xFFFF; }
    HB(map + names) = (uint8_t)n; HSQ(M, hk_less(HQ(M), 0xFFFFFFFFu)); return names & 0xFFFF;
}
int hk_contact_slot(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t a = HR(5), b = HR(6); uint32_t p, x; const uint32_t id = hk_slot(ctx, HR(3), HR(4), &p, &x); HSW(a, p); HSW(b, x); return hk_give(ctx, id);
}
/* 07318: contact r4 of the pair r3 is gone */
int hk_contact_gone(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t m = HR(3), id = HR(4) & 0xFFFF, info = HR(5), A = HW(0x266A0), M = HW(0x26760), map = HW(M + 32);
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 192); const uint32_t sp = HR(1);
    { const uint32_t i = HB(map + id); hk_arg(ls, sp + 32, F(id), 4); hk_arg(ls, sp + 48, F(i == 255 ? 0 : HK_EXTRA(A, i)), 4); hk_arg(ls, sp + 64, F(HW(0x266D0)), 4);
      hk_arg(ls, sp + 80, F(HW(0x266E0)), 4); hk_arg(ls, sp + 112, F(m), 4); hk_arg(ls, sp + 128, F(info), 4); }
    hk_do(ctx, HW(0x26720), 0x7408, HW(0x266D0), HW(0x266E0), sp + 32, 0, 0); hk_args_done();
    const uint32_t at = HB(map + id), n = nj_h(ls, A + 4), left = (n - 1) & 0xFFFF, bytes = HB(A + 10); HB(map + id) = 255; HSH(A + 4, left);
    for (uint32_t i = at; (int32_t)i < (int32_t)n - 1; i++) {
        const uint32_t p = A + 48 + 32 * i, x = HK_EXTRA(A, i); HSQ(p, HQ(p + 32)); HSQ(p + 16, HQ(p + 48));
        for (uint32_t k = 0; k < bytes >> 2; k++) HSW(x + 4 * k, HW(x + bytes + 4 * k));
    }
    HB(HK_EXTRA(A, at) + 15) &= ~2;
    for (int32_t i = (int32_t)HW(HW(0x26760)) - 1; i >= 0; i--) { const uint32_t w = HB(map + i); if (w != 255 && w > at) HB(map + i) = (uint8_t)(w - 1); }
    const uint32_t p = HW(HW(m + 56) + 40); if (p) hk_cost(ls, info, p, (n == 2 ? 32 : 0) + (n & 1 ? 48 : 64), n == 2 ? 2 : 1, -1);
    HSH(A + 16, nj_h(ls, A + 16) | 5);
    if (n == 1) hk_don(ctx, 2, HW(HW(info) + 12), 0x7770, info, m + 68, HR(5), HR(6), HR(7));
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return 1;
}
/* 07D48: a new contact of the pair r3 (bodies r4, r5; r9 the point), its name or FFFF */
int hk_contact_new(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t m = HR(3), a = HR(4), b = HR(5), r6 = HR(6), info = HR(7), r8 = HR(8), at = HR(9), A = HW(0x266A0);
    if ((int32_t)(nj_h(ls, A + 4) + nj_h(ls, m + 16)) > (int32_t)nj_h(ls, A + 12) - 2) return hk_give(ctx, 0xFFFF);
    const u128 was = hk_frame(ctx, 448), link = ctx->gpr[0]; const uint32_t sp = HR(1); uint32_t p, x;
    if (!nj_h(ls, A + 4)) { const uint32_t I = HW(info + 16); hk_don(ctx, 2, HW(HW(I) + 8), 0x8038, I, m + 68, HR(5), HR(6), HR(7)); }
    const uint32_t id = hk_slot(ctx, m + 20, HW(info + 16), &p, &x); const u128 P = HQ(at), N = HQ(at + 16); HSQ(p + 16, N); HSQ(p, P);
    ctx->gpr[3] = F(m); ctx->gpr[4] = F(a); ctx->gpr[5] = F(b); ctx->gpr[6] = F(10000); ctx->gpr[7] = F(x); hk_contact_of(ctx);
    const uint32_t body = HR(3), other = body ^ HW(0x266D0) ^ HW(0x266E0); u128 v[2];
    for (int i = 0; i < 2; i++) {
        const uint32_t o = i ? other : body; const u128 w = HQ(o + 0x1B0), d = spu_fs(P, HQ(o + 0x130)), Y = HQ(0x25A60), Z = HQ(0x25A70);
        v[i] = spu_fa(spu_fnms(spu_shufb(w, w, Z), spu_shufb(d, d, Y), spu_fm(spu_shufb(w, w, Y), spu_shufb(d, d, Z))), HQ(o + 0x1A0));
    }
    const u128 k = spu_fm(spu_fs(v[0], v[1]), N), speed = spu_fa(spu_fa(k, spu_rotqbyi(k, 8)), spu_rotqbyi(k, 4)); HSW(x, 0); HSW(x + 8, 0);
#define ARG(o, v) hk_arg(ls, sp + (o), F(v), 4)
    ARG(0x40, a); ARG(0x50, b); ARG(0x60, 1); ARG(0x80, at); ARG(0x90, r8); ARG(0xA0, x); hk_arg(ls, sp + 0xB0, speed, 4); ARG(0xC0, 0); ARG(0xD0, m); ARG(0xE0, r6); ARG(0xF0, info); ARG(0x100, id); ARG(0x110, 0);
    hk_do(ctx, HW(0x26700), 0x7FA4, body, other, sp + 64, 0, 0); hk_args_done();
    if (HW(sp + 0xC0) == 1) {
        ctx->gpr[3] = F(m); ctx->gpr[4] = F(id); ctx->gpr[5] = F(HW(info + 16)); ctx->gpr[0] = F(0x7FD0); hk_contact_gone(ctx); ctx->gpr[0] = link; ctx->gpr[1] = was; return hk_give(ctx, 0xFFFF);
    }
    HSH(m + 18, HW(sp + 0x110)); const uint32_t I = HW(info + 16); hk_do(ctx, HW(HW(I) + 16), 0x8088, I, HW(m + 56), 1, HR(6), HR(7));
    ctx->gpr[0] = link; ctx->gpr[1] = was; return hk_give(ctx, id);
}
/* 072B0: tells the game's callback that a contact is gone; 07BC8: asks it about a contact found on the way */
static void hk_gone_out(spu_context* ctx, uint32_t m, uint32_t info, uint32_t x) {
    uint8_t* const ls = ctx->ls; const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 144); const uint32_t sp = HR(1);
    ARG(0x20, 0xFFFF); ARG(0x30, x); ARG(0x40, HW(0x266D0)); ARG(0x50, HW(0x266E0)); ARG(0x70, m); ARG(0x80, info);
    hk_do(ctx, HW(0x26720), 0x7308, HW(0x266D0), HW(0x266E0), sp + 32, 0, 0); hk_args_done(); ctx->gpr[1] = was; ctx->gpr[0] = lr;
}
int hk_contact_out(spu_context* ctx) { hk_gone_out(ctx, HR(3), HR(4), HR(5)); return 1; }
int hk_contact_ask(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t m = HR(3), a = HR(4), b = HR(5), r6 = HR(6), info = HR(7), r8 = HR(8), r9 = HR(9), result = HR(11), x = HR(12); const u128 r10 = ctx->gpr[10];
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 400); const uint32_t sp = HR(1); ctx->gpr[6] = F(7); ctx->gpr[7] = F(x); hk_contact_of(ctx); const uint32_t body = HR(3);
    ARG(0x20, a); ARG(0x30, b); ARG(0x40, 0); ARG(0x60, r9); hk_arg(ls, sp + 0x70, r10, 4); ARG(0x80, x); ARG(0x90, HW(result)); ARG(0xA0, 0); ARG(0xB0, m); ARG(0xC0, r6); ARG(0xD0, info); ARG(0xE0, r8);
    hk_do(ctx, HW(0x26700), 0x7CD0, body, body ^ HW(0x266D0) ^ HW(0x266E0), sp + 32, 0, 0); hk_args_done();
    const uint32_t no = HW(sp + 0xA0); if (no == 1) hk_gone_out(ctx, m, HW(info + 16), x); else HSW(result, HW(sp + 0x90));
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, no);
}

/* --- the job queue. Its head q is here: +28 lock, +38 the queues' line, +3C for each kind of worker { how many queues, which },
 * +5C pop, +60 finish, +68/+6C/+74 semaphores. The line: +0 jobs being done, +4/+8/+C workers waiting, +10 stay when all is done,
 * +14 + 20 * queue { jobs, room, first, last, how many }; a job is 128 bytes. --- */
static uint32_t hk_jobs(const uint8_t* ls, uint32_t d, uint32_t queue) { return HW(d + 36 + 20 * queue); }
static void hk_line_in(spu_context* ctx, uint32_t q, uint32_t d) { const uint8_t* ls = ctx->ls; hk_lock(ctx, HW(q + 0x28)); hk_dma(ctx, d, HW(q + 0x38) & ~15u, 128, 0x40); spu_wrch(ctx, MFC_WrTagMask, nj_splat(0xFFFFFFFFu)); }
static void hk_line_out(spu_context* ctx, uint32_t q, uint32_t d) { const uint8_t* ls = ctx->ls; hk_dma(ctx, d, HW(q + 0x38) & ~15u, 128, 0x20); hk_wait14(ctx); hk_unlock(ctx, HW(q + 0x28)); }
int hk_queue_in(spu_context* ctx) { const uint32_t d = HR(4); hk_line_in(ctx, HR(3), d); return hk_give(ctx, d); }
int hk_queue_out(spu_context* ctx) { hk_line_out(ctx, HR(3), HR(4)); return hk_give(ctx, 0); }
/* 11640: all is done, everyone may go */
static void hk_wake_all(spu_context* ctx, uint32_t q, uint32_t d) {
    uint8_t* const ls = ctx->ls; int32_t n = (int32_t)HW(d + 4); HSW(d + 4, 0); while (n-- > 0) hk_sem_up(ctx, HW(q + 0x6C), 1);
    while (HW(d + 12)) { hk_sem_up(ctx, HW(q + 0x68), 1); HSW(d + 12, HW(d + 12) - 1); }
    n = (int32_t)HW(d + 8); HSW(d + 8, 0); while (n-- > 0) hk_sem_up(ctx, HW(q + 0x74), 1);
}
int hk_queue_end(spu_context* ctx) { hk_wake_all(ctx, HR(3), HR(4)); return 1; }
static int hk_wake(spu_context* ctx, uint32_t q, uint32_t d, uint32_t waits, uint32_t sem) {
    uint8_t* const ls = ctx->ls; const uint32_t n = HW(d + waits); if (!n) return 0; HSW(d + waits, n - 1); hk_sem_up(ctx, HW(q + sem), 1); return 1;
}
/* 11760: something went into a queue: someone who waits for that kind */
int hk_queue_tell(spu_context* ctx) {
    const uint8_t* ls = ctx->ls; const uint32_t q = HR(3), t = HR(4), d = HR(5);
    if (t == 3 || t == 4) hk_wake(ctx, q, d, 8, 0x74); else if (hk_jobs(ls, d, 0) + hk_jobs(ls, d, 1) && !hk_wake(ctx, q, d, 12, 0x68)) hk_wake(ctx, q, d, 4, 0x6C);
    return 1;
}
static void hk_queue_more(spu_context* ctx, uint32_t q, uint32_t d, uint32_t t) {              /* the same inside 11968, which also knows how many workers there are */
    const uint8_t* ls = ctx->ls;
    if (t != 3 && t != 4) { if (hk_jobs(ls, d, 0) + hk_jobs(ls, d, 1) && !hk_wake(ctx, q, d, 12, 0x68)) hk_wake(ctx, q, d, 4, 0x6C); return; }
    if (!hk_jobs(ls, d, 4) && !hk_jobs(ls, d, 3)) return;
    if (!hk_wake(ctx, q, d, 8, 0x74) && HB(q + 60) == 5) hk_wake(ctx, q, d, 4, 0x6C);
}
static void hk_job_push(spu_context* ctx, uint32_t d, uint32_t t, uint32_t job, int back) {
    uint8_t* const ls = ctx->ls; const uint32_t Q = d + 20 + 20 * t; uint32_t at;
    if (back) { at = HW(Q + 12); if (at == HW(Q + 4)) at = 0; HSW(Q + 12, at + 1); } else { at = HW(Q + 8); if (!at) at = HW(Q + 4); HSW(Q + 8, --at); }
    hk_dma(ctx, job, (HW(Q) + 128 * at) & ~15u, 128, 0x20); hk_wait14(ctx); HSW(Q + 16, HW(Q + 16) + 1);
}
/* 11968: job r5 is done (or none), the next for a worker of kind r4 into r6: 0 a job, 1 none now, 2 none, but others have some, 3 all done */
static int hk_job_next_(spu_context* ctx, uint32_t q, uint32_t kind, uint32_t done, uint32_t out, uint32_t dont_wait) {
    uint8_t* const ls = ctx->ls; const hk_own* const own = hk_mine(ctx); const uint32_t clock = HW(own->clock), mine = q + 60 + 6 * kind; if ((int32_t)(HW(clock + 16) - HW(clock)) > 512) return 0;
    const u128 was = hk_frame(ctx, 688), lr = ctx->gpr[0]; const uint32_t sp = HR(1), d = sp + 32; uint32_t result;
    for (;; done = 0) {
        int added = 0, none = 1; hk_line_in(ctx, q, d);
        if (done) {
            hk_don(ctx, 4, HW(q + 0x60), own->done, q, d, done, sp + 288, HR(7));
            if (!HR(3)) { hk_job_push(ctx, d, HW(sp + 288), sp + 320, HW(sp + 304) != 0); added = 1; }
            if (kind == 0xFFFFFFFFu) { hk_queue_more(ctx, q, d, HW(sp + 288)); hk_line_out(ctx, q, d); result = 1; break; }
            HSW(d, HW(d) - 1);
        }
        for (uint32_t i = 0; i < HB(mine) && none; i++) {
            const uint32_t Q = d + 20 + 20 * HB(mine + 1 + i); if (!HW(Q + 16)) continue;
            const uint32_t at = HW(Q + 8); hk_dma(ctx, sp + 160, (HW(Q) + 128 * at) & ~15u, 128, 0x40); hk_wait14(ctx);
            HSW(Q + 8, at + 1 == HW(Q + 4) ? 0 : at + 1); HSW(Q + 16, HW(Q + 16) - 1);
            hk_don(ctx, 4, HW(q + 0x5C), own->pop, q, d, sp + 160, out, HR(7)); if (HR(3) == 1) hk_job_push(ctx, d, HB(mine + 1 + i), sp + 160, 0);      /* only a part of it was taken */
            HSW(d, HW(d) + 1); none = 0;
        }
        if (added && HW(sp + 288) != kind) hk_queue_more(ctx, q, d, HW(sp + 288));
        if (!none) { hk_queue_more(ctx, q, d, kind); hk_line_out(ctx, q, d); result = 0; break; }
        if (!HW(d) && !(hk_jobs(ls, d, 0) + hk_jobs(ls, d, 1) + hk_jobs(ls, d, 3) + hk_jobs(ls, d, 4))) {
            const int go = !HB(d + 16); if (go) hk_wake_all(ctx, q, d); else if ((int32_t)HW(d + 12) > 0) hk_wake(ctx, q, d, 12, 0x68);
            if (go || kind == 2) { hk_line_out(ctx, q, d); result = 3; break; }
        }
        if (dont_wait == 1) { hk_line_out(ctx, q, d); result = 1; break; }
        if (hk_jobs(ls, d, HB(mine + 2))) { hk_line_out(ctx, q, d); result = 2; break; }
        HSW(d + 8, HW(d + 8) + 1); hk_line_out(ctx, q, d); hk_stamp(ctx, HA(0x25E50)); hk_sem_down(ctx, HW(q + 0x74)); hk_stamp(ctx, HA(0x25E60));
        if (HK_LOST) { result = 1; break; }
    }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, result);
}
int hk_job_next(spu_context* ctx) { return hk_job_next_(ctx, HR(3), HR(4), HR(5), HR(6), HR(8)); }
int hk_job_get(spu_context* ctx) { return hk_job_next_(ctx, HR(3), HR(4), 0, HR(5), HR(6)); }

/* 08510: the task's pop: takes the job, or the next part of it (then 1: the rest stays) */
int hk_job_pop(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t j = HR(5), o = HR(6), k = nj_h(ls, j), what = k < 16 ? HW(0x8584 + 4 * k) : 0x85C4; uint32_t rest = 0;
    if (what != 0x8764 && what != 0x85C4) return 0;             /* kinds this game does not queue */
    hk_copy(ls, o, j, 8);
    if (what == 0x8764) {
        const uint32_t n = nj_h(ls, j + 20), most = nj_h(ls, j + 22);
        if (n > most) { HSW(j + 0x60, HW(j + 0x60) + most); HSH(j + 20, n - most); HSH(j + 16, nj_h(ls, j + 16) + 1); HSH(o + 20, most); HSH(o + 0x64, 512); rest = 1; }
    }
    return hk_give(ctx, rest);
}
/* 08970: the task's finish: 0 when the job's end is a new job (r6 { queue, back, job }) */
int hk_job_done(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t j = HR(5), o = HR(6), k = nj_h(ls, j) - 1u; if (k >= 15 || HW(0x8A24 + 4 * k) != 0x8ACC || HW(j + 8)) return 0;
    const uint32_t left = HW(j + 12); if (!left) return hk_give(ctx, 1);
    const uint32_t v = hk_word_at(ctx, left + 4) - 1; hk_word_to(ctx, left + 4, v); hk_wait14(ctx); if (v) return hk_give(ctx, 1);
    HSQ(o + 32, HQ(j)); HSH(o + 32, 14); HS1(o, 0); HS1(o + 16, 0); return hk_give(ctx, 0);
}
/* 10CD8: a cache of main memory at r4: +0 lines a set.. +10 bytes a line, +30 sets; its lines, then a header of 64 bytes a set */
int hk_cache_init(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t c = HR(3), at = HR(4), line = HW(c + 16), sets = HW(c + 48), four = 4 * line, heads = at + (uint32_t)((int32_t)sets * (int32_t)four); u128 age, v; for (uint32_t k = 0; k < 4; k++) age._u32[k] = k;
    for (int i = 0; i < 4; i++) v._u32[i] = at + (uint32_t)((int32_t)(int16_t)age._u32[i] * (int32_t)(int16_t)line);
    HS1(c + 64, at); HS1(c + 80, heads);
    uint32_t i = 0; do { const uint32_t h = heads + 64 * i; HSQ(h, v); HSQ(h + 16, F(0)); HSQ(h + 32, age); for (int k = 0; k < 4; k++) v._u32[k] += four; } while ((int32_t)++i < (int32_t)sets);
    return 1;
}
static int hk_shares(spu_nctx_fn fn) {                          /* works on lines and queues of all tasks: compared by one real run */
    return fn == sk_new || fn == sk_flag || fn == sk_less || fn == sk_take || fn == sk_taken || fn == hk_add_to || fn == hk_up || fn == hk_down || fn == hk_lock_it || fn == hk_unlock_it || fn == hk_heap_flush || fn == hk_heap_flush_all || fn == hk_heap_free || fn == hk_heap_more || fn == hk_heap_alloc
        || fn == hk_contact_slot || fn == hk_contact_gone || fn == hk_contact_new || fn == hk_contact_out || fn == hk_contact_ask || fn == hk_queue_in || fn == hk_queue_out || fn == hk_queue_end || fn == hk_queue_tell
        || fn == hk_pair_job || fn == hk_job_next || fn == hk_job_get || fn == hk_job_done || fn == hk_word_add || fn == hk_event_out
        || fn == hs_pop || fn == hs_move_job || fn == hs_job_done || fn == hs_solve_job || fn == hs_pass_job || fn == hs_begin_job || fn == hs_end_job || fn == hs_store_job || fn == hq_pairs || fn == an_blend_job || fn == an_ragdoll_job;
}
static int hk_answers(spu_nctx_fn fn) {                         /* r3 is a result */
    return fn == sk_new || fn == sk_flag || fn == sk_less || fn == sk_take || fn == sk_taken || fn == hk_add_to || fn == hk_lock_it || fn == hk_unlock_it || fn == hk_heap_more || fn == hk_heap_alloc || fn == hk_contact_slot || fn == hk_contact_new || fn == hk_contact_ask || fn == hk_queue_in
        || fn == hk_pair_job || fn == hk_job_next || fn == hk_job_get || fn == hk_job_done || fn == hk_word_add
        || fn == hs_pop || fn == hs_move_job || fn == hs_job_done || fn == hs_solve_job || fn == hs_pass_job || fn == hs_begin_job || fn == hs_end_job || fn == hs_store_job;
}
#undef ARG
