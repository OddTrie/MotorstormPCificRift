/* The constraint solver's functions (task A96C7480), included by spu_nj_hk_impl.h. All of it is exact:
 * a race replays from its inputs, so not one bit may differ.
 *
 * P, the solver's parameters: +8 1/step?  +10 what a step adds to a velocity  +30 +40 step factors
 *   +110 { , how many steps, how often each }  +120 damping
 * body, 128 bytes: +0 kind, +4 which limits   +10 velocity   +20 angular velocity   +30 inverse inertia,
 *   fourth word inverse mass   +40 +50 what the velocities add up to
 * program: rows of 16 byte quads, the opcode in byte 3 of the first. A row's quads are the direction
 *   (fourth word: wanted speed), the angular directions for A and B (fourth of A's: 1 / effective mass).
 * impulses: words, as many a row as hs_size says. */
#define HB(a) nj_b(ls, a)
#define HH(a) nj_h(ls, a)
NJ_I u128 hs_sum(u128 m) { return spu_fa(spu_fa(m, ROT(m, 2)), ROT(m, 1)); }
NJ_I void hs_add(uint8_t* ls, uint32_t p, u128 x) { HSW(p, spu_fa(x, F(HW(p)))._u32[0]); }
/* the impulse x (all four lanes) on both bodies, along n and about ra and rb */
NJ_I void hs_push(uint8_t* ls, uint32_t A, uint32_t B, u128 x, u128 n, u128 nb, u128 ra, u128 rb) {
    const u128 a = spu_fm(HQ(A + 0x30), x), b = spu_fm(HQ(B + 0x30), x);
    HSQ(A + 0x10, spu_fma(HL(a, 3), n, HQ(A + 0x10)));
    HSQ(B + 0x10, spu_fnms(HL(b, 3), nb, HQ(B + 0x10)));
    HSQ(A + 0x20, spu_fma(a, ra, HQ(A + 0x20)));
    HSQ(B + 0x20, spu_fma(b, rb, HQ(B + 0x20)));
}
NJ_I void hs_spin(uint8_t* ls, uint32_t A, uint32_t B, u128 x, u128 ra, u128 rb) {
    const u128 a = spu_fm(HQ(A + 0x30), x), b = spu_fm(HQ(B + 0x30), x);
    HSQ(A + 0x20, spu_fma(a, ra, HQ(A + 0x20)));
    HSQ(B + 0x20, spu_fma(b, rb, HQ(B + 0x20)));
}
/* wanted speed less the speed of the row */
NJ_I u128 hs_miss(const uint8_t* ls, uint32_t A, uint32_t B, u128 n, u128 ra, u128 rb) {
    const u128 m = spu_fma(HQ(A + 0x20), ra, spu_fm(HQ(B + 0x20), rb));
    return HL(spu_fs(HL(n, 3), hs_sum(spu_fma(spu_fs(HQ(A + 0x10), HQ(B + 0x10)), n, m))), 0);
}
NJ_I u128 hs_miss_spin(const uint8_t* ls, uint32_t A, uint32_t B, u128 ra, u128 rb, u128 want) {
    return HL(spu_fs(want, hs_sum(spu_fma(HQ(A + 0x20), ra, spu_fm(HQ(B + 0x20), rb)))), 0);
}
NJ_I u128 hs_mul(u128 a, u128 b) { return spu_fma(a, b, F(0)); }

/* the next piece of a program that is read from main memory (15E48), of impulses written back (15948) */
static uint32_t hs_more(spu_context* ctx, uint32_t rd, uint32_t at) {
    uint8_t* const ls = ctx->ls; const uint32_t from = at & ~15u, now = HW(rd + 0x90), next = HW(rd + 0x80), off = from - HW(now + 0x20), to = HW(next) + off;
    const int32_t n = (int32_t)(HW(rd + 0xB0) - off) >> 4;
    for (int32_t i = 0; i < n; i++) HSQ(to + 16 * i, HQ(from + 16 * i));
    const uint32_t ea = HW(rd + 0xD0), end = HW(rd + 0xE0);
    if (end > ea) {
        const int32_t full = (int32_t)(HW(rd + 0xA0) + HW(rd + 0xB0)), left = (int32_t)(end - ea), size = full > left ? left : full;
        hk_dma(ctx, HW(now + 0x10), ea, (uint32_t)size, 0x40); HS1(rd + 0xD0, ea + (uint32_t)size);
    }
    const uint32_t back = at + HW(next) - HW(now + 0x20); const u128 a = HQ(rd + 0x80), b = HQ(rd + 0x90);
    HSQ(rd + 0x80, b); HSQ(rd + 0x90, a);
    return back;
}
static uint32_t hs_flush(spu_context* ctx, uint32_t wr, uint32_t at) {
    uint8_t* const ls = ctx->ls; const uint32_t from = at & ~15u, own = HW(wr), next = HW(wr + 0x100), now = HW(wr + 0x110), then = HW(wr + 0x120), room = HW(wr + 0x130) + HW(wr + 0x140);
    if (own) for (uint32_t i = 0, to = HW(next + 0x20); i < room >> 4; i++) HSQ(to + 16 * i, F(0));
    const uint32_t off = from - HW(now + 0x30), to = HW(next) + off; const int32_t n = (int32_t)(HW(wr + 0x140) - off) >> 4;
    for (int32_t i = 0; i < n; i++) HSQ(to + 16 * i, HQ(from + 16 * i));
    HS1(next + 0x10, to);
    const uint32_t lsa = HW(now + 0x10), size = from - lsa, ea = HW(wr + 0x170);
    if (size) hk_dma(ctx, lsa, ea, size, 0x20);
    HS1(wr + 0x170, ea + size);
    const uint32_t get = HW(wr + 0x160), end = HW(wr + 0x180);
    if (!own && end > get) {
        const int32_t left = (int32_t)(end - get), some = (int32_t)room > left ? left : (int32_t)room;
        hk_dma(ctx, HW(then + 0x20), get, (uint32_t)some, 0x40); HS1(wr + 0x160, get + (uint32_t)some);
    }
    const uint32_t back = at + HW(next) - HW(now + 0x30); const u128 a = HQ(wr + 0x100), b = HQ(wr + 0x110), c = HQ(wr + 0x120);
    HSQ(wr + 0x120, b); HSQ(wr + 0x110, a); HSQ(wr + 0x100, c);
    return back;
}
static void hs_finish(spu_context* ctx, uint32_t wr, uint32_t at) {         /* 156F0 */
    uint8_t* const ls = ctx->ls; const uint32_t now = HW(wr + 0x110), lsa = HW(now + 0x10), size = ((at + 15) & ~15u) - lsa, ea = HW(wr + 0x170);
    if (lsa == at) return;
    if (size) hk_dma(ctx, lsa, ea, size, 0x20);
    HS1(wr + 0x170, ea + size);
}
int hs_read(spu_context* ctx) { return hk_ret(ctx, hs_more(ctx, HR(3), HR(4))); }
int hs_write(spu_context* ctx) { return hk_ret(ctx, hs_flush(ctx, HR(3), HR(4))); }

/* impulses held to a limit: x and how much of it is left at p + 4 */
NJ_I u128 hs_within(uint8_t* ls, uint32_t p, u128 x, uint32_t most) {
    const u128 size = hk_abs(x); uint32_t part = 0x3F800000u;
    if (nj_gt(size._u32[0], most)) { const u128 s = hk_div(F(most), size); part = s._u32[0]; x = spu_fm(x, s); }
    HSW(p + 4, part); return x;
}
NJ_I u128 hs_between(uint8_t* ls, uint32_t p, u128 x, uint32_t most, uint32_t least) {
    uint32_t part = 0x3F800000u;
    if (nj_gt(x._u32[0], most)) { part = hk_div(F(most), x)._u32[0]; x = F(most); }
    else if (nj_gt(least, x._u32[0])) { part = hk_div(F(least), x)._u32[0]; x = F(least); }
    HSW(p + 4, part); return x;
}

