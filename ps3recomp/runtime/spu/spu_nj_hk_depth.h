/* How deep two convex shapes are in each other (EPA), for the collision and the casts task: when the closest-point search
 * (hk_gjk) finds that they touch. In the shape of all differences of their points, a tetrahedron around the origin grows by
 * the farthest point beyond its nearest side until that side is as far out as it goes.
 * Included by spu_nj_hk_impl.h after spu_nj_hk_casts.h.
 * The hull at 27800's top: +0 +10 smallest and largest distance of the point from the sides seen, +20 points, +30 free sides, +40 sides,
 *   +50 the points of 64 bytes { difference, of A, of B, an edge while a hole is open }, +790 the free sides, +850 the sides of 80 bytes
 *   { its normal, three edges { point, next, the one of the side beyond, side }, distance and how it was seen: 1 from in front,
 *     2 not, 3 looked at, 4 trouble } */
typedef struct { spu_context* ctx; const hk_image* im; uint32_t A, B, pa, pb, n, tries; u128 T[4], W[4], tol; } hu_in;
typedef struct { u128 w, a, b; } hu_point;
static hu_point hu_far(hu_in* e, u128 d) {                       /* 21900 */
    hu_point p; p.a = hk_far(e->ctx, e->im, e->A, d); p.b = hk_far(e->ctx, e->im, e->B, hk_back(e->T, spu_fs(F(0), d))); p.w = spu_fs(p.a, hk_point(e->T, p.b)); return p;
}
static uint32_t hu_farther(hu_in* e, u128 d, u128 from, hu_point* out) {       /* 21A78: along d or against it, what is farther from there */
    const u128 back = spu_fs(F(0), d); const hu_point p = hu_far(e, d), q = hu_far(e, back);
    const u128 sq = hk_dot(spu_fs(q.w, from), back), sp = hk_dot(spu_fs(p.w, from), d); if (HGT(sq, sp)) { *out = q; return sq._u32[0]; } *out = p; return sp._u32[0];
}
static void hu_more(hu_in* e, const hu_point* p) { uint8_t* const ls = e->ctx->ls; const uint32_t i = e->n++; e->W[i] = p->w; HSQ(e->pa + 16 * i, p->a); HSQ(e->pb + 16 * i, p->b); }      /* 216F0 */
static u128 hu_across(u128 d) {                                 /* some direction across d */
    const u128 a = hk_abs(d); const int less = nj_gt(a._u32[0], a._u32[1]), more = 1 - less, o = nj_gt(a._u32[less], a._u32[2]) ? less : 2; u128 q = F(0); q._u32[more] = d._u32[o]; q._u32[o] = d._u32[more] ^ 0x80000000u; return q;
}
static u128 hu_unit(u128 v) { return spu_fm(v, F(hk_unit(hk_dot(v, v)))); }
/* 21E00: a tetrahedron from up to four differences. 1: done without (state 0: they only touch, with a direction; 3: no way) */
static int hu_begin(hu_in* e, u128* way, int* state) {
    uint8_t* const ls = e->ctx->ls; spu_context* const ctx = e->ctx; const u128 tol2 = spu_fm(e->tol, e->tol); int from = -1; hu_point p, q; u128* const W = e->W; *state = 0;
    switch (e->n) { case 4: goto four; case 3: goto three; case 2: goto two; case 1: goto one; case 0: goto none; default: goto fail; }
none: { e->n = 0; const u128 d = HGT(hk_dot(e->T[3], e->T[3]), tol2) ? spu_fs(F(0), e->T[3]) : HQ(HA(0x27790)); p = hu_far(e, d); hu_more(e, &p); from = 0; if (!HGT(hk_dot(W[0], W[0]), tol2)) { *way = d; return 1; } }
one: if (!HGT(hk_dot(W[0], W[0]), tol2)) { if (from > -1) goto fail; goto none; }
    { p = hu_far(e, W[0]); q = hu_far(e, spu_fs(F(0), W[0])); const u128 a = spu_fs(p.w, W[0]), b = spu_fs(q.w, W[0]); hu_more(e, HGT(hk_dot(b, b), hk_dot(a, a)) ? &q : &p); from = 1; }
two: { const u128 d = spu_fs(W[0], W[1]); if (!HGT(hk_dot(d, d), tol2)) { if (from > 0) goto fail; e->n = 1; goto one; }
      const u128 a = hu_across(d), b = hk_cross(d, a); const uint32_t fa = hu_farther(e, hu_unit(a), W[0], &p), fb = hu_farther(e, hu_unit(b), W[0], &q); hu_more(e, nj_gt(fa, fb) ? &p : &q); from = 2; }
three: { const u128 n = hk_cross(spu_fs(W[0], W[1]), spu_fs(W[1], W[2])), nn = hk_dot(n, n);
      if (nj_key(nn._u32[0]) == 0) { if (from > 1) { *way = hu_unit(hu_across(spu_fs(W[0], W[1]))); return 1; } e->n = 2; goto two; }
      const u128 d = hu_unit(n); const uint32_t f = hu_farther(e, d, W[0], &p); if (HGT(e->tol, F(f))) { *way = d; return 1; } hu_more(e, &p); from = 3; }
four: { const u128 n = hk_cross(spu_fs(W[0], W[1]), spu_fs(W[1], W[2])), s = hk_dot(spu_fs(W[3], W[0]), n); if (HGT(spu_fm(s, s), spu_fm(hk_dot(n, n), tol2))) return 0;
      if (from > 2) goto fail; e->n = 3; goto three; }
fail: *state = 3; return 1;
}
static void hu_plane(uint8_t* ls, uint32_t f, u128 n) { n = hu_unit(n); HSQ(f, n); HSW(f + 64, hk_dot(n, HQ(HW(f + 16)))._u32[0]); }
static void hu_side(uint8_t* ls, uint32_t f) { const u128 a = HQ(HW(f + 16)), b = HQ(HW(f + 32)), c = HQ(HW(f + 48)); hu_plane(ls, f, hk_cross(spu_fs(a, b), spu_fs(b, c))); }       /* 239D8 */
static void hu_four(uint8_t* ls, uint32_t H) {                  /* 23AB8: the first four sides */
    static const uint8_t t[12][3] = { { 0, 0xA0, 0x20 }, { 0x80, 0xF0, 0 }, { 0x40, 0x50, 0 }, { 0, 0, 0x20 }, { 0x40, 0xF0, 0x20 }, { 0xC0, 0xA0, 0 }, { 0, 0x50, 0x20 }, { 0xC0, 0xF0, 0x10 }, { 0x80, 0, 0 }, { 0x40, 0, 0x10 }, { 0x80, 0xA0, 0x10 }, { 0xC0, 0x50, 0x10 } };
    const uint32_t S = H + 2128, V = H + 80; HSQ(H + 64, F(4));
    for (uint32_t i = 0; i < 4; i++) { const uint32_t f = S + 80 * i; HSW(f + 68, 0); for (uint32_t k = 0; k < 3; k++) { const uint32_t e = f + 16 + 16 * k; const uint8_t* const w = t[3 * i + k]; HSW(e, V + w[0]); HSW(e + 4, f + 16 + 16 * ((k + 1) % 3)); HSW(e + 8, S + w[1] + 16 + w[2]); HSW(e + 12, f); } }
    hu_side(ls, S + 240);
    if (HGT(hk_dot(spu_fs(HQ(V), HQ(V + 64)), HQ(S + 240)), F(0))) {            /* inside out: the first two points change places */
        HSW(S + 176, V + 64); HSW(S + 96, V + 64); HSW(S + 16, V + 64); HSW(S + 256, V); HSW(S + 112, V); HSW(S + 48, V);
    }
    for (uint32_t i = 0; i < 4; i++) hu_side(ls, S + 80 * i);
}
#define EPS F(0x33D6BF94u)
static int hu_seen(uint8_t* ls, uint32_t H, uint32_t f, u128 p) {            /* does p see this side? the closest calls are kept */
    const u128 d = hk_dot(HQ(f), spu_fs(p, HQ(HW(f + 16)))); int how = 1;
    if (!HGT(d, HQ(H))) { const u128 l = spu_fa(d, EPS); how = 2; if (HGT(l, HQ(H))) HSQ(H, l); } else if (HGT(HQ(H + 16), d)) HSQ(H + 16, d);
    if (!HGT(HQ(H + 16), HQ(H))) how = 4;
    HSW(f + 68, (uint32_t)how); return how;
}
static int hu_open(uint8_t* ls, uint32_t H, uint32_t f, u128 p, uint32_t* n, uint32_t* last) {     /* 23140: takes side f and all p sees beyond it away; the hole's rim is kept at its points */
    int bad = 0;
    for (uint32_t e = f + 16; e != f + 64; e += 16) {
        const uint32_t over = HW(e + 8), g = HW(over + 12); int how = (int)HW(g + 68);
        if (!how) { how = hu_seen(ls, H, g, p); if (how == 4) { bad = 2; break; } if (how == 1) { bad = hu_open(ls, H, g, p, n, last); if (bad == 2) break; continue; } }
        if (how == 2) { HSQ(HW(over) + 48, ROT(HQ(e), 2)); (*n)++; *last = over; }
    }
    HSW(f + 64, 0x7F7FFFEDu); const uint32_t k = HW(H + 48); if ((int32_t)k > 47) return 2;
    HSW(H + 1936 + 4 * k, f); HSQ(H + 48, hs_plus(HQ(H + 48), 1)); return bad;
}
static void hu_unmark(uint8_t* ls, uint32_t H) { for (int32_t i = 0; i < (int32_t)HW(H + 64); i++) HSW(H + 2196 + 80 * i, 0); for (int32_t i = 0; i < (int32_t)HW(H + 32); i++) HSQ(H + 128 + 64 * i, F(0)); }
static int hu_close(uint8_t* ls, uint32_t H, uint32_t n, uint32_t last, uint32_t v) {       /* 233A8: n new sides from the rim to the new point v */
    uint32_t side[64], k = 0, e = last; if ((int32_t)n > 60) return 2;
    while (k != n && (int32_t)HW(H + 48) > 0) { side[k++] = HW(H + 1932 + 4 * HW(H + 48)); HSQ(H + 48, hs_plus(HQ(H + 48), ~0u)); }
    for (; (int32_t)k < (int32_t)n; k++) { side[k] = H + 2128 + 80 * HW(H + 64); HSQ(H + 64, hs_plus(HQ(H + 64), 1)); }
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++) {
        if (!e) return 2;
        const uint32_t f = side[i], next = i + 1 < n ? side[i + 1] : side[0], a = f + 16, b = f + 32, c = f + 48;
        HSW(a + 12, f); HSW(b + 12, f); HSW(c + 12, f); HSW(a + 4, b); HSW(b + 4, c); HSW(c + 4, a);
        const uint32_t from = HW(e), to = HW(HW(e + 4)); HSW(b, from); HSW(c, v); HSW(a, to); HSW(e + 8, a); HSW(a + 8, e); HSW(next + 40, c); HSW(c + 8, next + 32);
        const u128 n_ = hk_cross(spu_fs(HQ(to), HQ(from)), spu_fs(HQ(from), HQ(v))); if (nj_key(hk_dot(n_, n_)._u32[0]) == 0) return 2;
        hu_plane(ls, f, n_); const uint32_t at = HW(HW(e + 4)); e = HW(at + 48); HSQ(at + 48, F(0));
    }
    hu_unmark(ls, H); return e == last ? 0 : 2;
}
static int hu_grow(hu_in* e, uint32_t H, uint32_t f, uint32_t v, int* state) {        /* 21B88: 1: done, as state says */
    uint8_t* const ls = e->ctx->ls; const u128 p = HQ(v), n = HQ(f); u128 D[3]; for (int k = 0; k < 3; k++) D[k] = spu_fs(p, HQ(HW(f + 16 + 16 * k)));
    for (int k = 0; k < 3; k++) if (HGT(e->tol, spu_fma(HL(n, 2), HL(D[k], 2), spu_fma(HL(n, 1), HL(D[k], 1), spu_fm(HL(n, 0), HL(D[k], 0)))))) { *state = 0; return 1; }
    HSQ(H, EPS); HSQ(H + 16, F(0x7F7FFFEDu)); uint32_t count = 0, last = 0;
    if (hu_seen(ls, H, f, p) != 1 || hu_open(ls, H, f, p, &count, &last)) { *state = 3; return 1; }
    if ((int32_t)count > (int32_t)(HW(H + 48) - HW(H + 64) + 48)) { *state = 2; return 1; }
    if (hu_close(ls, H, count, last, v)) { *state = 3; return 1; }
    return 0;
}
/* 25468: p over the triangle a b c as shares of its points */
static void hu_shares(u128 p, u128 a, u128 b, u128 c, u128* out) {
    const u128 u = spu_fs(a, b), v = spu_fs(c, b), uu = hk_dot(u, u), uv = hk_dot(v, u), vv = hk_dot(v, v), det = spu_fms(uu, vv, spu_fm(uv, uv)), one = F(0x3F800000u), z = F(0);
    if (HGT(det, z)) {
        const u128 r = spu_fs(b, p), ru = hk_dot(r, u), rv = hk_dot(r, v), i = hk_div(one, det), x = spu_fms(uv, rv, spu_fm(vv, ru)), y = spu_fms(uv, ru, spu_fm(uu, rv));
        out[0] = spu_fm(i, x); out[2] = spu_fm(i, y); out[1] = spu_fm(i, spu_fs(spu_fs(det, x), y)); return;
    }
    const u128 w = spu_fs(a, c), ww = hk_dot(w, w);                            /* no area: along its longest side */
    if (HGT(vv, uu) ? HGT(vv, ww) : 0) { const u128 s = hk_div(hk_dot(spu_fs(p, b), v), vv); out[0] = z; out[2] = s; out[1] = spu_fs(one, s); return; }
    if (!HGT(vv, uu)) {
        if (HGT(uu, ww)) { const u128 s = hk_div(hk_dot(spu_fs(p, b), u), uu); out[2] = z; out[0] = s; out[1] = spu_fs(one, s); return; }
        if (!HGT(ww, z)) { out[0] = out[1] = out[2] = z; return; }
    }
    { const u128 s = hk_div(hk_dot(spu_fs(p, c), w), ww); out[1] = z; out[0] = s; out[2] = spu_fs(one, s); }
}
static uint32_t hu_nearer(uint8_t* ls, uint32_t H, uint32_t start) {        /* 237E8: over the edges the origin is beyond */
    uint32_t f = start, came = 0; const u128 far_ = F(HW(start + 64)); hu_unmark(ls, H);
    for (;;) {
        HSW(f + 68, 3); uint32_t go = 0;
        for (uint32_t e = f + 16; e != f + 64; e += 16) {
            if (e == came) continue;
            const u128 a = HQ(HW(e)), d = spu_fs(HQ(HW(HW(e + 4))), a), s = hk_dot(hk_cross(d, HQ(f)), a); if (!HGT(spu_fm(hk_dot(d, d), F(0xAEDBE6FEu)), spu_fm(s, hk_abs(s)))) continue;
            const uint32_t over = HW(e + 8), g = HW(over + 12); if (HGT(far_, F(0)) && HGT(spu_fm(far_, F(0x3F666666u)), F(HW(g + 64)))) continue;
            if (HW(g + 68) == 3) return g;
            go = g; came = over; break;
        }
        if (!go) return f;
        f = go;
    }
}
/* 22758: 0 found, way: the direction out; 1: more points would do, 2: no room, 3: no way */
static int hu_search(hu_in* e, u128* way) {
    spu_context* const ctx = e->ctx; uint8_t* const ls = ctx->ls; const uint32_t top = HA(0x27800); int state;
    for (;;) {
        if (hu_begin(e, way, &state)) { if (state != 3) return state; }
        else {
            const u128 was = HQ(top); const uint32_t H = was._u32[0]; uint32_t f; HSQ(top, hs_plus(was, 6016)); HSQ(H + 32, F(4));
            for (uint32_t i = 0; i < 4; i++) { const uint32_t v = H + 80 + 64 * i; HSQ(v, e->W[i]); HSQ(v + 16, HQ(e->pa + 16 * i)); HSQ(v + 32, HQ(e->pb + 16 * i)); HSQ(v + 48, F(0)); }
            hu_four(ls, H); HSQ(H + 48, F(0));
            for (;;) {
                f = H + 2128; for (int32_t i = 1; i < (int32_t)HW(H + 64); i++) if (nj_gt(HW(f + 64), HW(H + 2192 + 80 * i))) f = H + 2128 + 80 * i;
                const uint32_t v = H + 80 + 64 * HW(H + 32); HSQ(H + 32, hs_plus(HQ(H + 32), 1)); HSQ(v + 48, F(0));
                const hu_point p = hu_far(e, HQ(f)); HSQ(v + 16, p.a); HSQ(v + 32, p.b); HSQ(v, p.w);
                if (hu_grow(e, H, f, v, &state)) break;
                if ((int32_t)HW(H + 32) > 28) { state = 2; break; }
            }
            HSQ(top, was);
            if (state != 3) {                                 /* 21730: the points of the side the origin is over */
                for (int i = 1; ; i++) { u128 s[3]; hu_shares(HQ(HA(0x277D0)), HQ(HW(f + 16)), HQ(HW(f + 32)), HQ(HW(f + 48)), s); if (!HGT(F(0), s[0]) && !HGT(F(0), s[1]) && !HGT(F(0), s[2])) break; f = hu_nearer(ls, H, f); if (i == 10) break; }
                for (uint32_t i = 0; i < 3; i++) { const uint32_t v = HW(f + 16 + 16 * i); HSQ(e->pa + 16 * i, HQ(v + 16)); HSQ(e->pb + 16 * i, HQ(v + 32)); }
                *way = spu_fs(F(0), HQ(f)); return state;
            }
        }
        if (++e->tries == 1) { e->n = 1; continue; }          /* once more from one point, then from none with B moved a little */
        if ((int32_t)e->tries > 19) return 3;
        e->n = 0; const u128 r = hk_div(spu_csflt(F((e->tries * 0x41C64E6Du + 12345) & 0x7FFFFFFFu), 155), F(0x4EFFFFFFu)); u128 by = spu_fm(spu_fa(r, F(0xB8D1B717u)), F(0x3951B717u)); by._u32[3] = 0; e->T[3] = spu_fa(by, e->T[3]);
    }
}
/* 1A658: more than four points: a triangle and more */
static void hu_fewer(uint8_t* ls, uint32_t st, uint32_t tmp) {
    static const uint8_t t[5] = { 2, 0, 1, 2, 0 }; const uint32_t A = st + 0x60, B = st + 0xE0, L = st + 0x120;
    if (HW(st + 16) == 3) for (int32_t i = 0; i < (int32_t)HW(st); i++) if (hk_over(ls, st, HQ(A + 16 * i), B, 0) == 14) { HSQ(st, F(1)); HSQ(A, HQ(A + 16 * i)); return; }
    if (HW(st) == 3) for (int32_t i = 0; i < (int32_t)HW(st + 16); i++) if (hk_over(ls, st, HQ(B + 16 * i), A, 0) == 14) { HSQ(L, HQ(L + 16 * i)); HSQ(B, HQ(B + 16 * i)); HSQ(st + 16, F(1)); return; }
    const int na = HW(st) == 3 ? 3 : 1, nb = HW(st + 16) == 3 ? 3 : 1; uint32_t best = 0x7F7FFFEDu; int a = 0, b = 0;
    for (int i = 0; i < na; i++) for (int j = 0; j < nb; j++) {
        const u128 p = HQ(A + 16 * i), q = HQ(B + 16 * j); hk_edges(ls, p, spu_fs(HQ(A + 16 * t[2 + i]), p), q, spu_fs(HQ(B + 16 * t[2 + j]), q), tmp);
        if (nj_gt(best, HW(tmp + 32))) { best = HW(tmp + 32); a = i; b = j; }
    }
    if (na == 3) { HSQ(st, hs_plus(HQ(st), ~0u)); HSQ(A + 16 * t[a], HQ(A + 16 * HW(st))); }
    if (nb == 3) { HSQ(st + 16, hs_plus(HQ(st + 16), ~0u)); const uint32_t n = HW(st + 16), k = t[b]; HSQ(L + 16 * k, HQ(L + 16 * n)); HSQ(B + 16 * k, HQ(B + 16 * n)); }
}
/* 1A9A8: st the search's state as hk_gjk left it, T: B's place seen from A */
static void hk_depth(spu_context* ctx, uint32_t st, uint32_t a, uint32_t b, uint32_t at) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 304), lr = ctx->gpr[0]; const uint32_t A = st + 0x60, B = st + 0xE0, L = st + 0x120; const int na = (int32_t)HW(st), nb = (int32_t)HW(st + 16); int m;
#define PB(to, from) do { HSQ(L + 16 * (to), HQ(L + 16 * (from))); HSQ(B + 16 * (to), HQ(B + 16 * (from))); } while (0)
#define PA(to, from) HSQ(A + 16 * (to), HQ(A + 16 * (from)))
    if (nb > 3) { m = 4; PA(3, 0); PA(2, 0); PA(1, 0); }
    else if (nb == 3) { if (na > 1) { m = 4; PA(3, 1); PB(3, 0); } else m = 3; PA(2, 0); PA(1, 0); }
    else if (na > 3) { m = 4; PB(3, 0); PB(2, 0); PB(1, 0); }
    else if (na == 3) { if (nb > 1) { m = 4; PA(3, 0); PB(3, 1); } else m = 3; PB(2, 0); PB(1, 0); }
    else m = 1;
