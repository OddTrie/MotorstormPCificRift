/* Havok's closest-point search between two convex shapes (GJK), shared by the collision and the 01A3D6AA
 * task. Included by spu_nj_hk_impl.h. st, the search's state in local store:
 *   +0 +10 how many points of A and of B   +20 +30 how many there can be   +40 shallow test only
 *   +50 the point ids changed   +60 A's points   +E0 B's points in A's space   +120 B's points as they are
 *   +160 the direction   +170 closest points of two edges   +1A0 where a point is over a triangle
 *   +1B0 B's points last time   +1C0 8 or -8: no new point for A or B
 * A point's fourth word is its id. Ids and scalars are preferred words, the rest of their quads is junk. */
NJ_I void hk_one(uint8_t* ls, uint32_t a, uint32_t v) {
    nj_sq(ls, a, nj_splat(v)); if (!t_junk.on || t_junk.n >= 8192) return;
    for (int i = t_junk.n - 1; i >= 0 && i > t_junk.n - 200; i--) if (t_junk.at[i] == (a & 0x3FFF0u)) return;
    t_junk.at[t_junk.n++] = a & 0x3FFF0u;
}
#define HS1(a, v) hk_one(ls, a, v)
#define HL(v, k) fx_l(v, k)
#define F(x) nj_splat(x)
#define HGT(a, b) nj_gt((a)._u32[0], (b)._u32[0])
NJ_I __m128i hk_m(u128 v) { __m128i x; memcpy(&x, &v, 16); return x; }
NJ_I u128 hk_u(__m128i x) { u128 v; memcpy(&v, &x, 16); return v; }
#define YZX(v) hk_u(_mm_shuffle_epi32(hk_m(v), _MM_SHUFFLE(3, 0, 2, 1)))
#define ZXY(v) hk_u(_mm_shuffle_epi32(hk_m(v), _MM_SHUFFLE(3, 1, 0, 2)))
#define ROT(v, n) hk_u(_mm_shuffle_epi32(hk_m(v), (n) == 1 ? _MM_SHUFFLE(0, 3, 2, 1) : _MM_SHUFFLE(1, 0, 3, 2)))
/* (x + z) + y with y from the products, as most of the code has it */
NJ_I u128 hk_dot(u128 a, u128 b) { const u128 m = spu_fm(a, b); return spu_fa(spu_fa(m, ROT(m, 2)), ROT(m, 1)); }
NJ_I u128 hk_cross(u128 a, u128 b) { return spu_fnms(ZXY(a), YZX(b), spu_fm(YZX(a), ZXY(b))); }
NJ_I u128 hk_abs(u128 v) { return hk_u(_mm_and_si128(hk_m(v), _mm_set1_epi32(0x7FFFFFFF))); }
NJ_I u128 hk_neg(u128 v) { return hk_u(_mm_xor_si128(hk_m(v), _mm_set1_epi32((int)0x80000000u))); }
NJ_I u128 hk_div(u128 n, u128 d) { const u128 r = spu_fi(d, spu_frest(d)), q = spu_fm(n, r); return spu_fma(spu_fnms(q, d, n), r, q); }
NJ_I u128 hk_rsq(u128 v) { return spu_fi(v, spu_frsqest(v)); }
NJ_I uint32_t hk_unit(u128 dd) {                    /* 1 / sqrt, 0 for 0 */
    if (!dd._u32[0]) return 0;
    const u128 r = hk_rsq(dd); return spu_fma(spu_fnms(dd, spu_fm(r, r), F(0x3F800000u)), spu_fm(r, F(0x3F000000u)), r)._u32[0];
}
NJ_I u128 hk_sqrt(u128 dd) { const u128 r = hk_rsq(dd), s = spu_fm(r, dd); return spu_fma(spu_fnms(r, s, F(0x3F800001u)), spu_fm(s, F(0x3F000000u)), s); }
NJ_I u128 hk_w(u128 v, uint32_t w) { v._u32[3] = w; return v; }
/* a transform: three columns and the origin */
NJ_I u128 hk_point(const u128* t, u128 v) { return spu_fma(HL(v, 2), t[2], spu_fma(HL(v, 1), t[1], spu_fma(HL(v, 0), t[0], t[3]))); }
NJ_I u128 hk_turn(const u128* t, u128 v) { return spu_fma(HL(v, 2), t[2], spu_fma(HL(v, 1), t[1], spu_fm(HL(v, 0), t[0]))); }
NJ_I u128 hk_back(const u128* t, u128 v) {           /* turned by the transpose; fourth word: 0 * w's, as there */
    const __m128i a = hk_m(t[0]), b = hk_m(t[1]), c = hk_m(t[2]);
    const __m128i p = _mm_unpacklo_epi32(a, c), q = _mm_unpackhi_epi32(a, c);      /* a0 c0 a1 c1, a2 c2 a3 c3 */
    const __m128i x = _mm_unpacklo_epi32(p, b), y = _mm_unpackhi_epi32(p, _mm_shuffle_epi32(b, _MM_SHUFFLE(1, 1, 1, 1)));
    const __m128i z = _mm_unpacklo_epi32(q, _mm_shuffle_epi32(b, _MM_SHUFFLE(2, 2, 2, 2)));
    return spu_fma(HL(v, 2), hk_u(z), spu_fma(HL(v, 1), hk_u(y), spu_fm(HL(v, 0), hk_u(x))));
}
NJ_I void hk_load(const uint8_t* ls, uint32_t a, u128* t) { for (int i = 0; i < 4; i++) t[i] = nj_q(ls, a + 16 * i); }