/* 0F518: one pass over the program. iter: which step; fresh: 1.0 in a step's first pass */
static void hs_pass(spu_context* ctx, uint32_t P, uint32_t iter, uint32_t fresh, uint32_t ip, uint32_t bodies, uint32_t p, uint32_t rd, uint32_t wr) {
    uint8_t* const ls = ctx->ls; uint32_t A = 0, B = 0;
    if (!HB(ip + 3)) return;
    int op = 1; goto bodies_;
    for (;;) {
        op = (int8_t)HB(ip + 3);
        if (op == 16 || op == 18 || op == 20) {
            if (rd && HW(HW(rd + 0x90) + 0x20) <= ip) ip = hs_more(ctx, rd, ip);
            if (wr && HW(HW(wr + 0x110) + 0x30) <= p) p = hs_flush(ctx, wr, p);
        }
        switch (op) {
        case 0: if (wr) hs_finish(ctx, wr, p); return;
        case 1:
            if (rd && HW(HW(rd + 0x90) + 0x20) <= ip) ip = hs_more(ctx, rd, ip);
            if (wr && HW(HW(wr + 0x110) + 0x30) <= p) p = hs_flush(ctx, wr, p);
        bodies_:
            A = bodies + 128 * HH(ip + 4); B = bodies + 128 * HH(ip + 6); ip += 16; continue;
        case 2: ip += HW(ip + 4); continue;
        case 3: ip += 16; continue;
        case 5: case 15: case 16: case 17: case 18: {            /* one row; 15: only pushing; 17: only so much in all */
            const u128 n = HQ(ip), ra = HQ(ip + 16), rb = HQ(ip + 32), v = hs_miss(ls, A, B, n, ra, rb);
            if (op == 5 || !nj_gt(0, v._u32[0])) {
                u128 x = hs_mul(v, HL(ra, 3));
                if (op >= 17) { const u128 had = F(HW(p)), most = HL(rb, 3); if (HGT(spu_fa(had, x), most)) x = spu_fs(most, had); }
                hs_push(ls, A, B, x, n, n, ra, rb); hs_add(ls, p, x);
            }
            ip += 48; p += 4; continue; }
        case 6: {
            const u128 n = HQ(ip), ra = HQ(ip + 16), rb = HQ(ip + 32), r = HQ(ip + 48), a4 = HQ(A + 0x40), a5 = HQ(A + 0x50), b4 = HQ(B + 0x40), b5 = HQ(B + 0x50);
            const u128 was = spu_fma(spu_fs(a4, b4), n, spu_fma(a5, ra, spu_fm(b5, rb)));
            const u128 now = spu_fma(spu_fs(spu_fs(HQ(A + 0x10), a4), spu_fs(HQ(B + 0x10), b4)), n, spu_fma(spu_fs(HQ(A + 0x20), a5), ra, spu_fm(spu_fs(HQ(B + 0x20), b5), rb)));
            const u128 s = hs_sum(spu_fma(was, HL(spu_fm(HL(r, 0), HQ(P + 0x40)), 0), spu_fm(now, HL(r, 1))));
            const u128 x = HL(hs_mul(HL(ra, 3), spu_fms(HL(r, 0), HL(n, 3), s)), 0);
            hs_push(ls, A, B, x, n, n, ra, rb); hs_add(ls, p, x);
            ip += 64; p += 4; continue; }
        case 7: {                                               /* free between two speeds */
            const u128 n = HQ(ip), ra = HQ(ip + 16), rb = HQ(ip + 32), r = HQ(ip + 48), v = hs_miss(ls, A, B, n, ra, rb), hi = spu_fs(v, HL(r, 0)), lo = spu_fs(v, HL(r, 1));
            if (nj_gt(hi._u32[0], 0)) { const u128 x = spu_fm(hi, HL(ra, 3)); hs_push(ls, A, B, x, n, n, ra, rb); hs_add(ls, p, x); }
            if (nj_gt(0, lo._u32[0])) { const u128 x = spu_fm(lo, HL(ra, 3)); hs_push(ls, A, B, x, n, n, ra, rb); hs_add(ls, p, x); }
            ip += 64; p += 4; continue; }
        case 8: {
            const u128 n = HQ(ip), ra = HQ(ip + 16), rb = HQ(ip + 32), x = hs_within(ls, p, spu_fm(hs_miss(ls, A, B, n, ra, rb), HL(ra, 3)), HW(ip + 48));
            hs_push(ls, A, B, x, n, n, ra, rb); hs_add(ls, p, x);
            ip += 64; p += 8; continue; }
        case 9: {                                               /* a motor along n */
            const u128 n = HQ(ip), ra = HQ(ip + 16), rb = HQ(ip + 32), r = HQ(ip + 48), a4 = HQ(A + 0x40), a5 = HQ(A + 0x50), b4 = HQ(B + 0x40), b5 = HQ(B + 0x50);
            const u128 at = spu_fma(HL(r, 2), F(fresh), F(HW(p + 8))); HSW(p + 8, at._u32[0]);
            const u128 was = spu_fma(spu_fs(a4, b4), n, spu_fma(a5, ra, spu_fm(b5, rb)));
            const u128 now = spu_fma(spu_fs(spu_fs(HQ(A + 0x10), a4), spu_fs(HQ(B + 0x10), b4)), n, spu_fma(spu_fs(HQ(A + 0x20), a5), ra, spu_fm(spu_fs(HQ(B + 0x20), b5), rb)));
            const u128 s = hs_sum(spu_fma(was, HL(spu_fm(HL(r, 3), HQ(P + 0x40)), 0), spu_fm(now, F(HW(ip + 64)))));
            const u128 x = hs_between(ls, p, HL(spu_fm(spu_fms(spu_fa(at, HL(n, 3)), HL(r, 3), s), HL(ra, 3)), 0), r._u32[0], r._u32[1]);
            hs_push(ls, A, B, x, n, n, ra, rb); hs_add(ls, p, x);
            ip += 80; p += 12; continue; }
        case 10: {                                              /* two directions: a pulley */
            const u128 na = HQ(ip), nb = HQ(ip + 16), ra = HQ(ip + 32), rb = HQ(ip + 48);
            const u128 l = spu_fms(HQ(A + 0x10), na, spu_fm(HQ(B + 0x10), nb)), s = spu_fma(HQ(A + 0x20), ra, spu_fm(HQ(B + 0x20), rb));
            const u128 x = HL(hs_mul(spu_fs(HL(na, 3), hs_sum(spu_fa(s, l))), HL(ra, 3)), 0);
            hs_push(ls, A, B, x, na, nb, ra, rb); hs_add(ls, p, x);
            ip += 64; p += 4; continue; }
        case 11: {
            const u128 ra = HQ(ip), rb = HQ(ip + 16), x = hs_mul(hs_miss_spin(ls, A, B, ra, rb, HL(rb, 3)), HL(ra, 3));
            hs_spin(ls, A, B, x, ra, rb); hs_add(ls, p, x);
            ip += 32; p += 4; continue; }
        case 12: {                                              /* an angle between two limits */
            const u128 ra = HQ(ip), rb = HQ(ip + 16), r = HQ(ip + 32), a5 = HQ(A + 0x50), b5 = HQ(B + 0x50);
            const u128 was = spu_fma(a5, ra, spu_fm(b5, rb)), now = spu_fma(spu_fs(HQ(A + 0x20), a5), ra, spu_fm(spu_fs(HQ(B + 0x20), b5), rb));
            const u128 s = hs_sum(spu_fma(was, HL(spu_fm(HL(r, 2), HQ(P + 0x40)), 0), spu_fm(now, F(HW(P + 8)))));
            const u128 v = spu_fms(HL(r, 2), HL(rb, 3), s), hi = spu_fs(v, HL(r, 0)), lo = spu_fs(v, HL(r, 1));
            const int up = nj_gt(hi._u32[0], 0);
            if (up || nj_gt(0, lo._u32[0])) { const u128 x = HL(spu_fm(up ? hi : lo, HL(ra, 3)), 0); hs_spin(ls, A, B, x, ra, rb); hs_add(ls, p, x); }
            ip += 48; p += 4; continue; }
        case 13: {
            const u128 ra = HQ(ip), rb = HQ(ip + 16), x = hs_within(ls, p, spu_fm(hs_miss_spin(ls, A, B, ra, rb, HL(rb, 3)), HL(ra, 3)), HW(ip + 32));
            hs_spin(ls, A, B, x, ra, rb); hs_add(ls, p, x);
            ip += 48; p += 8; continue; }
        case 14: {                                              /* a motor about ra */
            const u128 ra = HQ(ip), rb = HQ(ip + 16), r = HQ(ip + 32), a5 = HQ(A + 0x50), b5 = HQ(B + 0x50);
            const u128 at = spu_fma(HL(r, 2), F(fresh), F(HW(p + 8))); HSW(p + 8, at._u32[0]);
            const u128 was = spu_fma(a5, ra, spu_fm(b5, rb)), now = spu_fma(spu_fs(HQ(A + 0x20), a5), ra, spu_fm(spu_fs(HQ(B + 0x20), b5), rb));
            const u128 s = hs_sum(spu_fma(was, HL(spu_fm(HL(r, 3), HQ(P + 0x40)), 0), spu_fm(now, F(HW(ip + 48)))));
            const u128 x = hs_between(ls, p, HL(spu_fm(spu_fms(spu_fa(at, HL(rb, 3)), HL(r, 3), s), HL(ra, 3)), 0), r._u32[0], r._u32[1]);
            hs_spin(ls, A, B, x, ra, rb); hs_add(ls, p, x);
            ip += 64; p += 12; continue; }
        case 19: case 20: {                                     /* two contacts at once, only pushing */
            const u128 n0 = HQ(ip), a0 = HQ(ip + 16), b0 = HQ(ip + 32), n1 = HQ(ip + 48), a1 = HQ(ip + 64), b1 = HQ(ip + 80), k = F(HW(ip + 96));
            const u128 v0 = hs_miss(ls, A, B, n0, a0, b0), v1 = hs_miss(ls, A, B, n1, a1, b1);
            u128 x0 = spu_fma(v0, HL(b0, 3), spu_fm(v1, k)), x1; int one = 0, two = 0;
            if (nj_gt(x0._u32[0], 0)) { x1 = spu_fma(v1, HL(b1, 3), spu_fm(v0, k)); one = two = nj_gt(x1._u32[0], 0); }
            else { x1 = spu_fm(v1, HL(a1, 3)); two = nj_gt(x1._u32[0], 0); }
            if (!two) { x0 = spu_fm(v0, HL(a0, 3)); one = nj_gt(x0._u32[0], 0); }
            if (one) { hs_push(ls, A, B, x0, n0, n0, a0, b0); hs_add(ls, p, x0); }
            if (two) { hs_push(ls, A, B, x1, n1, n1, a1, b1); hs_add(ls, p + 4, x1); }
            ip += 112; p += 8; continue; }
        case 21: case 22: {                                     /* friction: two directions, 22: and about the normal */
            const u128 n0 = HQ(ip), a0 = HQ(ip + 16), b0 = HQ(ip + 32), n1 = HQ(ip + 48), a1 = HQ(ip + 64), b1 = HQ(ip + 80);
            const int spin = op == 22; const uint32_t more = ip + (spin ? 128 : 96); const u128 k = F(HW(more));
            const u128 v0 = hs_miss(ls, A, B, n0, a0, b0), v1 = hs_miss(ls, A, B, n1, a1, b1), most = F(HW(more + 4)), most2 = spu_fm(most, most);
            u128 x1 = spu_fma(v1, HL(b1, 3), spu_fm(v0, k)), x0 = spu_fma(v0, HL(b0, 3), spu_fm(v1, k)), x2 = F(0), a2 = x2, b2 = x2;
            u128 all = spu_fma(x0, x0, spu_fm(x1, x1)); uint32_t part = 0x3F800000u;
            if (spin) { a2 = HQ(ip + 96); b2 = HQ(ip + 112); x2 = spu_fm(hs_miss_spin(ls, A, B, a2, b2, HL(b2, 3)), HL(a2, 3)); all = spu_fma(x2, x2, all); }
            if (HGT(all, most2)) {
                const u128 s = spin ? spu_fm(most, hk_div(F(0x3F800000u), hk_sqrt(all))) : hk_sqrt(hk_div(most2, all));
                part = s._u32[0]; x0 = spu_fm(x0, s); x1 = spu_fm(x1, s); x2 = spu_fm(x2, s);
            }
            HSW(p + (spin ? 12 : 8), part);
            hs_push(ls, A, B, x0, n0, n0, a0, b0); hs_add(ls, p, x0);
            hs_push(ls, A, B, x1, n1, n1, a1, b1); hs_add(ls, p + 4, x1);
            if (spin) { x2 = spu_fm(x2, F(HW(ip + 136))); hs_spin(ls, A, B, x2, a2, b2); hs_add(ls, p + 8, x2); }
            ip += spin ? 144 : 112; p += spin ? 16 : 12; continue; }
        case 23: HSQ(A + 0x30, HQ(ip)); HSQ(B + 0x30, HQ(ip + 16)); ip += 32; continue;
        case 24: {
            const uint32_t X = HW(ip + 16) ? B : A; const u128 v = HQ(ip), s = spu_fm(v, HL(spu_fm(HQ(P + 0x30), spu_csflt(F(iter), 155)), 0));
            const u128 all = spu_fa(HQ(X + 0x40), s), vel = spu_fa(spu_fa(HQ(X + 0x10), v), s);
            HSQ(X + 0x40, all); HSQ(X + 0x10, vel); ip += 32; continue; }
        default: { static volatile long told; if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED)) fprintf(stderr, "[njob] solver: row type %d at 0x%05X\n", op, ip); return; }
        }
    }
}

