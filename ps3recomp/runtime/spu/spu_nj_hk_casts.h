/* The task for casts and closest points (01A3D6AA) from the outside in: 03278 sets up its memory, 036F0 gets jobs until all is
 * done, 04BA8 does one (pairs of bodies to ask about), 040A0 goes through its pairs with four of them on their way at a time.
 * What is asked of two shapes goes by their kinds (a table at 24180); what is found goes to a collector.
 * Included by spu_nj_hk_impl.h after spu_nj_hk_island.h.
 * A body here: +0 shape, +10 its key in the parent, +20 transform, +30 parent. ask: +0 +10 tables of functions, +20 how far,
 * +30 the filter + 12. A collector: +0 { functions, how near so far }; +10 places for hits, +20 the next, +30 room, +40 how many.
 * A hit: +0 place, +10 direction and distance, +20 the two bodies. */
#define HS_GO(fn, guest, link, frame, ...) hs_go(ctx, fn, guest, link, frame, (const uint32_t[8]){ __VA_ARGS__ }, 8)
static int hq_ask(spu_context* ctx, uint32_t fn, uint32_t link, uint32_t X, uint32_t Y, uint32_t ask, uint32_t coll);
/* the next job: 0 there is one, 1 none now, 2 others have some, 3 all done */
static uint32_t hk_next(spu_context* ctx, uint32_t q, uint32_t kind, uint32_t done, uint32_t out, uint32_t dont_wait) {
    const u128 sp = ctx->gpr[1], lr = ctx->gpr[0]; ctx->gpr[7] = F(0);
    if (!hk_job_next_(ctx, q, kind, done, out, dont_wait)) { ctx->gpr[8] = F(dont_wait); hk_pure(ctx, ctx->image_id == 8 ? 0x10350 : 0x12BA0, ctx->image_id == 8 ? 0x7110 : 0x4CA8, q, kind, done, out, 0); }
    ctx->gpr[1] = sp; ctx->gpr[0] = lr; return HR(3);
}
static void hq_call(spu_context* ctx, uint32_t fn, uint32_t link, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {       /* the same, or lifted code; r0, r1 and r3 stay */
    const u128 sp = ctx->gpr[1], lr = ctx->gpr[0], r3 = ctx->gpr[3];
    if (!hq_ask(ctx, fn, link, a, b, c, d)) hk_pure(ctx, fn, link, a, b, c, d, HR(7));
    ctx->gpr[1] = sp; ctx->gpr[0] = lr; ctx->gpr[3] = r3;
}

/* --- collectors --- */
static void hq_add(uint8_t* ls, uint32_t hit, uint32_t c) {          /* 03148: keeps it, instead of the farthest if there is no room */
    const uint32_t n = HW(c + 64); uint32_t d;
    if ((int32_t)HW(c + 48) > (int32_t)n) { d = HW(c + 32); HSQ(c + 64, hs_plus(HQ(c + 64), 1)); HSQ(c + 32, hs_plus(HQ(c + 32), 48)); }
    else {
        uint32_t e = d = HW(c + 16); u128 most = F(HW(d + 28));
        for (int32_t i = 1; (int32_t)n > i; i++) { e += 48; const u128 f = F(HW(e + 28)); if (HGT(f, most)) { most = f; d = e; } }
        if (!HGT(most, F(HW(hit + 28)))) return;
    }
    const uint32_t a = HW(hit + 32), b = HW(hit + 36); HSQ(d, HQ(hit)); HSQ(d + 16, HQ(hit + 16));
    HSW(d + 32, HW(0x24030)); HSW(d + 40, HW(0x24040)); HSW(d + 36, HW(a + 16)); HSW(d + 44, HW(b + 16));
    if (HGT(F(HW(c + 4)), F(HW(hit + 28)))) HSW(c + 4, HW(hit + 28));
}
int hq_collect(spu_context* ctx) { hq_add(ctx->ls, HR(3), HR(4)); return 1; }
static void hq_tell(spu_context* ctx, uint32_t c, uint32_t hit, uint32_t link);
static void hq_flipped(spu_context* ctx, uint32_t c, uint32_t hit) {          /* 10748: seen from the other body, to the collector at +8 */
    uint8_t* const ls = ctx->ls; const uint32_t to = HW(c + 8); const u128 q = HQ(hit + 16), was = hk_frame(ctx, 128); const uint32_t h = HR(1) + 32; u128 r = hk_neg(q); r._u32[3] = q._u32[3];
    HSQ(h, spu_fma(q, HL(q, 3), HQ(hit))); HSQ(h + 16, r); HSW(h + 32, HW(hit + 36)); HSW(h + 36, HW(hit + 32)); hq_tell(ctx, to, h, 0x107E8);
    ctx->gpr[1] = was; HSW(c + 4, HW(to + 4));
}
int hq_flip(spu_context* ctx) { hq_flipped(ctx, HR(3), HR(4)); return 1; }
static void hq_tell(spu_context* ctx, uint32_t c, uint32_t hit, uint32_t link) {
    const uint8_t* const ls = ctx->ls; const uint32_t fn = HW(HW(c) + 8);
    if (fn == 0x3FD8 && HW(0x24020) == 0x3148) hq_add(ctx->ls, hit, c); else if (fn == 0x10748) hq_flipped(ctx, c, hit);
    else { const u128 sp = ctx->gpr[1], lr = ctx->gpr[0], r3 = ctx->gpr[3]; hk_pure(ctx, fn, link, c, hit, HR(5), HR(6), HR(7)); ctx->gpr[1] = sp; ctx->gpr[0] = lr; ctx->gpr[3] = r3; }
}

/* --- two shapes --- */
/* 171C8: where on the first shape the closest point is: a point of it, seen from one of the other's, or between two edges */
static u128 hq_at(const uint8_t* ls, uint32_t st, u128 q) { return HW(st) == 1 ? HQ(st + 0x60) : HW(st + 16) == 1 ? spu_fma(q, HL(q, 3), HQ(st + 0xE0)) : HQ(st + 0x170); }
int hq_found_at(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(5); const u128 q = HQ(HR(4)), at = hq_at(ls, HR(3), q); HSQ(to + 32, spu_rotqbyi(q, 12)); HSQ(to, q); HSQ(to + 16, at); return 1; }
/* 112F8: convex shapes: how near they are, if near enough */
static int hq_convex(spu_context* ctx, uint32_t X, uint32_t Y, uint32_t ask, uint32_t coll) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 928), lr = ctx->gpr[0], r3 = ctx->gpr[3]; const uint32_t sp = HR(1), T = sp + 96, st = sp + 240, a = HW(X), b = HW(Y); hk_stamp(ctx, 0x23B90);
    ctx->gpr[3] = F(T); ctx->gpr[4] = F(HW(X + 32)); ctx->gpr[5] = F(HW(Y + 32)); hk_relative(ctx);
    if (HW(b + 12) == 4) hk_begin_triangle(ctx, sp + 32, a, b, T); else hk_begin_any(ctx, sp + 32, a, b, T);
    const uint32_t na = HB(sp + 40), nb = HB(sp + 41), k = HB(sp + 42);
    HSQ(st, F(na)); HSQ(st + 16, F(nb)); HSQ(st + 32, F(k >> 4)); HSQ(st + 48, F(k & 15)); HSQ(st + 64, F(0)); HSQ(st + 80, F(0));
    hk_points(ctx, hk_im(ctx), a, sp + 32, (int32_t)na, st + 0x60); hk_points(ctx, hk_im(ctx), b, sp + 32 + 2 * na, (int32_t)nb, st + 0x120);
    if (!hk_gjk(ctx, hk_im(ctx), st, a, b, T, sp + 48)) {
        const u128 q = HQ(sp + 48), ra = F(HW(a + 16)), d = spu_fs(spu_fs(HL(q, 3), ra), F(HW(b + 16)));
        if (HGT(F(HW(ask + 32)), d)) {
            u128 t[4]; hk_load(ls, HW(X + 32), t); const u128 way = hk_turn(t, q), at = spu_fma(q, F(ra._u32[0] ^ 0x80000000u), hq_at(ls, st, q)), on = spu_fma(q, F(d._u32[0] ^ 0x80000000u), at);
            hk_load(ls, T, t); const u128 l = hk_back(t, spu_fs(on, t[3])); hk_load(ls, HW(Y + 32), t);
            HSQ(sp + 48, hk_point(t, l)); HSQ(sp + 64, hk_w(way, d._u32[0])); HSW(sp + 80, X); HSW(sp + 84, Y); hq_tell(ctx, coll, sp + 48, 0x116F8);
        }
    }
    hk_stamp(ctx, 0x236A0); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