/* a guest function, or while comparing what it did when the lifted code called it */
static void hk_don(spu_context* ctx, int args, uint32_t fn, uint32_t link, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    ctx->gpr[3] = nj_splat(a); ctx->gpr[4] = nj_splat(b); ctx->gpr[5] = nj_splat(c); ctx->gpr[6] = nj_splat(d); ctx->gpr[7] = nj_splat(e);
    if (!hk_replay(ctx, link, args)) mx_call(ctx, fn, link, a, b, c, d, e);
}
#define hk_do(ctx, ...) hk_don(ctx, 3, __VA_ARGS__)
#define hk_args_done() (t_args.n = 0)          /* the stack arguments of the last call are gone */
/* a guest function from native code: a frame below the caller's */
static void hk_guest(spu_context* ctx, uint32_t fn, uint32_t link, uint32_t frame, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    const u128 sp = ctx->gpr[1], lr = ctx->gpr[0]; u128 low = sp; for (int i = 0; i < 4; i++) low._u32[i] -= frame;
    nj_sq(ctx->ls, low._u32[0], sp); ctx->gpr[1] = low; hk_do(ctx, fn, link, a, b, c, d, e); ctx->gpr[1] = sp; ctx->gpr[0] = lr;
}

/* --- shapes: the point farthest along d, and points by their ids --- */
#define IDBITS 0x3F000000u
static void hk_get(spu_context* ctx, uint32_t shape, uint32_t to) {      /* its child is still in main memory */
    uint8_t* const ls = ctx->ls; const uint32_t n = HW(shape + 0x1C); if ((int32_t)n <= 0) return;
    hk_dma(ctx, to, HW(shape + 0x18) & ~0xFu, n, 0x40); spu_wrch(ctx, MFC_WrTagMask, nj_splat(1u << 14)); HSW(shape + 0x1C, 0);
}
static u128 hk_rim(const uint8_t* ls, const hk_image* im, uint32_t s, uint32_t i) {            /* 0D488: a cylinder's point: 16 a quarter, half swapped */
    const u128 a = spu_fm(spu_fa(spu_csflt(F(i & 15), 155), F(0x3F000000u)), HQ(im->rim + 16)), b = hk_sqrt(spu_fnms(a, a, F(0x3F800000u)));
    u128 x = i >> 4 & 1 ? a : b, y = i >> 4 & 1 ? b : a;
    if (!(i >> 6 & 1)) x = hk_neg(x);
    if (!(i >> 5 & 1)) y = hk_neg(y);
    return spu_fma(spu_fma(HQ(s + 0x40), HL(y, 0), spu_fm(HQ(s + 0x50), HL(x, 0))), HL(HQ(s + 0x10), 1), HQ(s + 0x20 + (i >> 7 & 1 ? 0 : 16)));
}
static u128 hk_corner(spu_context* ctx, const hk_image* im, uint32_t s, uint32_t i) {     /* point i of a hull: fours of them, five a piece */
    uint8_t* const ls = ctx->ls; const uint32_t four = i >> 2, five = four / 5; const int32_t past = (int32_t)(five * 5 - HW(s + 0x44) + 5);
    const uint32_t size = 48 * (5 - (past > 0 ? past : 0)); (void)size;   /* the cache always gets a whole line */
    const uint32_t p = hk_line(ctx, HW(im->points), HW(s + 0x40) + 240 * five, 14) + 48 * (four - 5 * five) + 4 * (i & 3);
    u128 v; v._u32[0] = HW(p); v._u32[1] = HW(p + 16); v._u32[2] = HW(p + 32); v._u32[3] = i | IDBITS; return v;
}
static int hk_kind(const uint8_t* ls, const hk_image* im, uint32_t shape, int ids, uint32_t* fn) {
    *fn = HW(im->types + 64 * HW(shape + 12) + 4 * ids);
    for (int k = 1; k < 9; k++) if ((ids ? im->fn[k].ids : im->fn[k].away_) == *fn) return k;
    return 0;
}
static u128 hk_far(spu_context* ctx, const hk_image* im, uint32_t s, u128 d) {
    uint8_t* const ls = ctx->ls; uint32_t fn; u128 v;
    switch (hk_kind(ls, im, s, 0, &fn)) {
    case HF_BOX: { const __m128i h = _mm_xor_si128(_mm_and_si128(hk_m(d), _mm_set1_epi32((int)0x80000000u)), hk_m(HQ(s + 0x20))); v = hk_u(h);
        uint32_t id = IDBITS; for (int i = 0; i < 3; i++) if (nj_key(v._u32[i]) < 0) id |= 8u >> i;
        return hk_w(v, id); }
    case HF_CAPSULE: { const u128 a = HQ(s + 0x20), b = HQ(s + 0x30); return HGT(F(0), hk_dot(spu_fs(b, a), d)) ? hk_w(a, IDBITS) : hk_w(b, IDBITS | 16); }
    case HF_MOVED: { u128 t[4]; hk_load(ls, s + 0x20, t); const u128 e = hk_back(t, d); hk_get(ctx, s, s + 0x60);
        v = hk_far(ctx, im, s + 0x60, e); return hk_w(hk_point(t, v), v._u32[3]); }
    case HF_SHIFTED: hk_get(ctx, s, s + 0x30); v = hk_far(ctx, im, s + 0x30, d); return spu_fa(v, HQ(s + 0x20));
    case HF_POINTS: {
        uint32_t ea = HW(s + 0x40); int32_t left = (int32_t)(HW(s + 0x44) << 2);
        u128 best = F(0xFF7FFFEDu), at = F(0); int32_t base = 0;
        const u128 x = HL(d, 0), y = HL(d, 1), z = HL(d, 2);
        for (;;) {
            int32_t n = left; uint32_t p;
            if (left > 19) { p = hk_line(ctx, HW(im->points), ea, 14); ea += 240; left -= 20; n = 20; }
            else { p = hk_line(ctx, HW(im->points), ea, 14); left = 0; if (n <= 0) break; }
            for (int32_t i = 0; i < n; i += 4, p += 48, base += 4) {
                const u128 r = spu_fma(z, HQ(p + 32), spu_fma(x, HQ(p), spu_fm(y, HQ(p + 16)))), more = spu_fcgt(r, best);
                u128 now; for (int k = 0; k < 4; k++) now._u32[k] = (uint32_t)(base + k);
                at = nj_sel(at, now, more); best = nj_sel(best, r, more);
            }
            if (!left) break;
        }
        const int a = nj_gt(best._u32[0], best._u32[1]) ? 0 : 1, b = nj_gt(best._u32[2], best._u32[3]) ? 2 : 3;
        return hk_corner(ctx, im, s, at._u32[nj_gt(best._u32[a], best._u32[b]) ? a : b]); }
    case HF_CYLINDER: {
        const u128 a = hk_dot(HQ(s + 0x40), d), b = hk_dot(HQ(s + 0x50), d), dd = spu_fma(b, b, spu_fm(a, a)), e = F(0x34000000u);
        u128 c = F(0x3F800000u), k = F(0);
        if (!HGT(spu_fm(e, e), dd)) { const u128 r = hk_div(F(0x3F800000u), hk_sqrt(dd)); c = spu_fm(a, r); k = spu_fm(b, r); }
        uint32_t id = (HGT(F(0), c) ? 0 : 32) + (HGT(F(0), k) ? 0 : 64); const int swap = !HGT(hk_abs(k), hk_abs(c)); if (swap) id += 16;
        if (!HGT(hk_dot(spu_fs(HQ(s + 0x30), HQ(s + 0x20)), d), F(0))) id += 128;
        id += spu_cflts(spu_fa(spu_fms(swap ? hk_abs(k) : hk_abs(c), HQ(im->rim), HQ(im->rim + 32)), F(0x3D4CCCCCu)), 173)._u32[0];
        return hk_w(hk_rim(ls, im, s, id), id | IDBITS); }
    case HF_SPHERE: return F(0);
    case HF_TRIANGLE: { u128 t[4]; hk_load(ls, s + 0x20, t); const u128 e = hk_back(t, d);
        uint32_t k = nj_gt(e._u32[2], e._u32[1]) ? 2 : 1; if (nj_gt(e._u32[0], e._u32[k])) k = 0;
        v = HQ(s + 0x20 + 16 * k); if (HGT(hk_dot(d, t[3]), F(0))) { v = spu_fa(v, t[3]); k += 3; }
        return hk_w(v, k | IDBITS); }
    }
    { const uint32_t buf = ctx->gpr[1]._u32[0] - 32;
      ctx->gpr[4] = d; const u128 sp = ctx->gpr[1], lr = ctx->gpr[0]; u128 low = sp; for (int i = 0; i < 4; i++) low._u32[i] -= 64;
      nj_sq(ls, low._u32[0], sp); ctx->gpr[1] = low; ctx->gpr[3] = nj_splat(s); ctx->gpr[5] = nj_splat(buf);
      ctx->pc = fn; ctx->gpr[0] = spu_link(0x1C048); const int32_t image = (int32_t)ctx->image_id;
      ctx->host_depth++; spu_indirect_branch(ctx); spu_drain_call(ctx, 0x1C048); ctx->host_depth--; spu_img_restore(ctx, image);
      ctx->gpr[1] = sp; ctx->gpr[0] = lr; return HQ(buf); }
}
static void hk_points(spu_context* ctx, const hk_image* im, uint32_t s, uint32_t ids, int32_t n, uint32_t to) {
    uint8_t* const ls = ctx->ls; uint32_t fn; const int kind = hk_kind(ls, im, s, 1, &fn);
    if (!kind) { hk_guest(ctx, fn, 0x1C4B0, 64, s, ids, (uint32_t)n, to, 0); return; }
    if (n <= 0 && kind != HF_MOVED && kind != HF_SHIFTED) return;
    switch (kind) {
    case HF_MOVED: { hk_get(ctx, s, s + 0x60); hk_points(ctx, im, s + 0x60, ids, n, to); u128 t[4]; hk_load(ls, s + 0x20, t);
        for (int32_t i = n - 1; ; i--) { const u128 v = HQ(to + 16 * i); HSQ(to + 16 * i, hk_w(hk_point(t, v), v._u32[3])); if (i <= 0) break; }
        return; }
    case HF_SHIFTED: hk_get(ctx, s, s + 0x30); hk_points(ctx, im, s + 0x30, ids, n, to);
        for (int32_t i = 0; i < n; i++) HSQ(to + 16 * i, spu_fa(HQ(to + 16 * i), HQ(s + 0x20)));
        return;
    }
    for (int32_t i = 0; i < n; i++, to += 16) {
        const uint32_t id = nj_h(ls, ids + 2 * i); u128 v;
        switch (kind) {
        case HF_BOX: v = spu_fm(HQ(s + 0x20), HQ(im->half + 8 * id)); break;
        case HF_CAPSULE: v = HQ(s + 0x20 + id); break;
        case HF_POINTS: v = hk_corner(ctx, im, s, id); break;
        case HF_CYLINDER: v = hk_rim(ls, im, s, id); break;
        case HF_SPHERE: HSQ(to, F(0)); continue;
        default: v = spu_fma(HQ(s + 0x50), F(HW(im->triway + 4 * id)), HQ(s + 0x20 + 16 * HW(im->tri + 16 * id))); break;
        }
        HSQ(to, hk_w(v, id | IDBITS));
    }
}

