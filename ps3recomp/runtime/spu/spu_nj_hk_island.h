/* The solver task from the outside in: 034B0 sets up its memory, 03178 gets jobs until all is done, each a step of one island
 * of bodies: 5E00 their data, 64D8 the rows of its constraints, 3998 solve and move; islands too large for one task go through
 * 3738 (begin), 4700 (a pass over some rows), 3F90 (end of a step), 4238 (store), 7938 (move). 4D10 and 5170 take jobs from the queue and say
 * what comes next. And the boxes of shapes. Included by spu_nj_hk_impl.h after spu_nj_hk_joints.h. */

/* --- the box around a shape r3, moved by r4, r5 larger, to r6 { low, high } --- */
static void hs_box(spu_context* ctx, uint32_t s, uint32_t T, uint32_t to, u128 low, u128 high) { (void)s; (void)T; uint8_t* const ls = ctx->ls; HSQ(to, low); HSQ(to + 16, high); }
static uint32_t hs_child(spu_context* ctx, uint32_t s, uint32_t size_at, uint32_t child) {     /* its child is still in main memory */
    uint8_t* const ls = ctx->ls; const int32_t n = (int32_t)HW(s + size_at); if (n > 0) { hk_dma(ctx, child, HW(s + size_at - 4), (uint32_t)n, 0x40); hk_fence(ctx, 14); HSW(s + size_at, 0); } return child;
}
static uint32_t hs_box_fn(const spu_context* ctx, uint32_t kind) {          /* the box function of a kind; those of the task for casts by the solver's names */
    const uint8_t* const ls = ctx->ls; if (ctx->image_id != 7) return HW(0x18FC0 + 64 * kind + 24);
    switch (HW(0x24C00 + 64 * kind + 24)) {
        case 0x9178: case 0xA1A0: return 0x12F80; case 0xABE8: return 0x13A08; case 0xC800: return 0x13E10; case 0xB188: return 0x13AC0; case 0xDD00: return 0x13EE8; case 0xE2B8: return 0x14188;
        case 0xA810: return 0x13948; case 0xBDC0: return 0x13BE0; case 0xC678: return 0x13D10; default: return 0;
    }
}
static int hs_box_at(spu_context* ctx, uint32_t s, uint32_t T, u128 slack, uint32_t to, int depth) {
    uint8_t* const ls = ctx->ls; const uint32_t kind = HW(s + 12); const u128 none = F(0); if (depth > 4 || kind > 15) return 0;
    const uint32_t fn = hs_box_fn(ctx, kind); u128 m[4]; hk_load(ls, T, m); m[3] = HQ(T + 48);
    if (fn == 0x140C0) { const u128 r = HL(spu_fa(slack, F(HW(s + 16))), 0); hs_box(ctx, s, T, to, spu_fs(m[3], r), spu_fa(m[3], r)); return 1; }                                                    /* a ball */
    if (fn == 0x13A08 || fn == 0x13E10 || fn == 0x12F80 || fn == 0x12EC0) {                    /* a box; one with its middle elsewhere, as hulls and meshes have */
        const int plain = fn == 0x13A08, mesh = fn == 0x12F80 || fn == 0x12EC0; const u128 h = HQ(s + (mesh ? 0x30 : 0x20)), e = HL(mesh ? slack : spu_fa(slack, F(HW(s + 16))), 0);
        const u128 x = hk_abs(spu_fm(HL(h, 0), m[0])), y = hk_abs(spu_fm(HL(h, 1), m[1])), z = hk_abs(spu_fm(HL(h, 2), m[2])), r = spu_fa(spu_fa(y, x), spu_fa(e, z)), c = plain ? m[3] : hk_point(m, HQ(s + (mesh ? 0x40 : 0x30)));
        hs_box(ctx, s, T, to, spu_fa(spu_fs(none, r), c), spu_fa(r, c)); return 1;
    }
    if (fn == 0x13AC0) {                                        /* a capsule */
        const u128 e = HL(spu_fa(slack, F(HW(s + 16))), 0), a = hk_point(m, HQ(s + 0x20)), b = hk_point(m, HQ(s + 0x30)), g = spu_fcgt(a, b);
        hs_box(ctx, s, T, to, spu_fs(spu_selb(a, b, g), e), spu_fa(spu_selb(b, a, g), e)); return 1;
    }
    if (fn == 0x13EE8) {                                        /* a cylinder */
        const u128 e = HL(spu_fa(slack, F(HW(s + 16))), 0), a = hk_point(m, HQ(s + 0x20)), b = hk_point(m, HQ(s + 0x30)), g = spu_fcgt(a, b), d = spu_fs(b, a), sq = spu_fm(d, d);
        u128 dir = spu_fm(d, F(hk_unit(HL(spu_fa(spu_fa(sq, spu_rotqbyi(sq, 8)), spu_rotqbyi(sq, 4)), 0))));
        for (int i = 0; i < 3; i++) { const u128 x = HL(dir, i); dir._u32[i] = hk_sqrt(spu_fnms(x, x, F(0x3F8147AEu)))._u32[0]; }
        const u128 r = spu_fma(dir, F(HW(s + 20)), e); hs_box(ctx, s, T, to, spu_fs(spu_selb(a, b, g), r), spu_fa(spu_selb(b, a, g), r)); return 1;
    }
    if (fn == 0x14188) {                                        /* a triangle, perhaps pushed out one way */
        const u128 e = HL(spu_fa(slack, F(HW(s + 16))), 0), a = hk_point(m, HQ(s + 0x20)), b = hk_point(m, HQ(s + 0x30)), c = hk_point(m, HQ(s + 0x40)), g = spu_fcgt(a, b), more = HQ(s + 0x50);
        u128 hi = spu_selb(b, a, g), lo = spu_selb(a, b, g); hi = spu_selb(c, hi, spu_fcgt(hi, c)); lo = spu_selb(lo, c, spu_fcgt(lo, c));
        const u128 l = spu_fa(lo, more), h = spu_fa(hi, more); lo = spu_selb(lo, l, spu_fcgt(lo, l)); hi = spu_selb(h, hi, spu_fcgt(hi, h)); hs_box(ctx, s, T, to, spu_fs(lo, e), spu_fa(hi, e)); return 1;
    }
    if (fn == 0x13D10) {                                        /* moved */
        if (!hs_box_at(ctx, hs_child(ctx, s, 28, s + 48), T, slack, to, depth + 1)) return 0;
        const u128 d = hk_turn(m, HQ(s + 0x20)); HSQ(to + 16, spu_fa(HQ(to + 16), d)); HSQ(to, spu_fa(HQ(to), d)); return 1;
    }
    if (fn == 0x13948) return hs_box_at(ctx, hs_child(ctx, s, 56, s + 64), T, slack, to, depth + 1);
    if (fn == 0x13BE0) {                                        /* moved and turned */
        const uint32_t t = (HR(1) - 144 * (depth + 1) + 32) & 0x3FFF0u; for (int i = 0; i < 4; i++) { const u128 v = hk_turn(m, HQ(s + 32 + 16 * i)); HSQ(t + 16 * i, i == 3 ? spu_fa(v, m[3]) : v); }
        return hs_box_at(ctx, hs_child(ctx, s, 28, s + 96), t, slack, to, depth + 1);
    }
    return 0;
}
int hs_shape_box(spu_context* ctx) {
    const uint32_t s = HR(3), T = HR(4), to = HR(6); const u128 slack = ctx->gpr[5], r3 = ctx->gpr[3]; if (hs_box_at(ctx, s, T, slack, to, 0)) { ctx->gpr[3] = r3; return 1; }
    static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) == 1) fprintf(stderr, "[njob] a shape without a box: kind %u\n", nj_w(ctx->ls, s + 12)); return 0;
}

