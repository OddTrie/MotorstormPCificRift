/* The collision task's walk over the child pairs of two bodies (15880: one of them has children, 17008: both),
 * included by spu_nj_hk_impl.h. The track is a list of 512-byte sectors in main memory, { +0 bytes used, +10.. entries },
 * sorted by child key; the keys that touch now come sorted too. Entries that are no longer asked for go, new ones are made,
 * the rest are run, and the track is written back as it is read.
 * An entry { +0 command, +1 agent, +2 has contacts, +3 size, +4 +8 keys, +C when, +10 separating plane, +1C its distance, +20 .. }.
 * Commands: 0 1 nothing to do   2 3 run it   4 5 run it unless its plane still separates   6 a longer nothing;
 * 3 and 5 with the bodies swapped. */
typedef struct {
    uint16_t frame, in, swapped, b_room, a_room, at, asked, sat, sasked;     /* places in the frame, as the callees may see them */
    uint32_t timer, alloc, free, end, gone, filter, make_plane, make, drop;   /* return addresses */
    uint32_t kid[5][2], run[4], sweep[2];                                     /* commands 2..5, new; B's and A's child */
    uint32_t kid2[2][2];                                                      /* commands 4 5: before the sweep */
} hk_track_code;
static const hk_track_code hk_track_one = { 2000, 0x190, 0x240, 0x3F0, 0, 0x4F0, 0x110, 0x2F0, 0x90, 0x15C5C, 0x15DA0, 0x15EF8, 0x16D18, 0x165D8, 0x16628, 0x167F8, 0x16F94, 0x16528,
    { { 0x15E18 }, { 0x16120 }, { 0x16BA0 }, { 0x16900 }, { 0x16688 } }, { 0x15E5C, 0x16178, 0x16BE4, 0x16960 }, { 0x16ED0, 0x16440 }, { { 0x16E80 }, { 0x163E8 } } };
static const hk_track_code hk_track_two = { 2416, 0x1D0, 0x280, 0x630, 0x530, 0x430, 0x150, 0x330, 0xD0, 0x17550, 0x17518, 0x176A8, 0x187C4, 0x17448, 0x17F28, 0x18154, 0x18928, 0x17EB8,
    { { 0x17728, 0x17778 }, { 0x17858, 0x178A8 }, { 0x18668, 0x186B8 }, { 0x18358, 0x183A8 }, { 0x17F90, 0x17FEC } }, { 0x177BC, 0x17900, 0x186FC, 0x18410 }, { 0x18A80, 0x17DD0 }, { { 0x189B4, 0x18A14 }, { 0x17D04, 0x17D64 } } };
typedef struct { spu_context* ctx; const hk_track_code* k; uint32_t sp, in, fl, A, B, keys, out, table, ka, kb, have_a, have_b; int two, swept[2]; } hk_track;