/* 25250: closest points of the edges p + s d and q + t e, s and t in 0..1: +0 the point, +10 from the other, +20 squared
 * distance. Returns which ends: 1 s = 1, 2 s = 0, 4 t = 1, 8 t = 0. */
static SPU_THREAD_LOCAL uint32_t t_tmp;            /* stack room below the caller */
static uint32_t hk_edges(uint8_t* ls, u128 p, u128 d, u128 q, u128 e, uint32_t out) {
    const u128 r = spu_fs(q, p), one = F(0x3F800000u), b = hk_dot(d, e), c = hk_dot(e, e), a = hk_dot(d, d), dr = hk_dot(d, r), er = hk_dot(e, r);
    const u128 ac = spu_fm(a, c), bb = spu_fm(b, b), num = spu_fms(dr, c, spu_fm(b, er)), det = hk_abs(spu_fs(ac, bb));
    uint32_t at = 1; u128 s = one, t;
    if (HGT(spu_fm(det, det), spu_fm(det, num))) {
        if (!HGT(num, F(0))) { at = 2; s = F(0); }
        else if (HGT(det, spu_fm(spu_fa(ac, bb), spu_fm(F(0x34000000u), F(0x41000000u))))) { at = 0; s = hk_div(num, det); }
    }
    const u128 k = spu_fms(s, b, er);
    if (HGT(c, k) && HGT(k, F(0))) t = hk_div(k, c);
    else {
        if (HGT(c, k)) { at = 8; t = F(0); } else { at = 4; t = one; }
        const u128 l = spu_fma(t, b, dr);
        if (!HGT(l, F(0))) { at |= 2; s = F(0); } else if (HGT(a, l)) s = hk_div(l, a); else { at |= 1; s = one; }
    }
    const u128 y = spu_fma(e, HL(t, 0), q), x = spu_fma(d, HL(s, 0), p), g = spu_fs(x, y);
    HSQ(out, x); HSQ(out + 16, g); HSQ(out + 32, hk_dot(g, g)); return at;
}
/* 1A488: is p over the triangle? 8 4 2 for each side it is inside of. who (8 or -8): the direction becomes the triangle's
 * normal, and points to p: its first two points change places if it has to be turned */
