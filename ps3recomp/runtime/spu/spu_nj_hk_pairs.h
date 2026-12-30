/* The collision task's loop over the pairs of a job (054A8 from 05930 to 05F50), included by spu_nj_hk_impl.h.
 * A pair { +1 kind, +2 state, +C hint, +18 when, +20 separating plane, +10.. +2C its distance } is followed by what is fetched for
 * it: +80 its agent (+1E0 / +3E0 what the bodies' shapes are asked), +100 and +300 the bodies' motions, +500 DMA tag,
 * +510 where its shapes and contacts go. Five of them take turns, each fetched a step ahead of the next; here a fetch
 * is there at once, but the order is kept, so that local store ends up the same. */
static void hk_rel(spu_context* ctx, uint32_t to, uint32_t a, uint32_t b) { ctx->gpr[3] = nj_splat(to); ctx->gpr[4] = nj_splat(a); ctx->gpr[5] = nj_splat(b); hk_relative(ctx); }
/* 0F580: a unit quaternion as three columns */
static void hk_matrix(uint8_t* ls, uint32_t to, u128 q) {
    static const uint8_t k[80] = { 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15, 8, 9, 10, 11, 0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14, 15, 255, 255, 255, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0, 0x3F, 0x80, 0, 0, 0x3F, 0x80, 0, 0, 0x3F, 0x80, 0, 0, 0x3F, 0x80, 0, 0 };
    const u128 P = nj_q(k, 0), Q = nj_q(k, 16), m1 = nj_q(k, 32), m2 = nj_q(k, 48), w = HL(q, 3), d = spu_fa(q, q);
    const u128 a = spu_shufb(q, q, P), c = spu_shufb(q, q, Q), da = spu_shufb(d, d, P), dc = spu_shufb(d, d, Q);
    const u128 x = spu_fnms(dc, w, spu_fm(a, d)), y = spu_fma(c, d, spu_fm(da, w)), z = spu_fnms(c, dc, spu_fnms(a, da, nj_q(k, 64)));
    HSQ(to, nj_sel(nj_sel(y, z, m1), x, m2)); HSQ(to + 16, nj_sel(nj_sel(z, x, m1), y, m2)); HSQ(to + 32, nj_sel(nj_sel(x, y, m1), z, m2));
}
/* 0F8F8: a body's transform at time t (+ more): r3 { +0 +10 places (time, 1 / length), +20 +30 turns, +40 centre } */
static void hk_sweep(uint8_t* ls, uint32_t s, uint32_t t, uint32_t more, uint32_t to) {
    const u128 p0 = HQ(s), p1 = HQ(s + 16), q0 = HQ(s + 32), q1 = HQ(s + 48), one = F(0x3F800000u); u128 q = spu_fa(q0, q1);
    const u128 k = spu_fm(spu_fa(F(more), spu_fs(F(t), HL(p0, 3))), HL(p1, 3)); u128 m = spu_fm(q, q); m = spu_fa(m, ROT(m, 2)); m = spu_fa(m, ROT(m, 1)); m = HL(m, 0);
    const u128 e = spu_fma(m, F(0xBE000000u), F(0x3F400000u));
    q = spu_fm(q, spu_fm(e, spu_fma(e, spu_fm(e, spu_fm(m, F(0xBF000000u))), F(0x3FC00000u))));
    if (HGT(F(0x3F000000u), k)) { const u128 b = spu_fa(k, k); q = spu_fma(b, q, spu_fm(spu_fs(one, b), q0)); }
    else { const u128 b = spu_fs(spu_fa(k, k), one); q = spu_fma(b, q1, spu_fm(spu_fs(one, b), q)); }
    m = spu_fm(q, q); m = spu_fa(m, ROT(m, 2)); m = spu_fa(m, ROT(m, 1));
    hk_matrix(ls, to, spu_fm(q, F(hk_unit(m))));
    const u128 at = spu_fma(k, p1, spu_fm(spu_fs(one, k), p0)), c = HQ(s + 64);
    HSQ(to + 48, spu_fs(at, spu_fma(HL(c, 2), HQ(to + 32), spu_fma(HL(c, 1), HQ(to + 16), spu_fm(HL(c, 0), HQ(to))))));
}
int hk_transform(spu_context* ctx) { hk_sweep(ctx->ls, HR(3), HR(4), HR(5), HR(6)); return 1; }
int hk_columns(spu_context* ctx) { hk_matrix(ctx->ls, HR(3), nj_q(ctx->ls, HR(4))); return 1; }