/* 0EE90: before the steps: v += g, nothing added up yet */
static void hs_begin(uint8_t* ls, u128 g, uint32_t b, uint32_t end) {
    if (!end) end = ~0u;
    for (; end > b; b += 128) {
        const uint32_t kind = HB(b); if (kind >= 3) return;
        if (!kind) HSQ(b + 0x10, spu_fa(HQ(b + 0x10), g));
        HSQ(b + 0x50, F(0)); HSQ(b + 0x40, F(0));
    }
}
/* 0EFB8: after a step: the velocities added up; resting bodies are slowed or stopped */
static void hs_step(uint8_t* ls, uint32_t P, u128 g, int last, u128 damp, uint32_t b, uint32_t end) {
    const u128 stop = HQ(0x19430), none = HQ(0x19480); const uint32_t P0 = HW(P);
    if (!end) end = ~0u;
    for (; end > b; b += 128) {
        const uint32_t kind = HB(b); if (kind >= 3) return;
        if (kind != 1) {
            const uint32_t e = P + 96 + 28 * HW(b + 4); u128 v = HQ(b + 0x10), w = HQ(b + 0x20); const u128 av = hk_abs(v), aw = hk_abs(w);
            const u128 speed = spu_fma(aw, F(HW(e + 8)), spu_fm(av, F(HW(e + 4))));
            const u128 in = hk_u(_mm_and_si128(hk_m(spu_fcgt(HQ(0x18500), av)), hk_m(spu_fcgt(HQ(0x18500), aw))));
            if (!(in._u32[0] && in._u32[1] && in._u32[2])) { HSQ(b + 0x10, stop); HSQ(b + 0x20, stop); }
            const u128 fast = spu_fcgt(speed, F(P0));
            if (!(fast._u32[0] | fast._u32[1] | fast._u32[2])) {
                {
                    const u128 some = spu_fcgt(speed, F(HW(e + 16)));
                    if (!(some._u32[0] | some._u32[1] | some._u32[2])) { HSQ(b + 0x10, F(0)); HSQ(b + 0x20, F(0)); }
                    else { const u128 s = F(HW(e + 12)); HSQ(b + 0x20, spu_fm(HQ(b + 0x20), s)); HSQ(b + 0x10, spu_fm(HQ(b + 0x10), s)); }
                }
            }
        }
        const u128 s = HL(HQ(P + 0x30), 0), v4 = HQ(b + 0x40), v5 = HQ(b + 0x50); u128 dv = spu_fs(HQ(b + 0x10), v4), dw = spu_fs(HQ(b + 0x20), v5);
        const u128 a = spu_fma(dv, s, v4), c = spu_fma(dw, s, v5);
        if (last) { HSQ(b + 0x40, spu_fm(a, damp)); HSQ(b + 0x50, spu_fm(c, damp)); }
        else { HSQ(b + 0x40, a); HSQ(b + 0x50, c); dv = spu_fa(spu_fa(dv, a), kind ? none : g); dw = spu_fa(dw, c); }
        HSQ(b + 0x10, dv); HSQ(b + 0x20, dw);
    }
}
int hs_solve(spu_context* ctx) {                    /* 11918: the parameters, the program, the bodies, the impulses */
    uint8_t* const ls = ctx->ls; const uint32_t P = HR(3), prog = HR(4), bodies = HR(5), imp = HR(6); const u128 g = HQ(P + 0x10);
    hs_begin(ls, g, bodies, 0);
    const u128 damp = HL(spu_fm(HQ(P + 0x120), HQ(P + 0x40)), 0); const int32_t steps = (int32_t)HW(P + 0x114);
    for (int32_t i = 0; i < steps; i++) {
        uint32_t fresh = 0x3F800000u; int32_t often = (int32_t)HW(P + 0x118);
        do { hs_pass(ctx, P, (uint32_t)i, fresh, prog, bodies, imp, 0, 0); fresh = 0; } while (--often > 0);
        hs_step(ls, P, g, i == steps - 1, damp, bodies, 0);
    }
    return hk_ret(ctx, 1);
}
int hs_one_pass(spu_context* ctx) {                 /* 118B8 */
    hs_pass(ctx, HR(3), HR(4), HR(5) ? 0 : 0x3F800000u, HR(6), HR(7), HR(8), HR(10), HR(11)); return hk_ret(ctx, 1);
}
int hs_begin_some(spu_context* ctx) { uint8_t* const ls = ctx->ls; hs_begin(ls, HQ(HR(3) + 0x10), HR(4), HR(5)); return 1; }     /* 0EF80 */
int hs_end_step(spu_context* ctx) {                 /* 0F468 */
    uint8_t* const ls = ctx->ls; const uint32_t P = HR(3); const int last = !((int32_t)HW(P + 0x114) - 1 > (int32_t)HR(4));
    ls[HR(7) & 0x3FFFFu] = (uint8_t)last;
    hs_step(ls, P, HQ(P + 0x10), last, HL(spu_fm(HQ(P + 0x120), HQ(P + 0x40)), 0), HR(5), HR(6)); return hk_ret(ctx, 1);
}

/* 161D8: an impulse (two words) to where it belongs in main memory */
static void hs_swap(uint8_t* ls, uint32_t out) {                            /* 15F78: the other buffer */
    const uint32_t q = HW(out + 0x60), other = HW(out + 0x64); HSW(out + 0x60, other); HSW(out + 0x64, q); HSQ(out + 0x70, HQ(other));
}
NJ_I void hs_out(spu_context* ctx, uint32_t out, uint32_t a, uint32_t b, uint32_t ea) {
    uint8_t* const ls = ctx->ls; uint32_t p = HW(out + 0x70); p += (ea - p) & 15;
    HSW(p, a); HSW(p + 4, b);
    if (ea & 7) { hk_dma(ctx, p, ea, 4, 0x20); hk_dma(ctx, p + 4, ea + 4, 4, 0x20); }
    else hk_dma(ctx, p, ea, 8, 0x20);
    HS1(out + 0x70, p + 8);
    if (HW(HW(out + 0x60) + 16) <= p + 8) hs_swap(ls, out);
}
int hs_put(spu_context* ctx) { hs_out(ctx, HR(3), HR(4), HR(5), HR(6)); return 1; }

