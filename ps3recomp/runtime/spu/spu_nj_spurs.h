/* What a SPURS task asks of the system: waiting for a signal, event flags, queues, and how it starts. Every task was linked
 * with its own copy of this library; sk_mine says where a program has it. Included by spu_nj_hk_impl.h.
 * An address in main memory is the first doubleword of its register: the second word.
 * An event flag: +0 events, +2 tasks that were woken, +4 what the main processor waits for, +6 its slot and mode, +7 it was
 * woken, +8 slots in use, +A which wait for all, +C port, +D its tasks may be anywhere, +E direction, +F keeps its events,
 * +10 what each slot waits for, +30 what it got, +50 its task, +60 its workload, +70 the taskset. */
typedef struct { uint32_t queue, workload, signal, wake; } sk_own;
static const sk_own* sk_mine(const spu_context* ctx) {
    static const sk_own zlib = { 0x36480, 0x97C0, 0x9870, 0x9A48 }, mixer = { 0, 0x15C48, 0x15CC8, 0 };
    return ctx->image_id == 1 ? &mixer : &zlib;
}
void spu_stop(spu_context* ctx);
#define EA(n) (ctx->gpr[n]._u32[1])
#define SK_LIFT 0xFFFFFFFFu                                     /* a kind this game does not have: the lifted code */
static u128 sk_ea(uint32_t ea) { u128 r; r._u32[0] = r._u32[2] = 0; r._u32[1] = r._u32[3] = ea; return r; }
static uint32_t sk_call(spu_context* ctx, uint32_t fn, u128 a, uint32_t b) {
    if (g_hk_rec == 2) return 0;
    const u128 lr = ctx->gpr[0]; ctx->gpr[3] = a; ctx->gpr[4] = F(b); ctx->gpr[5] = F(0); ctx->pc = fn; ctx->gpr[0] = spu_link(ctx->gpr[0]._u32[0]);
    const uint32_t link = HR(0); const int32_t image = (int32_t)ctx->image_id;
    ctx->host_depth++; spu_indirect_branch(ctx); spu_drain_call(ctx, link); ctx->host_depth--; spu_img_restore(ctx, image);
    const uint32_t r = HR(3); ctx->gpr[0] = lr; return r;
}
/* 0 the task is over, 1 let others run, 2 wait for a signal, 3 is anything else to be run? */
static uint32_t sk_ask(spu_context* ctx, uint32_t what) { const uint8_t* ls = ctx->ls; return sk_call(ctx, HW(HW(0x2FB8) + 196), F(what), 0); }
static uint32_t sk_wait(spu_context* ctx, uint32_t what) {      /* 9448 */
    uint8_t* const ls = ctx->ls; const uint32_t set = HW(0x2FB8) + 152; if (!(HW(set) | HW(set + 4))) return 0x8041090Fu;
    HSW(0x2FD8, 0); HSW(0x2FDC, what); const uint32_t r = sk_ask(ctx, 2); HSW(0x2FD8, 0); HSW(0x2FDC, 0); return r;
}
static uint32_t sk_flag_set(spu_context* ctx, uint32_t ea, uint32_t bits) {
    uint8_t* const ls = ctx->ls; const uint32_t L = 0x80; uint32_t woken, ppu;
    if (!ea) return 0x80410911u; if (ea & 127) return 0x80410910u;
    do {
        hk_atomic(ctx, HL_GET, L, ea); const uint32_t way = HB(L + 14), ev = (nj_h(ls, L) | bits) & 0xFFFF; uint32_t used = 0; woken = ppu = 0;
        if (way == 2 || way > 3) return 0x80410909u;
        if (way != 1) {
            const uint32_t ask = nj_h(ls, L + 8) & ~nj_h(ls, L + 2), all = nj_h(ls, L + 10);
            for (uint32_t i = 0; i < 16; i++) if (ask >> (15 - i) & 1) {
                const uint32_t m = nj_h(ls, L + 16 + 2 * i), got = m & ev; if (got != m && (!got || all >> (15 - i) & 1)) continue;
                woken |= 0x8000u >> i; used |= got; HSH(L + 48 + 2 * i, nj_h(ls, L + 48 + 2 * i) | got);
            }
            HSH(L + 2, nj_h(ls, L + 2) | woken);
        }
        const uint32_t m = nj_h(ls, L + 4), got = m & ev, slot = HB(L + 6);
        if (way && m && (got == m || got && !(slot & 15))) { ppu = 1; used |= got; HSH(L + 48 + 2 * (slot >> 4), got); HB(L + 7) = 1; HSH(L + 4, 0); }
        HSH(L, HB(L + 15) ? ev : ev & ~used);
    } while (hk_atomic(ctx, HL_PUT, L, ea));
    const uint32_t port = HB(L + 12), any = HB(L + 13); const u128 set = HQ(L + 112), who = HQ(L + 80), where = HQ(L + 96);
    for (uint32_t i = 0; i < 16; i++) if (woken >> (15 - i) & 1) {
        const uint32_t sh = 24 - 8 * (i & 3), task = who._u32[i >> 2] >> sh & 255, w = where._u32[i >> 2] >> sh & 255; u128 ts = set;
        if (any && g_hk_rec != 2) { sk_call(ctx, sk_mine(ctx)->workload, F(w), 0); ts = ctx->gpr[3]; }
        const uint32_t r = sk_call(ctx, sk_mine(ctx)->signal, ts, task); if (r) return r;
    }
    if (ppu) hk_event(ctx, port, 0, 0); return 0;
}
int sk_flag(spu_context* ctx) { const uint32_t ea = EA(3), bits = HR(4); return hk_give(ctx, sk_flag_set(ctx, ea, bits)); }       /* 9038, 15838 */
/* waits for bits of an event flag; `at` holds which ones, and then which came. all 1: every one of them; wait 0: only looks */
static uint32_t sk_flag_wait(spu_context* ctx, uint32_t ea, uint32_t at, int all, int wait) {                /* bink's 13120 */
    uint8_t* const ls = ctx->ls; const uint32_t L = 0x80; const uint32_t want = nj_h(ls, at); uint32_t slot, bit, got;
    if (!ea) return 0x80410911u; if (ea & 127) return 0x80410910u;
    do {
        hk_atomic(ctx, HL_GET, L, ea); if (HB(L + 14) == 1) return 0x80410909u;
        uint32_t used = nj_h(ls, L + 8), every = nj_h(ls, L + 10), main_ = 0; const uint32_t m = nj_h(ls, L + 4), ev = nj_h(ls, L);
        if (m) { const uint32_t w = HB(L + 6); main_ = 0x8000u >> (w >> 4); used |= main_; HSH(L + 16 + 2 * (w >> 4), m); if (w & 15) every |= main_; }
        const uint32_t others = used & ~nj_h(ls, L + 2) & (all ? 0xFFFF : every);
        for (uint32_t i = 0; i < 16; i++) if (others >> (15 - i) & 1) { const uint32_t o = nj_h(ls, L + 16 + 2 * i); if (o != want && o & want) return 0x80410901u; }
        got = ev & want; slot = 16; bit = 0;
        if (got == want || (!all && got)) HSH(L, HB(L + 15) ? ev : ev & ~got);
        else {
            if (!wait || used == 0xFFFF) return 0x8041090Au;
            slot = (uint32_t)__builtin_clz(~(used << 16)); bit = 0x8000u >> slot;
            HB(L + 80 + slot) = (uint8_t)HW(HW(0x2FB8) + 212); if (HB(L + 13)) HB(L + 96 + slot) = (uint8_t)HW(0x1DC);
            HSH(L + 16 + 2 * slot, want); HSH(L + 48 + 2 * slot, 0); HSH(L + 10, (every & ~bit) | (all ? bit : 0)); HSH(L + 8, (used | bit) & ~main_);
        }
    } while (hk_atomic(ctx, HL_PUT, L, ea));
    if (bit) {
        if (sk_wait(ctx, ea | 3)) { HSH(at, 0); return 0x80410914u; }
        do { hk_atomic(ctx, HL_GET, L, ea); got = nj_h(ls, L + 48 + 2 * slot); HSH(L + 8, nj_h(ls, L + 8) & ~bit); HSH(L + 2, nj_h(ls, L + 2) & ~bit); } while (hk_atomic(ctx, HL_PUT, L, ea));
    }
    HSH(at, got); return 0;
}
/* A848: the word at r4, less one; r3 the line's buffer */
static uint32_t sk_less_one(spu_context* ctx, uint32_t buf, uint32_t ea) {
    uint8_t* const ls = ctx->ls; const uint32_t at = buf + (ea & 124); uint32_t was;
    do { hk_atomic(ctx, HL_GET, buf, ea); was = HW(at); HSW(at, was - 1); } while (hk_atomic(ctx, HL_PUT, buf, ea)); return was;
}
int sk_less(spu_context* ctx) { const uint32_t buf = HR(3), ea = EA(4); if (buf & 127 || ea & 3) return 0; return hk_give(ctx, sk_less_one(ctx, buf, ea)); }
/* A queue between any two: +0 first not yet given back, +2 a bit for each behind it that was, +4 those who wait to take { 5 bits served, 5 told, 5 came },
 * +6 next to take, +8 behind the last that is there, +C those who wait to put, +E next to put, +10 bytes each, +14 how many, +18 where, +20 ports,
 * +24 direction, +32 who waits to take, +52 to put, +70 the taskset. Places count to twice the room, waiting numbers to 30 for 15 slots. */