/* --- jobs --- */
static uint32_t hs_go(spu_context* ctx, int (*fn)(spu_context*), uint32_t guest, uint32_t link, uint32_t frame, const uint32_t* a, int n) {        /* native, or else the lifted code; its result */
    const u128 sp = ctx->gpr[1], lr = ctx->gpr[0]; (void)frame; for (int i = 0; i < n; i++) ctx->gpr[3 + i] = F(a[i]);
    if (!fn || !fn(ctx)) { for (int i = 0; i < n; i++) ctx->gpr[3 + i] = F(a[i]); ctx->gpr[1] = sp; hk_do(ctx, guest, link, a[0], a[1], a[2], a[3], a[4]); }
    ctx->gpr[1] = sp; ctx->gpr[0] = lr; return HR(3);
}
#define HS_GO(fn, guest, link, frame, ...) hs_go(ctx, fn, guest, link, frame, (const uint32_t[8]){ __VA_ARGS__ }, 8)
#define HS_CLOCK_ON() (HW(HW(0x194C0) + 48) > HW(HW(0x194C0) + 16))
static int hs_job_end(spu_context* ctx, uint32_t q, uint32_t J, uint32_t dont_wait) { return hk_job_next_(ctx, q, 3, J, J, dont_wait); }      /* done, and the next one */