int hq_near(spu_context* ctx) { return hq_convex(ctx, HR(3), HR(4), HR(5), HR(6)); }
/* 22840: where two lines, a + s u and b + t v, are nearest, s and t in 0..1: the point on the first, from there to the other, how far (squared).
 * Tells which ends were met: 1 s = 1, 2 s = 0, 4 t = 1, 8 t = 0 */
static uint32_t hq_lines(u128 a, u128 u, u128 b, u128 v, u128* at, u128* gap, u128* far2) {
    const u128 w = spu_fs(b, a), uv = hk_dot(u, v), vv = hk_dot(v, v), uu = hk_dot(u, u), uw = hk_dot(u, w), vw = hk_dot(v, w), p = spu_fm(uu, vv), q = spu_fm(uv, uv), det = hk_abs(spu_fs(p, q)), top = spu_fms(uw, vv, spu_fm(uv, vw));
    uint32_t met = 1; u128 s = F(0x3F800000), t;
    if (HGT(spu_fm(det, det), spu_fm(det, top))) {
        if (!HGT(top, F(0))) { met = 2; s = F(0); }
        else if (HGT(det, spu_fm(spu_fa(p, q), spu_fm(F(0x34000000), F(0x41000000))))) { met = 0; s = hk_div(top, det); }
    }
    const u128 x = spu_fms(s, uv, vw); int ends = 1;
    if (!HGT(vv, x)) { t = F(0x3F800000); met = 4; } else if (!HGT(x, F(0))) { t = F(0); met = 8; } else { t = hk_div(x, vv); ends = 0; }
    if (ends) {
        const u128 y = spu_fma(t, uv, uw);
        if (!HGT(y, F(0))) { met |= 2; s = F(0); } else if (!HGT(uu, y)) { met |= 1; s = F(0x3F800000); } else s = hk_div(y, uu);
    }
    const u128 P = spu_fma(u, HL(s, 0), a), g = spu_fs(P, spu_fma(v, HL(t, 0), b)); *at = P; *gap = g; *far2 = HL(hk_dot(g, g), 0); return met;
}
/* 21900: a capsule (two ends, its radius) and a triangle (and its): up to two contacts { point, normal and distance }.
 * p: one over the length of each side and of the normal, and the normal's length; near_ how far apart still counts */