static u128 hk_flip(u128 v) { v._u32[0] ^= 0x80000000u; v._u32[1] ^= 0x80000000u; v._u32[2] ^= 0x80000000u; return v; }
static void tr_child(hk_track* t, uint32_t from, uint32_t key, uint32_t room, uint32_t body, uint32_t link) {
    uint8_t* const ls = t->ctx->ls; hk_do(t->ctx, HW(0x27000 + (HW(from + 12) << 6) + 0x20), link, from, key, room, 0, 0);
    if (g_hk_rec == 2 && !t_rec.void_ && t_rec.at) memcpy(ls + room, t_rec.r[t_rec.at - 1]->post + room, 256);      /* comparing: it may have been there already, left by an earlier call */
    hk_arg(ls, body + 16, F(key), 4); hk_arg(ls, body, F(t->ctx->gpr[3]._u32[0]), 4);
}
static void tr_children(hk_track* t, const uint32_t* link) {
    if (!t->two) { tr_child(t, t->B, t->kb, t->sp + t->k->b_room, t->sp + 0x50, link[0]); return; }
    if (t->kb != t->have_b) { t->have_b = t->kb; tr_child(t, t->B, t->kb, t->sp + t->k->b_room, t->sp + 0x50, link[0]); }
    if (t->ka != t->have_a) { t->have_a = t->ka; tr_child(t, t->A, t->ka, t->sp + t->k->a_room, t->sp + 0x90, link[1]); }
}
/* 15718: the question with the bodies swapped */
static void tr_swap(hk_track* t) {
    uint8_t* const ls = t->ctx->ls; const uint32_t a = t->in, b = t->fl; u128 m[4]; hk_load(ls, a + 64, m);
    hk_arg(ls, b, HQ(a + 16), 4); hk_arg(ls, b + 16, HQ(a), 4); hk_arg(ls, b + 32, HQ(a + 32), 4); hk_arg(ls, b + 48, HQ(a + 48), 4); hk_arg(ls, b + 0x90, HQ(a + 0x90), 4); hk_arg(ls, b + 0xA0, hk_flip(HQ(a + 0xA0)), 16);
    u128 r[4]; for (int i = 0; i < 3; i++) { r[i]._u32[0] = m[0]._u32[i]; r[i]._u32[1] = m[1]._u32[i]; r[i]._u32[2] = m[2]._u32[i]; r[i]._u32[3] = 0; }
    r[3] = hk_turn(r, spu_fs(F(0), m[3])); for (int i = 0; i < 4; i++) hk_arg(ls, b + 64 + 16 * i, r[i], 16);
}
/* 15768: the question asked for the time the plane is good for: both bodies where they are then */
static uint32_t tr_then(hk_track* t, int swapped) {
    uint8_t* const ls = t->ctx->ls; const uint32_t q = swapped ? t->fl : t->in, X = t->sp + (swapped ? t->k->sat : t->k->at), Y = t->sp + (swapped ? t->k->sasked : t->k->asked);
    if (!t->swept[swapped]) {
        const uint32_t a = HW(q), b = HW(q + 16), when = HW(HW(q + 32) + 0x90); t->swept[swapped] = 1;
        hk_sweep(ls, HW(a + 32) + 64, when, 0, X + 128); hk_sweep(ls, HW(b + 32) + 64, when, 0, X + 192);
        hk_arg(ls, Y, F(X), 4); hk_arg(ls, Y + 16, F(X + 64), 4); hk_arg(ls, Y + 32, HQ(q + 32), 4); hk_arg(ls, Y + 48, HQ(q + 48), 4);
        hk_arg(ls, X, HQ(a), 4); hk_arg(ls, X + 16, HQ(a + 16), 4); hk_arg(ls, X + 32, F(X + 128), 4); hk_arg(ls, X + 48, F(a), 4); hk_arg(ls, X + 96, F(X + 192), 4); hk_arg(ls, X + 112, F(b), 4);
        hk_rel(t->ctx, Y + 64, X + 128, X + 192);
        if (swapped && !t->two) { hk_arg(ls, X + 80, HQ(b + 16), 4); hk_arg(ls, X + 64, HQ(b), 4); }
    }
    return Y;
}
static void tr_then_children(hk_track* t, int swapped) {
    uint8_t* const ls = t->ctx->ls; const uint32_t X = t->sp + (swapped ? t->k->sat : t->k->at), b = swapped ? X : X + 64, a = swapped ? X + 64 : X;
    hk_arg(ls, b + 16, F(t->kb), 4); hk_arg(ls, b, HQ(t->sp + 0x50), 4); if (t->two) { hk_arg(ls, a + 16, F(t->ka), 4); hk_arg(ls, a, HQ(t->sp + 0x90), 4); }
}
/* what a swapped run found, the other way round again: contacts from `from`, and when they meet if that is news */
static void tr_unswap(uint8_t* ls, uint32_t out, uint32_t from, uint32_t when) {
    for (uint32_t p = from, end = HW(out); end > p; p += 48) { const u128 n = HQ(p + 16); HSQ(p + 16, hk_flip(n)); HSQ(p, spu_fma(n, HL(n, 3), HQ(p))); }
    if (nj_key(when) == nj_key(HW(out + 0xC40))) return;
    const uint32_t T = out + 0xC20, f = T + 64; HSQ(T + 16, hk_flip(HQ(T + 16)));
    HB(f + 10) = (uint8_t)(HB(f + 10) << 4 | HB(f + 10) >> 4); const uint32_t a = HB(f + 9), b = HB(f + 8), last = f + 2 * (a + b - 1); HB(f + 8) = (uint8_t)a; HB(f + 9) = (uint8_t)b;
    const uint32_t x = nj_h(ls, last), y = nj_h(ls, f); HSH(f, x); HSH(last, y);
    if ((a & b) == 2) { const uint32_t p = nj_h(ls, f + 2), q = nj_h(ls, f + 4); HSH(f + 2, q); HSH(f + 4, p); }
}
static uint32_t tr_run(hk_track* t, uint32_t e, int cmd) {
    uint8_t* const ls = t->ctx->ls; const uint32_t from = HW(t->out), when = HW(t->out + 0xC40);
    hk_do(t->ctx, HW(t->table + 32 * HB(e + 1) + 0x290), t->k->run[cmd - 2], cmd & 1 ? t->fl : t->in, e, cmd < 4 ? e + 16 : e + 32, cmd < 4 ? 0 : e + 16, t->out);
    const uint32_t end = t->ctx->gpr[3]._u32[0]; HB(e + 3) = (uint8_t)(end - e); if (cmd & 1) tr_unswap(ls, t->out, from, when);
    return end;
}
/* the entry at e: where the next goes */
static uint32_t tr_entry(hk_track* t, uint32_t e, uint32_t* skipped) {
    uint8_t* const ls = t->ctx->ls; const int cmd = HB(e), odd = cmd & 1;
    if (cmd < 2) return e + 16;
    if (cmd == 6) return e + 32;
    if (cmd > 6) return e;
    if (odd) tr_swap(t);
    if (cmd >= 4) {
        const uint32_t q = odd ? t->fl : t->in, C = HW(q + 32); uint32_t d; int run = 0;
        if (nj_key(HW(e + 12)) != nj_key(HW(C + 0x90)) && (odd || nj_gt(HW(C + 0xA0), HW(e + 12)))) {
            const uint32_t P = HW(C + 0xD0);
            if (!HW(P + 16)) { d = spu_fm(F(HW(P + 32)), F(odd ? 0x3F000000u : 0x3DCCCCCCu))._u32[0]; HSW(e + 12, HW(C + 0xA0)); HSQ(e + 16, F(0)); HSW(e + 28, d); run = 1; }
            else {
                const uint32_t y = tr_then(t, odd); tr_children(t, t->k->kid2[odd]); tr_then_children(t, odd);
                hk_do(t->ctx, HW(t->table + 32 * HB(e + 1) + 652), t->k->sweep[odd], y, e, e + 32, e + 16, 0);
            }
        }
        if (!run) {
            const u128 v = HQ(q + 0xA0), m = spu_fm(v, HQ(e + 16)); const uint32_t old = HW(e + 28); HSW(e + 12, HW(C + 0xA0));
            d = spu_fs(F(old), spu_fa(spu_fa(spu_fa(m, ROT(m, 2)), ROT(m, 1)), HL(v, 3)))._u32[0];
            if (!nj_gt(HW(C + 0x20), d)) {                    /* still apart */
                HSW(e + 28, d); ++*skipped; if (!HB(e + 2)) return e + HB(e + 3);
                hk_do(t->ctx, HW(t->table + 32 * HB(e + 1) + 648), t->k->drop, e, e + 32, HW(q + 48), HW(t->out + 16), 0);
                const uint32_t end = t->ctx->gpr[3]._u32[0]; HB(e + 3) = (uint8_t)(end - e); return end;
            }
        }
        hk_arg(ls, q + 0x80, F(d), 4);
    }
    tr_children(t, t->k->kid[cmd - 2]); return tr_run(t, e, cmd);
}
/* a new entry for the keys at hand */
static void tr_new(hk_track* t, uint32_t e) {
    spu_context* const ctx = t->ctx; uint8_t* const ls = ctx->ls; const uint32_t C = HW(t->in + 32);
    const uint32_t bodies = HW(t->in), b = HW(t->sp + 0x80);
    if (t->two) { ctx->gpr[8] = nj_splat(t->ka); ctx->gpr[9] = nj_splat(t->kb); hk_do(ctx, HW(0x26740), t->k->filter, C, HW(t->sp + 0xC0), b, t->A, t->B); }
    else hk_do(ctx, HW(0x26730), t->k->filter, C, bodies, b, t->B, t->kb);
    if (!(HR(3) >> 24)) { HSW(e, 0); HSW(e + 4, t->two ? t->ka : ~0u); HSW(e + 8, t->kb); HB(e + 3) = 16; return; }
    tr_children(t, t->k->kid[4]);
    HSW(e + 4, t->two ? t->ka : ~0u); HSW(e + 8, t->kb);
    const uint32_t A = HW(HW(t->in)), B = HW(t->sp + 0x50), way = t->table + 16 * HW(A + 12) + HW(B + 12), agent = HB(HW(C + 0x50) ? way + 0x100 : way), g = t->table + 32 * agent;
    HB(e + 1) = (uint8_t)agent; HB(e + 2) = 0; const int swap = HW(g + 664) == 2; if (swap) tr_swap(t);
    const uint32_t q = swap ? t->fl : t->in;
    if (HW(g + 652)) { HB(e) = (uint8_t)(4 + swap); HSW(e + 12, 0xBF800000u); HSQ(e + 16, F(0)); hk_do(ctx, HW(g + 0x280), t->k->make_plane, q, e, e + 32, 0, 0); }
    else { HB(e) = (uint8_t)(2 + swap); hk_do(ctx, HW(g + 0x280), t->k->make, q, e, e + 16, 0, 0); }
    HB(e + 3) = (uint8_t)(HR(3) - e);
}
static int hk_tracks(spu_context* ctx, const hk_track_code* k) {
    uint8_t* const ls = ctx->ls; hk_track t = { ctx, k }; const int two = k == &hk_track_two; const uint32_t track = HR(3), ask = HR(5);
    if (two) { t.A = HR(6); t.B = HR(7); t.keys = HR(8); t.out = HR(9); } else { t.B = HR(6); t.keys = HR(7); t.out = HR(8); }
    const u128 sp0 = ctx->gpr[1], lr = ctx->gpr[0]; u128 low = sp0; for (int i = 0; i < 4; i++) low._u32[i] -= k->frame;
    ctx->gpr[1] = low; const uint32_t sp = low._u32[0], top = HW(0x27800), list = top, made = top + 1024, heap = 0x277E0; HSQ(sp, sp0);
    t.two = two; t.sp = sp; t.in = sp + k->in; t.fl = sp + k->swapped; t.have_a = t.have_b = ~0u;
    uint32_t in = top + 2048, next = in + 512, put = in + 1024, put2 = in + 1536; HS1(0x27800, in);
    const uint32_t sectors = HW(track + 4); HSQ(sp + 0x30, F(256)); HSQ(sp + 0x40, F(top));
    if ((int32_t)HW(track + 8) >= 0) { const uint32_t size = (4 * sectors + 15) & ~15u; if (size) hk_dma(ctx, list, HW(track), size, 0x40); }
    else for (uint32_t i = 0; (int32_t)i < (int32_t)sectors; i++) HSW(list + 4 * i, HW(track + 12 + 4 * i));
    for (int i = 0; i < 176; i += 16) HSQ(t.in + i, HQ(ask + i));
    const uint32_t a = HW(t.in), b = HW(t.in + 16); t.table = HW(HW(t.in + 32));
    HSQ(sp + 0x80, F(b)); hk_arg(ls, sp + 0x70, HQ(b + 32), 4); hk_arg(ls, t.in + 16, F(sp + 0x50), 4);
    if (two) { HSQ(sp + 0xC0, F(a)); hk_arg(ls, sp + 0xB0, HQ(a + 32), 4); hk_arg(ls, t.in, F(sp + 0x90), 4); }
    HS1(0x27800, in + 2048); hk_dma(ctx, in, HW(list), 512, 0x40); if ((int32_t)sectors > 1) hk_dma(ctx, next, HW(list + 4), 512, 0x40);
    uint32_t r = in + 16, end = r + HW(in), w = put + 16, ea = HW(list), done = 0, seen = 1, skipped = 0; hk_arg(ls, t.in + 0x90, F(ea - put), 4);
    for (;;) {
        const uint32_t clock = HW(0x27830); if ((int32_t)(HW(clock + 16) - HW(clock)) > 512) hk_do(ctx, 0x11148, k->timer, HR(3), HR(4), HR(5), HR(6), HR(7));
        int go = 1; const uint32_t ka = HW(r + 4), kb = HW(r + 8), size = HB(r + 3);
        if (!t.keys) { t.ka = ka; t.kb = kb; }
        else { t.kb = HW(t.keys + (two ? 4 : 0)); if (two) t.ka = HW(t.keys); }
        if (!t.keys || (kb == t.kb && (!two || ka == t.ka))) {
            uint32_t n = size >> 4, i = 0; do { HSQ(w + i, HQ(r + i)); i += 16; } while (i < 16 * n);
            r += size; if (t.keys) t.keys += two ? 8 : 4;
        } else if (t.kb > kb || (two && t.kb == kb && t.ka > ka)) {   /* no longer asked for */
            const uint32_t e = r; r += size; go = 0;
            hk_do(ctx, HW(t.table + 32 * HB(e + 1) + 644), k->gone, e, (HB(e) & 14) == 4 ? e + 32 : e + 16, HW(t.in + 48), HW(t.out + 16), t.table);
        } else { tr_new(&t, w); t.keys += two ? 8 : 4; }
        if (go) w = tr_entry(&t, w, &skipped);
        if (r == end) {
            const uint32_t n = HW(track + 4); if ((int32_t)n <= (int32_t)seen) break;
            const uint32_t used = seen++; if ((int32_t)n > (int32_t)seen) hk_dma(ctx, in, HW(list + 4 * seen), 512, 0x40);
            hk_do(ctx, 0x101B8, k->free, HW(heap), HW(list + 4 * used), 512, 4, HR(7));
            r = next + 16; end = r + HW(next); const uint32_t x = in; in = next; next = x;
        }
        if ((int32_t)(w - put - 16 + HB(r + 3)) > 416) {
            HSW(put, w - put - 16); HSW(made + 4 * done, ea); hk_dma(ctx, put, ea, 512, 0x20); done++;
            hk_do(ctx, 0x107C0, k->alloc, HW(heap), 512, 4, HR(6), HR(7)); ea = HR(3);
            const uint32_t x = put; put = put2; put2 = x; w = put + 16; hk_arg(ls, t.in + 0x90, F(ea - put), 4);
        }
    }
    HSW(put, w - put - 16); HSW(made + 4 * done, ea); hk_dma(ctx, put, ea, 512, 0x20); done++;
    HSQ(sp + 0x40, F(made)); HSQ(sp + 0x20, F(done));
    for (int again = 0; again < 2; again++) {
        ctx->gpr[3] = F(sp + 32); ctx->gpr[4] = F(track); ctx->gpr[5] = ctx->gpr[6] = ctx->gpr[7] = F(0); ctx->gpr[8] = F(4); ctx->gpr[9] = F(14);
        if (!again) { if (hk_array_put(ctx)) break; } else hk_do(ctx, 0xF1C0, k->end, sp + 32, track, 0, 0, 0);
    }
    const uint32_t clock = HW(0x27830), at = HW(clock + 16);
    if (HW(clock + 48) > at) { HSW(at, 0x26360); HSW(at + 4, spu_csflt(F(skipped), 155)._u32[0]); HS1(clock + 16, at + 8); }
    HS1(0x27800, top); ctx->gpr[1] = sp0; ctx->gpr[0] = lr; return 1;
}
int hk_track_child(spu_context* ctx) { return hk_tracks(ctx, &hk_track_one); }
int hk_track_children(spu_context* ctx) { return hk_tracks(ctx, &hk_track_two); }
static u128 hk_frame(spu_context* ctx, uint32_t size) {          /* a frame below the caller's; returns the caller's r1 */
    const u128 was = ctx->gpr[1]; u128 low = was; for (int i = 0; i < 4; i++) low._u32[i] -= size;
    nj_sq(ctx->ls, low._u32[0], was); ctx->gpr[1] = low; return was;
}
static void hk_stamp(spu_context* ctx, uint32_t what) {          /* the task's own timing notes, off in this game */
    uint8_t* const ls = ctx->ls; const uint32_t clock = HW(ctx->image_id == 5 ? 0x194C0 : HA(0x27830)), at = HW(clock + 16);
    if (HW(clock + 48) <= at) return;
    HSW(at, what); HSW(at + 4, 0u - spu_rdch(ctx, SPU_RdDec)._u32[0]); HS1(clock + 16, at + 12);
}
/* 14F60: a list of shapes against one body: the track over the children that are switched on (+50, a bit each) */
int hk_list_agent(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t ask = HR(3), data = HR(5), out = HR(7); const u128 sp = hk_frame(ctx, 64), lr = ctx->gpr[0]; hk_stamp(ctx, 0x26350);
    const uint32_t shape = HW(HW(ask + 16)), keys = HW(0x27800), n = HW(shape + 0x1C); uint32_t k = keys; HS1(0x27800, keys + ((4 * n + 131) & ~127u));
    for (uint32_t i = 0; (int32_t)n > 0 && i < n; i++) if (i > 255 || HW(shape + 0x50 + 4 * (i >> 5)) >> (i & 31) & 1) { HSW(k, i); k += 4; }
    HSW(k, ~0u);
    ctx->gpr[3] = F(data); ctx->gpr[4] = F(data + HW(ask + 0x90)); ctx->gpr[5] = F(ask); ctx->gpr[6] = F(shape); ctx->gpr[7] = F(keys); ctx->gpr[8] = F(out); hk_track_child(ctx);
    hk_stamp(ctx, 0x25E60); HS1(0x27800, keys); ctx->gpr[1] = sp; ctx->gpr[0] = lr; ctx->gpr[3] = F(data + 16); return 1;
}
/* 15150: a track with nothing on it: one sector, with the last entry */
static void hk_track_make(spu_context* ctx, uint32_t track) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 592), lr = ctx->gpr[0]; const uint32_t sp = HR(1), heap = 0x277E0;
    hk_do(ctx, 0x107C0, 0x15180, HW(heap), 512, 31, HR(6), HR(7)); const uint32_t sector = HR(3); HSW(sp + 32, sector);
    hk_do(ctx, 0x107C0, 0x151B0, HW(heap), 16, 31, HR(6), HR(7)); const uint32_t list = HR(3);
    HSW(track, list); HSW(track + 4, 1); HSW(track + 8, 4); hk_dma(ctx, sp + 32, list, 4, 0x20);
    HSW(sp + 48, 16); HB(sp + 64) = 1; HB(sp + 67) = 16; HSW(sp + 68, ~0u); HSW(sp + 72, ~0u); hk_dma(ctx, sp + 48, sector, 32, 0x20);
    ctx->gpr[1] = was; ctx->gpr[0] = lr;
}
int hk_track_new(spu_context* ctx) {                              /* 14EE8 */
    uint8_t* const ls = ctx->ls; const uint32_t track = HR(5); const u128 was = hk_frame(ctx, 48);
    HSW(track, 0); HSW(track + 4, 0); HSW(track + 8, 0x80000000u); hk_track_make(ctx, track); ctx->gpr[1] = was; ctx->gpr[3] = F(track + 16); return 1;
}
/* memory of 512 bytes goes to a short list of the task's own, or back */
static void hk_sector_free(spu_context* ctx, uint32_t ea, uint32_t link) {
    uint8_t* const ls = ctx->ls; const uint32_t h = HW(0x277E0), own = h + 624; if (!ea) return;
    if ((int32_t)HW(h + 36) <= (int32_t)HW(h + 0x290)) { hk_do(ctx, 0xFC20, link, h, 12, ea, 31, HR(7)); return; }
    const uint32_t n = HW(own + 0x20); if (n == 8) { ctx->stop_code = 0x3FFF; ctx->status = SPU_STATUS_STOPPED_BY_STOP; return; }
    HSW(own + 4 * n, ea); HS1(own + 0x20, n + 1);
}
/* 152C8: a track goes: every entry's agent is told */
int hk_track_end(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t track = HR(3), table = HR(4), a = HR(5), b = HR(6), list = HW(0x27800); const u128 was = hk_frame(ctx, 720), lr = ctx->gpr[0];
    const uint32_t sp = HR(1), in = sp + 32, size = (4 * HW(track + 4) + 15) & ~15u; HS1(0x27800, list + 1024);
    if (size) hk_dma(ctx, list, HW(track), size, 0x40);
    for (uint32_t i = 0, last = 0; ; i++) {
        hk_dma(ctx, in, HW(list + 4 * i), 512, 0x40);
        for (uint32_t e = in + 16, end = in + 16 + HW(in); ; ) {
            const int cmd = HB(e); if (cmd == 1) { last = 1; break; }
            if (cmd < 7) {
                const uint32_t next = e + HB(e + 3); if (cmd) hk_do(ctx, HW(table + 32 * HB(e + 1) + 644), 0x1565C, e, cmd == 4 || cmd == 5 ? e + 32 : e + 16, a, b, table);
                e = next;
            }
            if (end <= e) break;
        }
        hk_sector_free(ctx, HW(list + 4 * i), last ? 0x156F0 : 0x15480); if (last) break;
    }
    HS1(0x27800, list); uint32_t cap = HW(track + 8);
    if ((int32_t)cap >= 0) { hk_do(ctx, 0x101B8, 0x15568, HW(0x277E0), HW(track), 4 * cap, 23, HR(7)); cap = HW(track + 8); }
    HSW(track, 0); HSW(track + 4, 0); HSW(track + 8, (cap & 0x40000000u) | 0x80000000u); ctx->gpr[1] = was; ctx->gpr[0] = lr; return 1;
}
static void hk_copy(uint8_t* ls, uint32_t to, uint32_t from, int quads);
/* a key with the top bit: one of the mesh's shapes (+58: 64 bytes a part: +10 which ones, +18 1: it is shifted, +19 1: turned, +20 the turn, +30 where) */
static void hk_mesh_shape(spu_context* ctx, uint32_t mesh, uint32_t key, uint32_t to) {
    uint8_t* const ls = ctx->ls; const uint32_t bits = HW(mesh + 24), cache = HW(HA(0x27400)), part = bits ? key << 1 >> 1 >> (32 - bits) : 0, one = bits > 31 ? 0 : key & (0xFFFFFFFFu >> bits); uint8_t p[64];
    const uint32_t from = HW(mesh + 88) + 64 * part; memcpy(p, ls + hk_line(ctx, cache, from & ~255u, 14) + (from & 255), 64);
    const uint32_t at = nj_w(p, 16) + 4 * one, s = hk_line(ctx, cache, HW(hk_line(ctx, cache, at & ~255u, 14) + (at & 255)), 14);
    if (!p[24] && !p[25]) { hk_copy(ls, to, s, 16); return; }
    const uint32_t child = to + (p[25] ? 96 : 48); const u128 where = nj_q(p, 48);
    hk_copy(ls, child, s, p[25] ? 10 : 13); HSW(to + 12, p[25] ? 13 : 12); HSW(to + 16, HW(s + 16)); HSW(to + 24, child); HSW(to + 28, 0);
    if (p[25]) { hk_matrix(ls, to + 32, nj_q(p, 32)); HSQ(to + 80, where); } else { HSQ(to + 32, where); HSW(to + 44, 0); }
}
/* 0A128: triangle r4 of a mesh, with its corners from main memory, as a shape at r5.
 * mesh: +18 bits of the key for the part, +20 scale, +50 parts (54 how many), +60 materials (64 how many), +B0 radius
 * part: +14 corners, +18 bytes a corner, +20 which way it is thick, +30 indices, +34 bytes a triangle, +38 1: 16 bits, +39 1: every other one turned, +3C first */