/* 04D10: takes the job at r5, or a part of it (then 1: the rest stays), to r6 */
int hs_pop(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t j = HR(5), o = HR(6), mem = HW(0x19490); hk_copy(ls, o, j, 8); uint32_t rest = 0;
    switch (HH(j)) {
        case 0: { const uint32_t n = HW(j + 12); if ((int32_t)n > 1) { HSH(j + 2, HH(j + 2) + 1); HSW(j + 12, n - 1); HSW(o + 12, 1); rest = 1; } break; }
        case 1: { const uint32_t n = HH(j + 0x12); if (n > 128) { HSH(j + 0x12, n - 128); HSH(j + 0x10, HH(j + 0x10) + 128); HSH(o + 0x12, 128); rest = 1; } break; }      /* bodies */
        case 4: case 10: {                                      /* a chain of steps: the next one stays */
            HSQ(0x19490, hs_plus(HQ(0x19490), HH(j) == 4 ? 3968 : 384)); hk_dma(ctx, mem, HW(j + 12), HH(j) == 4 ? 3968 : 304, 0x40); hk_fence(ctx, 14); HSW(o + 12, mem);
            const uint32_t next = HW(mem); if (next) { HSW(j + 12, next); rest = 1; } break; }
        case 7: case 9: { const uint32_t at = HW(j + 0x10) + 16384; if (HW(j + 0x14) > at) { HSW(j + 0x10, at); HSW(o + 0x14, at); rest = 1; } break; }
        case 8: HSQ(0x19490, hs_plus(HQ(0x19490), 384)); hk_dma(ctx, mem, HW(j + 0x1C), 304, 0x40); hk_fence(ctx, 14); HSW(o + 0x1C, mem); if (!HB(mem + 28)) { HSW(j + 0x1C, HW(mem)); rest = 1; } break;
        case 11: { const uint32_t n = HH(j + 0x1C); if (n > 128) { HSH(j + 0x1C, n - 128); HSH(j + 0x1E, HH(j + 0x1E) + 128); HSH(o + 0x1C, 128); rest = 1; } else if (HW(j + 12)) { HSH(j, 10); rest = 1; } break; }
        case 13: case 15: { const uint32_t n = HH(j + 0x14), most = HH(j + 0x16); if (n <= most) break;
            HSH(j + 0x14, n - most); HSH(j + 0x10, HH(j + 0x10) + 1); HSH(o + 0x14, most); if (HH(o) == 13) { HSW(j + 0x60, HW(j + 0x60) + most); HSH(o + 0x64, 512); } rest = 1; break; }
    }
    return hk_give(ctx, rest);
}
/* 05170: job r5 is done: what follows it, if this was the last of its kind, goes to r6 { queue, at the back, .., job }: then 0 */
int hs_job_done(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t q = HR(3), d = HR(4), j = HR(5), o = HR(6), kind = HH(j), step = HW(j + 8); if (!step && kind != 15) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 320); const uint32_t sp = HR(1), s = sp + 64; uint32_t no = 1, store = 0, left;
    hk_dma(ctx, s, step, 144, 0x40); hk_fence(ctx, 14);
#define HS_NEXT(as, queue) do { HSQ(o + 32, HQ(j)); HSH(o + 32, as); HS1(o, queue); HS1(o + 16, 0); no = 0; } while (0)
#define HS_LAST() (left = HW(s) - 1, HSW(s, left), !left)
#define HS_BEFORE(k) HSQ(0x19490, hs_plus(HQ(0x19490), (uint32_t)-(k)))
    switch (kind) {
        case 1: case 2: { store = 1; if (!HS_LAST()) break;     /* the bodies are in: the rows */
            const uint32_t more = HW(s + 0x74), rest = HW(s + 0x7C); if ((int32_t)(more + rest) > 0) { HS_NEXT(3, 0); break; }
            const uint32_t n = HW(s + 0x6C), first = HW(s + 0x68); uint32_t to = 3, list = first; HSW(s, more + n);
            if (more) {
                list = HW(s + 0x70); to = 0;
                if ((int32_t)n > 0) { HSQ(sp + 32, HQ(j)); HSH(sp + 32, 4); HSW(sp + 44, first); HSW(sp + 48, HW(s + 0x4C)); HB(sp + 52) = HB(s + 0x58); hk_job_push(ctx, d, 3, sp + 32, 0); ctx->gpr[3] = F(q); ctx->gpr[4] = F(3); ctx->gpr[5] = F(d); hk_queue_tell(ctx); }
            }
            HS_NEXT(4, to); HSW(o + 0x30, HW(s + 0x4C)); HB(o + 0x34) = HB(s + 0x58); HSW(o + 0x2C, list); break; }
        case 4: { HS_BEFORE(3968); store = 1; if (!HS_LAST()) break;       /* the rows are in: solve, here or in parts */
            if (HB(s + 0x58)) {
                const uint32_t base = HW(s + 0x14); HS_NEXT(6, HB(s + 0x59) ? 0 : 3); HSW(o + 0x2C, base); HSW(o + 0x34, HW(s + 0x30) - base); HSW(o + 0x38, HW(s + 0x3C) - base); HSW(o + 0x3C, HW(s + 0x40) - base);
                HSW(o + 0x30, HW(s + 0x18)); HSW(o + 0x40, HW(s + 0x44)); HSW(o + 0x44, HW(s + 0x48));
            } else { HS_NEXT(7, 3); HSQ(o + 0x30, HQ(s + 0x30)); HSW(s, HH(s + 0x38)); }
            if (HB(s + 0x1D)) { hk_scratch(sp + 48, 112); HSQ(sp + 32, HQ(o + 32)); HSH(sp + 32, 5); hk_job_push(ctx, d, 0, sp + 32, 0); ctx->gpr[3] = F(q); ctx->gpr[4] = F(0); ctx->gpr[5] = F(d); hk_queue_tell(ctx); }
            break; }
        case 5: case 11: { uint32_t n = 0xFFFFFFFFu;            /* bodies were moved */
            if (kind == 11) { if ((int32_t)HW(j + 32) <= 5) hk_word_to(ctx, step + 8, 0); n = ~((HH(j + 28) - 1u) >> 7); }
            const uint32_t v = hk_word_at(ctx, step + 4) + n; hk_word_to(ctx, step + 4, v); hk_wait14(ctx); if (v) break;
            HS_NEXT(12, 1); HSW(o + 0x28, step); HSH(o + 0x2C, 1); break; }
        case 6: case 10: {
            if (kind == 10) { left = HW(s) - 1; HSW(s, left);
                if (HW(j + 0x14)) { HSW(sp + 32, HW(j + 0x14)); HSW(sp + 36, HW(s + 0x20)); HSW(s + 0x20, HW(j + 0x10)); hk_dma(ctx, sp + 32, HW(j + 0x10), 16, 0x20); hk_dma(ctx, s + 0x20, step + 32, 4, 0x20); }
                HS_BEFORE(384); if (left) { store = 1; break; } }
            const uint32_t t = HR(1) - 16 + ((step + 28) & 15); HB(t) = 1; hk_dma(ctx, t, step + 28, 1, 0x20); hk_wait14(ctx); break; }
        case 7: store = 1; if (!HS_LAST()) break; HS_NEXT(8, 3); HSW(o + 0x3C, HW(s + 0x80)); HSW(o + 0x30, 0); HSW(o + 0x38, 0); HSW(s, HH(s + 0x84)); break;
        case 8: { store = 1; const int last = HS_LAST(); HS_BEFORE(384); if (!last) break;
            const uint32_t p = HW(j + 0x1C), some = HH(p + 0x1E), pass = HW(j + 0x18);
            if (some || HW(j + 0x14) > pass + 1) { HS_NEXT(8, 3); HSQ(o + 0x30, HQ(j + 0x10)); if (some) { HSW(o + 0x3C, HW(p + 0x20)); HSW(s, some); } else { HSW(o + 0x38, pass + 1); HSW(o + 0x3C, HW(s + 0x80)); HSW(s, HH(s + 0x84)); } }
            else { HS_NEXT(9, 3); HSQ(o + 0x30, HQ(s + 0x30)); HSW(o + 0x38, HW(j + 0x10)); HB(o + 0x3C) = 0; HSW(s, HH(s + 0x38)); }
            break; }
        case 9: store = 1; if (!HS_LAST()) break;
            if (!HB(j + 0x1C)) { HS_NEXT(8, 3); HSW(o + 0x3C, HW(s + 0x80)); HSW(o + 0x30, HW(j + 0x18) + 1); HSW(o + 0x38, 0); HSW(s, HH(s + 0x84)); }
            else { HS_NEXT(11, 3); HSH(o + 0x3E, 0); HSW(o + 0x2C, HW(s + 0x80)); HSH(o + 0x3C, HH(s + 0x54)); HSW(o + 0x38, HW(s + 0x14)); HSW(s, HW(s + 0x6C) + HW(s + 0x74)); }
            break;
        case 13: { const uint32_t p = HW(j + 12); if (!p) break; const uint32_t v = hk_word_at(ctx, p + 4) - 1; hk_word_to(ctx, p + 4, v); hk_wait14(ctx); if (!v) HS_NEXT(14, 0); break; }
        case 15: break;
        default: store = 1;
    }
    if (store) { hk_dma(ctx, s, step, 4, 0x20); hk_wait14(ctx); }