static void hq_capsule_triangle(const uint8_t* ls, const u128 c[2], u128 rc, const u128 t[3], u128 rt, const u128 p[2], u128 near_, u128 out[4]) {
    const u128 e[3] = { spu_fs(t[2], t[1]), spu_fs(t[0], t[2]), spu_fs(t[1], t[0]) }, N = spu_fm(hk_cross(e[0], e[1]), HL(p[0], 3)), R = spu_fa(rc, rt), lim = HL(spu_fa(R, near_), 0), low = hk_neg(lim), D = hk_w(F(0), 0);
    u128 side[4], M[3], d[2], in_off = D; in_off._u32[0] = spu_fm(hk_neg(HL(p[0], 0)), HL(p[1], 0))._u32[0];
    for (int k = 0; k < 3; k++) side[k] = hk_cross(spu_fm(e[k], HL(p[0], k)), N); side[3] = N;
    for (int i = 0; i < 3; i++) for (int k = 0; k < 4; k++) M[i]._u32[k] = side[k]._u32[i];
    uint32_t in[2];
    for (int i = 0; i < 2; i++) { const u128 r = spu_fs(c[i], t[0]); d[i] = spu_fma(HL(r, 2), M[2], spu_fma(HL(r, 1), M[1], spu_fma(HL(r, 0), M[0], in_off))); }
    out[1]._u32[3] = out[3]._u32[3] = 0x7F7FFFEDu;
    for (int k = 0; k < 4; k++) if (nj_gt(d[0]._u32[k], lim._u32[0]) && nj_gt(d[1]._u32[k], lim._u32[0])) return;
    const u128 n0 = HL(d[0], 3), n1 = HL(d[1], 3); if (HGT(low, n0) && HGT(low, n1)) return;
    for (int i = 0; i < 2; i++) { in[i] = 0; for (int k = 0; k < 4; k++) in[i] = in[i] << 1 | nj_gt(0, d[i]._u32[k]); }
    if ((in[0] ^ in[1]) & 1) {                                  /* it goes through the plane: through the triangle too? */
        const u128 s = HL(hk_div(n0, spu_fs(n0, n1)), 0), at = spu_fma(s, d[1], spu_fm(spu_fs(F(0x3F800000), s), d[0])), eps = HQ(0x250D0);
        if (nj_gt(eps._u32[0], at._u32[0]) && nj_gt(eps._u32[1], at._u32[1]) && nj_gt(eps._u32[2], at._u32[2])) {
            u128 best = F(0xFF7FFFEDu); out[3]._u32[3] = best._u32[0];
            for (int i = 0; i < 2; i++) {                        /* out along the normal, by either end */
                const u128 n = i ? n1 : n0, w = spu_fs(hk_neg(hk_abs(n)), R); if ((in[i] & 14) != 14 || !HGT(w, best)) continue;
                const int under = in[i] & 1; out[2] = spu_fma(N, HL(spu_fs(under ? rt : hk_neg(rt), n), 0), c[i]); out[3] = hk_w(under ? N : spu_fs(F(0), N), w._u32[0]); best = F(w._u32[0]);
            }
            const u128 dd = spu_fs(d[1], d[0]), dn = HL(dd, 3);
            for (int k = 0; k < 3; k++) {                       /* or over a side */
                const u128 de = HL(dd, k), dk = HL(d[0], k), sum = spu_fa(R, best), cr = spu_fms(de, n0, spu_fm(dn, dk)), one = hk_div(F(0x3F800000), spu_fma(dn, dn, spu_fm(de, de))), d2 = spu_fm(one, spu_fm(cr, cr));
                if (!HGT(spu_fm(sum, sum), d2)) continue;
                const u128 s2 = spu_fm(spu_fma(de, dk, spu_fm(dn, n0)), hk_neg(one)); if (!HGT(s2, F(0xB8D1B717u)) || !HGT(F(0x3F800346), s2)) continue;
                const int down = nj_gt(0, dn._u32[0]); const u128 dist = hk_neg(hk_sqrt(d2)); u128 v = F(0); for (int i = 0; i < 3; i++) v._u32[i] = M[i]._u32[k];
                u128 n = spu_fma(N, HL(hk_neg(down ? hk_neg(de) : de), 0), spu_fm(v, HL(down ? hk_neg(dn) : dn, 0))); n = spu_fm(n, F(hk_unit(hk_dot(n, n))));
                const u128 s4 = HL(s2, 0); best = F(spu_fs(dist, R)._u32[0]); out[3] = hk_w(n, best._u32[0]);
                out[2] = spu_fma(n, HL(spu_fs(rt, dist), 0), spu_fma(s4, c[1], spu_fm(spu_fs(F(0x3F800000), s4), c[0])));
            }
            return;
        }
    }
    const u128 seg = spu_fs(c[1], c[0]); const int both = ((in[0] | in[1]) & 14) != 14;
    for (int i = 0; i < 2; i++) {                               /* by the ends that are over it, else by the sides */
        if (!both && (in[i] & 14) == 14) {
            const u128 n = HL(d[i], 3); const int under = in[i] & 1;
            out[2 * i] = spu_fma(N, HL(spu_fs(under ? hk_neg(rt) : rt, n), 0), c[i]); out[2 * i + 1] = hk_w(under ? spu_fs(F(0), N) : N, spu_fs(under ? hk_neg(n) : n, R)._u32[0]); continue;
        }
        static const uint8_t from[3] = { 1, 2, 0 }, to[3] = { 2, 0, 1 }; int o = i;
        for (int k = 0; k < 3; k++) {
            if ((both ? in[0] & in[1] : in[i]) & (8u >> k)) continue;
            const u128 v = spu_fs(t[to[k]], t[from[k]]); u128 at, gap, d2; const uint32_t met = hq_lines(c[0], seg, t[from[k]], v, &at, &gap, &d2);
            const u128 m = spu_fa(R, HL(out[2 * i + 1], 3)); if (!HGT(spu_fm(m, m), d2)) continue;
            if (met >> o & 1) { if (!both) continue; o = 1; }
            u128 n = spu_fnms(ZXY(seg), YZX(v), spu_fm(YZX(seg), ZXY(v))); const u128 eps = F(HW(0x23EE8)), e2 = spu_fm(eps, eps);
            if (met) {
                if (HGT(d2, e2)) n = gap;
                else { gap = F(0); for (int j = 0; j < 3; j++) gap._u32[j] = M[j]._u32[k]; if (!HGT(hk_dot(n, n), e2)) n = gap; }
            }
            n = spu_fm(n, F(hk_unit(hk_dot(n, n)))); const u128 h = hk_dot(n, gap); const int back = nj_gt(0, h._u32[0]); const u128 a = back ? hk_neg(h) : h; if (back) n = spu_fs(F(0), n);
            out[2 * i] = spu_fma(n, HL(spu_fs(rt, a), 0), at); out[2 * i + 1] = hk_w(n, spu_fs(a, R)._u32[0]);
        }
        if (both) return;
    }
}
/* 0F770: X a capsule, Y a triangle */
static int hq_capsule(spu_context* ctx, uint32_t X, uint32_t Y, uint32_t ask, uint32_t coll) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 416), lr = ctx->gpr[0], r3 = ctx->gpr[3]; const uint32_t hit = HR(1) + 96, a = HW(X), b = HW(Y); hk_stamp(ctx, 0x23B10);
    const u128 t0 = HQ(b + 32), t1 = HQ(b + 48), t2 = HQ(b + 64), u = spu_fs(t1, t0), v = spu_fs(t0, t2), w = spu_fs(t2, t1), x = hk_cross(w, v); u128 q, p[2], M[4], c[2], t[3], out[4];
    q._u32[0] = hk_dot(w, w)._u32[0]; q._u32[1] = hk_dot(v, v)._u32[0]; q._u32[2] = hk_dot(u, u)._u32[0]; q._u32[3] = hk_dot(x, x)._u32[0];
    const u128 r = hk_rsq(q); p[0] = spu_fma(spu_fnms(q, spu_fm(r, r), F(0x3F800000)), spu_fm(r, F(0x3F000000)), r); p[1] = spu_fm(HL(p[0], 3), HL(q, 3));
    for (int i = 0; i < 4; i++) M[i] = HQ(HW(X + 32) + 16 * i); c[0] = hk_point(M, HQ(a + 32)); c[1] = hk_point(M, HQ(a + 48));
    for (int i = 0; i < 4; i++) M[i] = HQ(HW(Y + 32) + 16 * i); t[0] = hk_point(M, t0); t[1] = hk_point(M, t1); t[2] = hk_point(M, t2);
    for (int i = 0; i < 4; i++) out[i] = F(0); hq_capsule_triangle(ls, c, F(HW(a + 16)), t, F(HW(b + 16)), p, HQ(ask + 32), out);
    const int k = HGT(HL(out[3], 3), HL(out[1], 3)) ? 0 : 2;
    if (nj_gt(HW(ask + 32), out[k + 1]._u32[3])) { HSQ(hit, out[k]); HSQ(hit + 16, out[k + 1]); HSW(hit + 32, X); HSW(hit + 36, Y); hq_tell(ctx, coll, hit, 0xF9F8); }
    hk_stamp(ctx, 0x236A0); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