#undef PA
#undef PB
    hu_in e; e.ctx = ctx; e.im = hk_im(ctx); e.A = a; e.B = b; e.pa = A; e.pb = L; e.n = (uint32_t)m; e.tries = 0; e.tol = F(0x38D1B717u); hk_load(ls, at, e.T); u128 T[4]; memcpy(T, e.T, sizeof T); u128 way = F(0);
    for (int i = 0; i < m; i++) e.W[i] = spu_fs(HQ(A + 16 * i), HQ(B + 16 * i));
    int r = hu_search(&e, &way);
    if (r == 3) { const uint32_t out = HR(1) + 32; ctx->gpr[8] = F(out); hk_pure(ctx, HA(0x22D50), 0x22BA8, a, b, at, A, L); way = HQ(out); r = 1; }
    if (m == 1 || r == 1) { HSQ(st, F(1)); HSQ(st + 16, F(1)); }
    else {                                                    /* the same point twice is one */
#define ID(x) (HW((x) + 12) & 0xC0FFFFFFu)
        HSQ(st, F(3)); HSQ(st + 16, F(3));
        if (ID(A + 16) == ID(A + 32) || ID(A) == ID(A + 32)) HSQ(st, F(2));
        uint32_t n = HW(st); if (n > 1 && ID(A + 16) == ID(A)) { n--; HSQ(st, F(n)); HSQ(A, HQ(A + 16 * n)); }
        if (ID(L + 16) == ID(L + 32) || ID(L) == ID(L + 32)) HSQ(st + 16, F(2));
        n = HW(st + 16); if (n > 1 && ID(L + 16) == ID(L)) { n--; HSQ(st + 16, F(n)); HSQ(L, HQ(L + 16 * n)); }
#undef ID
        for (int i = (int)n - 1; i >= 0; i--) HSQ(B + 16 * i, hk_point(T, HQ(L + 16 * i)));
        if (HW(st) + HW(st + 16) > 4) hu_fewer(ls, st, HR(1) + 32);
        if (HW(st) == 2 && HW(st + 16) == 2) { const u128 p = HQ(A), q = HQ(B); hk_edges(ls, p, spu_fs(HQ(A + 16), p), q, spu_fs(HQ(B + 16), q), st + 0x170); }
    }
    HSQ(st + 0x50, F(1)); HSQ(st + 0x160, way); ctx->gpr[1] = was; ctx->gpr[0] = lr;
}
int hk_deep(spu_context* ctx) { const u128 r3 = ctx->gpr[3]; hk_depth(ctx, HR(3), HR(4), HR(5), HR(6)); ctx->gpr[3] = r3; return 1; }