#undef HS_NEXT
#undef HS_LAST
#undef HS_BEFORE
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, no);
}

int hs_fetch_long(spu_context* ctx) {                          /* 15C50 */
    uint32_t to = HR(3), ea = HR(4); int32_t n = (int32_t)HR(5); const uint32_t tag = HR(7); const u128 r3 = ctx->gpr[3];
    do { const uint32_t c = n > 16384 ? 16384 : (uint32_t)n; hk_dma(ctx, to, ea, c, 0x40); to += c; ea += c; n -= (int32_t)c; } while (n > 0); hk_fence(ctx, tag); ctx->gpr[3] = r3; return 1;
}
/* 15CE0: a list in main memory read in pieces: two buffers, each with room in front of it for what is left of the last piece */
int hs_stream_in(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), ea = HR(4), end = ea + HR(5), buf = HR(6), piece = HR(7), room = HR(8), tag = HR(9), all = piece + room, two = buf + all + room; uint32_t at = ea;
    HS1(s, buf); HS1(s + 0x10, buf + room); HS1(s + 0x20, buf + all); HS1(s + 0x30, tag); HS1(s + 0x40, two); HS1(s + 0x50, two + room); HS1(s + 0x60, two + all); HS1(s + 0x70, tag + 1);
    HS1(s + 0x80, s + 64); HS1(s + 0x90, s); HS1(s + 0xA0, piece); HS1(s + 0xB0, room); HS1(s + 0xC0, ea); HS1(s + 0xE0, end);
    for (int i = 0; i < 2; i++) { int32_t n = (int32_t)(end - at); if (n > (int32_t)all) n = (int32_t)all; if (n) { hk_dma(ctx, (i ? two : buf) + room, at, (uint32_t)n, 0x40); at += (uint32_t)n; } }
    HS1(s + 0xD0, at); return 1;
}
/* 15790: the same for one that is read and written, or only written (r10): three buffers */
int hs_stream_out(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), ea = HR(4), end = ea + HR(5), buf = HR(6), piece = HR(7), room = HR(8), tag = HR(9), all = piece + room, fresh = (HR(10) >> 24) != 0; uint32_t at = ea;
    HS1(s, fresh); HS1(s + 0x130, piece); HS1(s + 0x140, room); HS1(s + 0x150, ea); HS1(s + 0x170, ea); HS1(s + 0x180, end); HS1(s + 0x120, s + 0xB0); HS1(s + 0x110, s + 0x10); HS1(s + 0x100, s + 0x60);
    for (uint32_t i = 0; i < 3; i++) { const uint32_t b = buf + i * (all + room), p = s + 16 + 80 * i; HS1(p, b); HS1(p + 0x10, b + room); HS1(p + 0x20, b + room); HS1(p + 0x30, b + all); HS1(p + 0x40, tag + i); }
    if (!fresh) for (uint32_t i = 0; i < 2; i++) { int32_t n = (int32_t)(end - at); if (n > (int32_t)all) n = (int32_t)all; if (n) { hk_dma(ctx, buf + i * (all + room) + room, at, (uint32_t)n, 0x40); at += (uint32_t)n; } }
    HS1(s + 0x160, at); return 1;
}
/* 12C98: what the rows pushed, to the contacts and constraints in main memory they came from: r3 the parameters, r4 the sums, r5 the program,
 * r6 where the program was in main memory, r7 the bodies, r8 and r9 readers if they come in pieces, r10 how many broke */