/* 150A0: the body cache's line for ea: the oldest goes. 15198: an empty cache */
int hs_line(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t ea = HR(4), set = HR(7); const u128 line = HQ(set); u128 tags = HQ(set + 16), age = HQ(set + 32); uint32_t top = 0, at = 0;
    for (int i = 0; i < 4; i++) if (age._u32[i] > top) top = age._u32[i];
    for (int i = 0; i < 4; i++) if (age._u32[i] == top) { tags._u32[i] = ea; age._u32[i] = 0; at |= line._u32[i]; }
    HSQ(set + 16, tags); HSQ(set + 32, age);
    hk_dma(ctx, at, ea, HW(HR(3) + 16), 0x40);
    if (HR(8) & 0xFF) spu_wrch(ctx, MFC_WrTagMask, nj_splat(HR(6) & 0x20 ? 0 : 1u << (HR(6) & 31)));
    return hk_ret(ctx, at);
}
int hs_cache(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t c = HR(3), size = HW(c + 0x10), n = HW(c + 0x30); uint32_t set = HR(4); const u128 ages = HQ(0x18660);
    HS1(c + 0x40, set); uint32_t line = set; set += (uint32_t)((int32_t)(int16_t)n * (int32_t)(int16_t)size * 4); HS1(c + 0x50, set); uint32_t i = 0; (void)line;
    u128 at; for (int k = 0; k < 4; k++) at._u32[k] = line + (uint32_t)((int32_t)(int16_t)ages._u32[k] * (int32_t)(int16_t)size);
    do { HSQ(set, at); HSQ(set + 16, F(0)); HSQ(set + 32, ages); for (int k = 0; k < 4; k++) at._u32[k] += size * 4; set += 64; } while ((int32_t)n > (int32_t)++i);
    return 1;
}

/* 14E68: atan2(y, x) */
static u128 hs_angle(u128 y0, u128 x0) {
    const u128 y = hk_abs(y0), x = hk_abs(x0), tiny = F(0x34000000u); const int steep = HGT(y, x);
    const u128 t = steep ? hk_div(x, spu_fa(y, tiny)) : hk_div(y, spu_fa(x, tiny));
    u128 a = spu_fma(t, spu_fm(t, spu_fm(t, F(0xBDBF88ECu))), spu_fma(t, spu_fm(t, F(0xBDF7F844u)), t));
    if (steep) a = spu_fs(F(0x3FC90FDAu), a);
    if (nj_gt(0, x0._u32[0])) a = spu_fs(F(0x40490FDAu), a);
    return F(nj_gt(0, y0._u32[0]) ? a._u32[0] ^ 0x80000000u : a._u32[0]);
}
int hs_atan2(spu_context* ctx) { return hk_ret(ctx, hs_angle(F(HR(3)), F(HR(4)))._u32[0]); }
int hs_rotated(spu_context* ctx) {                  /* 15008: *r3 = matrix r4 times vector r5 */
    uint8_t* const ls = ctx->ls; const u128 v = HQ(HR(5)); const uint32_t m = HR(4);
    const u128 c = spu_fma(HL(v, 1), HQ(m + 16), spu_fm(HL(v, 0), HQ(m))); HSQ(HR(3), spu_fma(HL(v, 2), HQ(m + 32), c)); return 1;
}
int hs_matrix(spu_context* ctx) {                   /* 14BF8: *r3 = the rotation *r4 as a matrix */
    uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); const u128 q = HQ(HR(4)), k = HQ(0x185C0), j = HQ(0x18560), d = spu_fa(q, q);
    const u128 z = spu_fm(YZX(q), d), one = spu_fnms(YZX(q), YZX(d), HQ(0x18520)), w = spu_fm(YZX(d), HL(q, 3));
    const u128 b = spu_fnms(ZXY(d), HL(q, 3), z), a = spu_fnms(ZXY(q), ZXY(d), one), c = spu_fma(ZXY(q), d, w);
    const u128 x = spu_selb(a, b, k), y = spu_selb(b, c, k), e = spu_selb(c, a, k);
    HSQ(to + 32, spu_selb(y, a, j)); HSQ(to, spu_selb(e, b, j)); HSQ(to + 16, spu_selb(x, c, j)); return 1;
}

/* 15FC0: two impulses, four words */
int hs_put_two(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t out = HR(3), ea = HR(8); uint32_t p = HW(out + 0x70); p += (ea - p) & 15;
    for (int i = 0; i < 4; i++) HSW(p + 4 * i, HR(4 + i));
    if (!(ea & 15)) hk_dma(ctx, p, ea, 16, 0x20);
    else if (!(ea & 7)) { hk_dma(ctx, p, ea, 8, 0x20); hk_dma(ctx, p + 8, ea + 8, 8, 0x20); }
    else { hk_dma(ctx, p, ea, 4, 0x20); hk_dma(ctx, p + 4, ea + 4, 8, 0x20); hk_dma(ctx, p + 12, ea + 12, 4, 0x20); }
    HS1(out + 0x70, p + 16);
    if (HW(HW(out + 0x60) + 16) <= p + 16) hs_swap(ls, out);
    return 1;
}

/* --- contacts and constraints to rows. d, what a constraint is about: +20.. factors, +A0 +B0 the bodies' data
 * (+30 inverse inertia and mass, +40 centre, +50 inverse inertia in the world) --- */