/* 07788: the contacts found (+0 end, +20 ..) go to the agent's own list */
static void hk_contacts(spu_context* ctx, uint32_t agent, uint32_t a, uint32_t b, uint32_t c, uint32_t found) {
    uint8_t* const ls = ctx->ls; uint32_t left = nj_h(ls, agent + 18);
    if (!left) {
        const uint32_t x = HW(a + 0x40), y = HW(b + 0x40), n = nj_h(ls, x + 0x96), m = nj_h(ls, y + 0x96), sp = HR(1) - 176; left = (m > n ? n : m) + 1;
        HSQ(sp + 32, nj_splat(a)); HSQ(sp + 48, nj_splat(b)); HSQ(sp + 80, nj_splat(found)); HSQ(sp + 96, nj_splat(agent));
        hk_guest(ctx, HW(0x26710), 0x78C8, 176, x, y, sp + 32, c, found); left = (m > n ? n : m) + 1;
    }
    HSH(agent + 18, left - 1);
    for (uint32_t p = found + 32, end = HW(found); end > p; p += 48) {
        const uint32_t to = HW(0x266A0) + 48 + 32 * (uint32_t)ls[(HW(HW(0x26760) + 0x20) + HW(p + 0x20)) & 0x3FFFFu];
        HSQ(to, HQ(p)); HSQ(to + 16, HQ(p + 16));
    }
}
int hk_contacts_out(spu_context* ctx) { hk_contacts(ctx, HR(3), HR(4), HR(5), HR(6), HR(7)); return 1; }

