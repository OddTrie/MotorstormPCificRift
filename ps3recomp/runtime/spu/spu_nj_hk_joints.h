/* The solver's joints (task A96C7480), included by spu_nj_hk_impl.h after spu_nj_hk_solve.h. 9568 is a small
 * interpreter: a joint is a program of commands, each a halfword and its numbers, that make rows. What it works
 * with is the two bodies' frames (three axes and the pivot); a row's impulse from last time is at k in local
 * store and at keep in main memory, 8 bytes a row. */
#define J_ONE F(0x3F800000u)
/* a motor in main memory: what is in byte 8 says how it pushes (1 to a place, 2 at a speed, 3 like a spring; 4 is the game's own) */
static int hs_motor_ok(uint32_t ea) { return !ea || (uint8_t)(vm_base[ea + 8] - 1) < 3; }
static const uint8_t hs_joint_size[28] = { 0, 0, 144, 48, 112, 2, 0, 0, 0, 0, 0, 0, 4, 4, 16, 20, 20, 12, 20, 80, 0, 0, 0, 0, 48, 0, 0, 32 };
static int hs_no(uint32_t op, uint32_t at) { (void)op; (void)at; return 0; }
static int hs_joint_ok(const uint8_t* ls, uint32_t p, uint32_t end) { const uint32_t from = p;        /* only commands that are written here */
    while (p < end) {
        const uint32_t op = HH(p); if (op > 27) return hs_no(op, p - from);
        if (!op) { p = (p + 15) & ~15u; if (!HH(p) && p < end) return hs_no(30, p - from); continue; }
        if (!hs_joint_size[op]) return hs_no(op, p - from);
        if (op == 18 && HB(p + 2) && !hs_motor_ok(HW(p + 16))) return hs_no(op, p - from);
        if (op == 19 && HB(p + 2)) for (int i = 0; i < 3; i++) if (!hs_motor_ok(HW(p + 64 + 4 * i))) return hs_no(op, p - from);
        p += hs_joint_size[op]; if (op == 24 && p < end) return hs_no(29, p - from);           /* what is there now is not what will be */
    }
    return 1;
}
static uint32_t hs_no_row(uint8_t* ls, uint32_t o, uint32_t rows) { ls[(o + 3) & 0x3FFFF] = 3; ls[(o + 4) & 0x3FFFF] = (uint8_t)rows; return o + 16; }
typedef struct { u128 dir, lo, hi, at, tau; } hs_limit;
static uint32_t hs_limit_row(uint8_t* ls, uint32_t o, uint32_t D, const hs_limit* l) {   /* AC60: an angle about dir, kept between two */
    const uint32_t A = HW(D + 0xA0), B = HW(D + 0xB0); const u128 ia = HQ(A + 0x30), ib = HQ(B + 0x30), rate = hk_neg(HL(HQ(D + 0x20), 0));
    const u128 tA[3] = { HQ(A + 0x50), HQ(A + 0x60), HQ(A + 0x70) }, tB[3] = { HQ(B + 0x50), HQ(B + 0x60), HQ(B + 0x70) };
    const u128 a = hk_turn(tA, l->dir), b = hk_turn(tB, spu_fs(F(0), l->dir)), w = HL(spu_fa(HS_TINY, hs_sum(hs_weight(a, b, ia, ib))), 0);
    HSQ(o, hk_w(a, hk_div(l->tau, w)._u32[0])); HSQ(o + 16, hk_w(b, spu_fm(spu_fm(rate, l->at), J_ONE)._u32[0]));
    HSW(o + 32, spu_fm(l->tau, spu_fm(rate, l->lo))._u32[0]); HSW(o + 36, spu_fm(l->tau, spu_fm(rate, l->hi))._u32[0]); HSW(o + 40, l->tau._u32[0]);
    ls[(o + 3) & 0x3FFFF] = 12; return o + 48;
}
static uint32_t hs_ball_rows(uint8_t* ls, uint32_t o, uint32_t D, u128 pa, u128 pb) {    /* B3B0: three rows that keep the pivots together */
    const uint32_t A = HW(D + 0xA0), B = HW(D + 0xB0); const u128 ia = HQ(A + 0x30), ib = HQ(B + 0x30), rate = HL(HQ(D + 0x70), 0), top = HL(HQ(D + 0x80), 0);
    const u128 tA[3] = { HQ(A + 0x50), HQ(A + 0x60), HQ(A + 0x70) }, tB[3] = { HQ(B + 0x50), HQ(B + 0x60), HQ(B + 0x70) };
    const u128 ra = spu_fs(pa, HQ(A + 0x40)), rb = spu_fs(pb, HQ(B + 0x40)), t = HL(hk_div(J_ONE, rate), 0);
    const u128 off = spu_fnms(hk_cross(ra, hk_back(tA, HQ(A + 0x20))), t, spu_fma(hk_cross(rb, hk_back(tB, HQ(B + 0x20))), t, spu_fs(pb, pa)));
    for (int i = 0; i < 3; i++, o += 48) {
        const u128 n = HQ(0x19430 + 16 * i), a = hk_turn(tA, hk_cross(ra, n)), b = hk_turn(tB, hk_cross(n, rb)), w = hs_effective(a, b, ia, ib);
        HSQ(o, hk_w(n, spu_fm(F(off._u32[i]), rate)._u32[0])); HSQ(o + 16, hk_w(a, hk_div(top, w)._u32[0])); HSQ(o + 32, hk_w(b, w._u32[0]));
        ls[(o + 3) & 0x3FFFF] = 5;
    }
    return o;
}
/* A960: the angle between an axis of each, with friction */
static int hs_cone(spu_context* ctx, uint32_t p, uint32_t D, const u128* a, const u128* b, uint32_t k, uint32_t keep, hs_limit* l) {
    uint8_t* const ls = ctx->ls; const u128 u = a[HB(p + 3)], v = b[HB(p + 4)], c = hk_cross(u, v), ss = HL(hs_sum(spu_fm(c, c)), 0);
    if (HGT(HS_TINY, ss)) return 0;
    const u128 s = hk_sqrt(ss); const uint32_t m = HB(p + 5), slip = HB(p + 6);
    u128 at = spu_fma(F(HW(0x184E0 + 4 * m)), hs_angle(s, HL(hs_sum(spu_fm(u, v)), 0)), F(HW(0x184D0 + 4 * m)));
    l->tau = spu_fm(HL(HQ(D + 0xE0), 0), F(HW(p + 16))); l->lo = F(HW(p + 8)); l->hi = F(HW(p + 12));
    l->dir = spu_fm(spu_fm(c, HL(hk_div(J_ONE, s), 0)), F(HW(0x184E0 + 4 * (1 - m))));
    if (slip > 1) {
        const u128 was = F(HW(k + slip)), push = hk_neg(F(HW(k + 4))), half = spu_fm(HL(HQ(D + 0x30), 0), F(0x3F000000u)), part = spu_fm(was, F(0x3D4CCCCCu));
        const u128 d = spu_fs(at, was), give = HGT(part, half) ? part : half, d2 = spu_fs(push, d); u128 now = spu_fs(was, give); at = spu_fa(give, d);
        const u128 room = spu_fm(spu_fa(half, spu_fa(give, give)), F(0x3F000000u));
        if (HGT(hk_neg(d2), room) && !spu_fceq(push, F(0))._u32[0]) { at = spu_fa(at, d2); now = spu_fs(now, d2); }
        if (HGT(HS_TINY, now)) now = HS_TINY;
        if (!HGT(F(0x3727C5ACu), hk_abs(spu_fs(now, was)))) { HSW(k + slip, now._u32[0]); hk_dma(ctx, k + slip, keep + slip, 4, 0x20); }
    }
    l->at = at; return 1;
}
/* EA30: what motor m asks of a row. e: 1 / its weight, last time's impulse and speed, how far from the target and what it moved */
typedef struct { u128 inv, was0, was1, far_, moved; } hs_ask;
typedef struct { u128 at, to, hi, lo, tau, damp; } hs_drive;
static hs_drive hs_motor(const uint8_t* ls, uint32_t m, uint32_t D, const hs_ask* e) {
    hs_drive r = { e->was1, F(0), F(HW(m + 16)), F(0), F(HW(m + 20)), F(HW(m + 20)) }; const uint32_t kind = HB(m + 8);
    if (kind == 1) {
        const u128 rate = HL(HQ(D + 0x30), 0), most = spu_fm(F(HW(m + 32)), rate), part = spu_fm(spu_fm(e->moved, F(HW(m + 28))), rate), rest = spu_fs(e->moved, part), size = hk_abs(e->moved);
        u128 v = e->moved; if (HGT(hk_abs(rest), most)) v = spu_fa(HGT(rest, F(0)) ? most : hk_neg(most), part);
        const u128 low = spu_fs(hk_neg(size), r.at), high = spu_fs(size, r.at); if (HGT(low, v)) v = low; else if (HGT(v, high)) v = high;
        r.to = spu_fm(spu_fa(v, e->far_), HL(HQ(D + 0x40), 0)); r.lo = hk_neg(r.hi); r.damp = F(HW(m + 24));
    } else if (kind == 2) {
        r.to = HB(m + 28) ? spu_fm(spu_fa(e->far_, e->moved), HL(HQ(D + 0x40), 0)) : F(HW(m + 24)); r.lo = F(HW(m + 12));
    } else {
        const u128 step = HL(HQ(D), 0), inv = hk_div(J_ONE, e->inv); u128 k = spu_fm(inv, spu_fm(step, spu_fm(step, F(HW(m + 20))))), c = spu_fm(inv, spu_fm(step, F(HW(m + 24))));
        if (HGT(k, J_ONE)) k = J_ONE; if (HGT(c, J_ONE)) c = J_ONE; if (HGT(F(0), k)) k = F(0); if (HGT(F(0), c)) c = F(0);
        r.at = spu_fa(e->far_, e->moved); r.lo = F(HW(m + 12)); r.tau = k; r.damp = c;
    }
    return r;
}
static uint32_t hs_drive_row(uint8_t* ls, uint32_t o, uint32_t D, u128 dir, uint32_t m, hs_ask* e) {
    const uint32_t A = HW(D + 0xA0), B = HW(D + 0xB0); const u128 ia = HQ(A + 0x30), ib = HQ(B + 0x30), rate = HL(HQ(D + 0x10), 0);
    const u128 tA[3] = { HQ(A + 0x50), HQ(A + 0x60), HQ(A + 0x70) }, tB[3] = { HQ(B + 0x50), HQ(B + 0x60), HQ(B + 0x70) };
    const u128 a = hk_turn(tA, dir), b = hk_turn(tB, spu_fs(F(0), dir)); e->inv = hk_div(J_ONE, HL(spu_fa(HS_TINY, hs_sum(hs_weight(a, b, ia, ib))), 0));
    const hs_drive r = hs_motor(ls, m, D, e);
    HSQ(o, hk_w(a, e->inv._u32[0])); HSQ(o + 16, hk_w(b, spu_fm(r.at, HL(HQ(D + 0x20), 0))._u32[0]));
    HSW(o + 32, spu_fm(r.hi, rate)._u32[0]); HSW(o + 36, spu_fm(r.lo, rate)._u32[0]); HSW(o + 40, r.to._u32[0]); HSW(o + 44, r.tau._u32[0]); HSW(o + 48, r.damp._u32[0]);
    ls[(o + 3) & 0x3FFFF] = 14; return o + 64;
}
/* the middle of two axes and how far the other two are turned about it */
static u128 hs_twist(u128 ai, u128 bi, u128 aj, u128 bj, u128* dir, u128* half) {
    const u128 sum = spu_fa(bi, ai), ss = HL(hs_sum(spu_fm(sum, sum)), 0), len = spu_fm(ss, F(hk_unit(ss))); *half = F(0); *dir = bi;
    if (HGT(len, F(0x24E69594u))) { *half = spu_fm(len, F(0x3F000000u)); *dir = spu_fm(sum, HL(hk_div(J_ONE, len), 0)); }
    const u128 c = hk_cross(*dir, bj), d = hk_cross(c, *dir); return hs_angle(HL(hs_sum(spu_fm(c, aj)), 0), HL(hs_sum(spu_fm(d, aj)), 0));
}
static u128 hs_near_turn(u128 x, u128 was) {         /* x, whole turns nearer to was */
    const u128 pi = F(0x40490FDAu), two = F(0x40C90FDAu);
    const int bx = (x._u32[0] >> 23 & 255) >= 147, bw = (was._u32[0] >> 23 & 255) >= 147; if (bw) was = x = F(0); else if (bx) x = was;   /* past any count: the loops would never end */
    while (HGT(spu_fs(was, x), pi)) x = spu_fa(x, two);
    while (HGT(spu_fs(x, was), pi)) x = spu_fs(x, two);
    return x;
}
/* A190: three powered axes, each to where N says: ang where it is, want where it should be */
static uint32_t hs_ragdoll(spu_context* ctx, uint32_t p, uint32_t D, const u128* N, const u128* a, const u128* b, uint32_t k, uint32_t keep, uint32_t m, uint32_t o) {
    uint8_t* const ls = ctx->ls; u128 T[3], v, half; int fresh = 0; const uint32_t seen = (uint32_t)(int32_t)(int16_t)HH(p + 4), last = (uint32_t)(int32_t)(int16_t)HH(p + 6);
    for (int i = 0; i < 3; i++) T[i] = hk_turn(N, HQ(p + 16 + 16 * i));
    for (uint32_t i = 0; i < 3; i++) {
        const uint32_t ea = HW(p + 64 + 4 * i), j = i ? 0 : 1, at = k + last + 4 * i, flag = k + seen + i; if (!ea) { o = hs_no_row(ls, o, 1); continue; }
        hk_dma(ctx, m, ea, 48, 0x40); hk_fence(ctx, 14);
        const u128 ang = hs_twist(a[i], b[i], a[j], b[j], &v, &half), want = hs_twist(T[i], b[i], T[j], b[j], &v, &half);
        if (!HB(flag)) { HSW(at, ang._u32[0]); hk_dma(ctx, at, keep + last + 4 * i, 4, 0x20); ls[flag & 0x3FFFF] = 1; fresh = 1; }
        const u128 was = F(HW(at)); hs_ask e = { F(0), F(HW(k + 8 * i)), F(HW(k + 8 * i + 4)), spu_fs(want, was), spu_fs(was, ang) };
        o = hs_drive_row(ls, o, D, v, m, &e);
        if (!spu_fceq(F(HW(at)), want)._u32[0]) { HSW(at, want._u32[0]); hk_dma(ctx, at, keep + last + 4 * i, 4, 0x20); }
    }
    if (fresh) hk_dma(ctx, k + seen, keep + seen, 4, 0x20);
    return o;
}
/* C434: one powered axis */
static uint32_t hs_axle(spu_context* ctx, uint32_t p, uint32_t D, const u128* a, const u128* b, uint32_t k, uint32_t keep, uint32_t m, uint32_t o) {
    uint8_t* const ls = ctx->ls; const uint32_t i = HB(p + 3), y = HB(0x184C1 + i) >> 4, z = HB(0x184C2 + i) >> 4, seen = (uint32_t)(int32_t)(int16_t)HH(p + 4), last = (uint32_t)(int32_t)(int16_t)HH(p + 6), sh = HH(p + 8);
    hk_dma(ctx, m, HW(p + 16), 48, 0x40); hk_fence(ctx, 14);
    u128 x = hs_angle(HL(hs_sum(spu_fm(b[z], a[y])), 0), HL(hs_sum(spu_fm(hk_cross(b[z], b[i]), a[y])), 0)); const u128 to = F(HW(p + 12));
    if (sh) x = hs_near_turn(x, spu_fm(F(HW(k + (uint32_t)(int32_t)(int16_t)sh + 4)), F(0xBF800000u)));
    const uint32_t at = k + last, flag = k + seen; if (!HB(flag)) HSW(at, x._u32[0]);
    const u128 was = F(HW(at)); hs_ask e = { F(0), F(HW(k)), F(HW(k + 4)), spu_fs(to, was), spu_fs(was, x) };
    o = hs_drive_row(ls, o, D, a[i], m, &e);
    if (HB(flag) && spu_fceq(F(HW(at)), to)._u32[0]) return o;
    HSW(at, to._u32[0]); if (!HB(flag)) { ls[flag & 0x3FFFF] = 1; hk_dma(ctx, flag, keep + seen, 1, 0x20); }
    hk_dma(ctx, at, keep + last, 4, 0x20); ls[flag & 0x3FFFF] = 1; return o;
}
int hs_joints(spu_context* ctx) {                   /* 09568: the r4 bytes of commands at r3, what they are about at r5, rows at *r6 */
    uint8_t* const ls = ctx->ls; const uint32_t start = HR(3), len = HR(4), end = start + len, from = HR(5), out = HR(6), sp = HR(1) - 1808, D = sp + 0x3D0;
    const u128 r3 = ctx->gpr[3]; uint32_t p = start; if (!hs_joint_ok(ls, p, end)) return 0;
    for (uint32_t i = 0; i < 352; i += 16) HSQ(D + i, HQ(from + i));
    const uint32_t axis = 0x184C0; uint32_t o = HW(out), k = HW(D + 0x110), keep = HW(D + 0x140); u128 a[4], b[4], M[4], N[4];
    hk_load(ls, HW(D + 0xC0), M); hk_load(ls, HW(D + 0xD0), N); for (int i = 0; i < 4; i++) { a[i] = M[i]; b[i] = N[i]; }
    ls[(o + 3) & 0x3FFFF] = 1; nj_sh(ls, o + 4, HW(D + 0x120)); nj_sh(ls, o + 6, HW(D + 0x130)); HSW(o + 8, keep); HSW(o + 12, HW(D + 0x100)); ls[(o + 1) & 0x3FFFF] = 8; o += 16;
    while (p < end) {
        const uint32_t op = HH(p); hs_limit l;
        switch (op) {
        case 0: p = (p + 15) & ~15u; continue;
        case 2: case 4: {                            /* the frames, in the bodies: with their pivots, or not */
            const uint32_t q = p + (op == 2 ? 80 : 64); for (int i = 0; i < 4; i++) { a[i] = hk_turn(M, HQ(p + 16 + 16 * i)); b[i] = hk_turn(N, HQ(q + 16 * i)); }
            if (op == 2) { a[3] = spu_fa(a[3], M[3]); b[3] = spu_fa(b[3], N[3]); }
            break; }
        case 3: a[3] = hk_point(M, HQ(p + 16)); b[3] = hk_point(N, HQ(p + 32)); break;
        case 5: o = hs_ball_rows(ls, o, D, a[3], b[3]); k += 24; keep += 24; break;
        case 12: case 13: {                          /* two axes kept at right angles: about two of them, or a list */
            const uint32_t t = sp + 0x40; HS1(out, o);
            if (op == 12) {
                const uint32_t i = axis + HB(p + 2), y = HB(i + 1) >> 4, z = HB(i + 2) >> 4;
                HSQ(t, a[HB(p + 2)]); HSQ(t + 32, b[y]); HSQ(t + 16, b[z]); hs_call(ctx, hs_hinge, 1808, t, D, out, 0, 0, 0);
                HSQ(t + 32, b[z]); HSQ(t + 16, spu_fs(F(0), b[y])); hs_call(ctx, hs_hinge, 1808, t, D, out, 0, 0, 0); k += 16; keep += 16;
            } else {
                const uint32_t i = axis + HB(p + 2), n = HB(p + 3);
                for (uint32_t j = 0; j < n; j++) { HSQ(t + 16, a[HB(i + j) >> 4]); HSQ(t, a[HB(i + j + 1) >> 4]); HSQ(t + 32, b[HB(i + j + 2) >> 4]); hs_call(ctx, hs_hinge, 1808, t, D, out, 0, 0, 0); }
                k += 8 * n; keep += 8 * n;
            }
            o = HW(out); break; }
        case 14:                                     /* ADFC: a turn about an axis, held within limits */
            if (HB(p + 2)) {
                const uint32_t i = HB(p + 3); const u128 y = a[HB(axis + i + 1) >> 4], z = b[HB(axis + i + 2) >> 4];
                l.dir = a[i]; l.tau = spu_fm(HL(HQ(D + 0xE0), 0), F(HW(p + 12))); l.lo = F(HW(p + 4)); l.hi = F(HW(p + 8));
                const u128 x = hs_near_turn(hs_angle(HL(hs_sum(spu_fm(z, y)), 0), HL(hs_sum(spu_fm(hk_cross(z, b[i]), y)), 0)), spu_fm(F(HW(k + 4)), F(0xBF800000u)));
                l.at = x; o = hs_limit_row(ls, o, D, &l);
            } else o = hs_no_row(ls, o, 1);
            k += 8; keep += 8; break;
        case 15: {                                   /* AA78: a twist, about the middle of two axes */
            const uint32_t i = HB(p + 3), j = HB(p + 4); u128 half; l.at = hs_twist(a[i], b[i], a[j], b[j], &l.dir, &half); l.lo = F(HW(p + 8)); l.hi = F(HW(p + 12));
            l.tau = spu_fm(spu_fm(spu_fm(HL(HQ(D + 0xE0), 0), F(HW(p + 16))), half), half); o = hs_limit_row(ls, o, D, &l); k += 8; keep += 8; break; }
        case 16: o = hs_cone(ctx, p, D, a, b, k, keep, &l) ? hs_limit_row(ls, o, D, &l) : hs_no_row(ls, o, 1); k += 8; keep += 8; break;
        case 17: {                                   /* A888: friction about some axes */
            const uint32_t n = HB(p + 4), t = sp + 0x270; const u128 most = F(HW(p + 8));
            if (HB(p + 2) && !spu_fceq(most, F(0))._u32[0]) {
                for (int i = 0; i < 4; i++) HSQ(sp + 0xE0 + 16 * i, a[i]);
                HSW(t, sp + 0xE0 + 16 * HB(p + 3)); HSW(t + 16, k); HSQ(t + 32, most); HSW(t + 48, n); HS1(out, o); hs_call(ctx, hs_motors, 1808, t, D, out, 0, 0, 0); o = HW(out);
            } else o = hs_no_row(ls, o, n);
            k += 8 * n; keep += 8 * n; break; }
        case 18: o = HW(p + 16) && HB(p + 2) ? hs_axle(ctx, p, D, a, b, k, keep, sp + 0x40, o) : hs_no_row(ls, o, 1); k += 8; keep += 8; break;
        case 19: o = HB(p + 2) ? hs_ragdoll(ctx, p, D, N, a, b, k, keep, sp + 0x270, o) : hs_no_row(ls, o, 3); k += 24; keep += 24; break;
        case 24: {                                   /* 9E88: contacts or a joint, with the bodies' masses scaled */
            const u128 sa = F(HW(p + 32)), sb = F(HW(p + 36)); const uint32_t C = sp + 0x270, size = HH(p + 18), ea = HW(p + 20), A = HW(D + 0xA0), B = HW(D + 0xB0), h = o - 16;
            HS1(D + 0x110, k); HS1(D + 0x140, keep); for (uint32_t i = 0; i < 352; i += 16) HSQ(C + i, HQ(D + i));
            HS1(C + 0x150, ea); hk_dma(ctx, p, ea, size, 0x40); hk_fence(ctx, 14);
            ls[(h + 3) & 0x3FFFF] = 1; nj_sh(ls, h + 4, HW(C + 0x120)); nj_sh(ls, h + 6, HW(C + 0x130)); HSW(h + 8, 0); HSW(h + 12, HW(C + 0x100)); ls[(h + 1) & 0x3FFFF] = 0;
            const uint32_t to[2] = { sp + 0x1F0, sp + 0x170 }, body[2] = { A, B };
            for (int i = 0; i < 2; i++) { for (uint32_t j = 0; j < 128; j += 16) HSQ(to[i] + j, HQ(body[i] + j)); HSQ(to[i] + 0x30, spu_fm(HQ(body[i] + 0x30), i ? sb : sa)); }
            HS1(C + 0xA0, to[0]); HS1(C + 0xB0, to[1]);
            HSQ(o, HQ(to[0] + 0x30)); HSQ(o + 16, HQ(to[1] + 0x30)); ls[(o + 3) & 0x3FFFF] = 23; HS1(out, o + 32);
            if (HH(p) == 22) hs_call(ctx, hs_contacts, 1808, p, C, 0x01000000u, out, 0, 0); else hk_guest(ctx, 0x9568, 0xBDD4, 1808, p, size, C, out, 0);
            o = HW(out); HSQ(o, HQ(A + 0x30)); HSQ(o + 16, HQ(B + 0x30)); ls[(o + 3) & 0x3FFFF] = 23; o += 32; break; }
        case 27: o -= 16; break;
        }
        p += hs_joint_size[op];
    }
    HS1(out, o); ctx->gpr[3] = r3; return 1;
}