int hk_mesh_triangle(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t mesh = HR(3), key = HR(4), to = HR(5), bits = HW(mesh + 24), cache = HW(HA(0x27400)); if ((int32_t)key < 0) { hk_mesh_shape(ctx, mesh, key, to); ctx->gpr[3] = F(to); return 1; } if (bits > 31) return 0;
    const uint32_t part = bits ? key << 1 >> 1 >> (32 - bits) : 0, tri = key & (0xFFFFFFFFu >> bits); uint8_t p[64]; uint32_t v[3], x[3];
    if (HW(mesh + 84) == 1) memcpy(p, ls + (mesh + 112), 64); else { const uint32_t at = HW(mesh + 80) + 64 * part; memcpy(p, ls + hk_line(ctx, cache, at & ~255u, 14) + (at & 255), 64); }
    const uint32_t turn = tri & (uint32_t)(int32_t)(int8_t)p[57], at = tri * nj_w(p, 52) + nj_w(p, 48), i = hk_line(ctx, cache, at & ~127u, 14) + (at & 127);
    const uint32_t one = (uint32_t)(int32_t)(int16_t)(turn + 1), two = (uint32_t)(int32_t)(int16_t)((turn ^ 1) + 1);
    if (p[56] == 1) { x[0] = nj_h(ls, i); x[1] = nj_h(ls, i + 2 * one); x[2] = nj_h(ls, i + 2 * two); } else { x[0] = HW(i); x[1] = HW(i + 4 * one); x[2] = HW(i + 4 * two); }
    for (int k = 0; k < 3; k++) { const uint32_t c = nj_w(p, 20) + nj_w(p, 24) * x[k]; v[k] = hk_line(ctx, cache, c & ~127u, 16) + (c & 127); }
    HSW(to + 12, 4); HSW(to + 16, HW(mesh + 0xB0)); HB(to + 22) = HB(mesh + 108);
    const u128 thick = nj_q(p, 32); HB(to + 23) = (uint8_t)nj_gt(hk_dot(thick, thick)._u32[0], 0); HSQ(to + 80, thick);
    uint32_t what = 0; if (HW(mesh + 100)) { const uint32_t m = 2 * (tri + nj_w(p, 60)) + HW(mesh + 96); what = nj_h(ls, hk_line(ctx, cache, m & ~255u, 14) + (m & 255)); }
    HSH(to + 20, what); const u128 scale = HQ(mesh + 32); for (int k = 0; k < 3; k++) { uint8_t c[16]; memcpy(c, ls + v[k], 16); HSQ(to + 32 + 16 * k, spu_fm(scale, nj_q(c, 0))); }
    ctx->gpr[3] = F(to); return 1;
}