static uint32_t hk_over(uint8_t* ls, uint32_t st, u128 p, uint32_t tri, int who) {
    const u128 a = HQ(tri), b = HQ(tri + 16), c = HQ(tri + 32), bc = spu_fs(c, b), ca = spu_fs(a, c), n = hk_cross(bc, ca);
    u128 in = F(0); in._u32[0] = hk_dot(hk_cross(spu_fs(p, b), bc), n)._u32[0]; in._u32[1] = hk_dot(hk_cross(spu_fs(p, c), ca), n)._u32[0];
    in._u32[2] = hk_dot(hk_cross(spu_fs(p, a), spu_fs(b, a)), n)._u32[0];
    HSQ(st + 0x1A0, in);
    uint32_t r = 0; for (int i = 0; i < 3; i++) if (nj_key(in._u32[i]) < 0) r |= 8u >> i;
    if (!who) return r;
    HSQ(st + 0x160, n); if (r != 14) return r;
    if (HGT(F(0), hk_dot(n, spu_fs(HQ(st + 0x60), HQ(st + 0xE0))))) {
        HSQ(st + 0x160, spu_fs(F(0), n)); const u128 x = HQ(tri), y = HQ(tri + 16), u = HQ(tri + 64), w = HQ(tri + 80);
        HSQ(tri + 16, x); HSQ(tri, y); HSQ(tri + 80, u); HSQ(tri + 64, w); HS1(st + 0x50, 1);
        const uint32_t k = in._u32[0]; in._u32[0] = in._u32[1]; in._u32[1] = k; HSQ(st + 0x1A0, in);
    }
    return r;
}
/* 1A020: which side of a tetrahedron does p see? -1: none, it is flat or p is inside */
static int hk_side(const uint8_t* ls, u128 p, uint32_t tet, uint32_t sign) {
    const u128 T[4] = { HQ(tet), HQ(tet + 16), HQ(tet + 32), HQ(tet + 48) };
    const u128 n[3] = { hk_cross(spu_fs(T[2], T[1]), spu_fs(T[3], T[1])), hk_cross(spu_fs(T[0], T[2]), spu_fs(T[3], T[2])), hk_cross(spu_fs(T[1], T[0]), spu_fs(T[3], T[0])) };
    u128 v = hk_back(n, spu_fm(spu_fs(p, T[3]), F(sign))), q = spu_fm(v, hk_abs(v)), r = F(0);
    for (int i = 0; i < 3; i++) { const u128 l = hk_dot(n[i], n[i]); r._u32[i] = nj_key(l._u32[0]) == 0 ? 0x7F7FFFEDu : hk_div(F(q._u32[i]), l)._u32[0]; }
    /* the largest, and the second */
    int best = 1; uint32_t top = r._u32[1], next = r._u32[0];
    if (nj_gt(r._u32[0], r._u32[1])) { best = 0; top = r._u32[0]; next = r._u32[1]; }
    const uint32_t z = r._u32[2];
    if (!nj_gt(top, z)) { best = 2; next = top; top = z; } else if (!nj_gt(next, z)) next = z;
    if (nj_gt(0x358637BBu, top)) return -1;
    if (nj_gt(top, spu_fm(F(next), F(0x3F8CCCCCu))._u32[0])) return best;
    for (int j = 0; j < 3; j++) {                   /* nearly the same: of two sides leave the one p is more over */
        static const uint8_t e[5] = { 2, 0, 1, 2, 0 }; const int a = e[j + 2], b = e[j];
        if (nj_key(v._u32[a]) < 0 || nj_key(v._u32[b]) < 0) continue;
        const u128 o = T[j], up = spu_fs(T[3], o), x = spu_fs(T[a], o), y = spu_fs(T[b], o), w = spu_fs(p, o);
        const u128 g = spu_fs(spu_fma(hk_dot(w, x), hk_dot(up, y), F(0)), spu_fma(hk_dot(w, y), hk_dot(up, x), F(0)));
        v._u32[HGT(F(0), g) ? b : a] = 0xBF800000u;
    }
    return nj_key(v._u32[0]) > 0 ? 0 : nj_key(v._u32[1]) > 0 ? 1 : nj_key(v._u32[2]) > 0 ? 2 : -1;
}
/* 1AE78: an edge against a triangle: 1 they cross; else one point goes: 0 of the edge, 2 of the triangle */
static int hk_edge_tri(uint8_t* ls, uint32_t st, uint32_t seg, uint32_t tri, uint32_t pn, uint32_t pm, int fresh, int who) {
#define LESS(p) HS1(p, HW(p) - 1)
#define COPY(to, from) do { HSQ(to, HQ(from)); HSQ((to) + 64, HQ((from) + 64)); } while (0)
    const u128 s0 = HQ(seg), s1 = HQ(seg + 16), o = HQ(tri); const u128 was = HQ(st + 0x1A0);
    const u128 ac = spu_fs(o, HQ(tri + 32)), bc = spu_fs(HQ(tri + 16), HQ(tri + 32)), n = fresh ? hk_cross(bc, ac) : HQ(st + 0x160);
    const u128 b = hk_dot(n, spu_fs(s1, o)), a = hk_dot(n, spu_fs(s0, o)); int over;
    const int cross = fresh ? (nj_key(b._u32[0]) < 0) != (nj_key(a._u32[0]) < 0) : HGT(F(0), spu_fma(a, b, F(0)));
    if (cross) {
        const u128 l = spu_fs(a, b), r = spu_fi(l, spu_frest(l)), i = spu_fma(spu_fnms(r, l, F(0x3F800000u)), r, r), u = HL(spu_fma(a, i, F(0)), 0);
        if (hk_over(ls, st, spu_fma(u, s1, spu_fm(spu_fs(F(0x3F800000u), u), s0)), tri, 0) == 14) return 1;
    }
    if (fresh) {
        if (!cross) {
            if (HGT(hk_abs(a), hk_abs(b))) { const u128 x = HQ(seg + 64), y = HQ(seg + 80); HSQ(seg, s1); HSQ(seg + 16, s0); HSQ(seg + 80, x); HSQ(seg + 64, y); }
            over = hk_over(ls, st, HQ(seg), tri, 8); if (over == 14) { LESS(pn); return 0; }
        }
        const u128 p = HQ(seg), d = spu_fs(HQ(seg + 16), p), c = HQ(tri + 32);
        const uint32_t save = t_tmp;
        hk_edges(ls, p, d, c, bc, save); hk_edges(ls, p, d, c, ac, save + 48);
        const uint32_t k = nj_gt(HW(save + 32), HW(save + 48 + 32)) ? 1 : 0;
        COPY(tri + 16 * k, tri + 32); LESS(pm); return 2;
    }
    over = hk_over(ls, st, HQ(seg + 16), tri, 0); const u128 now = HQ(st + 0x1A0);
#define DD(i) spu_fs(F(now._u32[i]), F(was._u32[i]))
#define MORE(i, k) HGT(spu_fm(DD(i), F(was._u32[k])), spu_fm(F(was._u32[i]), DD(k)))
    switch (over) {
    case 14: LESS(pn); COPY(seg, seg + 16); HSW(st + 0x1C0, (uint32_t)who); return 0;
    case 10: k1: LESS(pm); COPY(tri + 16, tri + 32); return 2;
    case 12: k2: LESS(pm); return 2;
    case 8: if (MORE(1, 2)) goto k2; goto k1;
    case 4: if (MORE(2, 0)) break; goto k2;
    case 2: if (MORE(0, 1)) goto k1; break;
    }
    LESS(pm); COPY(tri, tri + 32); return 2;
#undef DD
#undef MORE
}

