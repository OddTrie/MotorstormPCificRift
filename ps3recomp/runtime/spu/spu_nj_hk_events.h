/* The collision task's outer part: what the game itself is told (messages into a queue of each body: 03638..04350), which
 * pairs it leaves out (03718, 03CB8, 09AB8, 099E0), what two materials make of a contact (04448), and the tables the task
 * is set up with (05090, 09E18, 18B28 ..). Included by spu_nj_hk_impl.h.
 * A body here: +40 its properties { +74 list, +78 how many: { what, .., value, value } }, +C4 queue, +C8 its room in quads,
 * +CA what it wants to hear of: 1 a collision, 2 its contact points, 4 its end; +CB groups. */

/* --- atomic lines. While comparing, the native code gets the lines the lifted code got, and must leave the same in them. --- */
/* 127B0: add to a word of main memory, by way of the line buffer at 29980 */
static uint32_t hk_add(spu_context* ctx, uint32_t ea, uint32_t n) {
    uint8_t* const ls = ctx->ls; const uint32_t at = HA(0x29980) + (ea & 124); uint32_t was;
    do { hk_atomic(ctx, HL_GET, HA(0x29980), ea); was = HW(at); HSW(at, was + n); } while (hk_atomic(ctx, HL_PUT, HA(0x29980), ea)); return was;
}
/* 03638: a message for a body; one that does not fit any more is cut off, or gone */
static void hk_say(spu_context* ctx, uint32_t body, uint32_t m) {
    uint8_t* const ls = ctx->ls; const uint32_t q = HW(body + 0xC4), size = nj_h(ls, m), at = hk_add(ctx, q + 16, size), end = q + 32 + 16 * nj_h(ls, body + 0xC8);
    if (end > at) hk_dma(ctx, m, at, at + size > end ? 16 : size, 0x20);
}
static int hk_hears(const uint8_t* ls, uint32_t a, uint32_t b, uint32_t what) { return (HW(a + 0xC4) | HW(b + 0xC4)) && ((HB(a + 0xCA) | HB(b + 0xCA)) & what) && (HB(a + 0xCB) & HB(b + 0xCB)); }
static void hk_tell(spu_context* ctx, uint32_t a, uint32_t b, uint32_t what, uint32_t m) {
    uint8_t* const ls = ctx->ls; const uint32_t p = HW(a + 0xC4), q = HW(b + 0xC4);
    if (p && (HB(a + 0xCA) & what)) hk_say(ctx, a, m);
    if (q && q != p && (HB(b + 0xCA) & what)) hk_say(ctx, b, m);
    hk_wait14(ctx);
}
int hk_say_it(spu_context* ctx) { hk_say(ctx, HR(3), HR(4)); return 1; }
/* 037D8: two bodies have parted. The rest of the message is what was on the stack. */
int hk_say_parted(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t a = HR(3), b = HR(4), info = HR(5), m = HR(1) - 80; if (!hk_hears(ls, a, b, 4)) return 1;
    HSH(m, 32); HSH(m + 2, 2); HSW(m + 4, HW(0x266B0)); HSW(m + 8, HW(0x266C0)); HSW(m + 12, HW(0x266F0)); HSH(m + 16, HW(info) & 0xFFFF); HSW(m + 20, HW(HW(info + 16) + 8));
    hk_tell(ctx, a, b, 4, m); return 1;
}
/* 03990: the contact points of two bodies (+30 of the question: { end, .., +20 points of 48 bytes }) */
static void hk_say_points_(spu_context* ctx, uint32_t a, uint32_t b, uint32_t info) {
    uint8_t* const ls = ctx->ls; if (!hk_hears(ls, a, b, 2)) return;
    const uint32_t L = HW(info + 0x30), m = HW(0x27800), quads = (uint32_t)((int32_t)(HW(L) - L - 32) >> 4), n = quads * 0xAAAAAAABu;
    HS1(0x27800, m + ((16 * quads + 159) & ~127u)); HSH(m, 16 * quads + 32); HSH(m + 2, 1); HSW(m + 4, HW(0x266B0)); HSW(m + 8, HW(0x266C0)); HSW(m + 12, HW(0x266F0)); HSW(m + 16, n);
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++) {
        const uint32_t p = L + 32 + 48 * i, o = m + 32 + 48 * i, key = HW(p + 32), who = HB(HW(HW(0x26760) + 32) + key), P = HW(0x266A0);
        HSQ(o, hk_w(HQ(p), key | 0x3F000000u)); HSQ(o + 16, HQ(p + 16)); HSW(o + 32, HW((who == 255 ? 0 : P + 48 + 32 * nj_h(ls, P + 6) + who * HB(P + 10)) + 8));
    }
    hk_tell(ctx, a, b, 2, m); HS1(0x27800, m);
}
int hk_say_points(spu_context* ctx) { hk_say_points_(ctx, HR(3), HR(4), HR(5)); return 1; }
/* 04168: a body with 0F008A70 in its list is pushed straight up (the other one of the pair: straight down) */
static int hk_has(const uint8_t* ls, uint32_t props, uint32_t what, uint32_t* item) {
    const int32_t n = (int32_t)HW(props + 120); const uint32_t list = HW(props + 116);
    for (int32_t i = 0; i < n; i++) if (HW(list + 16 * i) == what) { if (item) *item = list + 16 * i; return 1; }
    return 0;
}
static void hk_upright(uint8_t* ls, uint32_t I, int down) {
    const uint32_t L = HW(I + 0x30), n = (uint32_t)((int32_t)(HW(L) - L - 32) >> 4) * 0xAAAAAAABu;
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++) { const uint32_t c = L + 48 + 48 * i; if (down ? HGT(F(0xBECCCCCCu), F(HW(c + 4))) : HGT(F(HW(c + 4)), F(0x3ECCCCCCu))) { HSW(c, 0); HSW(c + 4, down ? 0xBF800000u : 0x3F800000u); HSW(c + 8, 0); } }
}
static void hk_uprights(uint8_t* ls, uint32_t I) {
    const uint32_t a = HW(HW(I) + 0x40), b = HW(HW(I + 16) + 0x40); if (hk_has(ls, a, 0x0F008A70u, 0)) hk_upright(ls, I, 1); if (hk_has(ls, b, 0x0F008A70u, 0)) hk_upright(ls, I, 0);
}
int hk_point_pass(spu_context* ctx) { hk_uprights(ctx->ls, HR(3)); return 1; }
int hk_found_points(spu_context* ctx) { const uint32_t I = HR(5); hk_say_points_(ctx, HR(3), HR(4), I); hk_uprights(ctx->ls, I); return 1; }        /* 04418 */
/* 03DA8: two bodies meet */
static uint32_t hk_top(const uint8_t* ls, uint32_t s) { while (HW(s + 0x30)) s = HW(s + 0x30); return s; }
/* 03200: a body with a table at +8C (+10 kind, +18 what holds without a line of its own, +1C { key, value } in main memory, +20 how many, +24 mask)
 * gives the contact a number by the shape's key: the least of both bodies' */