int hs_store(spu_context* ctx) {
    static const uint8_t cnt[25] = { 0, 0, 0, 0, 0, 1, 1, 1, 2, 3, 1, 1, 1, 2, 3, 1, 1, 1, 1, 2, 2, 3, 4, 0, 0 }, size[25] = { 0, 0, 0, 0, 0, 48, 64, 64, 64, 80, 64, 32, 48, 48, 64, 48, 48, 48, 48, 112, 112, 112, 144, 32, 32 };
    uint8_t* const ls = ctx->ls; const uint32_t P = HR(3), notes = HR(6), bodies = HR(7), rd = HR(8), rs = HR(9), broke = HR(10); uint32_t p = HR(4), ip = HR(5), ea = 0, stride = 0, who = 0, n = 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 704), memq = HQ(0x19490); const uint32_t sp = HR(1), out = sp + 208, mem = memq._u32[0]; HSQ(0x19490, hs_plus(memq, 1280));
    HS1(out, mem); HS1(out + 0x10, mem + 512); HSQ(out + 0x20, F(0)); HS1(out + 0x30, mem + 640); HS1(out + 0x40, mem + 1152); HSQ(out + 0x50, F(1)); HSW(out + 0x60, out); HSW(out + 0x64, out + 48); HS1(out + 0x70, mem); HSQ(out + 0x80, F(128));
    const u128 rate = F(HW(P + 0x10C)), k = spu_fm(rate, F(HW(P + 0x50))), kf = spu_fm(rate, F(HW(P + 0x58))), steps = spu_fm(rate, spu_csflt(F(HW(P + 0x114)), 155)); u128 a4 = F(0), a5 = a4, b4 = a4, b5 = a4;
#define HS_SEEN(n, ra, rb) hs_sum(spu_fma(spu_fs(a4, b4), n, spu_fma(a5, ra, spu_fm(b5, rb))))          /* what the bodies did, along a row; about it */
#define HS_SPUN(ra, rb) hs_sum(spu_fma(a5, ra, spu_fm(b5, rb)))
#define HS_LEFT(c, w, seen) spu_fms(c, F(w), spu_fm(steps, seen))
#define HS_OUT(at, x) do { hs_out(ctx, out, HW(at), (x)._u32[0], ea); ea += stride; } while (0)
    for (;;) {
        const int op = (int8_t)HB(ip + 3); if (op < 0 || op > 24 || op == 4) { static volatile long told; if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED)) fprintf(stderr, "[njob] storing: row type %d at 0x%05X\n", op, ip); break; }
        if (!op) break;
        if (op == 1 || op == 16 || op == 18 || op == 20) {
            if (rd && HW(HW(rd + 0x90) + 0x20) <= ip) ip = hs_more(ctx, rd, ip);
            if (rs && HW(HW(rs + 0x90) + 0x20) <= p) p = hs_more(ctx, rs, p);
        }
        const uint32_t at = ip, q = p;
        if (op >= 5) { ip += size[op]; p += 4 * cnt[op]; }
        switch (op) {
        case 1: {
            const uint32_t A = bodies + 128 * HH(ip + 4), B = bodies + 128 * HH(ip + 6); a4 = HQ(A + 0x40); a5 = HQ(A + 0x50); b4 = HQ(B + 0x40); b5 = HQ(B + 0x50);
            ea = HW(ip + 8); stride = HB(ip + 1); who = HW(ip + 12); ip += 16;
            if (!ea) for (int o; (o = (int8_t)HB(ip + 3)) > 4 && o < 25;) { p += 4 * cnt[o]; ip += size[o]; }        /* nobody asks for these */
            break; }
        case 2: ip += HW(ip + 4); break;
        case 3: ea += stride * HB(ip + 4); ip += 16; break;
        case 17: case 18:
            if (HGT(F(HW(q)), spu_fm(F(HW(at + 0x2C)), F(0x3F7D70A3u)))) {                     /* it broke */
                hk_fence(ctx, 2); HSW(sp + 64, 0); HSW(sp + 68, who); HSW(sp + 72, ea); hk_dma(ctx, sp + 64, notes + 16 * ++n, 16, 0x20);
            }                                                                                 /* fall through */
        case 5: case 6: case 7: case 15: case 16: { const u128 x = HS_LEFT(k, HW(at + 12), HS_SEEN(HQ(at), HQ(at + 16), HQ(at + 32))); HS_OUT(q, x); break; }
        case 9: HSW(at + 12, spu_fa(F(HW(q + 8)), F(HW(at + 12)))._u32[0]);                    /* fall through */
        case 8: { const u128 x = spu_fm(F(HW(q + 4)), HS_LEFT(k, HW(at + 12), HS_SEEN(HQ(at), HQ(at + 16), HQ(at + 32)))); HS_OUT(q, x); break; }
        case 10: { const u128 x = HS_LEFT(k, HW(at + 12), hs_sum(spu_fa(spu_fma(a5, HQ(at + 32), spu_fm(b5, HQ(at + 48))), spu_fms(a4, HQ(at), spu_fm(b4, HQ(at + 16)))))); HS_OUT(q, x); break; }
        case 11: case 12: { const u128 x = HS_LEFT(rate, HW(at + 28), HS_SPUN(HQ(at), HQ(at + 16))); HS_OUT(q, x); break; }
        case 14: HSW(at + 28, spu_fa(F(HW(q + 8)), F(HW(at + 28)))._u32[0]);                   /* fall through */
        case 13: { const u128 x = spu_fm(F(HW(q + 4)), HS_LEFT(rate, HW(at + 28), HS_SPUN(HQ(at), HQ(at + 16)))); HS_OUT(q, x); break; }
        case 19: case 20: {
            const u128 x = HS_LEFT(k, HW(at + 12), HS_SEEN(HQ(at), HQ(at + 16), HQ(at + 32))), y = HS_LEFT(k, HW(at + 60), HS_SEEN(HQ(at + 48), HQ(at + 64), HQ(at + 80))); HS_OUT(q, x); HS_OUT(q + 4, y); break; }
        case 21: case 22: {
            const u128 part = F(HW(q + (op == 21 ? 8 : 12))), x = spu_fm(part, HS_LEFT(kf, HW(at + 12), HS_SEEN(HQ(at), HQ(at + 16), HQ(at + 32)))), y = spu_fm(part, HS_LEFT(kf, HW(at + 60), HS_SEEN(HQ(at + 48), HQ(at + 64), HQ(at + 80))));
            const uint32_t to = HW(at + (op == 21 ? 0x68 : 0x8C)); ctx->gpr[3] = F(out); ctx->gpr[4] = F(HW(q)); ctx->gpr[5] = x; ctx->gpr[6] = F(HW(q + 4)); ctx->gpr[7] = y; ctx->gpr[8] = F(to); hs_put_two(ctx);
            if (op == 22) { const u128 z = spu_fm(part, spu_fm(part, HS_LEFT(kf, HW(at + 0x7C), HS_SPUN(HQ(at + 0x60), HQ(at + 0x70))))); hs_out(ctx, out, HW(q + 8), z._u32[0], to + 16); }
            break; }
        case 24: if (HW(at + 16)) b4 = spu_fa(b4, HQ(at)); else a4 = spu_fa(a4, HQ(at)); break;
        }
    }