int hq_capsule_near(spu_context* ctx) { return hq_capsule(ctx, HR(3), HR(4), HR(5), HR(6)); }

/* --- what holds more shapes: asks for each child that may count --- */
static uint32_t hq_fn(const uint8_t* ls, uint32_t table, uint32_t a, uint32_t b) { return HW(table + 0x100 + 8 * (uint32_t)HB(table + (HW(a + 12) << 4) + HW(b + 12))); }
static uint32_t hq_filter(const uint8_t* ls, uint32_t ask, int* by_group) { const uint32_t p = HW(ask + 48), f = p ? p - 12 : 0; *by_group = HW(f + 32) == 2; return f; }
/* 0ECC0: Y a mesh or many shapes, with a tree over them */
static int hq_tree(spu_context* ctx, uint32_t X, uint32_t Y, uint32_t ask, uint32_t coll) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 1152), lr = ctx->gpr[0], r3 = ctx->gpr[3]; const uint32_t sp = HR(1), T = sp + 64, box = sp + 32, keys = sp + 396, a = HW(X), m = HW(Y); hk_stamp(ctx, 0x23AC0);
    ctx->gpr[3] = F(T); ctx->gpr[4] = F(HW(Y + 32)); ctx->gpr[5] = F(HW(X + 32)); hk_relative(ctx);
    if (!hs_box_at(ctx, a, T, HQ(ask + 32), box, 0)) { ctx->gpr[5] = HQ(ask + 32); const uint32_t s = HR(5); hk_pure(ctx, KIND(a, 24), 0xEDA8, a, T, s, box, HR(7)); }
    HSW(sp + 0x180, keys); HSW(sp + 0x184, 0); HSW(sp + 0x188, 0x80000080u);
    const uint32_t n = hk_touched(ctx, m, box, keys, 128); HSW(sp + 0x184, n); hk_stamp(ctx, 0x23AE0);
    HSQ(sp + 0x70, F(Y)); HSQ(sp + 0x60, HQ(Y + 32));
    if ((int32_t)HW(m + 56) > 0) { ctx->gpr[3] = F(m); hk_tree_rest(ctx); }
    const uint32_t H = m + 64, get = KIND(H, 32);
    for (uint32_t i = 0; (int32_t)n > 0 && i != n; i++) {
        const uint32_t key = HW(keys + 4 * i); int group; const uint32_t f = hq_filter(ls, ask, &group);
        if (group && !hk_allows(ctx, f, ask, X, H, key)) continue;
        ctx->gpr[3] = F(H); ctx->gpr[4] = F(key); ctx->gpr[5] = F(sp + 128);
        if (!(get == 0x9FE0 ? hk_child_at(ctx) : get == 0x92B8 && hk_mesh_triangle(ctx))) hk_pure(ctx, get, 0xEEB4, H, key, sp + 128, HR(6), HR(7));
        const uint32_t c = HR(3); HSQ(sp + 0x50, F(key)); HSQ(sp + 0x40, F(c)); hq_call(ctx, hq_fn(ls, HW(ask + 16), a, c), 0xEF14, X, sp + 0x40, ask, coll);
    }
    hk_stamp(ctx, 0x23AF0); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