static void hk_by_key(spu_context* ctx, uint32_t a, uint32_t b, uint32_t ask) {
    uint8_t* const ls = ctx->ls; const uint32_t cache = HW(0x27400); int32_t best = 255; uint32_t kind = 0;
    for (int i = 0; i < 2; i++) {
        const uint32_t X = i ? b : a, Y = i ? a : b, p = HW(X + 0x8C); uint32_t key = HW(HW(ask + 16 * i) + 16), it; if (!p) continue;
        const uint32_t t = hk_line(ctx, cache, p, 14); int32_t v = HB(t + 24); if (hk_has(ls, Y, 4, &it)) key |= HW(it + 12) << 24;
        const uint32_t mine = HW(t + 16), at = HW(t + 28), mask = HW(t + 36);
        if (key != ~0u && (HW(t + 32) & 0x7FFFFFFFu)) for (uint32_t h = (key >> 4) * 0x9E3779B1u & mask; ; h = (h + 1) & mask) {
            uint32_t e = at + 4 * h; const uint32_t k = HW(hk_line(ctx, cache, e & ~255u, 14) + (e & 255)); if (k == ~0u) break;
            if (k == key) { e = at + 4 * (h + mask) + 4; const uint32_t n = HW(hk_line(ctx, cache, e & ~255u, 14) + (e & 255)); if (n) v = (int32_t)n; break; }
        }
        if (best > v) { best = v; kind = mine; }
    }
    if (best == 255) return;
    const uint32_t c = HW(ask + 0x60); HB(c + 15) &= 0xFD; HB(c + 14) = (uint8_t)best;
    if (HW(HW(ask + 0x90) + 88) == kind) HB(c + 15) &= 0xFB; else HB(c + 15) |= 4;
}
static void hk_say_met_(spu_context* ctx, uint32_t a, uint32_t b, uint32_t ask) {
    uint8_t* const ls = ctx->ls; if (HW(a + 0x8C) | HW(b + 0x8C)) { const u128 was = hk_frame(ctx, 208); hk_by_key(ctx, a, b, ask); ctx->gpr[1] = was; } if (!hk_hears(ls, a, b, 1)) return;
    const uint32_t m = HR(1) - 176, A = HW(ask), B = HW(ask + 16), swap = a != HW(0x266D0), P = HW(ask + 0x40), q = HW(a + 0xC4), when = HW(ask + 0x20);
    HSH(m, 96); HSH(m + 2, 0); HSW(m + 4, HW(swap ? 0x266C0 : 0x266B0)); HSW(m + 8, HW(swap ? 0x266B0 : 0x266C0)); HSW(m + 12, HW(0x266F0));
    HSW(m + 16, HW(A + 16)); HSW(m + 20, HW(B + 16)); HSW(m + 28, HW(ask + 0x70)); HSQ(m + 32, HQ(P)); HSQ(m + 48, HQ(P + 16));
    HB(m + 64) = HW(hk_top(ls, A)) == HW(A); HB(m + 65) = HW(hk_top(ls, B)) == HW(B); HSW(m + 68, HW(HW(A) + 8)); HSW(m + 72, HW(HW(B) + 8));
    if (when) { HSH(m + 24, HW(ask + 0xC0) & 0xFFFF); HSW(m + 80, 0x64078678u); } else { HSH(m + 24, 0xFFFF); HSW(m + 80, HW(ask + 0xC0)); }
    if (q) HSW(m + 76, hk_add(ctx, q + 8, 1));
    HSW(HW(ask + 0x60) + 8, HW(m + 76)); hk_tell(ctx, a, b, 1, m);
}
int hk_say_met(spu_context* ctx) { hk_say_met_(ctx, HR(3), HR(4), HR(5)); return 1; }
/* 12710: a number as the byte that stands for it: where it belongs among the 256 at 25E80 */
static void hk_rough(uint8_t* ls, uint32_t to, uint32_t v) {
    uint32_t lo = 0x25E80, hi = 0x26280, mid = 0x26080; for (int i = 0; i < 7; i++) { if ((int32_t)v > (int32_t)HW(mid)) lo = mid; else hi = mid; mid = (lo >> 1) + (hi >> 1); }
    HB(to) = (uint8_t)((mid + ((int32_t)v > (int32_t)HW(mid) ? 4 : 0) - 0x25E80) >> 2);
}
int hk_rough_of(spu_context* ctx) { uint8_t* const ls = ctx->ls; hk_rough(ls, HR(3), HW(HR(4))); return 1; }
/* 04448: how rough and how springy the contact is, by the two materials (item 1 of the lists: 5 gives way, 7 has its own numbers) */
static int hk_item(const uint8_t* ls, uint32_t props, uint32_t what, uint32_t* value) { uint32_t it; if (!hk_has(ls, props, what, &it)) return 0; *value = HW(it + 12); return 1; }
static void hk_wheel(const uint8_t* ls, uint32_t P, uint32_t props, uint32_t other, uint32_t kind, u128* rough, u128* spring) {        /* item 11: a wheel that turns fast across the ground holds */
    uint32_t on; if (kind - 1 > 1 || other != 4 || !hk_item(ls, props, 11, &on) || !on) return;
    const u128 way = hk_cross(spu_fs(HQ(P), HQ(props + 0x110)), HQ(props + 0x1B0));
    if (HGT(hk_abs(hk_dot(way, HQ(P + 16))), F(0x40199999u))) { *rough = F(0x42480000u); *spring = F(0x3E3851EBu); }
}
static int hk_flat(const uint8_t* ls, uint32_t props) { uint32_t v; return hk_item(ls, props, 0x7FBCD93Au, &v) && (v == 0 || v == 2); }
static void hk_material(uint8_t* ls, uint32_t ask) {
    const uint32_t a = HW(hk_top(ls, HW(ask)) + 0x40), b = HW(hk_top(ls, HW(ask + 16)) + 0x40), P = HW(ask + 0x40), t = HW(ask + 0x60), least = 0x3C23D70Au; uint32_t ka = 0, kb = 0;
    hk_item(ls, a, 1, &ka); hk_item(ls, b, 1, &kb); if (HB(0x25A80 + 10 * ka + kb)) return;
    u128 ra = F(0x3F199999u), sa = F(least), rb = ra, sb = sa;
    if (ka == 7) { ra = F(HW(a + 0x84)); sa = F(HW(a + 0x88)); } if (kb == 7) { rb = F(HW(b + 0x84)); sb = F(HW(b + 0x88)); }
    if (ka == 5) { ra = F(0); sa = F(0x38D1B717u); }
    if (kb == 5) { rb = F(0); sb = F(0x38D1B717u); } else { hk_wheel(ls, P, a, kb, ka, &ra, &sa); hk_wheel(ls, P, b, ka, kb, &rb, &sb); }
    if (hk_flat(ls, a) && HGT(hk_dot(HQ(P + 16), HQ(a + 0xF0)), F(0x3F34FDF3u))) ra = F(least);
    if (hk_flat(ls, b) && HGT(F(0xBF34FDF3u), hk_dot(HQ(P + 16), HQ(b + 0xF0)))) rb = F(least);
    u128 r = spu_fm(ra, rb), s = spu_fm(sb, sa); if (HGT(r, F(least))) r = hk_sqrt(r); if (HGT(s, F(least))) s = hk_sqrt(s);
    hk_rough(ls, t + 12, r._u32[0]); HB(t + 13) = (uint8_t)spu_cflts(spu_fm(s, F(0x43000000u)), 173)._u32[0];
    if (ka == 1 && kb == 1 && HGT(F(0xC1700000u), F(HW(ask + 0x70)))) hk_rough(ls, t + 12, spu_fa(r, F(0x40800000u))._u32[0]);
}
int hk_materials(spu_context* ctx) { hk_material(ctx->ls, HR(3)); return 1; }
int hk_met(spu_context* ctx) {                               /* 04E98 */
    uint8_t* const ls = ctx->ls; const uint32_t ask = HR(5);
    const u128 was = hk_frame(ctx, 48); hk_say_met_(ctx, HR(3), HR(4), ask); ctx->gpr[1] = was; hk_material(ls, ask); return 1;
}
/* 078D0: what the two bodies' own numbers make of a new contact, and the keys of the shapes it lies in. The body to go by. */
static uint32_t hk_contact(uint8_t* ls, uint32_t a, uint32_t b, uint32_t levels, uint32_t t) {
    const uint32_t A = HW(0x266D0), B = HW(0x266E0), P = HW(0x266A0), na = HB(P + 8), nb = HB(P + 9);
    hk_rough(ls, t + 12, hk_sqrt(spu_fm(F(HW(A + 0x84)), F(HW(B + 0x84))))._u32[0]);
    HB(t + 13) = (uint8_t)spu_cflts(spu_fm(hk_sqrt(spu_fm(F(HW(A + 0x88)), F(HW(B + 0x88)))), F(0x43000000u)), 173)._u32[0]; HB(t + 14) = 0;
    const uint32_t body = HW(hk_top(ls, a) + 0x40); if (!(na + nb)) return body;
    const int32_t n = (int32_t)na > (int32_t)levels ? (int32_t)levels : (int32_t)na, left = (int32_t)levels - n, m = (int32_t)nb > left ? left : (int32_t)nb;
    uint32_t s = body == A ? a : b; for (int32_t i = 0; s && i < n; i++, s = HW(s + 0x30)) HSW(t + 20 + 4 * i, HW(s + 16));
    s = body == A ? b : a; for (int32_t i = 0; s && i < m; i++, s = HW(s + 0x30)) HSW(t + 20 + 4 * n + 4 * i, HW(s + 16));
    return body == A ? A : B;
}
int hk_contact_of(spu_context* ctx) { return hk_ret(ctx, hk_contact(ctx->ls, HR(4), HR(5), HR(6), HR(7))); }

