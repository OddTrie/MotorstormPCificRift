/* The physics step of a vehicle, see spu_nj_car.h. Included by spu_njob.c only. */
#define K(x) nj_splat(x)
#define ONE K(0x3F800000u)
#define ONEP K(0x3F800001u)
#define W(a) nj_w(ls, (a))
#define F(a) nj_splat(nj_w(ls, (a)))
#define Q(a) nj_q(ls, (a))
#define SW(a, v) nj_sw(ls, (a), (v))
#define P(a, v) nj_sw(ls, (a), (v)._u32[0])
#define SQ(a, v) nj_sq(ls, (a), (v))
#define SXYZ(a, v) do { const uint32_t a_ = (a); nj_sq(ls, a_, fx_xyz(v, W(a_ + 12))); } while (0)     /* w stays */
#define GT(a, b) nj_gt((a)._u32[0], (b)._u32[0])
#define NEG(v) spu_xor(v, K(0x80000000u))
#define ABS(v) spu_and(v, K(0x7FFFFFFFu))
#define LANE(v, k) fx_l(v, k)

/* v / d, the shorter way the game takes when d is one number for a whole vector */
NJ_I u128 ca_by(u128 v, u128 d) { const u128 r = fx_rc(d), q = spu_fm(v, r); return spu_fma(spu_fnms(d, r, ONEP), q, q); }
NJ_I void ca_sincos(u128 a, u128* s, u128* c) {
    const u128 q = spu_fm(a, K(0x3F22F983u)), n = spu_cflts(spu_fa(q, spu_selb(K(0x3F000000u), q, K(0x80000000u))), 173), f = spu_csflt(n, 155);
    const u128 x = spu_fnms(f, K(0x33A22168u), spu_fnms(f, K(0x3FC90FD9u), a)), y = spu_fm(x, x);
    const u128 co = spu_fma(spu_fma(spu_fma(y, K(0xBAB24992u), K(0x3D2AA035u)), y, K(0xBEFFFFDFu)), y, ONE);
    const u128 si = spu_fma(spu_fma(spu_fma(y, K(0xB94C8C6Du), K(0x3C088342u)), y, K(0xBE2AAAA1u)), spu_fm(y, x), x);
    const uint32_t k = n._u32[0], j = k + 1;
    *s = k & 1 ? co : si; if (k & 2) *s = NEG(*s);
    *c = j & 1 ? co : si; if (j & 2) *c = NEG(*c);
}
NJ_I u128 ca_asin(u128 v) {
    const u128 a = ABS(v); const int big = GT(a, K(0x3F000000u));
    const u128 x = big ? spu_fma(a, K(0xBF000000u), K(0x3F000000u)) : spu_fm(a, a), r = big ? spu_fm(cl_len(x), K(0xC0000000u)) : a;
    const u128 d = spu_fma(spu_fa(x, K(0xC0B18D0Bu)), x, K(0x40B350B7u)), n = spu_fm(spu_fm(r, x), spu_fma(x, K(0xBF012065u), K(0x3F6F163Fu)));
    u128 y = spu_fa(r, ca_by(n, d)); if (big) y = spu_fa(y, K(0x3FC90FDAu));
    return GT(v, K(0)) ? y : NEG(y);
}
NJ_I u128 ca_turn(const u128* r, u128 v) { return spu_fma(r[2], LANE(v, 2), spu_fma(r[1], LANE(v, 1), spu_fm(r[0], LANE(v, 0)))); }

/* ---- the drive train: what the parts answer ---- */
enum { CA_WHEEL = 0xC0B8, CA_GEARS = 0xC0E8, CA_DIFF = 0xC118 };
NJ_I u128 ca_ratio(const uint8_t* ls, uint32_t g) { return spu_fm(F(g + 4 * W(g + 0x4C) + 8), F(g + 0x24)); }
NJ_I int ca_shifting(const uint8_t* ls, uint32_t g) { return nj_b(ls, g + 0x51) || nj_b(ls, g + 0x52); }
/* how fast it turns */
static u128 ca_speed(uint8_t* ls, uint32_t o, u128 old) {
    const uint32_t kind = W(o);
    if (kind == CA_WHEEL) return F(o + 4);
    if (kind == CA_GEARS) {
        u128 v = spu_fm(ca_speed(ls, W(o + 0x64), old), ca_ratio(ls, o));
        if (ca_shifting(ls, o)) {
            const u128 t = spu_fm(F(o + 0x54), K(0x42700000u)), d = GT(ONE, t) ? ONE : t;
            v = spu_fa(old, fx_div(spu_fs(v, old), d));
        }
        P(o + 0x3C, v); return v;
    }
    const uint32_t n = W(o + 0x10); u128 sum = K(0), all = K(0);
    for (uint32_t i = 0, k = o; i < n; i++, k += 24) { sum = spu_fma(F(k + 0x20), ca_speed(ls, W(k + 0x14), F(o + 0x74)), sum); all = spu_fa(all, F(k + 0x20)); }
    return fx_div(sum, all);
}
/* the torque the road puts on it */
static u128 ca_load(uint8_t* ls, uint32_t o) {
    const uint32_t kind = W(o);
    if (kind == CA_WHEEL) return F(o + 0x29C);
    if (kind == CA_GEARS) return ca_shifting(ls, o) ? K(0) : fx_div(ca_load(ls, W(o + 0x64)), ca_ratio(ls, o));
    const uint32_t n = W(o + 0x10); u128 sum = K(0);
    for (uint32_t i = 0; i < n; i++) sum = spu_fa(sum, ca_load(ls, W(o + 24 * i + 0x14)));
    return sum;
}
static void ca_drive(uint8_t* ls, uint32_t o, u128 torque) {
    const uint32_t kind = W(o);
    if (kind == CA_WHEEL) { P(o + 0x2A0, torque); return; }
    if (kind == CA_GEARS) { P(o + 0x58, torque); ca_drive(ls, W(o + 0x64), ca_shifting(ls, o) ? K(0) : spu_fm(torque, ca_ratio(ls, o))); return; }
    const uint32_t n = W(o + 0x10); u128 sum = K(0), all = K(0); if (!n) return;
    for (uint32_t i = 0; i < n; i++) { sum = spu_fa(sum, ca_speed(ls, W(o + 24 * i + 0x14), F(o + 0x74))); all = spu_fa(all, F(o + 24 * i + 0x20)); }
    const u128 mean = fx_div(sum, spu_cuflt(K(n), 155)), part = fx_div(ONE, all);
    for (uint32_t i = 0; i < n; i++) {                  /* the slower wheel gets more */
        const uint32_t k = o + 24 * i, c = W(k + 0x14);
        const u128 t = spu_fma(F(o + 8), spu_fs(mean, ca_speed(ls, c, F(o + 0x74))), torque);
        ca_drive(ls, c, spu_fm(part, spu_fm(t, F(k + 0x20))));
    }
}
static u128 ca_inertia(uint8_t* ls, uint32_t o) {
    const uint32_t kind = W(o);
    if (kind == CA_WHEEL) return F(o + 0x2C);
    if (kind == CA_GEARS) { const u128 r = ca_ratio(ls, o); return fx_div(ca_inertia(ls, W(o + 0x64)), spu_fm(r, r)); }
    const uint32_t n = W(o + 0x10); if (!n) return fx_div(ONE, K(0));
    u128 sum = K(0), all = K(0);
    for (uint32_t i = 0; i < n; i++) { const u128 w = F(o + 24 * i + 0x20); all = spu_fa(all, w); sum = spu_fa(sum, fx_div(spu_fm(w, w), ca_inertia(ls, W(o + 24 * i + 0x14)))); }
    return fx_div(ONE, fx_div(sum, spu_fm(all, all)));
}
static void ca_push(uint8_t* ls, uint32_t o, u128 by) {
    const uint32_t kind = W(o);
    if (kind == CA_WHEEL) { P(o + 4, spu_fa(F(o + 4), fx_div(by, F(o + 0x2C)))); return; }
    if (kind == CA_GEARS) { if (!ca_shifting(ls, o)) ca_push(ls, W(o + 0x64), spu_fm(by, ca_ratio(ls, o))); return; }
    const uint32_t n = W(o + 0x10); if (!n) return;
    u128 all = K(0); for (uint32_t i = 0; i < n; i++) all = spu_fa(all, F(o + 24 * i + 0x20));
    const u128 part = fx_div(ONE, all);
    for (uint32_t i = 0; i < n; i++) ca_push(ls, W(o + 24 * i + 0x14), spu_fm(part, spu_fm(by, F(o + 24 * i + 0x20))));
}