/* 0F300: X a list of shapes; they come from main memory, sixteen of its entries at a time */
static int hq_list(spu_context* ctx, uint32_t X, uint32_t Y, uint32_t ask, uint32_t coll) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 4656), lr = ctx->gpr[0], r3 = ctx->gpr[3]; const uint32_t sp = HR(1), L = HW(X), many = HW(L + 28), one = sp + 0x60, some = sp + 352; uint32_t from = HW(L + 24); hk_stamp(ctx, 0x23B00);
    HSQ(sp + 0x50, F(X)); HSQ(sp + 0x40, HQ(X + 32));
    for (uint32_t i = 0; i < many; i += 16, from += 256) {
        const uint32_t n = many - i > 16 ? 16 : many - i; hk_dma(ctx, some, from & ~15u, 16 * n, 0x40); hk_fence(ctx, 15);
        for (uint32_t k = 0; k < n; k++) {
            int group; const uint32_t f = hq_filter(ls, ask, &group); if (group && !hk_allows(ctx, f, ask, Y, L, i + k)) continue;
            hk_copy(ls, one, hk_line(ctx, HW(0x25000), HW(some + 16 * k), 14), 16); HSQ(sp + 0x20, F(one)); HSQ(sp + 0x30, F(i + k));
            hq_call(ctx, hq_fn(ls, HW(ask + 16), one, HW(Y)), 0xF538, sp + 32, Y, ask, coll);
        }
    }
    hk_stamp(ctx, 0x236A0); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
int hq_in_tree(spu_context* ctx) { return hq_tree(ctx, HR(3), HR(4), HR(5), HR(6)); }
int hq_in_list(spu_context* ctx) { return hq_list(ctx, HR(3), HR(4), HR(5), HR(6)); }
/* 0F118, 0F6A0: the same with the bodies the other way around */
static int hq_other_way(spu_context* ctx, int (*fn)(spu_context*, uint32_t, uint32_t, uint32_t, uint32_t), uint32_t X, uint32_t Y, uint32_t ask, uint32_t coll) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 48); const uint32_t c = HR(1) + 32; HSW(c, 0x23B58); HSW(c + 4, 0x7F7FFFEDu); HSW(c + 8, coll); fn(ctx, Y, X, ask, c); ctx->gpr[1] = was; return 1;
}
int hq_in_tree2(spu_context* ctx) { return hq_other_way(ctx, hq_tree, HR(3), HR(4), HR(5), HR(6)); }
int hq_in_list2(spu_context* ctx) { return hq_other_way(ctx, hq_list, HR(3), HR(4), HR(5), HR(6)); }
static int hq_ask(spu_context* ctx, uint32_t fn, uint32_t link, uint32_t X, uint32_t Y, uint32_t ask, uint32_t coll) {
    (void)link; switch (fn) {
        case 0x112F8: return hq_convex(ctx, X, Y, ask, coll); case 0xECC0: return hq_tree(ctx, X, Y, ask, coll); case 0xF300: return hq_list(ctx, X, Y, ask, coll);
        case 0xF770: return hq_capsule(ctx, X, Y, ask, coll); case 0xFA50: return hq_other_way(ctx, hq_capsule, X, Y, ask, coll); case 0xF118: return hq_other_way(ctx, hq_tree, X, Y, ask, coll); case 0xF6A0: return hq_other_way(ctx, hq_list, X, Y, ask, coll); default: return 0;
    }
}

/* --- jobs --- */
/* 040A0: job r3, r4 { +10 table, +30 filter }, r5 the pairs (32 bytes: two bodies, where hits go, room, how many, where that is counted), r6 where they are in main
 * memory, r7 how many. Three caches: bodies (80 bytes), shapes (256), transforms (64). A pair on its way: +0 its tag, +10 +20 the pair here and there, +30 +40
 * its bodies, +50 +60 their names, +70 +80 shapes, +90 +A0 transforms, +B0 +C0 what else their body holds, +D0 room for hits. */