/* --- which pairs are left out. A filter: +20 2: by group, +34 for each group of 32 which others it meets.
 * What a body says about itself: 5 bits group, 5 bits its own part, 5 bits the part it does not meet, 16 bits its system. --- */
static uint32_t hk_meets(const uint8_t* ls, uint32_t f, uint32_t a, uint32_t b) {        /* 099E0 */
    if ((a ^ b) >> 16 || !(a >> 16)) return HW(f + 52 + 4 * (a & 31)) >> (b & 31) & 1;
    const uint32_t pa = a >> 5 & 31, pb = b >> 5 & 31; return pa && pb && (b >> 10 & 31) != pa && (a >> 10 & 31) != pb;
}
int hk_meet_bits(spu_context* ctx) { return hk_ret(ctx, hk_meets(ctx->ls, HR(3), HR(4), HR(5)) << 24); }
static uint32_t hk_group(spu_context* ctx, uint32_t s, uint32_t key, uint32_t link) { uint8_t* const ls = ctx->ls; hk_pure(ctx, KIND(s, 36), HA(link), s, key, HR(5), HR(6), HR(7)); return HR(3); }     /* what a shape says of its child */
static uint32_t hk_allows(spu_context* ctx, uint32_t f, uint32_t world, uint32_t body, uint32_t shape, uint32_t key) {        /* 09AB8: the child of a shape and a whole body */
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 128), lr = ctx->gpr[0]; const uint32_t mine = hk_group(ctx, shape, key, 0x9B28); uint32_t from = body, its = 0; int all = 0, top = 1;
    for (uint32_t n = HW(body + 0x30); n; n = HW(n + 0x30)) {
        const uint32_t s = HW(n), k = HW(s + 12), what = HW(HW(world) + 4 * k + 0x200);
        if (what & 256) { its = hk_group(ctx, s, HW(from + 16), 0x9C70); top = 0; break; }
        if (what & 512) { its = hk_group(ctx, hk_holder(ctx, HW(n)), HW(from + 16), 0x9CB0); top = 0; break; }
        from = n; if (what & 0x100000u) break;
        if (what & 0x200000u) { all = 1; break; }
    }
    if (top) its = HW(hk_top(ls, body) + 0x70);
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return all ? 1 : hk_meets(ls, f, its, mine);
}
int hk_allow_child(spu_context* ctx) { return hk_ret(ctx, hk_allows(ctx, HR(3), HR(4), HR(5), HR(7), HR(8)) << 24); }
static uint32_t hk_allows_two(spu_context* ctx, uint32_t f, uint32_t sa, uint32_t sb, uint32_t ka, uint32_t kb) {            /* 09CC0 */
    const uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 144), lr = ctx->gpr[0];
    const uint32_t a = hk_group(ctx, sa, ka, 0x9D38), b = hk_group(ctx, sb, kb, 0x9D68); ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_meets(ls, f, a, b);
}
int hk_allow_children(spu_context* ctx) { return hk_ret(ctx, hk_allows_two(ctx, HR(3), HR(7), HR(8), HR(9), HR(10)) << 24); }
static uint32_t hk_filter(spu_context* ctx, uint32_t world) { uint8_t* const ls = ctx->ls; const uint32_t f = HW(world + 0x30); return hk_line(ctx, HW(0x27400), f ? f - 12 : 0, 14); }
int hk_ask_child(spu_context* ctx) {                          /* 03718 */
    uint8_t* const ls = ctx->ls; const uint32_t w = HR(3), body = HR(4), s = HR(6), key = HR(7), f = hk_filter(ctx, w); uint32_t r = 1;
    if (HW(f + 0x20) == 2) { const u128 was = hk_frame(ctx, 112); r = hk_allows(ctx, f, w, body, s, key); ctx->gpr[1] = was; } return hk_ret(ctx, r << 24);
}
int hk_ask_children(spu_context* ctx) {                       /* 03CB8 */
    uint8_t* const ls = ctx->ls; const uint32_t w = HR(3), sa = HR(6), sb = HR(7), ka = HR(8), kb = HR(9), f = hk_filter(ctx, w); uint32_t r = 1;
    if (HW(f + 0x20) == 2) { const u128 was = hk_frame(ctx, 144); r = hk_allows_two(ctx, f, sa, sb, ka, kb); ctx->gpr[1] = was; } return hk_ret(ctx, r << 24);
}