/* ---- one small step, part by part ---- */
static void ca_body(uint8_t* ls, uint32_t b) {
    const u128 x = Q(b + 0xA0), y = NEG(Q(b + 0x90)), z = Q(b + 0xB0), spin = Q(b + 0x190), v = fx_xyz(Q(b + 0x180), 0);
    SQ(b + 0x30, spin); SQ(b + 0x10, v); SQ(b + 0xD0, z); SQ(b + 0xE0, y); SQ(b + 0xF0, x);
    const u128 len = cl_len(fx_dot(v, v)), l0 = LANE(len, 0);
    P(b + 0x100, fx_dot(spin, x)); P(b + 0x104, fx_dot(spin, y)); P(b + 0x108, fx_dot(spin, z)); P(b + 0xC, len);
    const u128 dir = GT(len, K(0)) ? ca_by(v, l0) : K(0); SQ(b + 0x110, dir);
    P(b + 0x174, fx_dot(dir, y)); P(b + 0x178, fx_dot(dir, z)); P(b + 0x17C, fx_dot(z, v));
}
/* what the rest of the game reads: positions, contacts, gear, turns of the wheels */
static void ca_report(uint8_t* ls, uint32_t o, uint32_t car, u128 dt) {
    const uint32_t e = car + 0x1100, g = car + 0x1190, gear = W(g + 0x4C), n = W(car + 0x1480);
    const u128 rev = F(e + 0x68), top = F(e + 0x58), low = F(e + 4), part = fx_div(spu_fs(rev, low), spu_fs(top, low));
    SW(o + 0xC8, gear); P(o + 0x84, spu_fm(rev, K(0x4118C9EBu))); P(o + 0x88, part);
    ls[(o + 0x8C) & 0x3FFFFu] = nj_b(ls, e + 0x3C); ls[(o + 0xCC) & 0x3FFFFu] = gear == 0;
    if (GT(K(0x3F333333u), F(car + 0x14AC)) && (GT(F(car + 0x13E4), K(0x3DCCCCCCu)) || GT(K(0x3DCCCCCCu), F(car + 0x13DC)))) P(o + 0xD0, spu_fa(F(o + 0xD0), dt));
    else { SW(o + 0xD0, 0); SW(o + 0xD4, W(car + 0x14AC)); SW(o + 0xD8, W(car + 0x14D4) & 0x7FFFFFFFu); }
    if ((int32_t)gear > 1) {
        const u128 r = fx_div(spu_fm(spu_fm(F(g + 0x24), F(g + 0x2C)), F(g + 4 * gear + 8)), spu_fm(F(g + 0x24), F(g + 4 * gear + 4)));
        P(o + 0xC4, fx_div(spu_fs(rev, r), spu_fs(top, r)));
    } else P(o + 0xC4, part);
    SW(o + 0xB0, W(e + 0x60)); SW(o + 0xC0, nj_b(ls, g + 0x52) ? 1 : nj_b(ls, g + 0x51) ? 2 : 0);
    SW(o + 0xB4, W(car + 0x13E0)); SW(o + 0xB8, W(car + 0x13D8)); SW(o + 0xBC, W(car + 0x13E4));
    for (uint32_t i = 0; i < n; i++) SQ(o + 0x140 + 16 * i, Q(car + 0x2C0 * i + 0xE0));
    const u128 up = Q(car + 0x1570);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t w = car + 0x2C0 * i, s = car + 0xB00 + 0x180 * i, m = o + 0x280 + 0x40 * i, h = o + 0x390 + 0x50 * i, k = o + 0x5B0 + 0x40 * i;
        const u128 a = Q(w + 0xB0), c = Q(w + 0xC0), x = hi_cross(a, c); u128 si, co; ca_sincos(F(w + 0x1AC), &si, &co);
        SQ(m, a); SQ(m + 0x10, spu_fa(spu_fm(x, si), spu_fm(c, co))); SQ(m + 0x20, spu_fa(spu_fm(x, co), spu_fm(c, NEG(si)))); SQ(m + 0x30, Q(o + 0x140 + 16 * i));
        for (int j = 0; j < 5; j++) SQ(h + 16 * j, Q(w + 0x220 + 16 * j));
        SQ(o + 0x4E0 + 16 * i, Q(w + 0xF0)); SW(o + 0x4D0 + 4 * i, W(s + 0x3C)); SQ(o + 0x530 + 16 * i, Q(w + 0x180));
        SW(o + 0x570 + 4 * i, W(w + 0x1A8)); SW(o + 0x580 + 4 * i, W(w + 0x1A4)); SW(o + 0x590 + 4 * i, W(w + 0x294)); SW(o + 0x5A0 + 4 * i, W(w + 4));
        for (int j = 0; j < 4; j++) SQ(k + 16 * j, Q(s + 0x130 + 16 * j));
        P(o + 0x380 + 4 * i, ca_asin(fx_dot(a, up))); SQ(o + 0x6B0 + 16 * i, Q(s + 0x100));
    }
    uint32_t down = 0; SW(o + 0x98, 0);
    for (uint32_t i = 0; i < n; i++) { const int on = nj_gt(W(car + 0x2C0 * i + 0x298), 0); ls[(o + 0x520 + i) & 0x3FFFFu] = (uint8_t)on; if (on) SW(o + 0x98, ++down); }
    ls[(o + 0x8F) & 0x3FFFFu] = down != 0;
    if (down) {                                         /* the ground under it, and time in the air */
        u128 sum = K(0); const uint32_t few = W(o + 4) == 2 ? 1 : W(o + 4) - 2;
        for (uint32_t i = 0; i < n; i++) if (nj_b(ls, o + 0x520 + i)) sum = spu_fa(sum, Q(o + 0x390 + 0x50 * i));
        SQ(o + 0xE0, ca_by(sum, spu_cuflt(K(down), 155))); SW(o + 0x90, 0);
        if (!(few > down)) P(o + 0x94, spu_fa(F(o + 0x94), dt));
    } else {
        const u128 t = spu_fa(F(o + 0x90), dt); P(o + 0x90, t); SW(o + 0x94, 0);
        if (GT(t, ONE)) SQ(o + 0xE0, Q(0xC060));
    }
    const u128 nrm = Q(o + 0xE0), fwd = Q(car + 0x1580); SQ(o + 0xF0, cl_unit(spu_fnms(nrm, fx_dot(nrm, fwd), fwd)));
    u128 r[3], T[4]; for (int j = 0; j < 3; j++) r[j] = Q(car + 0x1530 + 16 * j);
    for (int j = 0; j < 3; j++) { for (int q = 0; q < 3; q++) T[j]._u32[q] = r[q]._u32[j]; T[j]._u32[3] = 0; }
    T[3] = fx_xyz(ca_turn(T, NEG(Q(car + 0x14C0))), 0x3F800000u);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t a = o + 0x280 + 0x40 * i, d = o + 0x180 + 0x40 * i; SW(a + 0x3C, 0x3F800000u); u128 v[4];
        for (int j = 0; j < 4; j++) v[j] = bn_mul(T, Q(a + 16 * j));
        for (int j = 0; j < 4; j++) SQ(d + 16 * j, v[j]);
        SQ(o + 0x100 + 16 * i, v[3]);
    }
}
/* where the springs are fixed, then where the wheels hang */
static void ca_springs(uint8_t* ls, uint32_t car, uint32_t X) {
    const uint32_t n = W(car + 0x1480); const u128 R[4] = { Q(car + 0x1530), Q(car + 0x1540), Q(car + 0x1550), Q(car + 0x1560) };
    const u128 pos = Q(car + 0x14C0), spin = Q(car + 0x14D0), vel = Q(car + 0x14B0);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t s = car + 0xB00 + 0x180 * i, x = X + 16 * i, m = X + 0x40 + 0x40 * i;
        const u128 at = fx_xyz(ca_turn(R, Q(car + 0x13F0 + 16 * i)), 0); u128 si, co;
        SQ(x + 0x300, at); SXYZ(x + 0x340, spu_fa(at, pos)); ca_sincos(NEG(F(car + 0x1430 + 4 * i)), &si, &co);
        const u128 M[4] = { R[0], spu_fa(spu_fm(R[2], si), spu_fm(R[1], co)), spu_fa(spu_fm(R[2], co), spu_fm(R[1], NEG(si))), R[3] };
        const u128 turn = hi_cross(spin, at), place = Q(x + 0x340); SQ(X + 0x380, turn); SXYZ(X + 0x390, spu_fa(turn, vel)); const u128 going = Q(X + 0x390);
        SQ(s + 0x90, place); SQ(s + 0xA0, going); SQ(s + 0xB0, spin); for (int j = 0; j < 4; j++) SQ(s + 0xC0 + 16 * j, M[j]);
        const u128 down = NEG(M[1]), arm = fx_xyz(spu_fm(down, F(s + 0x34)), 0); const uint32_t w0 = W(s + 0x10C), w1 = W(s + 0x11C);
        const u128 end = fx_xyz(spu_fa(place, arm), w0), v = fx_xyz(spu_fa(spu_fa(fx_xyz(spu_fm(down, F(s + 0x30)), w1), hi_cross(spin, arm)), going), w1);
        SQ(s + 0x100, end); SQ(s + 0x110, v); SQ(s + 0x120, spin); for (int j = 0; j < 4; j++) SQ(s + 0x130 + 16 * j, M[j]);
        SQ(x, end); SQ(x + 0x140, v); SQ(x + 0x180, spin); for (int j = 0; j < 4; j++) SQ(m + 16 * j, M[j]);
    }
}
static void ca_steer(uint8_t* ls, uint32_t car, uint32_t X) {
    const uint32_t n = W(car + 0x1480); SQ(car + 0x1E80, K(0)); SQ(car + 0x1E90, K(0));
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t w = car + 0x2C0 * i, m = X + 0x40 + 0x40 * i, s = car + 0xB00 + 0x180 * i;
        if (spu_fceq(F(w + 0x110), K(0))._u32[0]) continue;
        const u128 in = F(car + 0x13D8), a = ABS(in), t = spu_fm(F(w + 0x110), NEG(in)), k = F(w + 0x114);     /* the inner wheel turns more */
        const u128 u = spu_fm(t, GT(spu_fm(k, t), K(0)) ? spu_fa(ABS(k), ONE) : spu_fs(ONE, ABS(k)));
        u128 si, co; ca_sincos(spu_fma(t, spu_fs(ONE, a), spu_fm(u, a)), &si, &co);
        const u128 M[4] = { spu_fma(Q(m + 0x20), NEG(si), spu_fm(Q(m), co)), Q(m + 0x10), spu_fma(Q(m + 0x20), co, spu_fm(Q(m), si)), Q(m + 0x30) };
        SQ(m, M[0]); SQ(m + 0x20, M[2]); for (int j = 0; j < 4; j++) SQ(s + 0x130 + 16 * j, M[j]);
    }
}
static void ca_brakes(uint8_t* ls, uint32_t car) {
    const uint32_t n = W(car + 0x1480), e = car + 0x1100; const int hand = nj_gt(W(car + 0x13E4), 0);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t w = car + 0x2C0 * i;
        P(w + 0x2A8, nj_gt(0x40000000u, W(w + 0x1A8) & 0x7FFFFFFFu) ? spu_fm(F(car + 0x1490 + 4 * i), F(car + 0x13E0)) : K(0));
    }
    SW(e + 0x84, hand ? 0 : 2); ls[(e + 0x3C) & 0x3FFFFu] = (uint8_t)hand;
    if (!hand) return;
    if (n > 2) for (uint32_t i = 2; i < 4; i++) P(car + 0x2C0 * i + 0x2A8, spu_fm(F(car + 0x1490 + 4 * i), K(0x40800000u)));
    else P(car + 0x568, spu_fm(F(car + 0x1494), K(0x40800000u)));
}
#define CLAMP(x, lo, hi) (!GT(x, lo) ? (lo) : GT(hi, x) ? (x) : (hi))
static void ca_engine(uint8_t* ls, uint32_t e, u128 dt) {
    const uint32_t was = W(e + 0x80), now = W(e + 0x84), drv = W(e + 0x74); const u128 idle = F(e + 4), top = F(e + 0x58), rev = F(e + 0x68), base = F(e + 0x7C);
    u128 turn = ca_speed(ls, drv, rev); SW(e + 0x6C, rev._u32[0]);
    u128 want = K(0);                                   /* engine speed while the clutch grips */
    if (now == 1) {
        const u128 t = fx_div(spu_fs(turn, idle), spu_fs(base, idle));
        want = GT(turn, base) ? turn : GT(turn, idle) ? spu_fma(spu_fs(ONE, t), F(e + 0x78), spu_fm(base, t)) : F(e + 0x78);
    }
    u128 r = was == 2 && now == 2 ? turn : rev; r = !GT(r, idle) ? idle : GT(top, r) ? r : top;
    P(e + 0x68, r);
    u128 pull = K(0);                                   /* its torque curve */
    if (GT(F(e + 0x40), r)) pull = spu_fm(F(e + 0x44), F(e));
    else if (!GT(r, top)) {
        uint32_t j = 1; while (j < 4 && !GT(F(e + 0x40 + 8 * j), r)) j++;
        if (j == 4) pull = K(0x33D6BF94u);
        else { const u128 x0 = F(e + 8 * j + 0x38), y = F(e + 8 * j + 0x44), t = fx_div(spu_fs(r, x0), spu_fs(F(e + 8 * j + 0x40), x0)); pull = spu_fm(spu_fma(y, spu_fs(ONE, t), spu_fm(t, y)), F(e)); }
    }
    const u128 road = ca_load(ls, drv), mass = ca_inertia(ls, drv), gas = F(e + 0x60);
    const u128 most = spu_fm(dt, spu_fm(spu_fm(gas, F(e + 0x30)), F(e + 0x38)));
    const int push = nj_gt(gas._u32[0], 0);
    if (GT(spu_fs(turn, F(e + 0x70)), most) && push && !nj_b(ls, e + 0x3C)) { const u128 t = spu_fa(F(e + 0x70), most); ca_push(ls, drv, spu_fm(mass, spu_fs(t, turn))); turn = t; }
    P(e + 0x70, turn);
    const u128 tq = push ? spu_fm(pull, gas) : GT(F(e + 0x68), idle) ? spu_fm(F(e + 0x68), NEG(F(e + 0xC))) : K(0);
    P(e + 0x64, tq);
    const u128 net = fx_div(tq, spu_fa(fx_div(F(e + 8), mass), ONE)); u128 out = net;
    if (!GT(K(0), tq)) { const u128 v = GT(K(0), road) ? spu_fs(net, road) : net; out = !GT(v, K(0)) ? K(0) : GT(v, tq) ? tq : v; }
    if (was == 0 && now != 0 && push) {                 /* the clutch comes in: engine and wheels meet */
        const u128 v = F(e + 0x68); ca_push(ls, drv, spu_fm(mass, spu_fs(v, ca_speed(ls, drv, v)))); P(e + 0x70, ca_speed(ls, drv, K(0)));
    } else {
        const int hand = nj_b(ls, e + 0x3C); if (hand) out = K(0);
        if (hand || now == 1) {
            const u128 lim = F(e + 0x38), v = F(e + 0x68), a = spu_fm(lim, gas), goal = spu_fa(a, idle); u128 x;
            if (GT(goal, v)) { x = spu_fma(dt, spu_fm(a, F(e + 0x30)), v); if (GT(x, goal)) x = goal; }
            else x = spu_fma(dt, spu_fm(spu_fm(lim, spu_fs(gas, ONE)), F(e + 0x34)), v);
            if (now == 1 && !hand) { x = GT(want, x) ? x : want; x = GT(x, turn) ? x : turn; }
            P(e + 0x68, x);
        }
    }
    ca_drive(ls, drv, out);
    { const u128 x = F(e + 0x68); P(e + 0x68, !GT(x, idle) ? idle : GT(top, x) ? x : top); }
    SW(e + 0x80, W(e + 0x84));
}
static void ca_gears(uint8_t* ls, uint32_t g, u128 dt) {
    const u128 rev = F(g + 0x3C), full = F(g + 0x2C); const int32_t gear = (int32_t)W(g + 0x4C); const uint32_t at = g + 4 * (uint32_t)gear;
    const u128 v = spu_fma(F(g + 0x40), K(0x3F799999u), spu_fm(rev, K(0x3CCCCCE0u)));
    P(g + 0x60, gear > 1 ? fx_div(spu_fm(full, F(at + 8)), F(at + 4)) : F(g + 0x30));
    if (ca_shifting(ls, g)) {
        const u128 left = spu_fs(F(g + 0x54), dt); P(g + 0x40, rev); P(g + 0x54, left);
        if (!GT(left, K(0))) ls[(g + 0x51) & 0x3FFFFu] = ls[(g + 0x52) & 0x3FFFFu] = 0;
        return;
    }
    u128 wait = F(g + 0x5C), r = v;
    if (GT(wait, K(0))) { wait = spu_fs(wait, dt); P(g + 0x5C, wait); r = rev; }
    P(g + 0x40, r); if (!gear || GT(wait, K(0))) return;
    const uint32_t hold = nj_b(ls, g + 0x50) ? 0 : W(g + 0x34);
    if (GT(spu_fm(full, K(0x3F7D70A3u)), r)) {
        const u128 lim = spu_fm(nj_gt(W(g + 0x58), 0) ? K(0x3F599999u) : K(0x3F7D70A3u), full); if (gear <= 1) return;
        if (!GT(lim, fx_div(spu_fm(r, F(at + 4)), F(at + 8)))) return;
        SW(g + 0x4C, (uint32_t)gear - 1); ls[(g + 0x51) & 0x3FFFFu] = 1; SW(g + 0x54, hold); SW(g + 0x5C, 0x3E4CCCCCu);
    } else {
        if (!GT(r, full) || !GT(spu_fm(F(g + 0x38), K(0x3FA00000u)), full) || (int32_t)W(g + 0x28) <= gear) return;
        SW(g + 0x4C, (uint32_t)gear + 1); ls[(g + 0x52) & 0x3FFFFu] = 1; SW(g + 0x54, hold); SW(g + 0x5C, 0x3F000000u);
    }
}
static void ca_power(uint8_t* ls, uint32_t car, u128 dt) {
    const uint32_t e = car + 0x1100, g = car + 0x1190, n = W(car + 0x1480);
    SW(e + 0x60, W(car + 0x13DC) & 0x7FFFFFFFu); if (W(g + 0x4C) == 1 && !nj_b(ls, e + 0x3C)) SW(e + 0x84, 1);
    ca_engine(ls, e, dt);
    P(g + 0x38, spu_fm(ca_ratio(ls, g), fx_div(F(car + 0x161C), F(car + 0x34)))); ca_gears(ls, g, dt);
    const u128 v = F(car + 0x14AC), five = K(0x40A00000u);          /* less torque where a wheel spins, once it is moving */
    const u128 k = !nj_b(ls, car + 0x176F) ? K(0x3F000000u) : GT(v, K(0x41700000u)) ? ONE : GT(five, v) ? K(0) : spu_fm(spu_fs(v, five), K(0x3DCCCCCCu));
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t w = car + 0x2C0 * i; const u128 s = F(w + 0x1A8), t = F(w + 0x2A0), a = ABS(s), z = K(0); u128 f = ONE;
        if ((GT(s, z) && GT(t, z)) || (GT(z, s) && GT(z, t))) {
            const u128 lo = F(car + 0x1E78), hi = F(car + 0x1E74), cut = F(car + 0x1E70);
            if (GT(a, hi)) f = spu_fnms(k, cut, ONE);
            else if (!GT(lo, a)) f = spu_fnms(k, spu_fm(fx_div(spu_fs(a, lo), spu_fs(hi, lo)), cut), ONE);
        }
        ca_drive(ls, w, spu_fm(f, t));
    }
}
static void ca_place(uint8_t* ls, uint32_t car, uint32_t X) {
    const uint32_t n = W(car + 0x1480);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t w = car + 0x2C0 * i, x = X + 16 * i, m = X + 0x40 + 0x40 * i;
        const u128 spin = Q(x + 0x180), off = nj_b(ls, w + 0xA0) ? spu_fm(Q(m), F(car + 0x1440 + 4 * i)) : K(0);
        SQ(w + 0xE0, spu_fa(Q(x), off)); for (int j = 0; j < 3; j++) SQ(w + 0xB0 + 16 * j, Q(m + 16 * j));
        SQ(w + 0xF0, spu_fa(Q(x + 0x140), hi_cross(spin, off))); SQ(w + 0x100, spin);
    }
}
/* the ray to the ground */
static void ca_ray(uint8_t* ls, uint32_t w) {
    const u128 a = Q(w + 0xB0), d = hi_cross(a, hi_cross(a, Q(w + 0xC0))), l2 = fx_dot(d, d), at = Q(w + 0xE0); u128 v;
    if (GT(cl_len(l2), K(0))) v = fx_xyz(spu_fm(d, fx_isq(l2)), d._u32[3]); else { v = d; v._u32[1] = 0xBF800000u; }
    v = spu_fm(v, nj_b(ls, w + 0xA0) ? F(w + 0x34) : K(0x3E4CCCCCu));
    SQ(w + 0x170, spu_fa(at, NEG(v))); SQ(w + 0x160, spu_fa(v, at));
}
NJ_I uint8_t* ca_far(uint32_t ea) { return vm_base + ea; }
NJ_I uint32_t ca_fw(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
NJ_I u128 ca_fq(const uint8_t* p) { u128 v; for (int i = 0; i < 4; i++) v._u32[i] = ca_fw(p + 4 * i); return v; }
/* what the wheel stands on, and how fast that moves; the bodies are in main memory */
static int ca_ground(uint8_t* ls, uint32_t w) {
    if (nj_b(ls, w + 0x68)) {
        const u128 nrm = Q(w + 0x80), at = Q(w + 0x70); const uint32_t body = W(w + 0x200);
        SQ(w + 0x1C0, nrm); SQ(w + 0x1D0, at);
        const u128 d = fx_dot(spu_fs(Q(w + 0x120), Q(w + 0xE0)), nrm); SW(w + 0x1FC, GT(K(0), d) ? 0 : d._u32[0]);
        u128 c = K(0), v = K(0), s = K(0);
        if (body & ~15u) {
            if (!mfc_ea_range_committed(body & ~15u, 0x200)) return 0;
            const uint8_t* p = ca_far(body); c = ca_fq(p + 0x110); v = ca_fq(p + 0x1A0); s = ca_fq(p + 0x1B0);
        }
        SQ(w + 0x1E0, spu_fa(hi_cross(s, spu_fs(at, c)), v));
    } else {
        SW(w + 0x1FC, 0); SW(w + 0x200, 0); SW(w + 0x204, 0xFFFFFFFFu);
        SQ(w + 0x1E0, K(0)); SQ(w + 0x1C0, Q(0xC060)); SQ(w + 0x1D0, Q(0xC0A0));
    }
    for (int j = 0; j < 5; j++) SQ(w + 0x220 + 16 * j, Q(w + 0x1C0 + 16 * j));
    return 1;
}
static void ca_tyre(uint8_t* ls, uint32_t w, uint32_t rows, uint32_t table) {
    const u128 spin = F(w + 4), R = F(w + 0x34), at = Q(w + 0xE0), ax = Q(w + 0xB0), vel = Q(w + 0xF0), rot = Q(w + 0x100), n = Q(w + 0x1C0), zero = K(0);
    SQ(w + 0x270, zero);
    u128 arm = spu_fs(nj_b(ls, w + 0x68) ? Q(w + 0x1D0) : Q(w + 0x160), at); const u128 l2 = fx_dot(arm, arm);
    if (GT(l2, zero)) arm = spu_fm(arm, LANE(fx_div(R, cl_len(l2)), 0));
    const u128 hub = spu_fa(vel, hi_cross(rot, arm)), rub = spu_fs(spu_fa(vel, hi_cross(spu_fma(ax, spin, rot), arm)), Q(w + 0x1E0));
    const u128 deep = F(w + 0x1FC); u128 load = spu_fm(deep, F(w + 0x24));
    if (GT(deep, zero)) load = spu_fma(fx_dot(n, hub), NEG(F(w + 0x20)), load);
    P(w + 0x290, fx_div(fx_dot(ax, hi_cross(hub, arm)), R));
    const int soft = nj_b(ls, w + 0xA2) != 0;
    if (GT(zero, load)) load = zero;
    else if (GT(load, F(w + 0x40)) && soft) { const u128 k = ABS(fx_dot(ax, n)); load = spu_fma(load, k, spu_fm(spu_fs(ONE, k), F(w + 0x40))); }
    SQ(w + 0x180, rub); P(w + 0x298, load);
    const u128 hold = spu_fm(n, load), slide = spu_fnms(n, fx_dot(n, rub), rub), slip = LANE(cl_len(fx_dot(slide, slide)), 0);
    SQ(w + 0x190, slide);
    if (!GT(slip, zero)) return;
    const u128 dir = fx_xyz(ca_by(slide, slip), slide._u32[3]);
    if (soft && GT(load, F(w + 0x44))) load = F(w + 0x44);
    const u128 fwd = cl_unit(hi_cross(n, ax)), side = cl_unit(spu_fnms(n, fx_dot(n, ax), ax));
    const u128 going = fx_dot(hub, fwd), miss = spu_fms(NEG(spin), R, going);
    SW(w + 0x1A0, spu_fceq(going, zero)._u32[0] ? 0x47C35000u : fx_div(miss, going)._u32[0] & 0x7FFFFFFFu);
    P(w + 0x1A4, fx_dot(vel, side)); P(w + 0x1A8, fx_dot(slide, fwd));
    const uint32_t what = W(w + 0x1F8), kind = W(w + 0x48); u128 grip = ONE, mud = zero;
    if (what != 0xFFFFFFFFu && kind != 0xFFFFFFFFu) { const uint32_t t = table + 12 * (kind + what * rows); grip = F(t); mud = F(t + 4); }
    P(w + 0x54, grip);
    const u128 whole = spu_csflt(spu_cflts(mud, 173), 155), along = spu_fm(whole, K(0x3C23D70Au)); mud = spu_fs(mud, whole); P(w + 0x50, mud);
    u128 f;                                             /* friction: the same both ways, or more along the wheel */
    if (GT(along, grip)) {
        const u128 a = spu_fm(along, fx_dot(dir, fwd)), b = spu_fm(fx_dot(dir, side), grip), d = cl_unit(spu_fma(side, b, spu_fm(fwd, a)));
        const u128 s = spu_fm(spu_fm(side, fx_dot(d, side)), grip), t = spu_fm(fwd, fx_dot(d, fwd));
        f = spu_fm(spu_fnms(t, along, NEG(s)), spu_fm(load, F(w + 0x4C)));
    } else f = spu_fm(spu_fm(load, spu_fm(grip, F(w + 0x4C))), NEG(dir));
    if (GT(K(0x3F000000u), slip)) f = spu_fm(f, spu_fa(slip, slip));
    { u128 a4, n4; for (int i = 0; i < 4; i++) { a4._u32[i] = ax._u32[(i + 1) & 3]; n4._u32[i] = n._u32[(i + 1) & 3]; }
      const u128 u = spu_fma(a4, n4, spu_fm(n, ax)), lean = ABS(spu_fa(LANE(u, 0), LANE(u, 2))), ny = ABS(LANE(n, 1)), flat = spu_fm(ny, ny), lim = K(0x3F34FDF3u);
      u128 g = f; if (GT(lean, K(0x3EAE147Au))) g = spu_fm(f, spu_fm(spu_fs(lim, lean), K(0x402E630Du)));
      if (GT(lean, lim)) g = zero;                      /* on its side it does not grip */
      f = spu_fma(f, flat, spu_fm(g, spu_fs(ONE, flat))); }
    if (!nj_b(ls, w + 0xA0)) { mud = ONE; SW(w + 0x50, 0x3F800000u); }
    P(w + 0x294, slip); P(w + 0x29C, fx_dot(ax, hi_cross(arm, f)));
    const u128 roll = spu_fnms(n, fx_dot(vel, n), vel), v = LANE(cl_len(fx_dot(roll, roll)), 0), ten = K(0x41200000u);
    u128 drag = spu_fm(roll, NEG(spu_fm(load, spu_fm(mud, K(0x3DCCCCCCu))))); if (GT(v, ONE)) drag = ca_by(drag, v);
    SQ(w + 0x270, spu_fa(spu_fma(drag, GT(ten, v) ? ONE : spu_fma(spu_fs(v, ten), K(0x3E4CCCCCu), ONE), f), hold));
}
/* While the native and the lifted form are compared, the first must not be seen in main memory */
static SPU_THREAD_LOCAL struct { int on, n; struct { uint32_t ea; uint8_t was[0x20], is[0x20]; } p[64]; } t_far;
/* what others did to the wheel since the last step */
static int ca_pushed(uint8_t* ls, uint32_t w, uint32_t flag, u128* force) {
    const uint32_t ea = W(w + 0x60); if (!(ea & ~15u) || !mfc_ea_range_committed(ea & ~15u, 0x220)) return 0;
    uint8_t* const p = ca_far(ea) + 0x200; int s = -1;
    if (t_far.on) { if (t_far.n == 64) return 0; s = t_far.n++; t_far.p[s].ea = ea + 0x200; memcpy(t_far.p[s].was, p, 0x20); }
    *force = ca_fq(p); P(w + 4, spu_fa(F(w + 4), nj_splat(ca_fw(p + 0x10)))); ls[flag & 0x3FFFFu] = p[0x1C];
    memset(p, 0, 0x14);
    if (s >= 0) memcpy(t_far.p[s].is, p, 0x20);
    return 1;
}
/* the wheel's own spin: engine, road, brake */
static void ca_spin(uint8_t* ls, uint32_t w, u128 dt) {
    if (nj_b(ls, w + 0xA1)) { SW(w + 4, 0); return; }
    const u128 z = K(0), rm = F(w + 0x30), brake = F(w + 0x2A8), road = spu_fa(F(w + 0x2A4), F(w + 0x29C)), k = spu_fm(dt, rm); u128 v = spu_fma(dt, spu_fm(F(w + 0x2A0), rm), F(w + 4));
#define AGAINST(x) (GT(x, z) ? NEG(brake) : GT(z, x) ? brake : z)
    if (GT(ABS(road), ABS(brake))) {
        const u128 lock = F(w + 0x290), v0 = v; v = spu_fma(spu_fa(AGAINST(v), road), k, v);
        if (GT(v, lock) ? GT(lock, v0) : GT(lock, v) && GT(v0, lock)) v = lock;
    } else {
        const u128 a = spu_fma(dt, spu_fm(road, rm), v); v = spu_fma(AGAINST(a), k, a);
        if (GT(z, spu_fm(a, v))) v = z;
    }
#undef AGAINST
    P(w + 4, v);
    const u128 a = spu_fma(dt, v, F(w + 0x1AC)), turn = K(0x40C90FDAu); P(w + 0x1AC, GT(a, turn) ? spu_fs(a, turn) : GT(z, a) ? spu_fa(a, turn) : a);
}
static void ca_spring(uint8_t* ls, uint32_t s, u128 dt) {
    if (!nj_b(ls, s + 0x170)) { SQ(s + 0x80, K(0)); SQ(s + 0x70, K(0)); }
    else {
        const u128 up = NEG(Q(s + 0xD0)), f = Q(s + 0x50), along = LANE(fx_dot(up, f), 0), len = F(s + 0x34), rest = F(s + 0x20), least = F(s + 0x1C), most = F(s + 0x2C), v = NEG(F(s + 0x30));
        const u128 t = fx_div(spu_fs(len, least), F(s + 0x24)), stiff = spu_fm(spu_fma(spu_fs(ONE, t), F(s + 0x10), t), F(s + 0xC));
        P(s + 0x38, stiff);
        u128 p = spu_fa(spu_fm(v, F(s + (nj_gt(W(s + 0x30), 0) ? 8 : 4))), spu_fma(stiff, spu_fs(rest, len), F(s + 0x28)));
        if (GT(p, most)) p = most; else if (GT(NEG(most), p)) p = NEG(most);
        P(s + 0x3C, p); const u128 net = spu_fa(along, p); u128 out = NEG(p);
        if (!GT(len, least) ? !GT(out, along) : GT(rest, len) || GT(out, along)) P(s + 0x178, net); else { out = along; SW(s + 0x178, 0); }
        if (GT(out, most)) out = most; else if (GT(NEG(most), out)) out = NEG(most);
        P(s + 0x174, out); SQ(s + 0x70, spu_fma(up, LANE(out, 0), spu_fnms(up, along, f)));
        SQ(s + 0x80, hi_cross(f, fx_xyz(spu_fs(Q(s + 0x90), Q(s + 0x60)), 0)));
    }
    const u128 v = spu_fma(spu_fm(F(s + 0x178), F(s + 0x18)), dt, F(s + 0x30)), l = spu_fma(dt, v, F(s + 0x34)), least = F(s + 0x1C); const int in = GT(least, l);
    if (GT(in ? least : l, F(s + 0x20))) { SW(s + 0x30, 0); SW(s + 0x34, W(s + 0x20)); }
    else { P(s + 0x34, in ? least : l); P(s + 0x30, in ? K(0) : v); }
}
static void ca_hang(uint8_t* ls, uint32_t car, uint32_t X, u128 dt) {
    const uint32_t n = W(car + 0x1480);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t s = car + 0xB00 + 0x180 * i, x = X + 16 * i; SQ(s + 0x40, Q(x + 0x1C0)); SQ(s + 0x50, Q(x + 0x200)); SQ(s + 0x60, Q(x + 0x240));
        ca_spring(ls, s, dt);
    }
    if (W(car + 0x1EA0) == 1) { const u128 m = spu_fm(spu_fa(F(car + 0xE34), F(car + 0xFB4)), K(0x3F000000u)); P(car + 0xE34, m); P(car + 0xFB4, m); }   /* a rigid axle */
    for (uint32_t i = 0; i < n; i++) { const uint32_t s = car + 0xB00 + 0x180 * i; SQ(X + 0x280 + 16 * i, Q(s + 0x70)); SQ(X + 0x2C0 + 16 * i, Q(s + 0x80)); }
}
static void ca_sum(uint8_t* ls, uint32_t car, uint32_t X, u128 dt) {
    const uint32_t n = W(car + 0x1480); const u128 R[3] = { Q(car + 0x1530), Q(car + 0x1540), Q(car + 0x1550) };
    u128 T = Q(car + 0x1470), S = Q(car + 0x1460); const uint32_t tw = T._u32[3], sw = S._u32[3]; const u128 mid = fx_xyz(ca_turn(R, Q(car + 0x1520)), 0);
    T = spu_fa(T, Q(car + 0x1E80));
    for (uint32_t i = 0; i < n; i++) {
        const u128 f = Q(X + 0x280 + 16 * i); S = spu_fa(S, f);
        T = spu_fa(spu_fa(T, hi_cross(spu_fs(Q(X + 0x300 + 16 * i), mid), f)), Q(X + 0x2C0 + 16 * i));
    }
    T = fx_xyz(T, tw); if (n) SQ(car + 0x1460, fx_xyz(S, sw));
    if (nj_b(ls, car + 0x176F) && nj_gt(W(car + 0x179C), 0) && GT(K(0x40400000u), F(car + 0x14AC))) {     /* the engine shakes it while it stands */
        const uint32_t e = car + 0x1100; u128 v = K(0);
        if (GT(dt, K(0))) v = spu_fm(spu_fm(Q(e + 0x20), LANE(fx_div(spu_fs(F(e + 0x68), F(e + 0x6C)), dt), 0)), F(e + 0x10));
        T = spu_fa(T, fx_xyz(ca_turn(R, v), 0));
    }
    SQ(car + 0x1470, T);
}
static void ca_move(uint8_t* ls, uint32_t car, u128 dt, u128 steps, uint32_t V) {
    const u128 up = Q(car + 0x1590), T0 = Q(car + 0x1470), S = Q(car + 0x1460), T = spu_fnms(up, LANE(spu_fm(fx_dot(up, T0), spu_fs(ONE, F(car + 0x1488))), 0), T0);
    SQ(car + 0x16C0, spu_fa(Q(car + 0x16C0), ca_by(S, steps))); SQ(car + 0x16D0, spu_fa(Q(car + 0x16D0), ca_by(T, steps)));
    const u128 M[4] = { Q(V), Q(V + 0x10), Q(V + 0x20), Q(V + 0x30) }, turn = spu_fm(cl_point(M, T), dt);
    if (nj_b(ls, car + 0x1640)) {
        const u128 d = spu_fm(spu_fma(spu_fs(Q(car + 0x14C0), Q(car + 0x1670)), F(car + 0x1EA4), spu_fm(spu_fs(Q(car + 0x1620), Q(car + 0x1650)), K(0x41A00000u))), dt);
        SQ(car + 0x1620, spu_fs(Q(car + 0x1620), d)); SQ(car + 0x1650, spu_fa(Q(car + 0x1650), d));
        if (!nj_b(ls, car + 0x1641)) {
            const u128 k = K(0x42800000u), c = spu_fa(spu_fa(hi_cross(Q(car + 0x1680), Q(car + 0x1530)), hi_cross(Q(car + 0x1690), Q(car + 0x1540))), hi_cross(Q(car + 0x16A0), Q(car + 0x1550)));
            const u128 a = spu_fm(spu_fma(c, k, spu_fm(spu_fs(Q(car + 0x1630), Q(car + 0x1660)), k)), dt);
            SQ(car + 0x1630, spu_fs(Q(car + 0x1630), a)); SQ(car + 0x1660, spu_fa(Q(car + 0x1660), a));
        }
    }
    u128 r = spu_fa(Q(car + 0x1630), turn), v = spu_fa(Q(car + 0x1620), ca_by(spu_fm(S, dt), F(car + 0x14A4)));
    if (nj_gt(W(car + 0x17B0), 0) && nj_gt(W(car + 0x13E4), 0x3F000000u) && W(car + 0x1778) == W(car + 0x1480)) {
        u128 k = spu_fma(F(car + 0x17B0), K(0xBF000000u), ONE); if (GT(K(0), k)) k = K(0);
        const u128 a = spu_fm(k, F(car + 0x17B4)), b = spu_fm(k, F(car + 0x17B8)), a_ = NEG(a), b_ = NEG(b), x = LANE(v, 0), z = LANE(v, 2), y = LANE(r, 1);
        v._u32[0] = CLAMP(x, a_, a)._u32[0]; v._u32[2] = CLAMP(z, a_, a)._u32[0]; v._u32[3] = 0; r._u32[1] = CLAMP(y, b_, b)._u32[0]; r._u32[3] = 0;
    }
    SQ(car + 0x1630, r); SQ(car + 0x1620, v);
}
/* the addresses inside the car: made real for this job, and put back; the old ones are kept where the game keeps them */
static void ca_links(uint8_t* ls, uint32_t car, int in) {
    uint32_t a = 0, b = 0; const uint32_t g = car + 0x1190, d0 = car + 0x11F8;
#define ONE_OF(cnt, list, at, v) do { const uint32_t p_ = (at), l_ = (list) + 4 * cnt++; if (in) { SW(l_, W(p_)); SW(p_, v); } else SW(p_, W(l_)); } while (0)
    ONE_OF(a, 0xC280, g, CA_GEARS);
    for (uint32_t i = 0; i < 4; i++) ONE_OF(a, 0xC280, d0 + 0x78 * i, CA_DIFF);
    for (uint32_t i = 0; i < 4; i++) ONE_OF(a, 0xC280, car + 0x2C0 * i, CA_WHEEL);
    ONE_OF(b, 0xC2D0, car + 0x1174, g);
    const uint32_t kind = W(g + 0x44), idx = W(g + 0x48), n = W(car + 0x1484);
    if (kind == 1 || kind == 2) ONE_OF(b, 0xC2D0, g + 0x64, kind == 1 ? d0 + 0x78 * idx : car + 0x2C0 * idx);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t d = d0 + 0x78 * i;
        for (uint32_t j = 0; j < W(d + 0x10); j++) {
            const uint32_t c = d + 24 * j + 0x14, k = W(c + 4), x = W(c + 8);
            if (k == 1 || k == 2) ONE_OF(b, 0xC2D0, c, k == 1 ? d0 + 0x78 * x : car + 0x2C0 * x);
        }
    }