static void hk_depth(spu_context* ctx, uint32_t st, uint32_t a, uint32_t b, uint32_t at);
/* 1B370: r7 := the direction from B to A with the distance. T: B's place seen from A */
static uint32_t hk_gjk(spu_context* ctx, const hk_image* im, uint32_t st, uint32_t sa, uint32_t sb, uint32_t at, uint32_t out) {
    uint8_t* const ls = ctx->ls; const uint32_t A = st + 0x60, B = st + 0xE0, L = st + 0x120; u128 T[4]; hk_load(ls, at, T);
    u128 tol = F(0x2EDBE6FEu); unsigned turn = 0; uint32_t result = 0; const uint32_t tmp = t_tmp;
    t_tmp = (ctx->gpr[1]._u32[0] - 0x100) & 0x3FFF0u;
    { u128 b[4]; for (int i = 0; i < 4; i++) b[i] = hk_point(T, HQ(L + 16 * i)); for (int i = 0; i < 4; i++) HSQ(B + 16 * i, b[i]); }
#define DIR(v) do { HSQ(st + 0x160, v); } while (0)
#define MOVEB(to, from) do { HSQ(B + 16 * (to), HQ(B + 16 * (from))); HSQ(L + 16 * (to), HQ(L + 16 * (from))); } while (0)
#define MOVEA(to, from) HSQ(A + 16 * (to), HQ(A + 16 * (from)))
    for (;;) {
        tol = spu_fa(tol, tol); HSW(st + 0x1C0, 0);
        const uint32_t had = HW(st) + HW(st + 0x10); int stop = 0, r;
    again:
        switch (HW(st) << 3 | HW(st + 0x10)) {
        case 9: DIR(spu_fs(HQ(A), HQ(B))); break;
        case 12:                                                         /* a point and a tetrahedron */
            r = hk_side(ls, HQ(A), B, 0x3F800000u); if (r < 0) { stop = 1; break; }
            HS1(st + 0x10, HW(st + 0x10) - 1); MOVEB(r, 3);
            /* fallthrough */
        case 11: {
            r = (int)hk_over(ls, st, HQ(A), B, 8); if (r == 14) break;
            const int k = (int8_t)ls[im->over + (uint32_t)r];
            if (k < 0) { const int f = k + 8 > 3 ? 1 : k + 8; HS1(st + 0x10, HW(st + 0x10) - 1); MOVEB(f, 2); goto b2; }
            const int a = (int8_t)ls[im->edges + (uint32_t)k], b = (int8_t)ls[im->edges + (uint32_t)k + 2];
            const u128 o = HQ(B + 16 * k), p = spu_fs(HQ(A), o), x = spu_fs(HQ(B + 16 * a), o), y = spu_fs(HQ(B + 16 * b), o);
            HS1(st + 0x10, 2);
            if (!HGT(F(0), hk_dot(p, x))) { MOVEB(b, 2); goto again; }
            MOVEB(a, 2); if (!HGT(F(0), hk_dot(p, y))) goto again;
            HS1(st + 0x10, 1); MOVEB(b != 2 ? b : a, 1); goto again; }
        case 10: b2: {
            const u128 b1 = HQ(B + 16), b0 = HQ(B), a = HQ(A), e = spu_fs(b1, b0), p = spu_fs(b0, a), q = spu_fs(b1, a);
            const int x = HGT(F(0), hk_dot(p, e)), y = HGT(F(0), hk_dot(q, e));
            if (x == y) { if (y) MOVEB(0, 1); HS1(st + 0x10, HW(st + 0x10) - 1); DIR(spu_fs(HQ(A), HQ(B))); }
            else { const u128 c = hk_cross(q, p), u = spu_fm(e, HL(hk_rsq(hk_dot(e, e)), 0)); DIR(hk_cross(u, c)); }
            break; }
        case 33:
            r = hk_side(ls, HQ(B), A, 0xBF800000u); if (r < 0) { stop = 1; break; }
            HS1(st, HW(st) - 1); MOVEA(r, 3);
            /* fallthrough */
        case 25: {
            r = (int)hk_over(ls, st, HQ(B), A, -8); if (r == 14) break;
            const int k = (int8_t)ls[im->over + (uint32_t)r];
            if (k < 0) { const int f = k + 8 > 3 ? 1 : k + 8; const u128 l = HQ(A + 32); HS1(st, HW(st) - 1); HSQ(A + 16 * f, l); goto a2; }
            const int a = (int8_t)ls[im->edges + (uint32_t)k], b = (int8_t)ls[im->edges + (uint32_t)k + 2];
            const u128 o = HQ(A + 16 * k), p = spu_fs(HQ(B), o), x = spu_fs(HQ(A + 16 * a), o), y = spu_fs(HQ(A + 16 * b), o);
            HS1(st, 2);
            if (!HGT(F(0), hk_dot(p, x))) { MOVEA(b, 2); goto again; }
            MOVEA(a, 2); if (!HGT(F(0), hk_dot(p, y))) goto again;
            HS1(st, 1); MOVEA(b != 2 ? b : a, 1); goto again; }
        case 17: a2: {
            const u128 a1 = HQ(A + 16), a0 = HQ(A), b = HQ(B), e = spu_fs(a1, a0), p = spu_fs(a1, b), q = spu_fs(a0, b);
            const int x = HGT(F(0), hk_dot(p, e)), y = HGT(F(0), hk_dot(q, e));
            if (x == y) { if (x) { HSQ(A, a1); HSQ(A + 64, HQ(A + 80)); } HS1(st, HW(st) - 1); DIR(spu_fs(HQ(A), HQ(B))); }
            else { const u128 c = hk_cross(p, q), u = spu_fm(e, HL(hk_rsq(hk_dot(e, e)), 0)); DIR(hk_cross(c, u)); }
            break; }
        case 19:
            r = hk_edge_tri(ls, st, A, B, st, st + 0x10, HW(st + 0x1B0) == 2, 8); if (r == 1) { stop = 1; break; }
            if (r != 2) break;
            goto edges;
        case 26:
            r = hk_edge_tri(ls, st, B, A, st + 0x10, st, HW(st + 0x1B0) == 2, -8); if (r == 1) { stop = 1; break; }
            if (r != 2) break;
            /* fallthrough */
        case 18: edges: {
            const u128 a0 = HQ(A), d = spu_fs(HQ(A + 16), a0), b0 = HQ(B), e = spu_fs(HQ(B + 16), b0);
            r = (int)hk_edges(ls, a0, d, b0, e, st + 0x170);
            if (!r) {
                const u128 n = hk_cross(d, e), s = hk_dot(n, spu_fs(a0, b0));
                DIR(hk_u(_mm_xor_si128(hk_m(n), _mm_set1_epi32((int)(s._u32[0] & 0x80000000u))))); break;
            }
            if (r & 1) { HS1(st, 1); HSQ(A, HQ(A + 16)); } else if (r & 2) HS1(st, 1);
            if (r & 4) { HSQ(B, HQ(B + 16)); HSQ(L, HQ(L + 16)); HS1(st + 0x10, 1); } else if (r & 8) HS1(st + 0x10, 1);
            goto again; }
        default: stop = 1;
        }
        uint32_t n = HW(st), m = HW(st + 0x10); if (!stop) HS1(st + 0x1B0, m);
        uint32_t changed = HW(st + 0x50) | (n + m - had); HS1(st + 0x50, changed);
        const u128 d = HQ(st + 0x160), dd = hk_dot(d, d), lim = spu_fm(tol, dd), p = hk_dot(spu_fs(HQ(A), HQ(B)), d);
        if (stop || !HGT(spu_fm(p, hk_abs(p)), lim) || HGT(tol, dd)) {          /* they touch, or as good as */
            if (HW(st + 0x40)) {
                if ((int32_t)(n + m) > 4) { HS1(st, n > m ? 3 : 1); HS1(st + 0x10, n > m ? 1 : 3); }
                result = 4; goto out;
            }
            hk_depth(ctx, st, sa, sb, at);
            break;
        }
        const u128 away = spu_fs(F(0), d), local = hk_back(T, d); const uint32_t id = HW(st + 0x1C0);
        const int fullA = n == HW(st + 0x20) || id == 8, fullB = m == HW(st + 0x30) || id == 0xFFFFFFF8u;
        if (!fullA) HSQ(A + 16 * n, hk_far(ctx, im, sa, away));
        if (!fullB) HSQ(L + 16 * m, hk_far(ctx, im, sb, local));
#define SAME(v, o, dir) ({ const u128 g_ = hk_dot(spu_fs(v, o), dir); HGT(lim, spu_fm(g_, hk_abs(g_))); })
        const u128 a = HQ(A + 16 * n), b = HQ(L + 16 * m);
        const int newB = !(fullB || SAME(b, HQ(L), local) || (m == 2 && SAME(b, HQ(L + 16), local)) || (m == 3 && SAME(b, HQ(L + 32), local)));
        const int newA = !(fullA || SAME(a, HQ(A), away) || (n == 2 && SAME(a, HQ(A + 16), away)) || (n == 3 && SAME(a, HQ(A + 32), away)));
        const int odd = ++turn & 1, addA = newA && (odd || !newB), addB = newB && !(addA && odd);
        if (addB) HSQ(B + 16 * m, hk_point(T, b));
        HS1(st, n + (uint32_t)addA); HS1(st + 0x10, m + (uint32_t)addB); if (addA || addB) HS1(st + 0x50, 1); else break;
    }
    { const u128 d = HQ(st + 0x160), n = spu_fm(d, F(hk_unit(hk_dot(d, d)))); const uint32_t away_ = hk_dot(spu_fs(HQ(A), HQ(B)), n)._u32[0];
      HSQ(st + 0x160, hk_w(n, away_)); HSQ(out, hk_w(n, away_)); }
out:
    t_tmp = tmp; return result;
#undef DIR
#undef MOVEA
#undef MOVEB
#undef SAME
#undef LESS
#undef COPY
}
int hk_distance(spu_context* ctx) { ctx->gpr[3] = nj_splat(hk_gjk(ctx, hk_im(ctx), HR(3), HR(4), HR(5), HR(6), HR(7))); return 1; }