#undef HS_SEEN
#undef HS_SPUN
#undef HS_LEFT
#undef HS_OUT
    HSQ(broke, F(n)); spu_wrch(ctx, MFC_WrTagMask, F(0xFFFFFFFFu)); HSQ(0x19490, memq); ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, 0x12098);
}
#define HS_MEM(size) HSQ(0x19490, hs_plus(HQ(0x19490), size))
/* 03998: solves the rows of a whole island and moves its bodies */
int hs_solve_job(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t info = HR(3), world = HR(4), space = HR(5), a = HR(6), q = HR(7), J = HR(8), dont_wait = HR(9); if (HS_CLOCK_ON()) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 640), memq = HQ(0x19490); const uint32_t sp = HR(1), s = sp + 224, note = sp + 48, mem = memq._u32[0], step = HW(J + 8), at = HW(J + 12);
    hk_dma(ctx, s, step, 144, 0x40); HS_MEM((HW(J + 0x10) + 127) & ~127u); int32_t n = (int32_t)HW(J + 0x10); for (uint32_t i = 0; n > 0; i += 16384, n -= 16384) hk_dma(ctx, mem + i, at + i, n > 16384 ? 16384 : (uint32_t)n, 0x40); hk_fence(ctx, 14);
    const uint32_t bodies = mem + HW(J + 0x14), rows = mem + HW(J + 0x18), sums = mem + HW(J + 0x1C); for (int32_t i = 0; i < (int32_t)(4 * HW(J + 0x24) + 15) >> 4; i++) HSQ(sums + 16 * (uint32_t)i, F(0));
    HS_GO(hs_solve, 0x11918, 0x3B2C, 640, info, rows, bodies, sums); hk_fence(ctx, 0);
    uint32_t need = ((4 * HH(s + 0x54) + 127) & ~127u) + 21856; if ((int32_t)need < 1280) need = 1280;
    const uint32_t moved = HS_GO(hs_bodies, 0x72F0, 0x3BD0, 640, info, world, space, a, HW(s + 0x50), HH(s + 0x54), need + ((HW(s + 0x18) + 127) & ~127u), bodies + 128);
    HSQ(note, HQ(J)); HSH(note, 11); HSW(note + 12, HW(s + 0x80)); HSW(note + 0x18, HW(s + 0x14)); HSH(note + 0x1C, HH(s + 0x54)); HSH(note + 0x1E, 0); HSW(note + 0x20, moved);
    ctx->gpr[7] = F(0); hk_job_next_(ctx, q, 0xFFFFFFFFu, note, sp + 96, 0);
    HS_GO(hs_store, 0x12C98, 0x3C94, 640, info, sums, rows, at + HW(J + 0x18), bodies, 0, 0, sp + 32); const uint32_t v = HW(sp + 32);
    if (v) { const uint32_t to = HW(s + 0x3C); HSW(note, v); HSW(note + 4, HW(s + 0x20)); HSW(s + 0x20, to); hk_dma(ctx, note, to, 16, 0x20); hk_dma(ctx, s + 0x20, step + 32, 4, 0x20); hk_wait14(ctx); }
    HSQ(0x19490, memq); ctx->gpr[7] = F(0); const int did = hs_job_end(ctx, q, J, dont_wait); ctx->gpr[1] = was; ctx->gpr[0] = lr; return did;
}
/* 03738, 03F90: the speeds of some bodies before the first pass, and after a step's last */
static int hs_some(spu_context* ctx, uint32_t frame, int end) {
    uint8_t* const ls = ctx->ls; const uint32_t info = HR(3), q = HR(5), J = HR(6), dont_wait = HR(7); if (HS_CLOCK_ON()) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, frame), memq = HQ(0x19490); const uint32_t sp = HR(1), mem = memq._u32[0], at = HW(J + 0x10), size = HW(J + 0x14) - at;
    HS_MEM((size + 127) & ~127u); hk_dma(ctx, mem, at, size, 0x40); hk_fence(ctx, 0);
    if (end) { HB(sp + 32) = 0; HS_GO(hs_end_step, 0xF468, 0x4068, frame, info, HW(J + 0x18), mem, mem + size, sp + 32); HB(J + 0x1C) = HB(sp + 32); } else HS_GO(hs_begin_some, 0xEF80, 0x37E8, frame, info, mem, mem + size);
    hk_dma(ctx, mem, at, size, 0x20); hk_fence(ctx, 0); HSQ(0x19490, memq); ctx->gpr[7] = F(0); if (!end) ctx->gpr[1] = was; const int did = hs_job_end(ctx, q, J, dont_wait); ctx->gpr[1] = was; ctx->gpr[0] = lr; return did;
}
int hs_begin_job(spu_context* ctx) { return hs_some(ctx, 144, 0); }
int hs_end_job(spu_context* ctx) { return hs_some(ctx, 160, 1); }
/* 04700, 04238: a pass over some rows of a large island, and storing what they pushed: the bodies they name, the rows and sums in pieces */
static int hs_large(spu_context* ctx, uint32_t frame, int store) {
    uint8_t* const ls = ctx->ls; const uint32_t info = HR(3), q = HR(5), J = HR(6), dont_wait = HR(7); if (HS_CLOCK_ON()) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, frame), memq = HQ(0x19490); const uint32_t sp = HR(1), mem = memq._u32[0], p = HW(J + (store ? 12 : 0x1C)), in = sp + (store ? 288 : 32), out = sp + (store ? 48 : 272);
    if (!store) HSW(J + 0x14, HW(info + 0x118));
    HS_MEM(4096); HS_GO(hs_stream_in, 0x15CE0, store ? 0x4300 : 0x47D8, frame, in, HW(p + 12), HW(p + 0x14), mem, 512, 768, 0);
    HS_MEM(1536); HS_GO(store ? hs_stream_in : hs_stream_out, store ? 0x15CE0 : 0x15790, store ? 0x4340 : 0x4828, frame, out, HW(p + 0x10), (HW(p + 0x18) + 15) & ~15u, mem + 4096, 256, 128, 3, HW(J + 0x10) ? 0 : 0x1000000u);
    const uint32_t n = HW(p + 0x124), bodies = HW(0x19490), list = bodies + 128 * n, base = HW(p + 8); HS_MEM(128 * n); HS_MEM((8 * n + (store ? 127 : 119)) & ~127u); hk_scratch(list, 8 * n);
    for (uint32_t i = 0; i < n; i++) hk_dma(ctx, bodies + 128 * i, i || store ? base + 128 * HH(p + 0x24 + 2 * i) : base, 128, 0x40); hk_fence(ctx, 6);
    if (store) {
        HS_GO(hs_store, 0x12C98, 0x4500, frame, info, HW(out + 0x10), HW(in + 0x10), HW(p + 12), bodies, in, out, sp + 32); HSW(J + 0x14, HW(sp + 32)); HSW(J + 0x10, HW(p + 12));
    } else {
        const uint32_t sums = HW(out + 16 + 0x20); if (HW(out)) for (uint32_t i = 0; i < 24; i++) HSQ(sums + 16 * i, F(0));
        ctx->gpr[11] = F(out); HS_GO(hs_one_pass, 0x118B8, 0x4A44, frame, info, HW(J + 0x10), HW(J + 0x18), HW(in + 0x10), bodies, sums, 0, in);
        for (uint32_t i = 1; i < n; i++) hk_dma(ctx, bodies + 128 * i, base + 128 * HH(p + 0x24 + 2 * i), 128, 0x20); hk_fence(ctx, 6);
    }
    HSQ(0x19490, memq); ctx->gpr[7] = F(0); const int did = hs_job_end(ctx, q, J, dont_wait); ctx->gpr[1] = was; ctx->gpr[0] = lr; return did;
}
int hs_pass_job(spu_context* ctx) { return hs_large(ctx, 848, 0); }
int hs_store_job(spu_context* ctx) { return hs_large(ctx, 688, 1); }