static uint32_t hq_line(spu_context* ctx, uint32_t cache, uint32_t ea, uint32_t tag) { return hk_line_(ctx, cache, ea, tag, 0); }
int hq_pairs(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t J = HR(3), C = HR(4), in = HR(5), there = HR(6), n = HR(7), base = HW(0x250F0), f = HW(C + 48); if ((int32_t)n < -2) return 0;
    const u128 room = HQ(0x250F0), lr = ctx->gpr[0], r3 = ctx->gpr[3], was = hk_frame(ctx, 1152); const uint32_t sp = HR(1), P = base + 256, ask = sp + 0x70, coll = sp + 0x20, X = sp + 0x100, Y = sp + 0x1C0;
    if (f && f != 12) hk_dma(ctx, base, f - 12, 256, 0x40); else HSW(base + 32, 1);
    HSQ(ask, F(0x24480)); HSQ(ask + 16, HQ(C + 16)); HSQ(ask + 32, F(HW(J + 12))); HSQ(ask + 48, F(base ? base + 12 : 0));
    uint32_t at = P + 1280, s[4]; for (uint32_t i = 0; i < 4; i++) { s[i] = P + 304 + 224 * i; HSQ(s[i], F(2 + i)); HS1(s[i] + 0xD0, at); at += 768; }
    static const uint16_t cache[3][4] = { { 80, 192, 4, 1536 }, { 256, 64, 2, 2176 }, { 64, 192, 4, 1280 } };
    for (uint32_t i = 0; i < 3; i++) { const uint32_t c = P + 96 * i; HSQ(c, F(1)); HSQ(c + 16, F(cache[i][0])); HSQ(c + 32, F(cache[i][1])); HSQ(c + 48, F(cache[i][2])); ctx->gpr[3] = F(c); ctx->gpr[4] = F(at); HS1(0x250F0, at += cache[i][3]); hk_cache_init(ctx); }
    hk_fence(ctx, 1);
    for (uint32_t i = 0; i != n + 3; i++) {
        const uint32_t s0 = s[-i & 3], s1 = s[(1 - i) & 3], s2 = s[(2 - i) & 3];
        const uint32_t t0 = HW(s0); hk_fence(ctx, t0);
        if (i < n) {
            const uint32_t p = in + 32 * i; HS1(s0 + 16, p); HS1(s0 + 32, there + 32 * i); HSQ(s0 + 0x50, HQ(p)); HSQ(s0 + 0x60, spu_rotqbyi(HQ(p), 4));
            HS1(s0 + 0x30, hq_line(ctx, P, HW(p), t0)); HS1(s0 + 0x40, hq_line(ctx, P, HW(p + 4), t0));
        }
        if (i - 1 < n) {
            const uint32_t t1 = HW(s1), body[2] = { HW(s1 + 0x30), HW(s1 + 0x40) }; hk_fence(ctx, t1);
            for (uint32_t k = 0; k < 2; k++) {
                const uint32_t b = body[k], shape = HW(b); if (!shape) { HSQ(s1 + 0x70 + 16 * k, F(0)); continue; }
                HS1(s1 + 0x70 + 16 * k, hq_line(ctx, P + 96, shape, t1)); HS1(s1 + 0x90 + 16 * k, hq_line(ctx, P + 192, HW(b + 8), t1)); HS1(s1 + 0xB0 + 16 * k, HW(b + 28));
            }
        }
        if (i - 2 >= n) continue;
        const uint32_t t2 = HW(s2); hk_fence(ctx, t2); const uint32_t a = HW(s2 + 0x70), b = HW(s2 + 0x80); if (!a || !b) continue;
        const uint32_t fn = hq_fn(ls, HW(C + 16), a, b), p = HW(s2 + 16), to = HW(s2 + 0xD0); if (!fn) continue;
        HSQ(X, F(a)); HSQ(X + 16, F(~0u)); HSQ(X + 32, F(HW(s2 + 0x90))); HSQ(X + 48, F(0)); HSQ(X + 0x70, F(HW(s2 + 0xB0)));
        HSQ(Y, F(b)); HSQ(Y + 16, F(~0u)); HSQ(Y + 32, F(HW(s2 + 0xA0))); HSQ(Y + 48, F(0)); HSQ(Y + 0x70, F(HW(s2 + 0xC0)));
        HSW(coll, 0x23798); HSW(coll + 4, 0x7F7FFFEDu); HSQ(coll + 16, F(to)); HSQ(coll + 32, F(to)); HSQ(coll + 48, F(HW(p + 12))); HSQ(coll + 64, F(0));
        HSQ(0x24030, HQ(s2 + 0x50)); HSQ(0x24040, HQ(s2 + 0x60));
        if (g_hk_rec == 2 || !hq_ask(ctx, fn, 0x48C0, X, Y, ask, coll)) { const u128 sp0 = ctx->gpr[1]; hk_do(ctx, fn, 0x48C0, X, Y, ask, coll, HR(7)); ctx->gpr[1] = sp0; }
        const uint32_t found = HW(coll + 64) & 0xFFFF, count = HW(p + 20); uint32_t out = HW(p + 8); HSW(p + 16, found);
        if (count) {                                            /* pairs that share the room for hits */
            ctx->gpr[3] = F(0x27280); ctx->gpr[4] = F(count); ctx->gpr[5] = F(found); hk_add_to(ctx); const uint32_t first = HR(3);
            if ((int32_t)(first + found) > (int32_t)HW(p + 12)) { ctx->gpr[3] = F(0x27280); ctx->gpr[4] = F(count); ctx->gpr[5] = F(0u - found); hk_add_to(ctx); continue; }
            out += 48 * first;
        }
        if (!out) continue;
        if (found) hk_dma(ctx, to, out, 48 * found, 0x20);
        if (there) hk_dma(ctx, p + 16, HW(s2 + 32) + 16, 4, 0x20);
    }
    spu_wrch(ctx, MFC_WrTagMask, F(~0u)); HSQ(0x250F0, room); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
/* 04BA8: job r6 of queue r3: +C how far, +14 its pairs in main memory, +18 how many; and the next one */
int hq_pairs_job(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t q = HR(3), j = HR(4), dont_wait = HR(5), J = HR(6), C = HR(7), mem = HW(0x250F0), n = HW(J + 24), at = HW(J + 20); const u128 room = HQ(0x250F0), lr = ctx->gpr[0], was = hk_frame(ctx, 160);
    HS1(0x250F0, mem + ((32 * n + 127) & ~127u)); hk_dma(ctx, mem, at & ~15u, 32 * n, 0x40); hk_fence(ctx, 0);
    HS_GO(hq_pairs, 0x40A0, 0x4C68, 0, J, C, mem, at, n); HSQ(0x250F0, room); const uint32_t end = hk_next(ctx, q, 4, j, j, dont_wait); ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, end);
}

