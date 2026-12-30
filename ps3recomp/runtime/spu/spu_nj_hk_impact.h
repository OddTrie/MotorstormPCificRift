/* The collision task's search for the time two convex shapes touch within a step (1DC78), included by spu_nj_hk_impl.h.
 * Frame, as in the original (contacts and shapes are asked with addresses in it):
 *   +30 how fast they meet   +50 ids of the points   +80 the point on B   +90 GJK's normal   +B0 +F0 the shapes' transforms, +130 B in A
 *   +170 +1B0 +1F0 the same three once more   +230 limits { near, nearer, least step, .. +40 play }   +380 the moving pair as below   +480 GJK's state
 * A moving pair: +0 +10 transforms   +20 planes of A, +30 how many   +50 radii   +60 +70 for how far it turns   +80 normal and +90 point in B's space
 *   +A0 the step's times   +B0 speed   +C0 +D0 +E0 velocities   +F0 from when */
NJ_I int nj_feq(uint32_t a, uint32_t b) { return spu_fceq(F(a), F(b))._u32[0] != 0; }
static void hk_moved(spu_context* ctx, uint32_t s, uint32_t a, uint32_t b, u128 t, uint32_t A, uint32_t B, uint32_t rel) {
    uint8_t* const ls = ctx->ls; const uint32_t more = spu_fm(t, HQ(s + 32))._u32[0]; hk_sweep(ls, a + 64, HW(s), more, A); hk_sweep(ls, b + 64, HW(s), more, B); hk_rel(ctx, rel, A, B);
}
/* 1D420: where the pair is at t. fr: +0 A, +40 B, +80 B in A, +C0 normal, +D0 point, +E0 velocities in A's space, +110 A's and +120 B's centre */
static void hk_pair_at(spu_context* ctx, uint32_t E, u128 t, uint32_t fr) {
    uint8_t* const ls = ctx->ls; u128 A[4], T[4]; hk_moved(ctx, HW(E + 0xA0), HW(E), HW(E + 16), t, fr, fr + 64, fr + 128); hk_load(ls, fr, A); hk_load(ls, fr + 128, T);
    HSQ(fr + 0xC0, hk_w(hk_turn(T, HQ(E + 0x80)), HW(E + 0x50) ^ 0x80000000u)); HSQ(fr + 0xD0, hk_point(T, HQ(E + 0x90)));
    HSQ(fr + 0x110, HQ(HW(E) + 0x80)); HSQ(fr + 0x100, hk_back(A, HQ(E + 0xE0))); HSQ(fr + 0xF0, hk_back(A, HQ(E + 0xD0)));
    HSQ(fr + 0x120, hk_point(T, HQ(HW(E + 16) + 0x80))); HSQ(fr + 0xE0, hk_back(A, HQ(E + 0xC0)));
}
/* 1D650: when the point meets the plane: false position, every other step kept off the ends */
static u128 hk_meet(spu_context* ctx, uint32_t E, uint32_t lims, uint32_t plane, u128 t0, u128 t1, u128 f0, u128 f1, uint32_t out, uint32_t fr) {
    uint8_t* const ls = ctx->ls; const u128 one = F(0x3F800000u), near_ = HQ(lims), play = spu_fm(HQ(lims + 0x40), F(0x3E800000u)); u128 t = t0;
    for (int i = 0; i < 10; ) {
        if (!HGT(f0, near_)) break;
        const u128 d = spu_fs(f1, f0); if (HGT(d, hk_neg(play))) break;
        u128 k = hk_div(spu_fs(near_, f0), d), l;
        if (!(i & 1)) { const u128 lo = F(0x3DCCCCCCu), hi = F(0x3F666666u); if (!HGT(k, lo)) { k = lo; l = spu_fs(one, k); } else if (HGT(hi, k)) l = spu_fs(one, k); else { k = hi; l = F(0x3DCCCCD0u); } } else l = spu_fs(one, k);
        t = spu_fma(l, t0, spu_fm(k, t1)); hk_pair_at(ctx, E, t, fr);
        const u128 n = HQ(fr + 0xC0), f = spu_fa(hk_dot(n, spu_fs(HQ(plane), HQ(fr + 0xD0))), HL(n, 3)), off = hk_abs(spu_fs(f, near_));
        if (HGT(play, off)) break;
        i++; if (HGT(near_, f)) { t1 = t; f1 = f; } else { t0 = t; f0 = f; }
    }
    if (HGT(HQ(out), t)) { HS1(out, t._u32[0]); HSQ(out + 16, HQ(plane)); return t; }
    return F(HW(out));
}
/* 1D888: the first time any plane is met */
static void hk_planes(spu_context* ctx, uint32_t E, uint32_t lims, uint32_t out) {
    uint8_t* const ls = ctx->ls; const uint32_t sp = HR(1), fr = sp - 0x400, planes = HW(E + 32); u128 t = F(HW(E + 0xF0)), was = t, best = F(0x3F800000u); uint32_t n = HW(E + 48);
    const u128 near_ = HQ(lims), turn = HQ(E + 0x70);
    while (n) {
        hk_pair_at(ctx, E, t, fr); const u128 rest = spu_fs(best, t), pass = spu_fa(spu_fm(rest, HQ(E + 0xB0)), near_); u128 next = best; uint32_t kept = 0;
        const u128 C = HQ(fr + 0xC0), P = HQ(fr + 0xD0), wa = HQ(fr + 0xF0), wb = HQ(fr + 0x100), v = HQ(fr + 0xE0), ca = HQ(fr + 0x110), cb = HQ(fr + 0x120);
        for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++) {
            const uint32_t at = planes + 16 * i; const u128 pl = HQ(at), dist = spu_fa(hk_dot(C, spu_fs(pl, P)), HL(C, 3)); if (HGT(dist, pass)) continue;
            const u128 rel = spu_fs(spu_fs(hk_cross(wa, spu_fs(pl, ca)), v), hk_cross(wb, spu_fs(pl, cb))), speed = hk_dot(rel, C);
            if (HGT(spu_fma(rest, speed, spu_fs(dist, near_)), spu_fm(spu_fm(rest, spu_fm(rest, F(0x3F000000u))), HQ(E + 0x60)))) continue;
            if (HGT(near_, dist)) {
                if (!nj_feq(t._u32[0], HW(E + 0xF0))) { best = hk_meet(ctx, E, lims, at, was, t, HL(pl, 3), dist, out, sp - 0x800); continue; }
                HS1(out, t._u32[0]); best = t; HSQ(out + 16, pl); continue;
            }
            const uint32_t to = planes + 16 * kept++; HSQ(at, HQ(to)); HSQ(to, hk_w(pl, dist._u32[0]));
            const u128 l1 = HQ(lims + 16), g = spu_fs(dist, l1), q = spu_fm(spu_fa(g, g), turn); if (HGT(q, spu_fm(rest, rest))) continue;
            u128 s = hk_sqrt(q);
            if (HGT(F(0), speed)) { const u128 o = spu_fm(hk_neg(speed), turn); if (HGT(o, s)) s = o; } else { const u128 o = spu_fm(speed, turn); s = spu_fa(s, spu_fa(o, o)); }
            if (HGT(s, rest)) continue;
            const u128 h = spu_fs(near_, l1), least = HQ(lims + 32); u128 step = spu_fa(s, hk_sqrt(spu_fm(spu_fa(h, h), turn))); if (HGT(least, step)) step = least;
            const u128 to_ = spu_fa(t, step); if (!HGT(to_, next)) next = to_;
        }
        if (HGT(t, best) || (!HGT(best, t) && nj_feq(next._u32[0], t._u32[0]))) return;
        was = t; t = next; n = kept;
    }
}
/* 19AC0: how far apart two features are along n: the point on B, and n with the distance */
static void hk_feature(uint8_t* ls, uint32_t A, uint32_t B, uint32_t na, uint32_t nb, u128 dir, uint32_t where, uint32_t out, uint32_t tmp) {
    const u128 zero = F(0); u128 n = dir;
    switch (na << 3 | nb) {
    case 9: { const u128 d = spu_fs(HQ(A), HQ(B)), s = hk_dot(dir, d), dd = hk_dot(d, d); u128 w = s;
        if (!HGT(dd, spu_fm(s, F(0x447A0000u)))) { n = d; if (!dd._u32[0]) w = zero; else { const u128 k = F(hk_unit(dd)); w = spu_fm(dd, k); n = spu_fm(d, k); } }
        HSQ(out, hk_w(n, w._u32[0])); HSQ(where, HQ(A)); return; }
    case 10: HSQ(out, hk_w(dir, hk_dot(dir, spu_fs(HQ(A), HQ(B)))._u32[0])); HSQ(where, HQ(A)); return;
    case 17: { const u128 s = hk_dot(dir, spu_fs(HQ(B), HQ(A))); HSQ(where, spu_fnms(dir, HL(s, 0), HQ(B))); HSQ(out, hk_w(dir, spu_fs(zero, s)._u32[0])); return; }
    case 11: case 25: {
        const uint32_t T = na == 1 ? B : A; const u128 p = HQ(na == 1 ? A : B), c = hk_cross(spu_fs(HQ(T + 32), HQ(T + 16)), spu_fs(HQ(T), HQ(T + 32)));
        const u128 sign = F(hk_dot(c, dir)._u32[0] & 0x80000000u), k = F(hk_unit(hk_dot(c, c))); n = spu_fm(k, hk_u(_mm_xor_si128(hk_m(c), hk_m(sign)))); const u128 s = hk_dot(spu_fs(p, HQ(T)), n);
        if (na == 1) { HSQ(where, p); HSQ(out, hk_w(n, s._u32[0])); } else { HSQ(where, spu_fnms(n, HL(s, 0), p)); HSQ(out, hk_w(n, spu_fs(zero, s)._u32[0])); }
        return; }
    case 18: {
        const u128 u = spu_fs(HQ(A + 16), HQ(A)), v = spu_fs(HQ(B + 16), HQ(B)), c = hk_cross(u, v), l = spu_fma(u, u, spu_fm(v, v)), len = spu_fa(spu_fa(l, ROT(l, 2)), ROT(l, 1));
        hk_edges(ls, HQ(A), u, HQ(B), v, tmp);
        if (HGT(spu_fm(hk_dot(c, c), F(0x3A83126Eu)), spu_fm(len, len))) {
            const u128 sign = F(hk_dot(c, dir)._u32[0] & 0x80000000u), x = hk_u(_mm_xor_si128(hk_m(c), hk_m(sign))); n = spu_fm(x, F(hk_unit(hk_dot(x, x))));
        }
        HSQ(where, HQ(tmp)); HSQ(out, hk_w(n, hk_dot(spu_fs(HQ(A), HQ(B)), n)._u32[0])); return; }
    default: return;
    }
}
static u128 hk_place(const uint8_t* ls, uint32_t body, u128 t) {     /* the centre at time t */
    const u128 k = F(spu_fm(spu_fs(t, F(HW(body + 0x4C))), F(HW(body + 0x5C)))._u32[0]);
    return spu_fma(k, HQ(body + 0x50), spu_fm(spu_fs(F(0x3F800000u), k), HQ(body + 0x40)));
}
/* the planes of A for hk_planes, in the task's scratch memory: how many */
static uint32_t hk_faces(spu_context* ctx, uint32_t sa, uint32_t E, uint32_t link, uint32_t wa, uint32_t wb, uint32_t ta, uint32_t tb) {
    uint8_t* const ls = ctx->ls; const uint32_t fn = 0x27010 + (HW(sa + 12) << 6); hk_don(ctx, 1, HW(fn), link, sa, HR(4), HR(5), HR(6), HR(7));
    const uint32_t n = HR(3), at = HW(0x27800), size = (16 * n + 127) & ~127u; HSQ(E + 48, F(n));
    if (!((int32_t)(HW(0x27810) - at) > (int32_t)size)) { HSQ(E + 32, F(0)); return 0; }
    HSQ(E + 32, F(at)); HS1(0x27800, at + size); hk_don(ctx, 2, HW(fn + 4), link == 0x1E4B0 ? 0x1E528 : 0x1F0E0, sa, at, HR(5), HR(6), HR(7));
    const u128 b = F(HW(wb + 12)), a = F(HW(wa + 12)), Ra = F(HW(ta + 0xA0)), Rb = F(HW(tb + 0xA0)), s = spu_fma(a, spu_fm(a, Ra), spu_fm(b, spu_fm(b, Rb)));
    HSQ(E + 0x60, s); HSQ(E + 0x70, hk_div(F(0x3F800000u), spu_fa(s, F(HW(0x26568))))); return at;
}
static void hk_toi(spu_context* ctx, uint32_t I, u128 f, u128 far_, u128 near_, uint32_t mem, uint32_t sep, uint32_t O) {
    uint8_t* const ls = ctx->ls; const hk_image* const im = hk_im(ctx); const u128 was = hk_frame(ctx, 2416), lr = ctx->gpr[0], one = F(0x3F800000u), zero = F(0);
    const uint32_t sp = HR(1), st = sp + 0x480, E = sp + 0x380, a = HW(I), b = HW(I + 16), s = HW(I + 32), times = s + 144, ta = HW(a + 32), tb = HW(b + 32), sa = HW(a), sb = HW(b), lim = HW(s + 0xD0), scratch = sp - 0x100;
    const u128 play = spu_fm(f, F(HW(lim + 56))), m0 = spu_fm(f, F(HW(lim + 40))), m1 = F(HW(lim + 44)), least = spu_fm(HGT(m1, m0) ? m1 : m0, HQ(s + 0xC0)), ra = F(HW(sa + 16)), rb = F(HW(sb + 16)), vel = HQ(I + 0xA0);
    HSQ(sp + 0x230, near_); HSQ(sp + 0x240, far_); HSQ(sp + 0x250, least); HSQ(sp + 0x260, F(HW(lim + 0x40))); HSQ(sp + 0x270, play); HSQ(E + 32, zero);
    const u128 wa = spu_fm(HQ(ta + 0x90), HL(spu_fm(HQ(s + 0xB0), F(HW(ta + 0x5C))), 0)), wb = spu_fm(HQ(tb + 0x90), HL(spu_fm(HQ(s + 0xB0), F(HW(tb + 0x5C))), 0)); HSQ(E + 0xD0, wa); HSQ(E + 0xE0, wb);
    const uint32_t nA = HB(mem + 8), nB = HB(mem + 9), room = HB(mem + 10); HSQ(st, F(nA)); HSQ(st + 16, F(nB)); HSQ(st + 32, F(room >> 4)); HSQ(st + 48, F(room & 15)); HSQ(st + 64, zero); HSQ(st + 80, zero);
    hk_points(ctx, im, sa, mem, (int32_t)nA, st + 0x60); hk_points(ctx, im, sb, mem + 2 * nA, (int32_t)nB, st + 0x120);
#define ONB(o) do { if (HW(st) == 1) HSQ(o, HQ(st + 0x60)); else if (HW(st + 16) == 1) HSQ(o, spu_fma(HQ(nrm), HL(HQ(nrm), 3), HQ(st + 0xE0))); else HSQ(o, HQ(st + 0x170)); } while (0)
    u128 t = zero, before = zero, gap0 = F(HW(sep + 12)), dir = zero, T[4]; int moved = 0, asked = 0, changed = 1; uint32_t planes = 0; const u128 stop = spu_fa(near_, play);
    for (;;) {
        const u128 gap = F(HW(sep + 12)); if (!HGT(gap, stop)) goto hit;
        const u128 rest = spu_fs(one, t); if (!HGT(rest, zero)) break;
        const u128 d = HQ(sep), lb = hk_cross(wb, d), la = hk_cross(wa, d), line = hk_dot(vel, d), bb = hk_dot(lb, lb), aa = hk_dot(la, la);
        const u128 turn = spu_fma(spu_fm(aa, F(hk_unit(aa))), HQ(ta + 0xA0), spu_fm(spu_fm(bb, F(hk_unit(bb))), HQ(tb + 0xA0))), v = spu_fa(turn, line);
        if (!HGT(v, zero) || HGT(spu_fnms(rest, v, gap), far_)) break;
        u128 step = hk_div(spu_fs(gap, far_), v);
        if (HGT(F(0x3E4CCCCCu), step) && moved && !asked && HGT(turn, spu_fm(line, one))) {
            if (!planes) {
                HSQ(E, F(ta)); HSQ(E + 16, F(tb)); HSQ(E + 0x50, spu_fa(ra, rb)); HSQ(E + 0xA0, F(times)); HSQ(E + 0xC0, vel);
                planes = hk_faces(ctx, sa, E, 0x1E4B0, E + 0xD0, E + 0xE0, ta, tb); asked = 1;
            }
            if (planes) {
                HSQ(E + 0xB0, v); HSQ(E + 0xF0, t); HSQ(sp + 0x90, one); hk_planes(ctx, E, sp + 0x230, sp + 0x90);
                if (!((int32_t)(HW(0x27810) - HW(0x27800)) > 6991)) { HSQ(E + 32, zero); HS1(0x27800, planes); planes = 0; }
                const u128 twice = spu_fa(step, step), ahead = spu_fs(F(HW(sp + 0x90)), t); if (!HGT(step, ahead)) step = ahead;
                asked = HGT(twice, ahead) ? 1 : 0;
            }
        }
        if (!HGT(one, spu_fa(t, step))) break;
        dir = d; if (HGT(least, step)) step = least;
        u128 next = spu_fa(step, t); if (HGT(next, one)) next = one;
        hk_moved(ctx, times, ta, tb, next, sp + 0xB0, sp + 0xF0, sp + 0x130); const uint32_t nrm = sp + 0x90; hk_gjk(ctx, im, st, sa, sb, sp + 0x130, nrm);
        hk_load(ls, sp + 0xB0, T); const u128 n = HQ(nrm); HSQ(sep, hk_turn(T, n)); ONB(scratch);
        before = t; t = next; const u128 on = spu_fnms(n, HL(n, 3), HQ(scratch)); hk_load(ls, sp + 0x130, T); HSQ(E + 0x90, hk_back(T, spu_fs(on, T[3])));
        gap0 = gap; HSW(sep + 12, spu_fs(spu_fs(F(n._u32[3]), ra), rb)._u32[0]); hk_load(ls, sp + 0xF0, T); HSQ(E + 0x80, hk_back(T, HQ(sep))); moved = 1; changed = HW(st + 80) != 0;
    }
    goto done;
hit: {
        const u128 gap = F(HW(sep + 12)), dt = spu_fs(t, before), dg = spu_fs(gap, gap0), radii = spu_fa(ra, rb); const uint32_t nrm = sp + 0x130; u128 t0 = before, t1 = t, g0 = gap0, g1 = gap, at, off, T1[4];
        for (int i = 0; ; ) {                                                 /* back to when they were near_ apart */
            const u128 dg_ = spu_fs(g1, g0); const int flat = HGT(dg_, hk_neg(play)); const u128 d = flat ? F(0x3F000000u) : dg_, e = flat ? t0 : t1; int last = 0;
            if (HGT(play, hk_abs(spu_fs(g1, near_)))) { at = e; changed = 0; last = 1; }
            else {
                u128 k = hk_div(spu_fs(near_, g0), d), l; const u128 lo = F(0x3DCCCCCCu), hi = F(0x3F666666u);
                if (!HGT(k, lo)) { k = lo; l = spu_fs(one, k); } else if (HGT(hi, k)) l = spu_fs(one, k); else { k = hi; l = F(0x3DCCCCD0u); }
                at = spu_fma(t0, l, spu_fm(e, k));
            }
            hk_moved(ctx, times, ta, tb, at, sp + 0x170, sp + 0x1B0, sp + 0x1F0);
            if (changed) { hk_gjk(ctx, im, st, sa, sb, sp + 0x1F0, nrm); ONB(sp + 0x80); }
            else {
                hk_copy(ls, sp + 0xB0, sp + 0x1F0, 4); hk_load(ls, sp + 0xB0, T); for (int k = (int)HW(st + 16) - 1; ; k--) { HSQ(st + 0xE0 + 16 * k, hk_point(T, HQ(st + 0x120 + 16 * k))); if (k <= 0) break; }
                hk_load(ls, sp + 0x170, T); hk_feature(ls, st + 0x60, st + 0xE0, HW(st), HW(st + 16), hk_back(T, dir), sp + 0x80, nrm, scratch);
            }
            off = spu_fs(F(HW(nrm + 12)), radii); if (HGT(play, hk_abs(spu_fs(off, near_))) || last) break;
            t1 = e; if (nj_feq(t1._u32[0], t0._u32[0])) break;
            if (HGT(near_, off)) { t1 = at; g1 = off; } else { t0 = at; g0 = off; }
            if (++i == 10) break;
        }
        const u128 l0 = F(HW(sp + 0x260)), l1 = spu_fm(at, HQ(s + 0xB0)), late = HGT(l0, l1) ? l0 : l1, toi = spu_fa(late, HQ(s + 0x90));
        if (!HGT(HQ(O + 0xC40), toi) || !HGT(spu_fs(HQ(s + 0xA0), l0), toi)) goto done;
        hk_load(ls, sp + 0x170, T1); HSQ(sp + 0x40, hk_point(T1, HQ(sp + 0x80))); const u128 n0 = hk_turn(T1, HQ(nrm)); u128 n = hk_w(n0, off._u32[0]); HSQ(sp + 0x100, n); HSQ(sp + 0x60, n);
        HSQ(sp + 0xF0, spu_fma(n0, HL(spu_fs(hk_neg(ra), off), 0), HQ(sp + 0x40))); uint32_t said = 2, weld = 0;
#define IDS(p, c) do { nj_sh(ls, sp + 0x70, HW((p) + 12)); nj_sh(ls, sp + 0x72, (c) > 1 ? HW((p) + 28) : 0xFFFF); nj_sh(ls, sp + 0x74, (c) > 2 ? HW((p) + 44) : 0xFFFF); HB(sp + 32) = (uint8_t)(c); hk_arg(ls, sp + 0x70, HQ(sp + 0x70), 4); } while (0)
        if (HW(sb + 12) == 4) {
            IDS(st + 0x120, HW(st + 16)); ctx->gpr[8] = F(sa); ctx->gpr[9] = F(sp + 0x170); ctx->gpr[10] = F(sp + 0x60); hk_arg(ls, sp + 0xF0, HQ(sp + 0xF0), 12); hk_arg(ls, sp + 0x60, n, 16);
            hk_do(ctx, HW(0x27108), 0x1F2F0, sb, sp + 0x70, sp + 32, sp + 0xF0, sp + 0x1B0); weld = 1;
        } else if (HW(sa + 12) == 4) {
            IDS(st + 0x60, HW(st)); HSQ(sp + 0x90, spu_fma(n, HL(n, 3), HQ(sp + 0xF0))); HSQ(sp + 0x60, hk_flip(n)); ctx->gpr[8] = F(sb); ctx->gpr[9] = F(sp + 0x1B0); ctx->gpr[10] = F(sp + 0x60); hk_arg(ls, sp + 0x90, HQ(sp + 0x90), 12); hk_arg(ls, sp + 0x60, HQ(sp + 0x60), 16);
            hk_do(ctx, HW(0x27108), 0x1F5D8, sa, sp + 0x70, sp + 32, sp + 0x90, sp + 0x170); HSQ(sp + 0x60, hk_flip(HQ(sp + 0x60))); weld = 1;
        }
        hk_args_done(); if (weld) { said = HR(3); n = HQ(sp + 0x60); HSQ(sp + 0x100, n); if (!said && HB(lim + 70)) goto done; }
        const u128 P = HQ(sp + 0xF0), xa = spu_fs(P, hk_place(ls, ta, toi)), xb = spu_fs(P, hk_place(ls, tb, toi)), ca = hk_cross(wa, xa), cb = hk_cross(wb, xb);
        const u128 meet = hk_dot(spu_fs(spu_fa(spu_fs(zero, vel), ca), cb), n);
        if (said == 1 && HGT(meet, F(HW(0x26568) ^ 0x80000000u))) {          /* on an edge that is not one: when is it a face? */
            const uint32_t G = sp + 0x280; HSQ(G + 0xF0, at); const u128 yb = hk_cross(wb, n), ya = hk_cross(wa, n), bb = hk_dot(yb, yb), aa = hk_dot(ya, ya);
            HSQ(G + 0xE0, wb); HSQ(G + 0xD0, wa); HSQ(G + 0xB0, spu_fa(spu_fma(spu_fm(aa, F(hk_unit(aa))), HQ(ta + 0xA0), spu_fm(spu_fm(bb, F(hk_unit(bb))), HQ(tb + 0xA0))), hk_dot(vel, n)));
            HSQ(G, F(ta)); HSQ(G + 16, F(tb)); HSQ(G + 0xC0, vel); HSQ(G + 0xA0, F(times)); HSQ(G + 0x50, spu_fa(ra, rb));
            const uint32_t mine = hk_faces(ctx, sa, G, 0x1F068, G + 0xD0, G + 0xE0, ta, tb); HSQ(G + 0x90, HQ(st + 0x120)); hk_load(ls, sp + 0x1B0, T); HSQ(G + 0x80, hk_back(T, HQ(sp + 0x100)));
            if (mine) { HSQ(sp + 0x90, one); hk_planes(ctx, G, sp + 0x230, sp + 0x90); HS1(0x27800, mine); if (HGT(one, HQ(sp + 0x90))) HSQ(sp + 0xF0, hk_point(T1, HQ(sp + 0xA0))); }
        }
        u128 speed = meet; const u128 seen = hk_div(dg, dt), more = F(0x3F999999u);
        if (HGT(meet, seen)) {
            if (HGT(seen, spu_fm(meet, more))) speed = seen;
            else {
                const u128 P2 = HQ(sp + 0xF0), n2 = HQ(sp + 0x100), va = hk_dot(hk_cross(wa, spu_fs(P2, hk_place(ls, ta, toi))), n2), vb = hk_dot(hk_cross(wb, spu_fs(P2, hk_place(ls, tb, toi))), n2), line = hk_dot(spu_fs(zero, vel), n2);
                const u128 less = F(0xBF999999u), x = HGT(va, zero) ? spu_fa(line, hk_div(va, more)) : spu_fma(va, more, line), y = HGT(zero, vb) ? spu_fa(x, hk_div(vb, less)) : spu_fma(vb, less, x);
                speed = HGT(y, zero) ? zero : y;
            }
        }
        HSQ(sp + 0x30, F(spu_fm(speed, HQ(s + 0xC0))._u32[0])); HSW(sp + 0xB0, 0); HSW(sp + 0xB4, 0); HSW(sp + 0xB8, 0); HSW(sp + 0xC0, 0x43A08000u);
        HB(sp + 0x58) = (uint8_t)HW(st); HB(sp + 0x59) = (uint8_t)HW(st + 16); hk_ids(ls, st + 0x60, HW(st), sp + 0x50); hk_ids(ls, st + 0x120, HW(st + 16), sp + 0x50 + 2 * HW(st));
        hk_arg(ls, sp + 0xF0, HQ(sp + 0xF0), 16); hk_arg(ls, sp + 0x100, HQ(sp + 0x100), 16); hk_arg(ls, sp + 0x30, HQ(sp + 0x30), 4);
        ctx->gpr[8] = toi; ctx->gpr[9] = F(sp + 0xF0); ctx->gpr[10] = F(sp + 0x50); ctx->gpr[11] = F(sp + 0x30); ctx->gpr[12] = F(sp + 0xB0); hk_do(ctx, 0x7BC8, 0x1EDD4, HW(I + 48), a, b, s, O); hk_args_done();
        if (HR(3)) goto done;
        if (!nj_feq(HW(O + 0xC40), 0x7F7FFFEDu)) hk_do(ctx, 0x72B0, 0x1EE04, HW(I + 48), HW(O + 16), O + 0xC70, HR(6), HR(7));
        HS1(O + 0xC50, HW(sp + 0x30)); hk_copy(ls, O + 0xC20, sp + 0xF0, 2); HS1(O + 0xC40, toi._u32[0]); hk_copy(ls, O + 0xC70, sp + 0xB0, 3); HSQ(O + 0xC60, HQ(sp + 0x50));
    }
done:
    if (planes) HS1(0x27800, planes);
    if (HW(st + 80)) { HB(mem + 8) = (uint8_t)HW(st); HB(mem + 9) = (uint8_t)HW(st + 16); hk_ids(ls, st + 0x60, HW(st), mem); hk_ids(ls, st + 0x120, HW(st + 16), mem + 2 * HW(st)); }
    ctx->gpr[1] = was; ctx->gpr[0] = lr;
}
int hk_impact(spu_context* ctx) { hk_toi(ctx, HR(3), F(HR(4)), F(HR(5)), F(HR(6)), HR(7), HR(8), HR(9)); return 1; }