/* 07938: some of a large island's bodies are moved on */
int hs_move_job(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t info = HR(3), world = HR(4), space = HR(5), a = HR(6), q = HR(7), J = HR(8), dont_wait = HR(9); if (HS_CLOCK_ON()) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 352), memq = HQ(0x19490); const uint32_t s = HR(1) + 32, mem = memq._u32[0], n = HH(J + 0x1C), first = HH(J + 0x1E);
    hk_dma(ctx, s, HW(J + 8), 144, 0x40); HS_MEM(128 * n); hk_fence(ctx, 1); hk_dma(ctx, mem, (HW(s + 0x30) + 128 * first + 128) & ~15u, 128 * n, 0x40); hk_fence(ctx, 14);
    const uint32_t still = HS_GO(hs_bodies, 0x72F0, 0x7A84, 352, info, world, space, a, HW(s + 0x50) + 4 * first, n, 0, mem); HSW(J + 0x20, still);
    HSQ(0x19490, memq); ctx->gpr[7] = F(0); const int did = hs_job_end(ctx, q, J, dont_wait); ctx->gpr[1] = was; ctx->gpr[0] = lr; return did;
}

/* 03178: jobs of queue r3 (r4: where the world and the step are in main memory), one after the other */
int hs_jobs_all(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t q = HR(3), a = HR(4), dont_wait = HR(5); const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 1040); const uint32_t sp = HR(1), J = (sp + 159) & ~127u, space = sp + 288, world = sp + 544, info = sp + 608;
    HSW(q + 92, 0x4D10); HSW(q + 96, 0x5170); HSW(q + 100, 0); ctx->gpr[7] = F(0); if (!hk_job_next_(ctx, q, 3, 0, J, dont_wait)) hk_do(ctx, 0x17448, 0x3228, q, 3, J, dont_wait, 0); uint32_t end = HR(3);
    if (!end) {
        hk_dma(ctx, world, HW(a + 16), 368, 0x40); hk_dma(ctx, space, HW(a), 256, 0x40); hk_fence(ctx, 14);
        do switch (HH(J)) {
            case 1: hk_dma(ctx, world, HW(a + 16), 368, 0x40); hk_fence(ctx, 14); end = HS_GO(NULL, 0x5E00, 0x33B4, 1040, world, q, J, dont_wait); break;
            case 4: end = HS_GO(NULL, 0x64D8, 0x33D0, 1040, q, J, dont_wait); break;
            case 6: end = HS_GO(hs_solve_job, 0x3998, 0x3404, 1040, info, world, space, a, q, J, dont_wait); break;
            case 7: end = HS_GO(hs_begin_job, 0x3738, 0x3428, 1040, info, world, q, J, dont_wait); break;
            case 8: end = HS_GO(hs_pass_job, 0x4700, 0x3450, 1040, info, world, q, J, dont_wait); break;
            case 9: end = HS_GO(hs_end_job, 0x3F90, 0x3478, 1040, info, world, q, J, dont_wait); break;
            case 10: end = HS_GO(hs_store_job, 0x4238, 0x34A0, 1040, info, world, q, J, dont_wait); break;
            case 11: end = HS_GO(hs_move_job, 0x7938, 0x3364, 1040, info, world, space, a, q, J, dont_wait); break;
            default: end = 1;
        } while (!end);
    }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, end);
}
/* 034B0: r3 { the step, the head of the queue, notes for a profiler }, r4 the memory it may use, r5 how much */
int hs_task_run(spu_context* ctx) {
    static const struct { uint32_t kind, fn; } box[11] = { { 5, 0x13A08 }, { 4, 0x14188 }, { 2, 0x140C0 }, { 6, 0x13AC0 }, { 3, 0x13EE8 }, { 10, 0x12F80 }, { 12, 0x13D10 }, { 13, 0x13BE0 }, { 11, 0x13948 }, { 15, 0x12EC0 }, { 7, 0x13E10 } };
    static const uint32_t none[10] = { 0x12CA0, 0x12CA8, 0x12CB0, 0x12CB8, 0x12CC0, 0x12CC8, 0x12CD8, 0x12CD0, 0x12CE0, 0x12CE8 };
    uint8_t* const ls = ctx->ls; const uint32_t a = HR(3), mem = HR(4), size = HR(5), step = HW(a), head = HW(a + 4); if (HW(a + 8)) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 336); const uint32_t sp = HR(1); HSW(sp + 32, 0); HSQ(0x194B0, F(sp + 32)); HSQ(0x19490, F(mem)); HSQ(0x194A0, F(mem + size));
    for (uint32_t k = 0; k < 16; k++) for (uint32_t i = 0; i < 10; i++) HSW(0x18FC0 + 64 * k + 4 * i, none[i]);
    for (int i = 0; i < 11; i++) HSW(0x18FC0 + 64 * box[i].kind + 24, box[i].fn);
    hk_dma(ctx, 0x18E80, step, 80, 0x40); hk_dma(ctx, 0x18F00, head, 128, 0x40); hk_fence(ctx, 14); uint32_t end = HS_GO(hs_jobs_all, 0x3178, 0x36A0, 336, 0x18F00, 0x18E80, 0); HSW(sp + 32, 0);
    if (end == 2) end = 1; else { hk_sem_up(ctx, HW(0x18F70), 1); end = 2; }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, end);
}
#undef HS_GO