/* --- small ones --- */
static int hk_step_note(spu_context* ctx, uint32_t by) { uint8_t* const ls = ctx->ls; const uint32_t m = HR(3); const u128 t = HQ(m + 0x70), n = spu_a(HQ(m + 0x50), nj_splat(by)); HSQ(m + 0x60, t); HSQ(m + 0x50, n); return 1; }
int hk_note_up(spu_context* ctx) { return hk_step_note(ctx, 1); }          /* 04F50 */
int hk_note_down(spu_context* ctx) { return hk_step_note(ctx, ~0u); }      /* 05078 */
int hk_queue_new(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t q = HR(3); HSW(q, 16); HSW(q + 4, 0); HSW(q + 8, 256); return 1; }     /* 04ED0 */
int hk_mark_body(spu_context* ctx) {                          /* 05020 */
    uint8_t* const ls = ctx->ls; const uint32_t o = HR(3), p = HW(HR(4) + 40); if (p) HB(p + 18) |= (uint8_t)HR(5); else HSQ(o + 0x80, spu_or(HQ(o + 0x80), ctx->gpr[5])); return 1;
}
int hk_nothing(spu_context* ctx) { (void)ctx; return 1; }                   /* 04EC8 */
int hk_mesh_kind(spu_context* ctx) {                          /* 0AE20: what a mesh says of its triangle */
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 32), a = ctx->gpr[3], b = ctx->gpr[4]; const int did = hk_index_at(ctx); ctx->gpr[1] = was;
    if (!did) { ctx->gpr[3] = a; ctx->gpr[4] = b; return 0; }
    return hk_ret(ctx, HR(3) ? HW(HR(3)) : 1);
}