/* 19878: the points' ids to the pair's memory, the largest first, the ring they are in kept */
static void hk_ids(uint8_t* ls, uint32_t from, uint32_t n, uint32_t to) {
    uint32_t a = HW(from + 12) & 0xFFFF; int k = 0;
    if ((int32_t)n > 1) {
        const uint32_t c = HW(from + 28) & 0xFFFF; uint32_t b = c > a ? a : c; if (c > a) { a = c; k = 1; }
        if ((int32_t)n > 2) {
            const uint32_t e = HW(from + 44) & 0xFFFF, l = e > a ? a : e; if (e > a) { a = e; k++; }
            if (k == 1) { nj_sh(ls, to + 4, b); b = l; } else nj_sh(ls, to + 4, l);
        }
        nj_sh(ls, to + 2, b);
    }
    nj_sh(ls, to, a);
}
/* 1C370: closest points of a pair { +0 B's place seen from A, +10 A's place, +20 +30 shapes, +40 how near }, begun with the
 * last frame's ids (r4). r5: normal and distance, r6: the point. Returns 0 if near_. */
int hk_closest(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const hk_image* const im = hk_im(ctx); const uint32_t pair = HR(3), mem = HR(4), out = HR(5), where = HR(6);
    const uint32_t sa = HW(pair + 0x20), sb = HW(pair + 0x30), n = nj_b(ls, mem + 8), m = nj_b(ls, mem + 9), k = nj_b(ls, mem + 10);
    const u128 sp = ctx->gpr[1]; u128 low = sp; for (int i = 0; i < 4; i++) low._u32[i] -= 672;
    HSQ(low._u32[0], sp); ctx->gpr[1] = low;
    const uint32_t st = low._u32[0] + 0x30, dir = st - 16;
    HSQ(st, F(n)); HSQ(st + 0x10, F(m)); HSQ(st + 0x20, F(k >> 4)); HSQ(st + 0x30, F(k & 15)); HSQ(st + 0x40, F(0)); HSQ(st + 0x50, F(0));
    hk_points(ctx, im, sa, mem, (int32_t)n, st + 0x60);
    hk_points(ctx, im, sb, mem + 2 * HW(st), (int32_t)HW(st + 0x10), st + 0x120);
    hk_gjk(ctx, im, st, sa, sb, HW(pair), dir);
    if (HW(st + 0x50)) {
        ls[(mem + 8) & 0x3FFFF] = (uint8_t)HW(st); ls[(mem + 9) & 0x3FFFF] = (uint8_t)HW(st + 0x10);
        hk_ids(ls, st + 0x60, HW(st), mem); hk_ids(ls, st + 0x120, HW(st + 0x10), mem + 2 * HW(st));
    }
    const uint32_t place = HW(pair + 0x10); u128 A[4]; hk_load(ls, place, A);
    const u128 d = HQ(dir), rb = F(nj_w(ls, sb + 0x10)), gap = spu_fs(spu_fs(HL(d, 3), F(nj_w(ls, sa + 0x10))), rb);
    HSQ(out, hk_w(hk_turn(A, d), gap._u32[0]));
    uint32_t away_ = 1;
    if (HGT(HQ(pair + 0x40), gap)) {
        const u128 in = spu_fs(rb, HL(d, 3)); away_ = 0;
        const u128 p = HW(st + 0x10) == 1 ? spu_fma(d, rb, HQ(st + 0xE0)) : spu_fma(d, in, HQ(HW(st) == 1 ? st + 0x60 : st + 0x170));
        HSQ(where, hk_point(A, p));
    }
    ctx->gpr[1] = sp; return hk_ret(ctx, away_);
}