/* what goes to the stack for others to read, a quad or its first word */
#define ARG(a, v) hk_arg(ls, a, v, 16)
#define ARG1(a, v) hk_arg(ls, a, nj_splat(v), 4)
/* what a body's shape is asked with: { shape, .., +20 body's motion, +40 .. } at `to` */
static void hk_view(uint8_t* ls, uint32_t to, uint32_t line, uint32_t motion) {
    hk_arg(ls, to, HQ(line), 4); ARG1(to + 0x10, (~0u)); ARG1(to + 0x20, (motion + 224)); ARG(to + 0x30, F(0)); ARG1(to + 0x40, (motion));
    ARG1(to + 0x50, (HW(motion + 88))); ARG1(to + 0x70, (HW(motion + 44))); for (int i = 0; i < 48; i += 16) ARG(to + 0x80 + i, HQ(motion + 48 + i));
}
static void hk_pair(spu_context* ctx, const uint32_t base, const uint32_t C, const uint32_t s, const uint32_t world) {
    uint8_t* const ls = ctx->ls; const uint32_t sp = HR(1), I = s + 128, ea = HW(s + 0x550), tag = HW(s + 0x500), b = HW(s + 0x510), found = base + 608, own = HW(s + 0x5C0);
    const uint32_t e = HW(C) + 80 * (uint32_t)(int32_t)(int8_t)HB(s + 12) + 1264, VA = sp + 464, VB = sp + 656, L = sp + 32, Q = sp + 288;
    HS1(C + 0xD0, e); HSQ(C + 0x50, HQ(e + 16)); HS1(C + 0xE0, s + 0x520);
    hk_view(ls, VA, b + 0xE00, s + 256); hk_view(ls, VB, b + 0xE10, s + 768); HS1(s + 0x530, VB); HS1(s + 0x520, VA);
    const uint32_t more = HW(b + 0xDF0), more_ea = HW(I + 108); HSW(I + 108, more);
    HS1(0x266A0, b); HS1(0x266B0, HW(s + 0x560)); HS1(0x266D0, s + 256); HS1(0x266E0, s + 768); HS1(0x266F0, own); HS1(0x266C0, HW(s + 0x570));
    ARG1(L + 0x20, (b + 3504)); ARG1(L + 0x10, (64)); const int32_t n = (int32_t)HW(I + 36); ARG1(L, ((uint32_t)n));
    if ((int32_t)HW(I + 40) >= 0) { const uint32_t size = (uint32_t)(n + 15) & ~15u; if (size) hk_dma(ctx, b + 3504, HW(I + 32), size, 0x40); }
    else for (int32_t i = 0, m = (n + 3) >> 2; i < m; i++) HSW(b + 3504 + 4 * i, HW(I + 44 + 4 * i));
    HS1(0x26760, L); const uint32_t length = HW(s + 0x5D0), state = HB(s + 2), none = 0x7F7FFFEDu, kind = HB(s); HS1(base + 192 + 0x70, length);
    HSQ(found + 0xC40, nj_splat(none)); HS1(found, found + 32); HS1(found + 0xCA0, I);
    if (kind == 2 || kind == 4) {
        const uint32_t P = HW(C + 0xE0), va = HW(P), vb = HW(P + 16), ma = HW(va + 32), mb = HW(vb + 32), T = HW(C), at = T + 32 * HB(s + 1);
        ARG1(Q, (va)); ARG1(Q + 0x10, (vb)); ARG1(Q + 0x20, (C)); hk_arg(ls, Q + 0x30, HQ(P + 32), 4); ARG1(Q + 0x90, (ea - s));
        const u128 dt = HL(HQ(C + 0xB0), 0), a1 = HQ(ma + 0x50), b1 = HQ(mb + 0x50), ta = spu_fm(dt, HL(a1, 3)), tb = spu_fm(dt, HL(b1, 3));
        u128 v = spu_fma(spu_fs(b1, HQ(mb + 0x40)), tb, spu_fm(spu_fs(HQ(ma + 0x40), a1), ta));
        v._u32[3] = spu_fma(spu_fm(ta, F(HW(ma + 156))), F(HW(ma + 0xA0)), spu_fm(spu_fm(tb, F(HW(mb + 156))), F(HW(mb + 0xA0))))._u32[0]; ARG(Q + 0xA0, v);
        if (kind == 2) { hk_rel(ctx, Q + 0x40, ma, mb); hk_do(ctx, HW(at + 0x290), 0x68D8, Q, s, s + 32, 0, found); }
        else {
            uint32_t room = 0; int ask = 1;
            if (nj_key(HW(s + 24)) != nj_key(HW(C + 0x90))) {
                if (HW(HW(C + 0xD0) + 16)) {
                    const uint32_t X = sp + 848;
                    hk_sweep(ls, ma + 64, HW(C + 0x90), 0, X + 128); hk_sweep(ls, mb + 64, HW(C + 0x90), 0, X + 192);
                    ARG1(sp + 0xA0, (X)); ARG1(sp + 0xB0, (X + 64)); hk_arg(ls, sp + 0xD0, HQ(Q + 0x30), 4); ARG1(sp + 0xC0, (C));
                    hk_arg(ls, X, HQ(va), 4); ARG(X + 16, HQ(va + 16)); ARG1(X + 32, (X + 128)); ARG1(X + 48, (va)); hk_arg(ls, X + 64, HQ(vb), 4); ARG(X + 80, HQ(vb + 16)); ARG1(X + 96, (X + 192)); ARG1(X + 112, (vb));
                    hk_rel(ctx, sp + 0xE0, X + 128, X + 192); hk_do(ctx, HW(at + 652), 0x6CC8, sp + 0xA0, s, s + 48, s + 32, 0);
                } else { HSW(s + 24, HW(C + 0xA0)); HSQ(s + 32, F(0)); HSW(s + 44, 0xFF7FFFEDu); room = 0xFF7FFFEDu; ask = 2; }
            }
            if (ask == 1) {
                HSW(s + 24, HW(C + 0xA0)); const u128 w = HQ(Q + 0xA0), m = spu_fm(w, HQ(s + 32));
                room = spu_fs(F(HW(s + 44)), spu_fa(spu_fa(spu_fa(m, ROT(m, 2)), ROT(m, 1)), HL(w, 3)))._u32[0]; ask = nj_gt(HW(C + 0x20), room);
                if (!ask) { HSW(s + 44, room); if (HB(s + 2)) hk_do(ctx, HW(HW(C) + 32 * HB(s + 1) + 648), 0x6AB0, s, s + 48, HW(Q + 0x30), HW(found + 16), 0); }
            }
            if (ask) { ARG1(Q + 0x80, (room)); hk_rel(ctx, Q + 0x40, ma, mb); hk_do(ctx, HW(HW(C) + 32 * HB(s + 1) + 0x290), 0x68D8, Q, s, s + 48, s + 32, found); }
        }
    }
    const uint32_t when = HW(found + 0xC40);
    if (nj_key(when) != nj_key(none)) {                       /* they will meet: a note for the world, under its lock */
        const uint32_t F0 = found + 0xC20, w = world + 48; u128 lock = F(0); lock._u32[1] = world + 832;
        for (int go = 0; go < 2; go++) {
            const uint32_t back = go ? 0x6658 : 0x6618; const int32_t image = (int32_t)ctx->image_id;
            if (go) {
                const uint32_t have = HW(Q + 4), room = HW(Q + 8) & 0x3FFFFFFFu, r = sp + 160;
                if ((int32_t)room > (int32_t)have) {
                    HSW(r, HW(F0 + 0x20)); HSW(r + 4, HW(s + 0x560)); HSW(r + 8, HW(s + 0x570)); HSW(r + 12, HW(F0 + 0x30)); HSW(r + 16, own); hk_arg(ls, r, HQ(r), 16); hk_arg(ls, r + 16, HQ(r + 16), 4);
                    ARG(r + 32, HQ(F0)); ARG(r + 48, HQ(F0 + 0x10)); ARG(r + 64, HQ(F0 + 0x50)); ARG(r + 80, HQ(F0 + 0x60)); ARG(r + 96, HQ(F0 + 0x70));
                    hk_dma(ctx, r, HW(Q) + 112 * have, 112, 0x20); HSW(Q + 4, have + 1); hk_dma(ctx, Q, w, 16, 0x20);
                }
            }
            ctx->gpr[3] = lock; ctx->pc = go ? 0x12A40 : 0x12870; ctx->gpr[0] = spu_link(back);
            if (!hk_replay(ctx, back, 0)) { ctx->host_depth++; spu_indirect_branch(ctx); spu_drain_call(ctx, back); ctx->host_depth--; spu_img_restore(ctx, image); }
            if (!go) hk_dma(ctx, Q, w, 16, 0x40);
        }
    }
    if (HW(found) != found + 32) hk_contacts(ctx, I, HW(s + 0x520), HW(s + 0x530), C, found);
    ctx->gpr[3] = nj_splat(L); ctx->gpr[4] = nj_splat(I + 32); ctx->gpr[5] = nj_splat(I + 44); ctx->gpr[6] = nj_splat(own + 44); ctx->gpr[7] = nj_splat(8); ctx->gpr[8] = nj_splat(1); ctx->gpr[9] = nj_splat(tag);
    if (!hk_array_put(ctx)) { ctx->gpr[8] = nj_splat(1); ctx->gpr[9] = nj_splat(tag); hk_do(ctx, 0xF1C0, 0x5DE0, L, I + 32, I + 44, own + 44, 8); }
    HSW(I + 56, length); HSW(I + 108, more_ea);
    if (HW(b) & 0xFFFF) hk_dma(ctx, b, HW(I + 60), HW(b) & 0xFFFF, 0x20);
    hk_dma(ctx, I, own, 128, 0x20); if (HW(b + 0xDF0)) hk_dma(ctx, more, more_ea, 32, 0x20);
    const int32_t note = (int32_t)HW(base + 192 + 0x50);
    if (note) {                                               /* contact points made (1) or given up (0) */
        const uint32_t q = base + 336, at = q + HW(q) + HW(q + 4);
        if (note > 0) HSW(at + 8, HW(base + 192 + 0x80));
        HSW(at + 4, HW(base + 192 + 0x60)); HB(at) = note > 0 ? 0 : 1; HSW(q + 4, HW(q + 4) + 16); if (note > 0) HSQ(base + 192 + 0x80, F(0));
    }
    HSQ(base + 192 + 0x50, F(0));
    if (HB(s + 2) != state) hk_dma(ctx, s + 2, ea + 2, 1, 0x20);
    hk_dma(ctx, s + 16, ea + 16, 112, 0x20);
}
int hk_pairs(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t base = HR(85), C = HR(95), world = HR(113), clock = HW(0x27830); const int32_t count = (int32_t)HR(94), steps = (int32_t)HR(103);
    if (HR(112) || steps != count + 4 || count < 0 || (int32_t)(HW(clock + 16) - HW(clock)) > 512) return 0;
    uint32_t s[5] = { HR(90), HR(89), HR(86), HR(83), HR(2) };  /* at step n: s[k] holds pair n - k */
    for (int i = 0; i < 5; i++) if (s[i] < base || s[i] > base + 0x6000 || s[i] & 15) return 0;
    for (int32_t n = 0; ; n++) {
        if (n < count) { const uint32_t ea = HW(base + 0xF10 + 4 * n); HS1(s[0] + 0x550, ea); hk_dma(ctx, s[0], ea, 128, 0x40); }
        if (n >= 1 && n < count + 1) {
            const uint32_t p = s[1], a = HW(p + 16), b = HW(p + 20), c = HW(p + 8); HS1(p + 0x580, a); HS1(p + 0x590, b); HS1(p + 0x5C0, c); HS1(p + 0x560, a - 16); HS1(p + 0x570, b - 16);
            hk_dma(ctx, p + 256, a - 16, 512, 0x40); hk_dma(ctx, p + 768, b - 16, 512, 0x40); hk_dma(ctx, p + 128, c, 128, 0x40); HS1(p + 0x540, p + 128);
        }
        if (n >= 2 && n < count + 2) {
            const uint32_t p = s[2], b = HW(p + 0x510), I = p + 128, x = HW(p + 256 + 16), y = HW(p + 768 + 16), size = HW(I + 64), tag = HW(p + 0x500);
            HS1(p + 0x5B0, y); HS1(p + 0x5A0, x); HS1(p + 0x5D0, HW(I + 56));
            HS1(b + 0xE00, hk_line(ctx, base, x, tag)); HS1(b + 0xE10, hk_line(ctx, base, y, tag));
            if (size) hk_dma(ctx, b, HW(I + 60), size, 0x40);
            const uint32_t more = HW(I + 108); if (more) { HS1(b + 0xDF0, b + 3456); hk_dma(ctx, b + 3456, more, 48, 0x40); } else HS1(b + 0xDF0, 0);
            HSW(I + 56, I + 68);
        }
        if (n >= 3 && n < count + 3) hk_pair(ctx, base, C, s[3], world);
        HSQ(s[1] + 0x510, HQ(s[4] + 0x510)); HSQ(s[4] + 0x510, F(0));
        if (n + 1 >= steps) break;
        const uint32_t t = s[4]; s[4] = s[3]; s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t;
    }
    ctx->gpr[101] = nj_splat(base + 192); return 1;
}