#undef ONE_OF
    SQ(in ? 0xC260 : 0xC270, K(a)); SQ(in ? 0xC2B0 : 0xC2C0, K(b));
}
static __attribute__((noinline)) int ca_run(uint8_t* ls, uint32_t t) {
    const uint32_t V = W(t), car = W(t + 8), X = car + 0x1EB0, rows = W(V + 0x48), table = W(t + 16), n = W(car + 0x1480); const int32_t steps = (int32_t)W(V + 0x44);
    const u128 dt = F(V + 0x40), count = spu_csflt(K((uint32_t)steps), 155); int ok = n <= 4;
    if (!ok) return 0;
    for (uint32_t i = 0; i < n; i++) {                  /* all or nothing: look before anything changes */
        const uint32_t w = car + 0x2C0 * i, ea = W(w + 0x60), body = W(w + 0x200) & ~15u;
        if (!(ea & ~15u) || !mfc_ea_range_committed(ea & ~15u, 0x220) || (nj_b(ls, w + 0x68) && body && !mfc_ea_range_committed(body, 0x200))) return 0;
    }
    ca_links(ls, car, 1);
    if (spu_fceq(F(car + 0x13DC), K(0))._u32[0] && GT(K(0x3F333333u), F(car + 0x14AC))) SW(car + 0x13E4, 0x3F800000u);
    for (int32_t s = 0; s < steps; s++) {
        ca_body(ls, car + 0x14A0); ca_report(ls, car + 0x16E0, car, K(0)); ca_springs(ls, car, X); ca_steer(ls, car, X); ca_brakes(ls, car);
        ca_power(ls, car, dt); ca_place(ls, car, X);
        for (uint32_t i = 0; i < n; i++) ca_ray(ls, car + 0x2C0 * i);
        for (uint32_t i = 0; i < n; i++) ca_ground(ls, car + 0x2C0 * i);
        for (uint32_t i = 0; i < n; i++) ca_tyre(ls, car + 0x2C0 * i, rows, table);
        u128 got = Q(car + 0x1450);
        for (uint32_t i = 0; i < n; i++) { u128 f = K(0); ca_pushed(ls, car + 0x2C0 * i, car + 0x1DD0 + i, &f); got = spu_fa(got, f); }
        for (uint32_t i = 0; i < n; i++) SQ(X + 0x200 + 16 * i, Q(car + 0x2C0 * i + 0x270));
        for (uint32_t i = 0; i < n; i++) { SQ(X + 0x240 + 16 * i, Q(car + 0x2C0 * i + 0x1D0)); ca_spin(ls, car + 0x2C0 * i, dt); }
        ca_hang(ls, car, X, dt);
        const uint32_t kind = W(car + 0x1EA0); const u128 v = F(car + 0x14AC), v2 = spu_fm(v, v); u128 air;
        const u128 thick = kind > 7 ? K(0) : kind > 4 ? K(0x3B449BA5u) : kind == 2 ? K(0x3A83126Eu) : K(0x3B03126Eu);
        if (nj_b(ls, car + 0x176F)) air = spu_fm(NEG(F(car + 0x148C)), v2);
        else air = spu_fm(spu_fm(v, F(car + 0x14A0)), spu_fm(NEG(thick), v));
        SQ(car + 0x1450, K(0)); SQ(car + 0x1470, K(0)); SQ(car + 0x1460, fx_xyz(spu_fa(fx_xyz(spu_fm(Q(car + 0x15B0), air), 0), got), 0));
        ca_sum(ls, car, X, dt); ca_move(ls, car, dt, count, V);
    }
    ca_links(ls, car, 0);
    return 1;
}
int nj_car_main(uint8_t* ls, uint32_t t) { return ca_run(ls, t); }
/* compare: put main memory back, then see that the lifted code left the same */
static void ca_undo(void) { t_far.on = 0; for (int i = t_far.n; i-- > 0;) memcpy(ca_far(t_far.p[i].ea), t_far.p[i].was, 0x20); }
static int ca_same(void) {
    for (int i = 0; i < t_far.n; i++) { int later = 0; for (int j = i + 1; j < t_far.n; j++) later |= t_far.p[j].ea == t_far.p[i].ea; if (!later && memcmp(ca_far(t_far.p[i].ea), t_far.p[i].is, 0x14)) return 0; }
    return 1;
}
#undef K
#undef ONE
#undef ONEP
#undef W
#undef F
#undef Q
#undef SW
#undef P
#undef SQ
#undef SXYZ
#undef GT
#undef NEG
#undef ABS
#undef LANE
#undef CLAMP