/* --- the bodies' data for the rows, and boxes of shapes made of parts --- */
int hs_gather(spu_context* ctx) {                   /* 08490: r5 bodies, at r6 + *r4: their speeds, slowed, and what a row needs of them, 128 bytes each at r7 */
    uint8_t* const ls = ctx->ls; const uint32_t d = HR(3), list = HR(4), base = HR(6), n = HR(5); uint32_t r = HR(7); if ((int32_t)n <= 0) return hk_ret(ctx, r);
    for (uint32_t i = 0; i < n; i++, r += 128) {
        const uint32_t b = base + HW(list + 4 * i), kind = HB(b + 8); if (kind > 9 || kind == 1) continue;
        if (kind == 7) { for (uint32_t j = 16; j < 128; j += 16) HSQ(r + j, F(0)); ls[r & 0x3FFFF] = 1; ls[(r + 1) & 0x3FFFF] = 1; continue; }
        const int plain = kind == 2 || kind == 3 || kind == 9 || kind == 6; u128 x = F(0); x._u32[0] = 0x3F800000u;
        if (plain) { HSQ(r + 0x50, x); x._u32[0] = 0; x._u32[1] = 0x3F800000u; HSQ(r + 0x60, x); x._u32[1] = 0; x._u32[2] = 0x3F800000u; HSQ(r + 0x70, x); }
        ls[(r + 1) & 0x3FFFF] = (uint8_t)plain; ls[r & 0x3FFFF] = kind == 6 ? 1 : kind == 9 ? 2 : 0;
        if (kind == 6) { HSQ(r + 0x30, F(0)); HSQ(r + 0x40, HQ(b + 0x60)); HSQ(r + 0x20, HQ(b + 0xE0)); HSQ(r + 0x10, HQ(b + 0xD0)); continue; }
        const u128 rate = HL(HQ(d + 0x20), 0), damp = HQ(b + 0xB0); u128 f = spu_fnms(rate, HL(damp, 1), J_ONE), g = spu_fnms(rate, HL(damp, 2), J_ONE); if (HGT(F(0), f)) f = F(0); if (HGT(F(0), g)) g = F(0);
        const u128 v = spu_fm(HQ(b + 0xD0), f), w = spu_fm(HQ(b + 0xE0), g); HSQ(b + 0xD0, v); HSQ(b + 0xE0, w);
        HSQ(r + 0x10, v); HSQ(r + 0x30, HQ(b + 0xC0));
        const u128 t = HL(spu_fm(spu_fs(F(HW(d)), F(HW(b + 0x5C))), F(HW(b + 0x6C))), 0); HSQ(r + 0x40, spu_fma(t, HQ(b + 0x60), spu_fm(spu_fs(J_ONE, t), HQ(b + 0x50))));
        if (plain) HSQ(r + 0x20, w); else { hs_turned(ls, r + 0x50, b + 16); const u128 m[3] = { HQ(r + 0x50), HQ(r + 0x60), HQ(r + 0x70) }; HSQ(r + 0x20, hk_turn(m, w)); }
        HSW(r + 4, HB(b + 0xBE));
    }
    return hk_ret(ctx, r);
}
static void hs_place_at(spu_context* ctx, uint32_t m, uint32_t sp, uint32_t out, u128 part) {     /* the motion's matrix when this part of the step is done */
    uint8_t* const ls = ctx->ls; const u128 from = F(HW(m + 0x4C)), t = HL(spu_fm(spu_fs(spu_fa(part, from), from), F(HW(m + 0x5C))), 0), s = spu_fs(J_ONE, t), q = spu_fma(t, HQ(m + 0x70), spu_fm(s, HQ(m + 0x60)));
    HSQ(sp + 32, spu_fm(q, F(hk_unit(HL(hs_sum4(spu_fm(q, q)), 0))))); hs_call(ctx, hs_matrix, 320, out, sp + 32, 0, 0, 0, 0);
    u128 c[4]; hk_load(ls, out, c); HSQ(out + 48, spu_fs(spu_fma(t, HQ(m + 0x50), spu_fm(s, HQ(m + 0x40))), hk_turn(c, HQ(m + 0x80))));
}
int hs_place(spu_context* ctx) {                    /* 14488: motion r3 at the step's start, and the other way round, for the box function at r4 */
    uint8_t* const ls = ctx->ls; const uint32_t m = HR(3), to = HR(4), sp = HR(1) - 320; const u128 r3 = ctx->gpr[3], turn = HL(HQ(m + 0x90), 3), rate = F(HW(m + 0x5C)), piece = F(0x3EC90FDAu);
    HS1(to, m); hs_call(ctx, hs_inverse, 320, to + 352, m, 0, 0, 0, 0); hs_place_at(ctx, m, sp, to + 288, F(0)); ctx->gpr[3] = r3;
    if (spu_fceq(rate, F(0))._u32[0]) { HSQ(to + 0x110, F(0)); return 1; }                    /* no step */
    const u128 step = hk_div(J_ONE, rate);
    if (HGT(turn, F(0x3F490FDAu))) {                                                          /* it turns far: so many matrices on the way */
        const u128 n = hk_div(spu_fa(turn, piece), piece), each = hk_div(J_ONE, n); uint32_t k = 0; u128 at = J_ONE;
        do { const uint32_t out = to + 16 + 64 * k++; hs_place_at(ctx, m, sp, out, spu_fm(step, spu_fm(each, at))); HSW(out + 60, 0x3F8A8C15u); at = spu_fa(at, F(0x40000000u)); } while (HGT(n, at) && k < 4);
        HSQ(to + 0x110, F(k)); ctx->gpr[3] = r3; return 1;
    }
    const u128 sq = spu_fm(turn, turn);
    if (HGT(turn, piece)) { hs_place_at(ctx, m, sp, to + 16, spu_fm(step, F(0x3F000000u))); HSW(to + 76, hk_div(J_ONE, spu_fma(spu_fm(sq, F(0x3E800000u)), F(0xBF000000u), J_ONE))._u32[0]); }
    else { for (int i = 0; i < 4; i++) HSQ(to + 16 + 16 * i, HQ(to + 288 + 16 * i)); HSW(to + 76, hk_div(J_ONE, spu_fma(sq, F(0xBF000000u), J_ONE))._u32[0]); }
    HSQ(to + 0x110, F(1)); ctx->gpr[3] = r3; return 1;
}
/* a box now (lo, hi) and on its way (l, h) as the space keeps it: whole steps, and how much further each way in a byte, times 1 << e */
static void hs_box_out(uint8_t* ls, uint32_t s, uint32_t to, u128 lo, u128 hi, u128 l, u128 h) {
    const u128 S0 = HQ(s + 0x60), S1 = HQ(s + 0x70), k = HQ(s + 0x80), I0 = hs_grid(ls, spu_fm(spu_fa(lo, S0), k)), J0 = hs_grid(ls, spu_fm(spu_fa(hi, S1), k)), I = hs_grid(ls, spu_fm(spu_fa(l, S0), k)), J = hs_grid(ls, spu_fm(spu_fa(h, S1), k));
    int32_t dl[3], dh[3], all = 0; uint32_t e = 0; HSQ(to, I0); HSQ(to + 16, J0);
    for (int j = 0; j < 3; j++) { dl[j] = (int32_t)(I0._u32[j] - I._u32[j]); dh[j] = (int32_t)(J._u32[j] - J0._u32[j]); all |= dl[j] | dh[j]; }
    while (all > 2047) { all = (int32_t)((uint32_t)all >> 4); e += 4; }
    while (all > 255) { all >>= 1; e++; }
    for (int j = 0; j < 3; j++) { ls[(to + 12 + j) & 0x3FFFF] = (uint8_t)(dl[j] >> e); ls[(to + 28 + j) & 0x3FFFF] = (uint8_t)(dh[j] >> e); }
    ls[(to + 15) & 0x3FFFF] = (uint8_t)e;
}
int hs_parts(spu_context* ctx) {                    /* 13040: the boxes of shape r3's parts at r10, 32 bytes each, and the box around them all at r9 */
    uint8_t* const ls = ctx->ls; const uint32_t shape = HR(3), s = HR(4), T = HR(5), m = HR(6), to = HR(9), out = HR(10), n = HW(shape + 0x1C), sp = HR(1) - 704, box = sp + 64;
    const u128 slack = ctx->gpr[8], memq = HQ(0x19490); if ((int32_t)n <= 0) return 0; const uint32_t mem = memq._u32[0], list = out + 16 * n;
    hk_scratch(mem + 1024, 160); hk_scratch(mem + 2208, 160);                      /* how it takes turns with two sets of four */
    hk_dma(ctx, list, HW(shape + 0x18), 16 * n, 0x40); HSQ(0x19490, hs_plus(memq, 2432));
    u128 lo = HQ(HR(7)), hi = lo, l = lo, h = lo;
#define HS_PART(i) ((i) > 255 || HW(shape + 0x50 + 4 * ((i) >> 5)) >> ((i) & 31) & 1)       /* is it switched on */
#define J_MIN(a, b) spu_selb(a, b, spu_fcgt(a, b))
#define J_MAX(a, b) spu_selb(b, a, spu_fcgt(a, b))
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t b = out + 32 * i, c = mem + 256 * (i & 3) + 1184 * (i >> 2 & 1);
        if (!(i & 3)) for (uint32_t j = i ? i + 4 : 0; j < i + 8 && j < n; j++) if (HS_PART(j)) hk_dma(ctx, mem + 256 * (j & 3) + 1184 * (j >> 2 & 1), HW(list + 16 * j), 256, 0x40);   /* the next four too */
        if (!HS_PART(i)) { for (int j = 0; j < 8; j++) HSW(b + 4 * j, j < 3 ? 0x7FFFFFFFu : 0); continue; }
        hk_guest(ctx, HW(0x18FC0 + 64 * HW(c + 12) + 24), 0x13438, 704, c, m, slack._u32[0], box, 0); hs_call(ctx, hs_bounds, 704, T, box, sp + 96, 0, 0, 0);
        const u128 a = HQ(box), d = HQ(box + 16), e = HQ(sp + 96), f = HQ(sp + 112); lo = J_MIN(lo, a); hi = J_MAX(hi, d); l = J_MIN(l, e); h = J_MAX(h, f); hs_box_out(ls, s, b, a, d, e, f);
    }
    hs_box_out(ls, s, to, lo, hi, l, h); HSQ(0x19490, memq); return 1;
}
int hs_hand_in(spu_context* ctx) {                  /* 05E00: a job: the data of some bodies, for the solver */
    uint8_t* const ls = ctx->ls; const u128 a0 = ctx->gpr[3], a1 = ctx->gpr[4], a3 = ctx->gpr[6], memq = HQ(0x19490); const uint32_t J = HR(5), sp = HR(1) - 1008, clock = HW(0x194C0), first = HH(J + 16), n = HH(J + 18), mem = memq._u32[0];
    if (HW(clock + 0x30) > HW(clock + 0x10)) return 0;                            /* times are being kept */
    hk_dma(ctx, sp + 0xB0, HW(J + 12) + 4 * first, (4 * n + 15) & ~15u, 0x40); hk_dma(ctx, sp + 0x20, HW(J + 8), 144, 0x40); const uint32_t rows = HW(sp + 0x50) + 128 + 128 * first;
    HSQ(0x19490, hs_plus(memq, 3584));
    for (uint32_t i = 0; i < 8; i++) { const uint32_t b = mem + 1792 * (i >> 2); HSW(b + 4 * (i & 3), b + 640 + 288 * (i & 3)); }
    for (uint32_t i = 0; i < n; i += 4) {
        const uint32_t b = mem + (i & 4 ? 0 : 1792), c = n - i > 4 ? 4 : n - i;
        for (uint32_t j = 0; j < c; j++) { hk_dma(ctx, b + 640 + 288 * j, HW(sp + 0xB0 + 4 * (i + j)) + 208, 288, 0x40); }
        hs_call(ctx, hs_gather, 1008, a0._u32[0], b, c, 0, b + 128, 0); hk_dma(ctx, b + 128, rows + 128 * i, 128 * c, 0x20);
    }
    hk_scratch(mem + 16, 112); hk_scratch(mem + 1808, 112);                        /* its lists of transfers */
    HSQ(0x19490, memq); ctx->gpr[8] = a3; hk_guest(ctx, 0x16930, 0x6390, 1008, a1._u32[0], 3, J, J, 0); return 1;
}