enum { SK_BUSY = (int)0x80410101 };
static uint32_t sk_after(uint32_t i) { return i == 29 ? 0 : i + 1; }
static uint32_t sk_span(uint32_t from, uint32_t to) { return from > to ? to + 30 - from : to - from; }
static uint32_t sk_slot(uint32_t from, uint32_t i) { return from + 2 * (i > 14 ? i - 15 : i); }
static uint32_t sk_pop(spu_context* ctx, uint32_t ea, int wait, uint32_t pos) {               /* 9B58 */
    uint8_t* const ls = ctx->ls; const uint32_t Q = sk_mine(ctx)->queue, me = wait ? HW(0x1DC) << 8 | HW(HW(0x2FB8) + 212) : 0; int asked = 0;
    for (;;) {
        uint32_t res, again; int no; int32_t next;
        do {
            hk_atomic(ctx, HL_GET, Q, ea); if (HW(Q + 36) != 3) return SK_LIFT;
            const uint32_t x = nj_h(ls, Q + 4), served = x >> 5 & 31, told = x >> 10 & 31, came = x & 31, ahead = sk_span(served, told); uint32_t y = x;
            const int32_t two = 2 * (int32_t)HW(Q + 20), last = nj_h(ls, Q + 8), first = nj_h(ls, Q); next = (int16_t)nj_h(ls, Q + 6);
            const int32_t have = next > last ? last - next + two : last - next, out = first > next ? next - first + two : next - first;
            no = asked ? have <= 0 || out > 15 : have <= (int32_t)ahead || out + (int32_t)ahead > 15 || came != told; res = again = 0;
            if (no && !asked) {
                res = SK_BUSY; if (!wait) { HSW(pos, next); return res; }
                if (sk_span(told, came) + ahead != 15) { HSH(sk_slot(Q + 50, came), me); y = (x & ~31u) | sk_after(came); again = 1; }
            } else if (!no && asked) y = (x & ~0x3E0u) | sk_after(served) << 5;
            if (!no) HSH(Q + 6, two > next + 1 ? next + 1 : 0);
            HSH(Q + 4, y);
        } while (hk_atomic(ctx, HL_PUT, Q, ea));
        HSW(pos, next);
        if (again) { const uint32_t r = sk_wait(ctx, ea | 5); if (r) return r; } else if (!no || res) return res;
        asked = wait;
    }
}
static uint32_t sk_pop_done(spu_context* ctx, uint32_t ea, uint32_t pos) {                      /* 9FE8, A6E0 */
    uint8_t* const ls = ctx->ls; const uint32_t Q = sk_mine(ctx)->queue; uint32_t tell[32], n;
    do {
        hk_atomic(ctx, HL_GET, Q, ea); if (HW(Q + 36) != 3) return SK_LIFT;
        const int32_t two = 2 * (int32_t)HW(Q + 20), first = nj_h(ls, Q), next = (int16_t)nj_h(ls, Q + 6), last = nj_h(ls, Q + 8), put = (int16_t)nj_h(ls, Q + 14), at = (int32_t)pos;
        const int32_t off = first > at ? at - first + two : at - first; uint32_t back = nj_h(ls, Q + 2) | ((uint32_t)(15 - off) < 32 ? 1u << (15 - off) : 0), k = 0; while (k < 16 && back >> (15 - k) & 1) k++;
        uint32_t y = nj_h(ls, Q + 4), z = nj_h(ls, Q + 12);
        int32_t have = (next > last ? last - next + two : last - next) - (int32_t)sk_span(y >> 5 & 31, y >> 10 & 31), more = (last > put ? put - last + two : put - last) + (int32_t)sk_span(z >> 5 & 31, z >> 10 & 31);
        uint32_t takers = have > 0 ? sk_span(y >> 10 & 31, y & 31) : 0, givers = more <= 15 ? sk_span(z >> 10 & 31, z & 31) : 0; n = 0;
        HSH(Q, two > first + (int32_t)k ? first + (int32_t)k : first + (int32_t)k - two); HSH(Q + 2, back << k);
        while (k--) {
            if (takers && have > 0) { const uint32_t i = y >> 10 & 31, v = nj_h(ls, sk_slot(Q + 50, i)); tell[n++] = v == 0xFFFF ? 0xFF00u | HB(Q + 32) : v; y = (y & 0x83FFu) | sk_after(i) << 10; have--; takers--; }
            if (givers && more <= 15) { const uint32_t i = z >> 10 & 31, v = nj_h(ls, sk_slot(Q + 82, i)); tell[n++] = v == 0xFFFF ? 0xFF00u | HB(Q + 33) : v; z = (z & 0x83FFu) | sk_after(i) << 10; more++; givers--; }
        }
        HSH(Q + 4, y); HSH(Q + 12, z);
    } while (hk_atomic(ctx, HL_PUT, Q, ea));
    const u128 set = HQ(Q + 112);
    for (uint32_t i = 0; i < n; i++) if (tell[i] >> 8 == 255) hk_event(ctx, tell[i] & 255, 0, 0); else { const uint32_t r = sk_call(ctx, sk_mine(ctx)->wake, set, tell[i]); if (r) return r; }
    return 0;
}
/* the element at place pos of the queue whose line is here, to `to` */
static void sk_fetch(spu_context* ctx, uint32_t to, uint32_t pos, uint32_t tag) {               /* A5F0 */
    const uint8_t* ls = ctx->ls; const uint32_t Q = sk_mine(ctx)->queue, size = HW(Q + 16), room = HW(Q + 20); (void)tag;
    hk_dma(ctx, to, (HW(Q + 28) & ~1u) + size * (pos >= room ? pos - room : pos), size, 0x40);
}
/* 95F8, 94E0: r4 { where the element goes, its place, tag } */
int sk_take(spu_context* ctx) {
    const uint8_t* ls = ctx->ls; const uint32_t ea = EA(3), c = HR(4), wait = HR(5); if (!ea || ea & 127 || !c || !HW(c) || HW(c) & 15 || HW(c + 8) > 31) return 0;
    const uint32_t r = sk_pop(ctx, ea, wait != 0, c + 4); if (r == SK_LIFT) return 0;
    if ((int32_t)r < 0) return hk_give(ctx, r == 0x8041090Fu ? 0x80410914u : (r & 255) | 0x80410900u);
    sk_fetch(ctx, HW(c), HW(c + 4), HW(c + 8)); return hk_give(ctx, 0);
}
int sk_taken(spu_context* ctx) {
    const uint8_t* ls = ctx->ls; const uint32_t ea = EA(3), c = HR(4); if (!ea || ea & 127 || !c || !HW(c) || HW(c) & 15 || HW(c + 8) > 31) return 0;
    hk_fence(ctx, HW(c + 8)); const uint32_t r = sk_pop_done(ctx, ea, HW(c + 4)); if (r == SK_LIFT) return 0;
    return hk_give(ctx, (int32_t)r < 0 ? (r & 255) | 0x80410900u : r);
}
/* the start of every task: its stack below 3FFD0, as much as is left above `end`; `made` a list of constructors to be run, -1 at its end */
static int sk_start(spu_context* ctx, uint32_t end, uint32_t made) {
    uint8_t* const ls = ctx->ls; if (HW(made) != 0xFFFFFFFFu) return 0;
    HS1(0x3FFD0, 0x3FFF0); HSQ(0x3FFF0, F(0)); ctx->gpr[1] = F(0x3FFD0); ctx->gpr[1]._u32[1] = 0x3FFD0 - end; return 1;
}
static void sk_stop(spu_context* ctx, const char* what, uint32_t a, uint32_t b) {
    fprintf(stderr, "[spu-task] program %d: %s (%X, %X)\n", (int)ctx->image_id, what, a, b); fflush(stderr);
    ctx->stop_code = 0x3FFF; ctx->status = SPU_STATUS_STOPPED_BY_STOP; spu_stop(ctx);
}