/* --- the tables, and the task --- */
#define QTABLE(name, n, ...) int name(spu_context* ctx) { static const uint32_t w[n][2] = { __VA_ARGS__ }; uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); for (int i = 0; i < n; i++) HSQ(to + w[i][0], F(w[i][1])); return 1; }
QTABLE(hq_fns_triangle, 5, { 0x60, 0xE2B8 }, { 0x70, 0xE5E8 }, { 0x10, 0xE3C0 }, { 0, 0xE4B8 }, { 0x40, 0xE218 })
QTABLE(hq_fns_sphere, 5, { 0x60, 0xDF10 }, { 0x70, 0xDF88 }, { 0x10, 0xDEE0 }, { 0, 0xDED0 }, { 0x40, 0xDEC8 })
QTABLE(hq_fns_box, 5, { 0x60, 0xABE8 }, { 0x70, 0xACE0 }, { 0x10, 0xAFD0 }, { 0, 0xAC80 }, { 0x40, 0xABE0 })
QTABLE(hq_fns_capsule, 5, { 0x60, 0xB188 }, { 0x70, 0xB4C8 }, { 0x10, 0xB270 }, { 0, 0xB130 }, { 0x40, 0xB080 })
QTABLE(hq_fns_moved, 5, { 0x60, 0xBDC0 }, { 0x70, 0xBFD0 }, { 0x10, 0xBC68 }, { 0, 0xBE80 }, { 0x40, 0xBBF8 })
QTABLE(hq_fns_shifted, 5, { 0x60, 0xC678 }, { 0x70, 0xC498 }, { 0x10, 0xC300 }, { 0, 0xC3F0 }, { 0x40, 0xC778 })
QTABLE(hq_fns_hull, 5, { 0x60, 0xC800 }, { 0x70, 0xCB30 }, { 0x10, 0xC8B8 }, { 0, 0xCEA0 }, { 0x40, 0xC7E8 })
QTABLE(hq_fns_storage, 4, { 0x60, 0xA1A0 }, { 0x70, 0xA280 }, { 0x90, 0xA668 }, { 0x80, 0x9FE0 })
QTABLE(hq_fns_tree, 2, { 0x60, 0xA810 }, { 0x70, 0xA9B8 })
/* what is asked of two shapes, and of two that move: by kinds */
static const struct { uint32_t near_, cast; uint8_t a, b; } hq_two[9] = { { 0x112F8, 0x100E0, 1, 1 }, { 0xFCB0, 0x100E0, 2, 4 }, { 0xFF28, 0xFF88, 4, 2 }, { 0xF770, 0x100E0, 6, 4 }, { 0xFA50, 0xFAB0, 4, 6 },
    { 0xF300, 0, 10, 2 }, { 0xF6A0, 0, 2, 10 }, { 0xECC0, 0xE9F0, 2, 11 }, { 0xF118, 0xF178, 11, 2 } };