#define HS_TINY F(0x34000000u)
NJ_I u128 hs_weight(u128 a, u128 b, u128 ia, u128 ib) {     /* what a row's two turned directions weigh, without the mass */
    return spu_fma(spu_fm(a, a), ia, spu_fm(spu_fm(b, b), ib));
}
NJ_I u128 hs_effective(u128 a, u128 b, u128 ia, u128 ib) {
    const u128 w = hk_w(hs_weight(a, b, ia, ib), spu_fa(ia, ib)._u32[3]), h = spu_fa(w, ROT(w, 2)); return HL(spu_fa(spu_fa(h, ROT(h, 1)), HS_TINY), 0);
}
/* two rows solved together: their coupling */
NJ_I void hs_pair(uint8_t* ls, uint32_t q, uint32_t o, uint32_t to, u128 ia, u128 ib, u128 top, u128 part) {
    const u128 l = spu_fm(HQ(o), HQ(q)), kq = F(HW(q + 44)), ko = F(HW(o + 44));
    const u128 w = spu_fma(spu_fm(HQ(o + 16), HQ(q + 16)), ia, spu_fm(spu_fm(HQ(o + 32), HQ(q + 32)), ib)), v = spu_fma(HL(ia, 3), l, spu_fm(HL(ib, 3), l));
    const u128 c = spu_fm(HL(hs_sum(spu_fa(w, v)), 0), part), x = hk_div(HL(top, 0), spu_fms(kq, ko, spu_fm(c, c)));
    HSW(q + 44, spu_fm(ko, x)._u32[0]); HSW(o + 44, spu_fm(kq, x)._u32[0]); HSW(to, spu_fm(x, hk_neg(c))._u32[0]);
}
int hs_contacts(spu_context* ctx) {                 /* 0D9A0: a contact manifold r3 to rows at *r6 */
    uint8_t* const ls = ctx->ls; const uint32_t m = HR(3), d = HR(4), out = HR(6), n = HH(m + 4), step = HB(m + 10);
    const uint32_t A = HW(d + 0xA0), B = HW(d + 0xB0); uint32_t p = m + 48 + 32 * HH(m + 6), at = m + 48, o = HW(out); int dirty = 0;
    if (HR(5) >> 24) {
        ls[(o + 3) & 0x3FFFF] = 1; nj_sh(ls, o + 4, HW(d + 0x120)); nj_sh(ls, o + 6, HW(d + 0x130)); HSW(o + 8, HW(d + 0x150) + p - m); HSW(o + 12, HW(d + 0x100)); ls[(o + 1) & 0x3FFFF] = (uint8_t)step;
        o += 16;
    }
    const u128 one = F(0x3F800000u), share = hk_div(one, HL(spu_csflt(F(n), 155), 0)), tA[3] = { HQ(A + 0x50), HQ(A + 0x60), HQ(A + 0x70) }, tB[3] = { HQ(B + 0x50), HQ(B + 0x60), HQ(B + 0x70) };
    const u128 ia = HQ(A + 0x30), ib = HQ(B + 0x30), ca = HQ(A + 0x40), cb = HQ(B + 0x40), top = HL(HQ(d + 0x80), 0), d30 = HL(HQ(d + 0x30), 0), d70 = HL(HQ(d + 0x70), 0), d90 = HL(HQ(d + 0x90), 0);
    u128 N = F(0), C = F(0); u128 grip = F(0), soft = F(0); uint32_t k = 0;
    for (uint32_t i = 0;;) {
        const u128 dir = HQ(at + 16), pos = HQ(at); const uint32_t had = k, flags = HB(p + 15);
        k = ((i & 7) + 1) >> 3;
        HSQ(o, dir);
        const u128 a = hk_turn(tA, hk_cross(spu_fs(pos, ca), dir)), b = hk_turn(tB, hk_cross(dir, spu_fs(pos, cb)));
        HSQ(o + 16, a); HSQ(o + 32, b);
        const u128 w = hs_effective(a, b, ia, ib);
        HSW(o + 44, w._u32[0]); HSW(o + 28, hk_div(top, w)._u32[0]);
        const u128 was = F(HW(p + 16)), give = spu_fm(was, F(0xBD4CCCCCu)), some = HGT(d30, give) ? give : d30, open = hk_neg(F(HW(p + 4)));
        u128 v = spu_fs(HL(dir, 3), was); const u128 over = spu_fs(open, v); u128 left = spu_fa(was, some);
        grip = spu_fa(grip, F(HW(p))); soft = spu_fa(soft, F(HW(0x186C0 + 4 * HB(p + 12))));
        v = spu_fs(v, some);
        if (HGT(over, spu_fa(d30, spu_fa(some, some)))) { v = spu_fa(v, over); left = spu_fs(left, over); }
        if (nj_gt(left._u32[0], 0xB4000000u)) left = F(0xB4000000u);
        HSW(p + 16, left._u32[0]); if (nj_key(left._u32[0]) != nj_key(was._u32[0])) dirty = 1;
        HSW(o + 12, spu_fm(hk_neg(v), d70)._u32[0]);
        N = spu_fa(N, dir); C = spu_fa(C, pos);
        if (flags & 2) {
            hs_pair(ls, o - 48, o, o + 48, ia, ib, top, F(0x3F7D70A3u));
            ls[(o - 45) & 0x3FFFF] = (uint8_t)((had | k) + 19); o += 64;
        } else {
            const uint32_t c = HB(p + 14); ls[(o + 3) & 0x3FFFF] = (uint8_t)(k + 15);
            if (c) { ls[(o + 3) & 0x3FFFF] = (uint8_t)(k + 17); HSW(o + 44, HW(0x186C0 + 4 * c)); }
            o += 48;
        }
        if (n <= ++i) break;
        p += step; at += 32;
    }
    u128 hold = spu_fm(share, HL(spu_fm(soft, grip), 0));
    if (nj_gt(hold._u32[0], 0)) {                    /* friction, at the middle of the contacts */
        const uint32_t f = o, g = o + 48; const u128 nn = HL(hs_sum(spu_fm(N, N)), 0);
        if (HGT(spu_fm(spu_fm(share, share), nn), F(0x3F7FF972u))) N = HQ(m + 64);
        else if (HGT(nn, F(0x3DCCCCCCu))) N = spu_fm(N, F(hk_unit(nn)));
        else {
            N = HQ(m + 64);
            if (HGT(F(0x3F666666u), hs_sum(spu_fm(N, N)))) { N = F(0); N._u32[1] = 0x3F800000u; hold = F(0); }
        }
        u128 T = hk_cross(HQ(0x19430 + 16 * HH(m + 18)), N), tt = HL(hs_sum(spu_fm(T, T)), 0);
        if (!HGT(tt, F(0x3DCCCCCCu))) {             /* along that axis: take the one N is the least along */
            const u128 s = hk_abs(N); uint32_t axis;
            if (nj_gt(s._u32[1], s._u32[0])) axis = nj_gt(s._u32[2], s._u32[0]) ? 0 : 2; else axis = nj_gt(s._u32[2], s._u32[1]) ? 1 : 2;
            nj_sh(ls, m + 18, axis); HSW(m + 28, 0); HSW(m + 36, 0);
            T = hk_cross(HQ(0x19430 + 16 * axis), N); tt = HL(hs_sum(spu_fm(T, T)), 0);
        }
        T = spu_fm(T, F(hk_unit(tt)));
        C = spu_fm(C, share); const u128 ra = spu_fs(C, ca), rb = spu_fs(C, cb), U = hk_cross(N, T);
        for (int i = 0; i < 2; i++) {
            const uint32_t r = i ? g : f; const u128 dir = i ? T : U, a = hk_turn(tA, hk_cross(ra, dir)), b = hk_turn(tB, hk_cross(dir, rb)), w = hs_effective(a, b, ia, ib);
            HSQ(r, dir); HSQ(r + 16, a); HSQ(r + 32, b);
            HSW(r + 44, w._u32[0]); HSW(r + 28, hk_div(top, w)._u32[0]); HSW(r + 12, spu_fm(F(HW(m + 28 + 8 * i)), d90)._u32[0]);
        }
        const uint32_t most = spu_fm(hold, HL(HQ(d + 0x60), 0))._u32[0], where = HW(d + 0x150) + 24;
        hs_pair(ls, f, g, f + 96, ia, ib, top, one); ls[(f + 3) & 0x3FFFF] = 21; HSW(f + 100, most); HSW(f + 104, where); o += 112;
        if ((int32_t)n > 1) {                       /* and turning about N: how far the contacts are from the middle */
            const uint32_t flags = HH(m + 16), couple = HW(f + 96); u128 size = F(HW(m + 20)); int spin = 1;
            if (flags & 4) {
                size = F(0);
                for (uint32_t i = 0; i < n; i++) { const u128 v = spu_fs(HQ(m + 48 + 32 * i), C), vv = HL(hs_sum(spu_fm(v, v)), 0); size = spu_fa(size, spu_fm(vv, F(hk_unit(vv)))); }
                size = spu_fm(share, size); HSW(m + 20, size._u32[0]); dirty = 1;
                if (HGT(F(0x358637BDu), size)) spin = 0; else nj_sh(ls, m + 16, flags & ~4u);
            }
            if (spin) {
                const u128 a = hk_turn(tA, N), b = hk_turn(tB, spu_fs(F(0), N)), w = HL(spu_fa(hs_sum(hs_weight(a, b, ia, ib)), HS_TINY), 0), x = hk_div(top, w);
                HSQ(f + 96, a); HSQ(f + 112, b);
                HSW(f + 108, spu_fm(hk_div(one, size), x)._u32[0]); HSW(f + 124, spu_fm(F(HW(m + 44)), d90)._u32[0]);
                ls[(f + 3) & 0x3FFFF] = 22; HSW(f + 128, couple); HSW(f + 132, most); HSW(f + 136, HW(m + 20)); HSW(f + 140, where); o = f + 144;
            }
        }
    }
    HS1(out, o);
    if (dirty) hk_dma(ctx, m, HW(d + 0x150), HH(m + 2), 0x20);
    return 1;
}
int hs_masses(spu_context* ctx) {                   /* 0CC68: the inverse masses for the rows that follow */
    uint8_t* const ls = ctx->ls; const uint32_t o = HW(HR(5)); HSQ(o, ctx->gpr[3]); HSQ(o + 16, ctx->gpr[4]); ls[(o + 3) & 0x3FFFF] = 23; HS1(HR(5), o + 32); return 1;
}
int hs_motors(spu_context* ctx) {                   /* 0CCA8: rows about r3's axes, held to a limit */
    uint8_t* const ls = ctx->ls; const uint32_t r = HR(3), d = HR(4), A = HW(d + 0xA0), B = HW(d + 0xB0); uint32_t axis = HW(r), want = HW(r + 16) + 4, o = HW(HR(5));
    const u128 ia = HQ(A + 0x30), ib = HQ(B + 0x30);
    for (int32_t n = (int32_t)HW(r + 0x30); n > 0; n--, axis += 16, want += 8, o += 48) {
        u128 tA[3] = { HQ(A + 0x50), HQ(A + 0x60), HQ(A + 0x70) }, tB[3] = { HQ(B + 0x50), HQ(B + 0x60), HQ(B + 0x70) };
        const u128 v = HQ(axis), a = hk_turn(tA, v), b = hk_turn(tB, spu_fs(F(0), v)), w = HL(spu_fa(hs_sum(hs_weight(a, b, ia, ib)), HS_TINY), 0);
        HSQ(o, hk_w(a, hk_div(F(0x3F800000u), w)._u32[0])); HSQ(o + 16, hk_w(b, spu_fm(F(HW(want)), HQ(d + 0x20))._u32[0]));
        ls[(o + 3) & 0x3FFFF] = 13; HSW(o + 32, spu_fm(HQ(r + 32), HQ(d + 16))._u32[0]);
    }
    HS1(HR(5), o); return 1;
}
int hs_hinge(spu_context* ctx) {                    /* 0D050: one row about r3's axis that keeps two directions apart */
    uint8_t* const ls = ctx->ls; const uint32_t r = HR(3), d = HR(4), A = HW(d + 0xA0), B = HW(d + 0xB0), o = HW(HR(5)); const u128 v = HQ(r + 16), ia = HQ(A + 0x30), ib = HQ(B + 0x30);
    const u128 tA[3] = { HQ(A + 0x50), HQ(A + 0x60), HQ(A + 0x70) }, tB[3] = { HQ(B + 0x50), HQ(B + 0x60), HQ(B + 0x70) };
    const u128 a = hk_turn(tA, v), b = hk_turn(tB, spu_fs(F(0), v)), w = HL(spu_fa(hs_sum(hs_weight(a, b, ia, ib)), HS_TINY), 0), p = HQ(r), q = HQ(r + 32);
    const u128 c = spu_fma(HL(p, 2), HL(q, 2), spu_fma(HL(p, 0), HL(q, 0), spu_fm(HL(p, 1), HL(q, 1))));
    HSQ(o, hk_w(a, hk_div(HL(HQ(d + 0x80), 0), w)._u32[0])); HSQ(o + 16, hk_w(b, spu_fm(hk_neg(c), HL(HQ(d + 0x70), 0))._u32[0])); ls[(o + 3) & 0x3FFFF] = 11;
    HS1(HR(5), o + 32); return 1;
}
static int hs_turned(uint8_t* ls, uint32_t to, uint32_t from) {
    if (to < from + 64 && from < to + 48) return 0;
    for (int i = 0; i < 3; i++) for (int k = 0; k < 4; k++) HSW(to + 16 * i + 4 * k, k < 3 ? HW(from + 16 * k + 4 * i) : 0);
    return 1;
}
int hs_transpose(spu_context* ctx) { return hs_turned(ctx->ls, HR(3), HR(4)); }                             /* 14A50 */
int hs_inverse(spu_context* ctx) {                  /* 14CE0: the transform r4 the other way round */
    uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); if (!hs_turned(ls, to, HR(4))) return 0;
    u128 t[3] = { HQ(to), HQ(to + 16), HQ(to + 32) }; HSQ(to + 48, hk_turn(t, spu_fs(F(0), HQ(HR(4) + 48)))); return 1;
}
int hs_bounds(spu_context* ctx) {                   /* 14290: the box r4 moved by the transforms of r3, all of them in *r5 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), box = HR(4), to = HR(5), k = HW(s), n = HW(s + 0x110); const u128 half = F(0x3F000000u), lo0 = HQ(box), hi0 = HQ(box + 16);
    u128 t[4]; const u128 mid = spu_fma(half, lo0, spu_fm(half, hi0)), size = spu_fm(spu_fs(hi0, lo0), half), c = HQ(k + 0x80);
    hk_load(ls, s + 0x160, t); const u128 v = hk_point(t, mid); hk_load(ls, s + 0x120, t); const u128 w = hk_point(t, v), far_ = spu_fs(v, c); u128 up = spu_fcgt(mid, w), lo = spu_selb(mid, w, up), hi = spu_selb(w, mid, up);
    for (int32_t i = 0; i < (int32_t)n; i++) {
        hk_load(ls, s + 16 + 64 * i, t); const u128 x = hk_point(t, spu_fma(far_, HL(t[3], 3), c));
        lo = spu_selb(lo, x, spu_fcgt(lo, x)); hi = spu_selb(x, hi, spu_fcgt(hi, x));
    }
    const u128 ss = HL(hs_sum(spu_fm(size, size)), 0), r = spu_fm(ss, F(hk_unit(ss))); u128 grow = spu_fma(r, HL(HQ(k + 0x90), 3), size); grow = spu_selb(r, grow, spu_fcgt(r, grow));
    hi = spu_fa(hi, grow); lo = spu_fs(lo, grow); HSQ(to + 16, hi); HSQ(to, lo);
    const u128 a = HQ(box); HSQ(to, spu_selb(a, lo, spu_fcgt(a, lo))); const u128 b = HQ(box + 16); HSQ(to + 16, spu_selb(hi, b, spu_fcgt(b, hi))); return 1;
}
/* 07C48: pairs { key, value } r4 .. r5 of the list r3 in the order of their keys (as that code leaves equal ones) */
static void hs_order(uint8_t* ls, uint32_t v, int32_t lo, int32_t hi) {
    do {
        int32_t i = lo, j = hi; const uint32_t mid = HW(v + 8 * ((lo + hi) >> 1));
        do {
            while (mid > HW(v + 8 * i)) i++;
            while (HW(v + 8 * j) > mid) j--;
            if (i > j) break;
            if (i != j) { const uint32_t a = HW(v + 8 * i), b = HW(v + 8 * i + 4); HSW(v + 8 * i, HW(v + 8 * j)); HSW(v + 8 * i + 4, HW(v + 8 * j + 4)); HSW(v + 8 * j, a); HSW(v + 8 * j + 4, b); }
            i++; j--;
        } while (i <= j);
        if (j > lo) hs_order(ls, v, lo, j);
        lo = i;
    } while (hi > lo);
}
int hs_sort(spu_context* ctx) { hs_order(ctx->ls, HR(3), (int32_t)HR(4), (int32_t)HR(5)); return 1; }
/* --- moving the bodies on --- */
NJ_I u128 hs_sum4(u128 m) { const u128 t = spu_fa(m, ROT(m, 2)); return spu_fa(t, ROT(t, 1)); }
NJ_I u128 hs_over(u128 v, u128 limit, u128 dd) { return spu_fm(v, HL(spu_fm(limit, hk_div(F(0x3F800000u), hk_sqrt(dd))), 0)); }   /* v, as long as the limit */
#define HS_LIMIT(i) HW(0x186C0 + 4 * (i))              /* limits are kept as a byte, an index here */
static uint32_t hs_small(const uint8_t* ls, u128 v) {                    /* 15048: a vector as four bytes, the first the lowest */
    const u128 x = spu_fma(v, HQ(0x18640), HQ(0x18650)); uint32_t r = 0;
    for (int i = 0; i < 4; i++) r |= (x._u32[i] >> 6 & 255) << (8 * i);
    return r;
}
int hs_move(spu_context* ctx) {                     /* 08960: r7 bodies, offsets *r6 from r8, their new speeds at r5; the least time any has been still */
    uint8_t* const ls = ctx->ls; const uint32_t kinds = HR(3), d = HR(4), ids = HR(6), base = HR(8); const int32_t n = (int32_t)HR(7); uint32_t row = HR(5), least = 0x7FFFFFFF;
    const u128 one = F(0x3F800000u), big = HQ(0x184B0);
    for (int32_t i = 0; i < n; i++, row += 128) {
        const uint32_t b = base + HW(ids + 4 * i), m = b + 16, kind = HB(b + 8); u128 t[4], v, w, spin = F(0);
        if (kind <= 9 && kind != 1 && kind != 7) {
            hk_load(ls, m, t);
            if (kind == 0 || kind == 8) {
                const u128 k = HQ(b + 0xC0), r = spu_fi(k, spu_frest(k)); spin = hk_turn(t, spu_fm(HQ(row + 0x20), spu_fma(spu_fnms(r, k, one), r, r)));
            }
            if (kind == 0 || kind == 4 || kind == 8) { HSQ(b + 0xD0, HQ(row + 0x10)); HSQ(b + 0xE0, hk_turn(t, HQ(row + 0x20))); v = HQ(row + 0x40); w = hk_turn(t, HQ(row + 0x50)); }
            else if (kind == 5) { HSQ(b + 0xD0, HQ(row + 0x40)); HSQ(b + 0xE0, HQ(row + 0x50)); v = HQ(row + 0x40); w = hk_turn(t, HQ(row + 0x50)); }
            else if (kind == 6) { v = HQ(b + 0xD0); w = HQ(b + 0xE0); }
            else { const uint32_t f = kind == 3 ? 0x40 : 0x10; HSQ(b + 0xD0, HQ(row + f)); HSQ(b + 0xE0, HQ(row + f + 16)); v = HQ(row + 0x40); w = HQ(row + 0x50); }
            const u128 okv = spu_fcgt(big, hk_abs(v)), okw = spu_fcgt(big, hk_abs(w));
            if (!(okv._u32[0] & okv._u32[1] & okv._u32[2] & okw._u32[0] & okw._u32[1] & okw._u32[2])) v = w = HQ(0x19430);
            HSQ(m + 0x40, hk_w(HQ(m + 0x50), HW(d)));
            { const u128 vv = HL(hs_sum(spu_fm(v, v)), 0), top = F(HS_LIMIT(HB(m + 172))); if (HGT(vv, spu_fm(top, top))) v = hs_over(v, top, vv); }
            HSQ(b + 0x60, hk_w(spu_fma(v, HL(HQ(d + 0x20), 0), HQ(b + 0x60)), HW(d + 0x30)));
            const u128 was = HQ(m + 0x70), step = HL(HQ(d + 0x20), 0); HSQ(m + 0x60, was);
            /* the turn over this step as a quaternion: a sine and a cosine by series */
            const u128 half = spu_fm(w, HL(spu_fm(step, F(0x3F000000u)), 0)), aa = HL(spu_fm(hs_sum(spu_fm(half, half)), F(0x3ECF817Cu)), 0);
            u128 most = spu_fm(step, F(HS_LIMIT(HB(m + 173)))); if (HGT(most, F(0x3F666666u))) most = F(0x3F666666u);
            const u128 mm = spu_fm(most, most); u128 h = half, x = aa;
            if (HGT(aa, mm)) { h = spu_fm(half, HL(spu_fm(most, hk_div(one, hk_sqrt(aa))), 0)); x = mm; }
            const u128 xx = spu_fm(x, x), cs = spu_fma(xx, spu_fm(x, F(0xBD35E529u)), spu_fma(xx, F(0xBE05A964u), spu_fma(x, F(0xBF52ACB8u), one)));
            const u128 q = hk_w(h, cs._u32[0]);
            HSQ(m + 0x90, hk_w(spu_fa(q, q), spu_fm(hk_sqrt(x), F(0x40490FDAu))._u32[0]));
            const u128 p = spu_fm(q, was), pv = spu_fma(q, HL(was, 3), spu_fma(was, HL(q, 3), hk_cross(q, was)));
            const u128 now = hk_w(pv, spu_fs(p, HL(hs_sum(p), 0))._u32[3]), rot = spu_fm(now, F(hk_unit(HL(hs_sum4(spu_fm(now, now)), 0))));
            HSQ(m + 0x60 + 16, rot);
            const u128 r3 = ctx->gpr[3], r4 = ctx->gpr[4]; ctx->gpr[3] = F(m); ctx->gpr[4] = F(m + 0x70); hs_matrix(ctx); ctx->gpr[3] = r3; ctx->gpr[4] = r4;
            hk_load(ls, m, t); HSQ(m + 0x30, spu_fs(HQ(m + 0x50), hk_turn(t, HQ(m + 0x80))));
        }
        if (kind == 8) {
            hk_load(ls, m, t); HSQ(b + 0xD0, HQ(row + 0x10)); HSQ(b + 0xE0, hk_turn(t, spu_fm(hk_back(t, spin), HQ(b + 0xC0))));
        }
        v = HQ(b + 0xD0); w = HQ(b + 0xE0);
        { const u128 vv = HL(hs_sum(spu_fm(v, v)), 0), ww = HL(hs_sum(spu_fm(w, w)), 0), tv = F(HS_LIMIT(HB(m + 172))), tw = F(HS_LIMIT(HB(b + 0xB0 + 13)));
          if (HGT(vv, spu_fm(tv, tv))) HSQ(b + 0xD0, hs_over(v, tv, vv));
          if (HGT(ww, spu_fm(tw, tw))) HSQ(b + 0xE0, hs_over(w, tw, ww)); }
        /* has it been still? Looked at every fourth step, against two places it was at, in turns */
        const uint32_t tick = HB(b + 9) + 1u; ls[(b + 9) & 0x3FFFF] = (uint8_t)tick;
        if (!(tick & 3)) {
            if (tick == 256) ls[(b + 9) & 0x3FFFF] = 0xFF;
            else {
                const uint32_t slow = !(tick & 15), at = b + 240 + 16 * slow, old = b + 272 + 4 * slow, cnt = b + 10 + 2 * slow; if (slow) ls[(b + 9) & 0x3FFFF] = 0;
                const uint32_t k = kinds + 28 * HB(b + 0xB0 + 14) + 100, g = HB(kinds + slow + 293);
                v = HQ(b + 0xD0); w = HQ(b + 0xE0); u128 size = HL(HQ(b + 0xB0), 0); if (HGT(size, one)) size = one;
                u128 e = spu_fma(HL(hs_sum(spu_fm(w, w)), 0), spu_fm(size, size), HL(hs_sum(spu_fm(v, v)), 0)); const u128 em = F(HW(at + 12)); if (HGT(em, e)) e = em;
                HSW(at + 12, e._u32[0]);
                const u128 far_ = spu_fs(HQ(at), HQ(b + 0x60)); int still = !HGT(hs_sum(spu_fm(far_, far_)), F(HW(k + 4 * slow + 16)));
                if (still) {
                    const uint32_t s = HW(old); u128 u; for (int j = 0; j < 4; j++) u._u32[j] = spu_fm(spu_csflt(F((s >> (8 * j) & 255) - 128), 155), F(0x3C0CCCCCu))._u32[0];
                    const u128 turn = spu_fs(u, HQ(b + 0x80)); still = !HGT(hs_sum4(spu_fm(turn, turn)), F(HH(k + 2 * slow + 24) << 16));
                }
                const uint32_t c = HH(cnt) & 127;
                if (still) nj_sh(ls, cnt, (c - (c >> 6) + 1) | c << 7 | g << 14);
                else { nj_sh(ls, cnt, c << 7 | g << 14); HSQ(at, hk_w(HQ(b + 0x60), 0)); HSW(old, hs_small(ls, HQ(b + 0x80))); }
            }
        }
        const uint32_t c0 = HB(b + 11) & 127, c1 = HB(b + 13) & 127, c = c1 > c0 ? c1 : c0; if (c < least) least = c;
    }
    return hk_ret(ctx, least);
}
/* one of these functions on a frame below ours, the first two arguments given: 0 = left to the lifted code */
static int hs_try(spu_context* ctx, int (*fn)(spu_context*), uint32_t frame, uint32_t a, uint32_t b) {
    const u128 sp = ctx->gpr[1]; u128 low = sp; for (int i = 0; i < 4; i++) low._u32[i] -= frame;
    ctx->gpr[3] = F(a); ctx->gpr[4] = F(b); ctx->gpr[1] = low; const int did = fn(ctx); ctx->gpr[1] = sp; return did;
}
/* --- the boxes the next search for pairs will use --- */
NJ_I u128 hs_grid(const uint8_t* ls, u128 v) { const u128 lo = HQ(0x19480), hi = HQ(0x18CD0); v = spu_selb(lo, v, spu_fcgt(v, lo)); return spu_cflts(spu_selb(v, hi, spu_fcgt(v, hi)), 173); }
int hs_boxes(spu_context* ctx) {                    /* 07DE8: r5 bodies, addresses at r4, the space's scale at r3 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), list = HR(4), sp = HR(1) - 1072, box = sp + 288; const int32_t n = (int32_t)HR(5); const u128 z = F(0), r3 = ctx->gpr[3];
    const u128 slack = spu_fm(HQ(s + 0x20), F(0x3F000000u));
    for (int32_t i = 0; i < n; i++) {
        const uint32_t b = HW(list + 4 * i), parts = HH(b + 0x50); uint32_t shape = HW(b + 16);
        if (parts) {
            const u128 memq = HQ(0x19490); const uint32_t mem = memq._u32[0]; uint32_t type = HW(shape + 12); u128 top = memq; for (int j = 0; j < 4; j++) top._u32[j] += (32 * parts + 127) & ~127u;
            HS1(0x19490, top._u32[0]);
            if (type == 11) { hk_dma(ctx, sp + 32, HW(shape + 52) & ~15u, 256, 0x40); shape = sp + 32; type = HW(shape + 12); }
            int whole = 1;
            if (type == 10) {
                if (!hs_try(ctx, hs_place, 1072, b + 224, box)) hk_guest(ctx, 0x14488, 0x83F0, 1072, b + 224, box, HR(5), HR(6), HR(7));
                if (!(HB(b + 0x21) & 2)) {
                    ctx->gpr[8] = slack; ctx->gpr[9] = F(b + 48); ctx->gpr[10] = memq; ctx->gpr[11] = F(parts);
                    ctx->gpr[5] = F(box); ctx->gpr[6] = F(b + 224); ctx->gpr[7] = F(b + 304); if (!hs_try(ctx, hs_parts, 1072, shape, s)) hk_guest(ctx, 0x13040, 0x8434, 1072, shape, s, box, b + 224, b + 304); whole = 0;
                }
            }
            if (whole) { HSW(b + 0x30, 1); HSW(b + 0x40, 0); }
            if (parts > 255) for (uint32_t k = 0; k < 256; k++) ls[(mem + 32 * k + 31) & 0x3FFFF] = (uint8_t)k;
            else {                                  /* each part's place in order of its key */
                const uint32_t p = HW(0x19490);
                for (uint32_t k = 0; k < parts; k++) { HSW(p + 8 * k + 4, k); HSW(p + 8 * k, HW(mem + 32 * k)); }
                if (parts > 1) hs_order(ls, p, 0, (int32_t)parts - 1);
                for (uint32_t k = 0; k < parts; k++) ls[(mem + 32 * HW(p + 8 * k + 4) + 31) & 0x3FFFF] = (uint8_t)k;
            }
            hk_dma(ctx, mem, HW(b + 84) & ~15u, 32 * parts, 0x20); HSQ(0x19490, memq);
            continue;
        }
        hk_guest(ctx, HW(0x18FC0 + 64 * HW(shape + 12) + 24), 0x8080, 1072, shape, b + 224, slack._u32[0], box, 24);
        const u128 lo = HQ(box), hi = HQ(box + 16), S0 = HQ(s + 0x60), S1 = HQ(s + 0x70), k = HQ(s + 0x80), at = HQ(b + 224 + 0x50), go = spu_fs(HQ(b + 224 + 0x40), at);
        const u128 fast = HL(F(HW(b + 384)), 0), room = HL(spu_fa(slack, fast), 0), more = HL(spu_fm(F(HW(b + 380)), fast), 0);
        const u128 back = spu_fcgt(z, go), ahead = spu_selb(go, z, back), behind = spu_selb(z, go, back);
        HSQ(b + 0x30, hs_grid(ls, spu_fm(spu_fa(lo, S0), k))); HSQ(b + 0x40, hs_grid(ls, spu_fm(spu_fa(hi, S1), k)));
        /* the box around the way it will go, as steps of 1 << e outward from the box itself */
        const u128 a0 = spu_fs(at, room), a1 = spu_fa(at, room), b0 = spu_fs(lo, more), b1 = spu_fa(hi, more);
        u128 l = spu_selb(a0, b0, spu_fcgt(b0, a0)), h = spu_selb(b1, a1, spu_fcgt(b1, a1));
        l = spu_selb(l, lo, spu_fcgt(l, lo)); h = spu_selb(hi, h, spu_fcgt(h, hi));
        const u128 I = hs_grid(ls, spu_fm(spu_fa(spu_fa(l, behind), S0), k)), J = hs_grid(ls, spu_fm(spu_fa(spu_fa(h, ahead), S1), k)), I0 = HQ(b + 0x30), J0 = HQ(b + 0x40);
        int32_t dl[3], dh[3], all = 0; uint32_t e = 0;
        for (int j = 0; j < 3; j++) { dl[j] = (int32_t)(I0._u32[j] - I._u32[j]); dh[j] = (int32_t)(J._u32[j] - J0._u32[j]); all |= dl[j] | dh[j]; }
        while (all > 2047) { all = (int32_t)((uint32_t)all >> 4); e += 4; }
        while (all > 255) { all >>= 1; e++; }
        for (int j = 0; j < 3; j++) { ls[(b + 0x3C + j) & 0x3FFFF] = (uint8_t)(dl[j] >> e); ls[(b + 0x4C + j) & 0x3FFFF] = (uint8_t)(dh[j] >> e); }
        ls[(b + 0x3F) & 0x3FFFF] = (uint8_t)e;
    }
    ctx->gpr[3] = r3; return 1;
}
/* --- a step's two outer loops --- */
/* another of these functions, on a frame below ours */
static uint32_t hs_call(spu_context* ctx, int (*fn)(spu_context*), uint32_t frame, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f) {
    const u128 sp = ctx->gpr[1]; u128 low = sp; for (int i = 0; i < 4; i++) low._u32[i] -= frame;
    const uint32_t v[6] = { a, b, c, d, e, f }; for (int i = 0; i < 6; i++) ctx->gpr[3 + i] = F(v[i]);
    ctx->gpr[1] = low; fn(ctx); ctx->gpr[1] = sp; return HR(3);
}
NJ_I u128 hs_plus(u128 v, uint32_t n) { for (int i = 0; i < 4; i++) v._u32[i] += n; return v; }
static void hs_make_cache(spu_context* ctx, uint32_t c, uint32_t ways, uint32_t mask, uint32_t line, uint32_t at) {
    uint8_t* const ls = ctx->ls; HSQ(c, F(1)); HSQ(c + 0x30, F(ways)); HSQ(c + 0x20, F(mask)); HSQ(c + 0x10, F(line)); hs_call(ctx, hs_cache, 0, c, at, 0, 0, 0, 0);
}
/* rows go to main memory through two buffers */
typedef struct { uint32_t at, spare, tag, tag2, limit, next, ea; } hs_rows;
static void hs_out_put(spu_context* ctx, hs_rows* w, uint32_t n) {                  /* 164E0 */
    hk_dma(ctx, w->at, w->ea & ~15u, n, 0x20); const uint32_t a = w->at, t = w->tag; w->at = w->spare; w->spare = a; w->tag = w->tag2; w->tag2 = t; w->ea += n; w->next = w->at;
}
/* a constraint's bodies, motions, what it keeps, and itself */
static void hs_fetch(spu_context* ctx, uint32_t slot, uint32_t d, uint32_t bodies, uint32_t base) {
    uint8_t* const ls = ctx->ls; const uint32_t tag = HW(slot + 0x50), keep = HW(d + 8);
    HS1(slot, hk_line(ctx, bodies, base + 128 * HH(d + 24), tag)); HS1(slot + 0x10, hk_line(ctx, bodies, base + 128 * HH(d + 26), tag));
    HS1(slot + 0x20, hk_line(ctx, bodies + 96, HW(d + 12), tag)); HS1(slot + 0x30, hk_line(ctx, bodies + 96, HW(d + 16), tag));
    if (keep) hk_dma(ctx, slot + 128, keep & ~15u, HH(d + 22), 0x40);
    HS1(slot + 0x40, keep ? slot + 128 : 0);
    hk_dma(ctx, slot + 256, HW(d) & ~15u, (HH(d + 20) + 15) & ~15u, 0x40);
}
int hs_build(spu_context* ctx) {                    /* 064D8: the rows of a list of constraints */
    uint8_t* const ls = ctx->ls; const u128 job = ctx->gpr[4], a0 = ctx->gpr[3], a2 = ctx->gpr[5]; const uint32_t j = job._u32[0], sp = HR(1) - 976, d = sp + 208, clock = HW(0x194C0);
    if (HW(clock + 0x30) > HW(clock + 0x10)) return 0;                            /* times are being kept */
    hk_dma(ctx, d, HW(j + 0x10) & ~15u, 352, 0x40);
    const u128 memq = HQ(0x19490); const uint32_t mem = memq._u32[0], in = HW(j + 12), n = HW(in + 24), base = HW(in + 8), end = HW(in + 16); const int chain = HB(j + 0x14) && HW(in);
    hs_rows w = { mem, mem + 5024, 0, 1, 1152, mem, HW(in + 12) }; HSQ(0x19490, hs_plus(memq, 10112 + 7680 + 9216 + 5120));
    const uint32_t c = mem + 10112; hs_make_cache(ctx, c, 16, 960, 128, c + 7680); hs_make_cache(ctx, c + 96, 16, 960, 64, c + 7680 + 9216);
    uint32_t cur = c + 3968, nxt = c + 256, k = in + 28; HSQ(nxt + 0x50, F(1)); HSQ(cur + 0x50, F(2));
    hs_fetch(ctx, cur, k, c, base);
    for (int32_t i = 0; i < (int32_t)n; i++, k += 32) {
        if (i < (int32_t)n - 1) hs_fetch(ctx, nxt, k + 32, c, base);
        HSQ(d + 0xC0, HQ(cur + 0x20)); HSQ(d + 0xD0, HQ(cur + 0x30)); HSQ(d + 0xA0, HQ(cur)); HSQ(d + 0xB0, HQ(cur + 0x10)); HSQ(d + 0x110, HQ(cur + 0x40));
        HSQ(d + 0x120, F(HH(k + 28))); HSQ(d + 0x130, F(HH(k + 30))); HSQ(d + 0x100, F(HW(k + 4))); HSQ(d + 0x140, F(HW(k + 8))); HSQ(d + 0x150, F(HW(k))); HSQ(sp + 32, F(w.next));
        if (HH(cur + 256) == 22) hs_call(ctx, hs_contacts, 976, cur + 256, d, 0x01000000u, sp + 32, 0, 0);
        else { ctx->gpr[5] = F(d); ctx->gpr[6] = F(sp + 32); if (!hs_try(ctx, hs_joints, 976, cur + 256, HH(k + 20))) hk_guest(ctx, 0x9568, 0x6BD0, 976, cur + 256, HH(k + 20), d, sp + 32, 0); }
        w.next = HW(sp + 32);
        if ((int32_t)w.limit <= (int32_t)(w.next - w.at)) hs_out_put(ctx, &w, w.next - w.at);
        const uint32_t t = cur; cur = nxt; nxt = t;
    }
    /* the end: a stop, or a jump to where the next list's rows begin */
    const uint32_t e = w.next, gap = end - (w.ea + e - w.at);
    if (!chain || (int32_t)gap > 0) {
        if (!chain) HSW(e, 0); else { HSW(e + 4, gap); ls[(e + 3) & 0x3FFFF] = 2; }
        w.next = e + 16; if ((int32_t)w.limit <= (int32_t)(w.next - w.at)) hs_out_put(ctx, &w, w.next - w.at);
    }
    { const int32_t left = (int32_t)(w.next - w.at); if (left > 0) hk_dma(ctx, w.at, w.ea & ~15u, (left + 15) & ~15, 0x20); }
    HSQ(0x19490, memq);
    ctx->gpr[8] = a2; hk_guest(ctx, 0x16930, 0x6D08, 976, a0._u32[0], 3, j, j, 0); return 1;
}
int hs_bodies(spu_context* ctx) {                   /* 072F0: r8 bodies, addresses at r7 in main memory: moved on, boxes made, written back */
    uint8_t* const ls = ctx->ls; const uint32_t kinds = HR(3), d = HR(4), space = HR(5), list = HR(7), n = HR(8), sp = HR(1) - 560; uint32_t row = HR(10), least = 0x7FFFFFFF;
    const u128 memq = HQ(0x19490); const uint32_t mem = memq._u32[0], size = (4 * n + 15) & ~15u; u128 q = memq; for (int i = 0; i < 4; i++) q._u32[i] += (((ctx->gpr[8]._u32[i] * 4 + 15) & ~15u) + 127) & ~127u;
    hk_dma(ctx, mem, list & ~15u, size, 0x40);
    const uint32_t c = q._u32[0]; const u128 lines = hs_plus(q, 2560 + 2176); HS1(0x19490, lines._u32[0] + 4608);
    hs_make_cache(ctx, c + 96, 2, 64, 256, c + 2560); HS1(c + 0x9C0, lines._u32[0]); hs_make_cache(ctx, c, 4, 192, 256, (lines._u32[0] + 255) & ~255u);
    uint32_t s[4] = { c + 192, c + 768, c + 1344, c + 1920 }; for (uint32_t i = 0; i < 4; i++) HSQ(s[i] + 0x200, F(2 + i));
    HS1(0x193C0, q._u32[0]);
    for (uint32_t k = 0; (int32_t)n > -3 && k != n + 3; k++) {
        if (k < n) { const uint32_t b = HW(mem + 4 * k); HS1(s[0] + 0x230, b); HS1(s[0] + 0x220, b + 208); hk_dma(ctx, s[0], b & ~15u, 512, 0x40); }
        if (k >= 1 && k < n + 1) HS1(s[1] + 0x210, HB(s[1] + 0x21) & 2 ? 0 : hk_line(ctx, c + 96, HW(s[1] + 0x10), HW(s[1] + 0x200)));
        if (k >= 2 && k < n + 2) {
            const uint32_t b = s[2]; HSW(sp + 32, b + 208); HSW(sp + 48, b);
            const uint32_t still = hs_call(ctx, hs_move, 560, kinds, d, row, sp + 32, 1, 0); const uint32_t shape = HW(b + 0x210);
            hk_dma(ctx, b + 208, HW(b + 0x220) & ~15u, 288, 0x20);
            if (shape) { HSW(b + 0x10, shape); hs_call(ctx, hs_boxes, 560, space, sp + 48, 1, 0, 0, 0); } else { HSW(b + 0x30, 1); HSW(b + 0x40, 0); }
            if ((int32_t)still < (int32_t)least) least = still;
            hk_dma(ctx, b + 48, (HW(b + 0x230) + 48) & ~15u, 32, 0x20); row += 128;
        }
        const uint32_t t = s[3]; s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t;
    }
    HSQ(0x193C0, F(0)); HSQ(0x19490, memq); return hk_ret(ctx, least);
}