/* --- two convex shapes begin to be a pair (18D68), stop being one (18B88), or are just asked how far apart they are (18EA8) --- */
static u128 hk_farthest(spu_context* ctx, uint32_t s, u128 way, uint32_t to) { nj_sq(ctx->ls, to, hk_far(ctx, hk_im(ctx), s, way)); return nj_q(ctx->ls, to); }
static uint8_t hk_counts(spu_context* ctx, uint32_t sa, uint32_t sb) {
    uint8_t* const ls = ctx->ls; hk_pure(ctx, KIND(sa, 16), HA(0x1C8D0), sa, HR(4), HR(5), HR(6), HR(7)); const int32_t a = (int32_t)HR(3); int32_t b = 3;
    if (sb) { hk_pure(ctx, KIND(sb, 16), HA(0x1C8F8), sb, HR(4), HR(5), HR(6), HR(7)); b = (int32_t)HR(3); }
    return (uint8_t)((a > 3 ? 15 : a & 15) << 4 | (b > 3 ? 15 : b & 15));
}
static void hk_begin_any(spu_context* ctx, uint32_t m, uint32_t sa, uint32_t sb, uint32_t T) {      /* 1C640: one point of each */
    uint8_t* const ls = ctx->ls; const hk_image* const im = hk_im(ctx); const u128 was = hk_frame(ctx, 320), lr = ctx->gpr[0]; const uint32_t f = HR(1); u128 t[4]; hk_load(ls, T, t);
    HSH(f + 32, 0); hk_points(ctx, im, sa, f + 32, 1, f + 80); hk_points(ctx, im, sb, f + 32, 1, f + 64);
    const u128 at = hk_point(t, HQ(f + 64)), a = hk_farthest(ctx, sa, spu_fs(at, HQ(f + 80)), f + 48);
    hk_farthest(ctx, sb, spu_fs(F(0), hk_back(t, spu_fs(at, a))), f + 96);
    HSH(m + 2, HW(f + 108)); HSH(m, HW(f + 60)); HSH(m + 4, 0); HSH(m + 6, 0); HB(m + 8) = 1; HB(m + 9) = 1;
    const uint8_t n = hk_counts(ctx, sa, sb); HB(m + 10) = n; HB(m + 11) = 0; ctx->gpr[1] = was; ctx->gpr[0] = lr;
}
static void hk_begin_triangle(spu_context* ctx, uint32_t m, uint32_t sa, uint32_t sb, uint32_t T) {   /* 1C9C8: the triangle, and a's point nearest its plane */
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 304), lr = ctx->gpr[0]; const uint32_t f = HR(1); u128 t[4]; hk_load(ls, T, t);
    if (HB(sb + 23)) hk_begin_any(ctx, m, sa, sb, T);
    else {
        HSH(m + 2, 0); HSH(m + 4, 1); HSH(m + 6, 2); u128 p[3]; for (int i = 0; i < 3; i++) p[i] = hk_point(t, HQ(sb + 32 + 16 * i));
        const u128 n = hk_cross(spu_fs(p[1], p[0]), spu_fs(p[2], p[1])); hk_points(ctx, hk_im(ctx), sa, m + 2, 1, f + 32);
        const uint32_t side = hk_dot(spu_fs(HQ(f + 32), p[0]), n)._u32[0] & 0x80000000u; u128 way = n; for (int i = 0; i < 4; i++) way._u32[i] ^= side;
        hk_farthest(ctx, sa, way, f + 48); HSH(m, HW(f + 60)); HB(m + 8) = 1; HB(m + 9) = 3; const uint8_t k = hk_counts(ctx, sa, 0); HB(m + 10) = k; HB(m + 11) = 0;
    }
    ctx->gpr[1] = was; ctx->gpr[0] = lr;
}
int hk_first_points(spu_context* ctx) { const u128 r3 = ctx->gpr[3]; hk_begin_any(ctx, HR(3), HR(4), HR(5), HR(6)); ctx->gpr[3] = r3; return 1; }
int hk_first_triangle(spu_context* ctx) { const u128 r3 = ctx->gpr[3]; hk_begin_triangle(ctx, HR(3), HR(4), HR(5), HR(6)); ctx->gpr[3] = r3; return 1; }
int hk_convex_new(spu_context* ctx) {                         /* 18D68 */
    uint8_t* const ls = ctx->ls; const uint32_t ask = HR(3), hdr = HR(4), m = HR(5), sa = HW(HW(ask)), sb = HW(HW(ask + 16)); const u128 was = hk_frame(ctx, 64);
    if (HW(sb + 12) == 4) hk_begin_triangle(ctx, m, sa, sb, ask + 64); else hk_begin_any(ctx, m, sa, sb, ask + 64);
    HB(hdr + 2) = 0; HB(m + 11) &= (uint8_t)~16; HSW(m + 12, 0); ctx->gpr[1] = was; return hk_ret(ctx, m + 16);
}
int hk_convex_end(spu_context* ctx) {                         /* 18B88 */
    uint8_t* const ls = ctx->ls; const uint32_t hdr = HR(3), m = HR(4), cb = HR(5), arg = HR(6), c = m + 12, x = m + 16, n = HB(c + 2); const u128 was = hk_frame(ctx, 400), lr = ctx->gpr[0];
    const uint32_t M = HR(1) + 32; HSQ(M, F(HB(c))); HSQ(M + 16, F(HB(c + 1))); HSQ(M + 32, F(n)); HSW(M + 0x130, x + 8 * n);
    for (uint32_t i = 0; i < n; i++) { HSQ(MF(i), F(HB(x + 8 * i))); HSQ(MF(i) + 16, F(HB(x + 8 * i + 1))); HSQ(MF(i) + 32, F(nj_h(ls, x + 8 * i + 2))); HSW(MF(i) + 48, HW(x + 8 * i + 4)); }
    const u128 low = hk_frame(ctx, 144); hk_mf_clear(ctx, M, cb, arg); ctx->gpr[1] = low; HSW(c, 0); HB(hdr + 2) = 0; ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_ret(ctx, m + 16);
}
int hk_convex_ask(spu_context* ctx) {                         /* 18EA8 */
    uint8_t* const ls = ctx->ls; const hk_image* const im = hk_im(ctx); const uint32_t ask = HR(3), m = HR(5), out = HR(6), sa = HW(HW(ask)), sb = HW(HW(ask + 16)); const u128 was = hk_frame(ctx, 688), lr = ctx->gpr[0], r3 = ctx->gpr[3];
    const uint32_t f = HR(1), st = f + 48, n = HB(m + 8), k = HB(m + 9), most = HB(m + 10);
    HSQ(st, F(n)); HSQ(st + 16, F(k)); HSQ(st + 32, F(most >> 4)); HSQ(st + 48, F(most & 15)); HSQ(st + 64, F(0)); HSQ(st + 80, F(0));
    hk_points(ctx, im, sa, m, (int32_t)n, st + 96); hk_points(ctx, im, sb, m + 2 * HW(st), (int32_t)HW(st + 16), st + 288);
    hk_gjk(ctx, im, st, sa, sb, ask + 64, f + 32);
    if (HW(st + 80)) { HB(m + 8) = (uint8_t)HW(st); HB(m + 9) = (uint8_t)HW(st + 16); hk_ids(ls, st + 0x60, HW(st), m); hk_ids(ls, st + 0x120, HW(st + 0x10), m + 2 * HW(st)); }
    u128 t[4]; hk_load(ls, HW(HW(ask) + 32), t); const u128 d = HQ(f + 32);
    HSQ(out, hk_w(hk_turn(t, d), spu_fs(HL(d, 3), spu_fa(F(HW(sa + 16)), F(HW(sb + 16))))._u32[0])); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
int hk_list_end(spu_context* ctx) { const u128 r3 = ctx->gpr[3]; ctx->gpr[3] = ctx->gpr[4]; ctx->gpr[4] = ctx->gpr[7]; hk_track_end(ctx); ctx->gpr[3] = r3; return 1; }      /* 14ED8 */

/* --- the tables the task is set up with. An agent: +0 begins a pair, +4 +8 ends one, +C how far apart, +10 the step, +14 how it is called. --- */
static void hk_agent(uint8_t* ls, uint32_t t, uint32_t begin, uint32_t end1, uint32_t end2, uint32_t gap, uint32_t step) {
    HSW(t, begin); HSW(t + 4, end1); HSW(t + 8, end2); HSW(t + 12, gap); HSW(t + 16, step); HB(t + 20) = 1;
}
int hk_agent_convex(spu_context* ctx) { hk_agent(ctx->ls, HR(3), 0x18D68, 0x18D60, 0x18B88, 0x18EA8, 0x190D8); return 1; }      /* 18B28 */
int hk_agent_list(spu_context* ctx) { hk_agent(ctx->ls, HR(3), 0x14EE8, 0x14ED8, 0, 0, 0x14F60); return 1; }                    /* 14E80 */
int hk_agent_mesh(spu_context* ctx) { hk_agent(ctx->ls, HR(3), 0x14EE8, 0x14ED8, 0, 0, 0x13840); return 1; }                    /* 13130 */
int hk_agent_meshes(spu_context* ctx) { hk_agent(ctx->ls, HR(3), 0x14EE8, 0x14ED8, 0, 0, 0x14238); return 1; }                  /* 13A70 */
TABLE(hk_fns_mesh, 3, { 0x60, 0x9FE8 }, { 0x80, 0xA128 }, { 0x90, 0xAE20 })                                                      /* 0A098 */
int hk_fns_cylinder(spu_context* ctx) {                       /* 0D3B0; and how much of it a rounded edge leaves: 1 - 101 * 0.01 */
    static const uint32_t w[7][2] = { { 0, 0xD660 }, { 0x10, 0xD578 }, { 0x20, 0xF1B8 }, { 0x30, 0xD458 }, { 0x40, 0xD3A8 }, { 0x50, 0xD838 }, { 0x60, 0xDA30 } };
    uint8_t* const ls = ctx->ls; hk_table(ctx, w, 7); if (!HGT(F(0), HQ(0x264D0))) return 1;
    u128 x = F(0x3C23D70Au), v = F(0); int i = 1; for (; i < 101; i++) { x = spu_fa(x, F(0x3C23D70Au)); if (!HGT(F(0x3F8CCCCCu), x)) break; }
    if (i == 101) v = spu_fs(F(0x3F800000u), x); HSQ(0x264D0, v); return 1;
}
int hk_fns_none(spu_context* ctx) {                           /* 09E18: what a kind without functions does; the last six words are whatever was on the stack */
    static const uint32_t fn[10] = { 0x9DC8, 0x9DD0, 0x9DD8, 0x9DE0, 0x9DE8, 0x9DF0, 0x9E00, 0x9DF8, 0x9E08, 0x9E10 }; uint8_t* const ls = ctx->ls; const uint32_t left = ((HR(1) - 160 + 95) & ~63u) + 32;
    u128 a = HQ(left); const u128 b = HQ(left + 16); a._u32[0] = HA(fn[8]); a._u32[1] = HA(fn[9]);
    const uint32_t to = HA(0x27000); for (uint32_t k = to; k < to + 0x400; k += 64) { for (int i = 0; i < 8; i++) HSW(k + 4 * i, HA(fn[i])); HSQ(k + 32, a); HSQ(k + 48, b); } return 1;
}
/* 04F68: all pairs of kinds that go with agent i, j get the one at r6 */
static void hk_use(uint8_t* ls, uint32_t w, uint32_t i, uint32_t j, uint32_t from) {
    const uint32_t k = HB(w + 16 * i + j); if (k < 2) return; const uint32_t was = HW(w + 32 * k + 0x290); const u128 a = HQ(from); const uint32_t b = HW(from + 16), c = HW(from + 20);
    for (uint32_t n = 2; n < 16; n++) { const uint32_t e = w + 32 * n + 0x280; if (HW(e + 16) == was) { HSQ(e, a); HSW(e + 16, b); HSW(e + 20, c); } }
}
int hk_use_agent(spu_context* ctx) { hk_use(ctx->ls, HR(3), HR(4), HR(5), HR(6)); return 1; }
/* 05090: the world's tables, and the functions for every kind of shape and pair */
int hk_set_up(spu_context* ctx) {
    static const struct { int (*fn)(spu_context*); uint32_t kind; } kinds[] = { { hk_fns_box, 5 }, { hk_fns_triangle, 4 }, { hk_fns_sphere, 2 }, { hk_fns_capsule, 6 }, { hk_fns_cylinder, 3 }, { hk_fns_storage, 10 },
        { hk_fns_shifted, 12 }, { hk_fns_moved, 13 }, { hk_fns_bv, 11 }, { hk_fns_mesh, 15 }, { hk_fns_hull, 7 } };
    uint8_t* const ls = ctx->ls; const uint32_t ea = HR(3), from = HR(4), w = HR(5), b = HW(0x27800); const u128 r3 = ctx->gpr[3], was = hk_frame(ctx, 240); const uint32_t t = HR(1) + 32;
    HS1(0x27800, b + 7680); hk_dma(ctx, b, from & ~15u, 7632, 0x40); hk_dma(ctx, 0x27480, ea & ~15u, 768, 0x40);
    for (uint32_t i = 0; i < 16; i++) { HSQ(w + 16 * i, HQ(b + 0xEB0 + 32 * i)); HSQ(w + 256 + 16 * i, HQ(b + 0x12B0 + 32 * i)); }
    for (uint32_t i = 0; i < 16; i++) { const uint32_t to = w + 0x280 + 32 * i, s = b + 0x16D0 + 64 * i; HSW(to + 4, 0x4EC8); HSW(to + 16, HW(s + 12)); HB(to + 20) = HB(s + 16); HSW(to + 24, HW(s + 20)); }
    hk_copy(ls, w + 1152, b + 6832, 6); hk_copy(ls, w + 1264, b + 6944, 40); hk_copy(ls, w + 512, b + 272, 8);
    HSW(t + 20, 0); HS1(0x27800, b); ctx->gpr[3] = F(t);
    hk_agent_convex(ctx); hk_use(ls, w, 1, 1, t); hk_agent_list(ctx); hk_use(ls, w, 1, 10, t); hk_agent_mesh(ctx); hk_use(ls, w, 1, 11, t);
    if (HB(w + 0x1B8) != HB(w + 0x1B1)) { hk_agent_meshes(ctx); hk_use(ls, w, 11, 8, t); }
    hk_fns_none(ctx); for (unsigned i = 0; i < sizeof kinds / sizeof kinds[0]; i++) { ctx->gpr[3] = F(t); kinds[i].fn(ctx); ctx->gpr[3] = F(kinds[i].kind); ctx->gpr[4] = F(t); hk_type(ctx); }
    ctx->gpr[1] = was; ctx->gpr[3] = r3; return 1;
}
/* these tell others something: compared by one real run */
static int hk_tells(spu_nctx_fn fn) {
    return fn == hk_say_it || fn == hk_say_parted || fn == hk_say_points || fn == hk_found_points || fn == hk_say_met || fn == hk_met || fn == hk_convex_end || fn == hk_list_end;
}