static int hq_two_fns(spu_context* ctx, int i) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); HSW(to, hq_two[i].near_); if (hq_two[i].cast) HSW(to + 4, hq_two[i].cast); return 1; }
#define QTWO(name, i) int name(spu_context* ctx) { return hq_two_fns(ctx, i); }
QTWO(hq_two0, 0) QTWO(hq_two1, 1) QTWO(hq_two2, 2) QTWO(hq_two3, 3) QTWO(hq_two4, 4) QTWO(hq_two5, 5) QTWO(hq_two6, 6) QTWO(hq_two7, 7) QTWO(hq_two8, 8)
static void hq_put_two(uint8_t* ls, uint32_t t, uint32_t a, uint32_t b, uint32_t near_, uint32_t cast) { const uint32_t i = HB(t + 16 * a + b); if (i > 1) { HSW(t + 0x100 + 8 * i, near_); HSW(t + 0x104 + 8 * i, cast); } }
int hq_two_put(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t h = HR(6); hq_put_two(ls, HR(3), HR(4), HR(5), HW(h), HW(h + 4)); return 1; }          /* 03488 */
/* 03508: the table from the world at r3, to r4: 16 * 16 bytes, which functions for each two kinds; r5 what each kind is besides */
int hq_two_all(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t from = HR(3), t = HR(4), to = HR(5), m = HW(0x250F0); uint32_t cast = 0; const u128 room = HQ(0x250F0);
    HS1(0x250F0, m + 7680); hk_dma(ctx, m, from & ~15u, 7632, 0x40); hk_fence(ctx, 14);
    for (uint32_t i = 0; i < 16; i++) HSQ(t + 16 * i, HQ(m + 416 + 32 * i));
    hk_copy(ls, to + 512, m + 272, 8); HSQ(0x250F0, room);
    for (int i = 0; i < 9; i++) { if (hq_two[i].cast) cast = hq_two[i].cast; hq_put_two(ls, t, hq_two[i].a, hq_two[i].b, hq_two[i].near_, cast); }
    return 1;
}
/* 036F0: jobs of queue r3, one after the other */
int hq_jobs_all(spu_context* ctx) {
    static const struct { uint16_t fn, link; } kinds[7] = { { 0x6220, 0x3944 }, { 0x82D8, 0x3A08 }, { 0x3CC0, 0x3A34 }, { 0x4BA8, 0x3A68 }, { 0x6B30, 0x3A98 }, { 0x58F0, 0x3AF8 }, { 0x7968, 0x3AC8 } };       /* 40 .. 46 */
    uint8_t* const ls = ctx->ls; const uint32_t q = HR(3), a = HR(4), dont_wait = HR(5); const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 880); const uint32_t sp = HR(1), J = (sp + 159) & ~127u, C = sp + 480;
    HSW(q + 92, 0x11060); HSW(q + 96, 0x10EF8); HSW(q + 100, 0); uint32_t end = hk_next(ctx, q, 4, 0, J, dont_wait);
    if (!end) {
        const uint32_t mem = HW(0x250F0), c1 = sp + 288, c2 = sp + 384;
        HSQ(c1, F(1)); HSQ(c1 + 16, F(256)); HSQ(c1 + 32, F(960)); HSQ(c1 + 48, F(16)); HS1(0x250F0, mem + 17408); ctx->gpr[3] = F(c1); ctx->gpr[4] = F(mem); hk_cache_init(ctx); HS1(0x25000, c1);
        HSQ(c2, F(1)); HSQ(c2 + 16, F(512)); HSQ(c2 + 32, F(448)); HSQ(c2 + 48, F(8)); HS1(0x250F0, mem + 34816); ctx->gpr[3] = F(c2); ctx->gpr[4] = F((mem + 17408 + 511) & ~511u); hk_cache_init(ctx); HS1(0x27320, c2);
        hk_dma(ctx, C, HW(a) & ~15u, 256, 0x40); hk_fence(ctx, 14); HS_GO(hq_two_all, 0x3508, 0x38BC, 0, HW(C), 0x24180, 0x24480); HS1(C + 16, 0x24180);
        do {
            const uint32_t k = HH(J) - 40u; if (k > 6) { end = 3; break; }
            end = HS_GO(k == 3 ? hq_pairs_job : NULL, kinds[k].fn, kinds[k].link, 0, q, J, dont_wait, J, C);
        } while (!end);
        HSQ(0x25000, F(0)); HSQ(0x27320, F(0)); HS1(0x250F0, mem);
    }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, end);
}
/* 03278: r3 { job queue's head, more, .. }, r4 the memory it may use, r5 how much */
int hq_task_run(spu_context* ctx) {
    static const struct { int (*fn)(spu_context*); uint32_t kind; } kinds[] = { { hq_fns_box, 5 }, { hq_fns_triangle, 4 }, { hq_fns_sphere, 2 }, { hq_fns_capsule, 6 }, { hk_cylinder_step, 3 }, { hq_fns_storage, 10 },
        { hq_fns_shifted, 12 }, { hq_fns_moved, 13 }, { hq_fns_tree, 11 }, { hk_fns_mesh, 15 }, { hq_fns_hull, 7 } };
    uint8_t* const ls = ctx->ls; const uint32_t a = HR(3), mem = HR(4), size = HR(5), head = HW(a), more = HW(a + 4); if (HW(a + 8)) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 272); const uint32_t sp = HR(1), t = sp + 48; HS1(0x25110, sp + 32); HSW(sp + 32, 0); HSQ(0x250F0, F(mem)); HSQ(0x25100, F(mem + size));
    ctx->gpr[3] = F(t); hk_fns_none(ctx); for (unsigned i = 0; i < sizeof kinds / sizeof kinds[0]; i++) { ctx->gpr[3] = F(t); kinds[i].fn(ctx); ctx->gpr[3] = F(kinds[i].kind); ctx->gpr[4] = F(t); hk_type(ctx); }
    hk_dma(ctx, 0x24080, head & ~15u, 16, 0x40); hk_dma(ctx, 0x24100, more & ~15u, 128, 0x40); hk_fence(ctx, 14);
    ctx->gpr[3] = F(0x24100); ctx->gpr[4] = F(0x24080); ctx->gpr[5] = F(1); hq_jobs_all(ctx); hk_sem_up(ctx, HW(0x24170), 1); ctx->gpr[1] = was; ctx->gpr[0] = lr; return 1;
}
