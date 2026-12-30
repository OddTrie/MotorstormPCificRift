/* The collision task's shapes (their functions by kind, 0B8A8..0E9F8), boxes of moving bodies, sorting, and the agents that
 * put a body against a mesh (13840) and two meshes against each other (14238). Included by spu_nj_hk_impl.h.
 * A shape: +C kind, +10 radius. Kinds have a table of functions at 27000: +0 farthest point, +4 points by id, +C centre, +10 how
 * many points, +14 all points, +18 box, +20 child by key. */
/* a call that changes nothing but registers, its results and the cache: made for real while comparing, too */
static void hk_pure(spu_context* ctx, uint32_t fn, uint32_t link, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    ctx->gpr[3] = nj_splat(a); ctx->gpr[4] = nj_splat(b); ctx->gpr[5] = nj_splat(c); ctx->gpr[6] = nj_splat(d); ctx->gpr[7] = nj_splat(e); mx_call(ctx, fn, link, a, b, c, d, e);
}
#define KIND(s, slot) HW(HA(0x27000) + (HW((s) + 12) << 6) + (slot))
static void hk_wait14(spu_context* ctx) { spu_wrch(ctx, MFC_WrTagMask, nj_splat(1u << 14)); }

/* --- sorting: by a word, by two words, and boxes by where they begin. The third has equals, so it goes the task's way. --- */
#define HK_SORT(name, SIZE, KEY) \
static void name(uint8_t* ls, uint32_t a, int32_t lo, int32_t hi) { \
    for (;;) { \
        const uint64_t p = KEY(a + SIZE * (uint32_t)((lo + hi) >> 1)); int32_t i = lo, j = hi; \
        do { while (p > KEY(a + SIZE * (uint32_t)i)) i++; while (KEY(a + SIZE * (uint32_t)j) > p) j--; \
             if (i > j) break; if (i != j) { uint8_t t[SIZE]; uint8_t* const x = ls + a + SIZE * i, * const y = ls + a + SIZE * j; memcpy(t, x, SIZE); memcpy(x, y, SIZE); memcpy(y, t, SIZE); } \
             j--; i++; } while (i <= j); \
        if (j > lo) name(ls, a, lo, j); \
        lo = i; if (hi <= lo) return; \
    } }
#define KEY1(p) HW(p)
#define KEY2(p) ((uint64_t)HW(p) << 32 | HW((p) + 4))
HK_SORT(hk_sort_keys, 4, KEY1)
HK_SORT(hk_sort_pairs, 8, KEY2)
HK_SORT(hk_sort_boxes, 32, KEY1)
int hk_sort1(spu_context* ctx) { hk_sort_keys(ctx->ls, HR(3), (int32_t)HR(4), (int32_t)HR(5)); return 1; }
int hk_sort2(spu_context* ctx) { hk_sort_pairs(ctx->ls, HR(3), (int32_t)HR(4), (int32_t)HR(5)); return 1; }
int hk_sort3(spu_context* ctx) { hk_sort_boxes(ctx->ls, HR(3), (int32_t)HR(4), (int32_t)HR(5)); return 1; }

/* --- points and boxes of shapes --- */
int hk_shape_far(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(5); HSQ(to, hk_far(ctx, hk_im(ctx), HR(3), ctx->gpr[4])); return 1; }
int hk_shape_points(spu_context* ctx) { hk_points(ctx, hk_im(ctx), HR(3), HR(4), (int32_t)HR(5), HR(6)); return 1; }
static u128 hk_max(u128 a, u128 b) { return nj_sel(b, a, spu_fcgt(a, b)); }
static u128 hk_min(u128 a, u128 b) { return nj_sel(a, b, spu_fcgt(a, b)); }
static int hk_put_box(uint8_t* ls, uint32_t out, u128 lo, u128 hi) { HSQ(out + 16, hi); HSQ(out, lo); return 1; }
static int hk_box_boxed(uint8_t* ls, uint32_t out, const u128* t, u128 ext, uint32_t tol, u128 c) {
    const u128 e = spu_fa(spu_fa(hk_abs(spu_fm(HL(ext, 1), t[1])), hk_abs(spu_fm(HL(ext, 0), t[0]))), spu_fa(F(tol), hk_abs(spu_fm(HL(ext, 2), t[2]))));
    return hk_put_box(ls, out, spu_fa(spu_fs(F(0), e), c), spu_fa(e, c));
}
static int hk_box_of(spu_context* ctx, uint32_t fn, uint32_t s, uint32_t T, uint32_t tol, uint32_t out) {
    uint8_t* const ls = ctx->ls; u128 t[4]; hk_load(ls, T, t); const uint32_t more = spu_fa(F(tol), F(HW(s + 16)))._u32[0];
    switch (fn) {
    case 0xB040: return hk_box_boxed(ls, out, t, HQ(s + 48), tol, hk_point(t, HQ(s + 64)));             /* a mesh */
    case 0xB8A8: return hk_box_boxed(ls, out, t, HQ(s + 32), more, t[3]);
    case 0xCA10: return hk_box_boxed(ls, out, t, HQ(s + 32), more, hk_point(t, HQ(s + 48)));             /* a hull */
    case 0xBBA0: { const u128 a = hk_point(t, HQ(s + 32)), b = hk_point(t, HQ(s + 48)); return hk_put_box(ls, out, spu_fs(hk_min(a, b), F(more)), spu_fa(hk_max(a, b), F(more))); }
    case 0xDA30: {                                                                                      /* a cylinder */
        const u128 a = hk_point(t, HQ(s + 32)), b = hk_point(t, HQ(s + 48)), d = spu_fs(b, a); u128 n = spu_fm(d, F(hk_unit(hk_dot(d, d))));
        for (int i = 0; i < 3; i++) n._u32[i] = hk_sqrt(spu_fnms(F(n._u32[i]), F(n._u32[i]), F(0x3F8147AEu)))._u32[0];
        const u128 e = spu_fma(n, F(HW(s + 20)), F(more)); return hk_put_box(ls, out, spu_fs(hk_min(a, b), e), spu_fa(hk_max(a, b), e)); }
    case 0xDED8: {                                                                                      /* a triangle, thick one way */
        const u128 a = hk_point(t, HQ(s + 32)), b = hk_point(t, HQ(s + 48)), c = hk_point(t, HQ(s + 64)), w = HQ(s + 80), hi = hk_max(hk_max(a, b), c), lo = hk_min(hk_min(a, b), c);
        return hk_put_box(ls, out, spu_fs(hk_min(lo, spu_fa(lo, w)), F(more)), spu_fa(hk_max(hi, spu_fa(hi, w)), F(more))); }
    }
    return 0;
}
static void hk_aabb(spu_context* ctx, uint32_t s, uint32_t T, uint32_t tol, uint32_t out, uint32_t link) {
    uint8_t* const ls = ctx->ls; const uint32_t fn = KIND(s, 24); if (!hk_box_of(ctx, hk_box_back(ctx, fn), s, T, tol, out)) hk_pure(ctx, fn, link, s, T, tol, out, 0);
}
#define BOXED(name, FN) int name(spu_context* ctx) { return hk_box_of(ctx, FN, HR(3), HR(4), HR(5), HR(6)); }
BOXED(hk_box_mesh, 0xB040) BOXED(hk_box_box, 0xB8A8) BOXED(hk_box_hull, 0xCA10) BOXED(hk_box_capsule, 0xBBA0) BOXED(hk_box_cylinder, 0xDA30) BOXED(hk_box_triangle, 0xDED8)
/* centres */
int hk_mid_box(spu_context* ctx) { uint8_t* const ls = ctx->ls; HSQ(HR(4), F(0)); return 1; }
int hk_mid_cylinder(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t s = HR(3); HSQ(HR(4), spu_fm(spu_fa(HQ(s + 32), HQ(s + 48)), F(0x3F000000u))); return 1; }
int hk_mid_shifted(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4); const u128 was = hk_frame(ctx, 64), lr = ctx->gpr[0], r3 = ctx->gpr[3]; hk_get(ctx, s, s + 48);
    hk_pure(ctx, KIND(s + 48, 12), HA(0xC510), s + 48, to, 0, 0, 0); HSQ(to, spu_fa(HQ(to), HQ(s + 32))); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
/* how many points */
int hk_count_box(spu_context* ctx) { return hk_ret(ctx, 8); }
int hk_count_capsule(spu_context* ctx) { return hk_ret(ctx, 2); }
int hk_count_cylinder(spu_context* ctx) { return hk_ret(ctx, 18); }
int hk_count_hull(spu_context* ctx) { return hk_ret(ctx, nj_w(ctx->ls, HR(3) + 76)); }
int hk_count_triangle(spu_context* ctx) { return hk_ret(ctx, 3 * ctx->ls[HR(3) + 23] + 3); }
static int hk_count_child(spu_context* ctx, uint32_t at) {
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3); const u128 was = hk_frame(ctx, 48), lr = ctx->gpr[0]; hk_get(ctx, s, s + at);
    hk_pure(ctx, KIND(s + at, 16), at == 96 ? HA(0xBD98) : HA(0xC970), s + at, HR(4), HR(5), HR(6), HR(7)); ctx->gpr[1] = was; ctx->gpr[0] = lr; return 1;
}
int hk_count_moved(spu_context* ctx) { return hk_count_child(ctx, 96); }
int hk_count_shifted(spu_context* ctx) { return hk_count_child(ctx, 48); }
/* all points, for the box of a turning one */
int hk_all_capsule(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4); HSQ(to, HQ(s + 32)); HSQ(to + 16, HQ(s + 48)); return hk_ret(ctx, to); }
int hk_all_hull(spu_context* ctx) {                                 /* CAD8 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4), n = HW(s + 76), w = HW(s + 16); uint32_t p = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (i % 20 == 0) p = hk_line(ctx, HW(HA(0x27400)), HW(s + 64) + 12 * i, 14);
        const uint32_t q = p + 48 * (i % 20 >> 2) + 4 * (i & 3); u128 v; v._u32[0] = HW(q); v._u32[1] = HW(q + 16); v._u32[2] = HW(q + 32); v._u32[3] = w; HSQ(to + 16 * i, v);
    }
    return hk_ret(ctx, to);
}
int hk_all_cylinder(spu_context* ctx) {                             /* D838: eight round each end, and the ends */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4), w = HW(s + 16); const u128 r = F(HW(s + 20)), P = HQ(s + 32), Q = HQ(s + 48), d = spu_fs(Q, P); u128 in = F(0), k = r;
    if (!HGT(spu_fm(r, spu_fm(r, F(0x40800000u))), hk_dot(d, d))) { in = r; k = spu_fm(r, F(HW(s + 24))); }
    k = F(k._u32[0]); const u128 u = HQ(s + 64), v = HQ(s + 80), h = F(spu_fm(k, F(0x3F3504F3u))._u32[0]);
    const u128 A = hk_w(spu_fm(u, k), 0), B = hk_w(spu_fm(v, k), 0), C = hk_w(spu_fm(spu_fs(u, v), h), 0), D = hk_w(spu_fm(spu_fa(u, v), h), 0);
    for (int e = 0; e < 2; e++) {
        const u128 p = hk_w(e ? Q : P, w); const uint32_t o = to + 128 * e;
        HSQ(o, spu_fa(p, A)); HSQ(o + 16, spu_fa(p, D)); HSQ(o + 32, spu_fa(p, B)); HSQ(o + 48, spu_fs(p, C)); HSQ(o + 64, spu_fs(p, A)); HSQ(o + 80, spu_fs(p, D)); HSQ(o + 96, spu_fs(p, B)); HSQ(o + 112, spu_fa(p, C));
    }
    const u128 ax = hk_cross(u, v); const uint32_t W = spu_fa(in, F(w))._u32[0]; HSQ(to + 256, hk_w(spu_fma(ax, F(in._u32[0] ^ 0x80000000u), P), W)); HSQ(to + 272, hk_w(spu_fma(ax, F(in._u32[0]), Q), W)); return hk_ret(ctx, to);
}
/* the tables themselves */
static int hk_table(spu_context* ctx, const uint32_t (*w)[2], int n) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); for (int i = 0; i < n; i++) HSQ(to + w[i][0], F(HA(w[i][1]))); return 1; }
#define TABLE(name, n, ...) int name(spu_context* ctx) { static const uint32_t w[n][2] = { __VA_ARGS__ }; return hk_table(ctx, w, n); }
TABLE(hk_fns_storage, 3, { 0x60, 0xB040 }, { 0x80, 0xAE50 }, { 0x90, 0xB0F0 })
TABLE(hk_fns_bv, 1, { 0x60, 0xB6C8 })
TABLE(hk_fns_box, 7, { 0, 0xB950 }, { 0x10, 0xBA20 }, { 0x20, 0xF1B8 }, { 0x30, 0xB940 }, { 0x40, 0xB858 }, { 0x50, 0xB9B0 }, { 0x60, 0xB8A8 })
TABLE(hk_fns_capsule, 7, { 0, 0xBAE8 }, { 0x10, 0xBC50 }, { 0x20, 0xF1B8 }, { 0x30, 0xBB40 }, { 0x40, 0xBA98 }, { 0x50, 0xBB70 }, { 0x60, 0xBBA0 })
TABLE(hk_fns_moved, 7, { 0, 0xC0C8 }, { 0x10, 0xBDD8 }, { 0x20, 0xF1B8 }, { 0x30, 0xBFF0 }, { 0x40, 0xBD68 }, { 0x50, 0xC218 }, { 0x60, 0xBF30 })
TABLE(hk_fns_shifted, 7, { 0, 0xC628 }, { 0x10, 0xC538 }, { 0x20, 0xF1B8 }, { 0x30, 0xC490 }, { 0x40, 0xC940 }, { 0x50, 0xC6D0 }, { 0x60, 0xC840 })
TABLE(hk_fns_hull, 7, { 0, 0xD030 }, { 0x10, 0xCDF0 }, { 0x20, 0xF1B8 }, { 0x30, 0xCAC8 }, { 0x40, 0xC9B0 }, { 0x50, 0xCAD8 }, { 0x60, 0xCA10 })
TABLE(hk_fns_sphere, 7, { 0, 0xDC90 }, { 0x10, 0xDCA0 }, { 0x20, 0xF1B8 }, { 0x30, 0xDCD0 }, { 0x40, 0xDBF8 }, { 0x50, 0xDC00 }, { 0x60, 0xDCE0 })
TABLE(hk_fns_triangle, 7, { 0, 0xE0E8 }, { 0x10, 0xDFE0 }, { 0x20, 0xE218 }, { 0x30, 0xDDC0 }, { 0x40, 0xDD20 }, { 0x50, 0xDDF8 }, { 0x60, 0xDED8 })

/* E218: a contact on a triangle's edge or corner: is it one? 2: as it is, 0: none, 1: the normal is turned to what the edge's
 * angle (5 bits an edge, +14) allows. r3 shape, r4 the feature's points, r5 how many, r6 where, r7 its transform, r8 r9 the other shape's, r10 normal */
int hk_weld(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), ids = HR(4), many = HR(5), where = HR(6), T = HR(7), other = HR(8), oT = HR(9), nrm = HR(10), kind = HB(s + 22), nxt = 0x27420; if (kind == 6) return hk_ret(ctx, 2);
    uint32_t e = HW(nxt + 16 * nj_h(ls, ids)), to;
    if (HB(many) > 1) {
        uint32_t f = HW(nxt + 16 * nj_h(ls, ids + 2));
        if (HB(many) == 3) {
            const uint32_t third = nj_h(ls, ids + 4); if (nj_h(ls, ids) + nj_h(ls, ids + 2) + third == 3) return hk_ret(ctx, 2);
            HB(many) = 2; if (e == f) f = HW(nxt + 16 * third); nj_sh(ls, ids, e); nj_sh(ls, ids + 2, f);
        }
        if (f != HW(nxt + 16 * (e + 1))) e = f;
    }
    to = HW(nxt + 16 * (e + 1)); const u128 was = hk_frame(ctx, 240), lr = ctx->gpr[0]; const uint32_t sp = HR(1); int said = 2;
    const u128 a = HQ(s + 32 + 16 * e), b = HQ(s + 32 + 16 * to), A = HQ(s + 32), B = HQ(s + 48), C = HQ(s + 64), n0 = HQ(nrm); u128 t[4]; hk_load(ls, T, t);
    const u128 N_ = hk_cross(spu_fs(B, A), spu_fs(C, B)), d_ = spu_fs(b, a), N = spu_fm(N_, F(hk_unit(hk_dot(N_, N_)))), d = spu_fm(d_, F(hk_unit(hk_dot(d_, d_)))), way = hk_dot(hk_back(t, n0), N);
    const uint32_t p = 0x27480 + 24 * ((uint32_t)nj_h(ls, s + 20) >> (5 * e > 31 ? 31 : 5 * e) & 31); u128 dist = spu_fm(F(way._u32[0] & 0x7FFFFFFFu), F(n0._u32[3])), n;
    if (kind == 5) {
        const u128 on = hk_dot(N, n0); uint32_t o = 0; if (!HGT(F(HW(p)), on)) goto out;
        if (HGT(F(HW(p + 8)), on)) { if (!HGT(F(HW(p + 12)), on)) { said = 0; goto out; } if (HGT(F(HW(p + 16)), on)) goto out; o = 16; }
        const u128 q = spu_fma(N, F(HW(p + o)), spu_fm(hk_cross(d, N), F(HW(p + o + 4)))), m = spu_fm(q, F(hk_unit(hk_dot(q, q))));
        n = spu_fma(m, F(hk_dot(m, n0)._u32[0]), spu_fm(d, F(hk_dot(d, n0)._u32[0]))); n = spu_fm(n, F(hk_unit(hk_dot(n, n))));
    } else {
        const u128 lim = F(HW(p + 4 * kind)); if (kind ? !HGT(way, lim) : !HGT(lim, way)) goto out;
        const u128 q = spu_fma(N, F(HW(p + 4 * kind)), spu_fm(hk_cross(d, N), F(HW(p + 4 * kind + 4)))); n = hk_turn(t, spu_fm(q, F(hk_unit(hk_dot(q, q)))));
        if (HB(s + 23)) {
            const u128 r = hk_dot(spu_fs(hk_back(t, spu_fs(HQ(where), t[3])), A), spu_fm(N, F(HW(0x25CA0 + 4 * kind)))); if (HGT(dist, r)) dist = r;
        } else {
            HSQ(sp + 32, n); hk_pure(ctx, KIND(other, 12), 0xE988, other, sp + 48, 0, 0, 0); u128 o[4]; hk_load(ls, oT, o);
            if (HGT(hk_dot(spu_fs(HQ(where), hk_point(o, HQ(sp + 48))), n), F(0))) { said = 0; goto out; }
        }
    }
    said = 1; HSQ(nrm, hk_w(n, dist._u32[0]));
out: ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_ret(ctx, (uint32_t)said);
}

/* --- a mesh's children --- */
int hk_index_at(spu_context* ctx) {                                /* AB08: where a triangle's material is written, 0 = there is none */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), key = HR(4), bits = HW(s + 24), cache = HW(HA(0x27400)), part = 32 - bits > 31 ? 0 : (key & 0x7FFFFFFFu) >> (32 - bits); uint32_t p;
    if ((int32_t)key < 0) { const uint32_t ea = 64 * part + HW(s + 88); p = hk_line(ctx, cache, ea & ~255u, 14) + (ea & 255); }
    else if (HW(s + 84) == 1) p = s + 112;
    else { const uint32_t ea = 64 * part + HW(s + 80); p = hk_line(ctx, cache, ea & ~255u, 14) + (ea & 255); }
    const uint32_t first = HW(p + 4), kind = nj_h(ls, p) & 255, size = (uint32_t)(int32_t)(int16_t)nj_h(ls, p + 2), wide = nj_h(ls, p + 8), base = HW(p + 12); if (!first) return hk_ret(ctx, 0);
    uint32_t ea = (key & (bits > 31 ? 0 : 0xFFFFFFFFu >> bits)) * wide + first, q = hk_line(ctx, cache, ea & ~255u, 14) + (ea & 255);
    ea = (kind == 1 ? HB(q) : nj_h(ls, q)) * size + base; return hk_ret(ctx, hk_line(ctx, cache, ea & ~255u, 14) + (ea & 255));
}
/* a list's child: { +0 where, +4 kind, +8 bytes } */
static uint32_t hk_entry(spu_context* ctx, uint32_t s, uint32_t i) {
    uint8_t* const ls = ctx->ls; const uint32_t ea = HW(s + 24) + 16 * i; if (!HB(HA(0x27410))) return hk_line(ctx, HW(HA(0x27400)), ea & ~255u, 14) + (ea & 255);
    const uint32_t to = HR(1) - 48; hk_dma(ctx, to, ea & ~15u, 16, 0x40); hk_wait14(ctx); return to;
}
int hk_child_at(spu_context* ctx) {                                /* AE50 */
    uint8_t* const ls = ctx->ls; const uint32_t to = HR(5), e = hk_entry(ctx, HR(3), HR(4)); const int32_t n = (int32_t)((HW(e + 8) & 0xFFFF) + 15) >> 4;
    const uint32_t from = hk_line(ctx, HW(HA(0x27400)), HW(e), 14); hk_copy(ls, to, from, n > 1 ? n : 1); return hk_ret(ctx, to);
}
int hk_child_kind(spu_context* ctx) { uint8_t* const ls = ctx->ls; return hk_ret(ctx, HW(hk_entry(ctx, HR(3), HR(4)) + 4)); }       /* B0F0 */
/* what holds the children: the shape itself, or for a tree over them (11) what comes behind it */
static uint32_t hk_holder(spu_context* ctx, uint32_t s) {
    uint8_t* const ls = ctx->ls; const uint32_t kind = HW(s + 12); if (kind == 10) return s;
    if (kind != 11) { hk_pure(ctx, HA(0x25A10), HA(0x25700), 34, 0, 0xAD8755AAu, HR(6), HR(7)); ctx->stop_code = 0x3FFF; ctx->status = SPU_STATUS_STOPPED_BY_STOP; return 0; }
    if ((int32_t)HW(s + 56) > 0) { hk_dma(ctx, s + 64, HW(s + 52) & ~15u, HW(s + 56), 0x40); hk_wait14(ctx); HSW(s + 56, 0); }
    return s + 64;
}
int hk_holder_of(spu_context* ctx) { return hk_ret(ctx, hk_holder(ctx, HR(3))); }
int hk_body_holder(spu_context* ctx) { return hk_ret(ctx, hk_holder(ctx, nj_w(ctx->ls, HR(3)))); }
int hk_tree_rest(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t s = HR(3); hk_dma(ctx, s + 64, HW(s + 52) & ~15u, HW(s + 56), 0x40); hk_wait14(ctx); HSW(s + 56, 0); return 1; }    /* B668 */
/* 25760, B778: the children a box touches */
static uint32_t hk_touched(spu_context* ctx, uint32_t s, uint32_t box, uint32_t keys, uint32_t max) {
    uint8_t* const ls = ctx->ls; if (HW(s + 12) != 11) return 0;
    const u128 was = hk_frame(ctx, 336), org = HQ(s + 32); const uint32_t sp = HR(1), ext = hk_div(F(0x4B800000u), F(org._u32[3]))._u32[0];
    HSQ(sp + 80, org); HSW(sp + 96, HW(s + 20)); HSW(sp + 100, HW(s + 24)); HSW(sp + 104, HW(s + 24)); HSQ(sp + 0x130, F(14));
    HSQ(sp + 32, hk_max(org, HQ(box))); HSQ(sp + 48, hk_min(spu_fa(org, F(ext)), HQ(box + 16)));
    ctx->gpr[3] = F(sp + 128); ctx->gpr[4] = F(sp + 64); ctx->gpr[5] = F(sp + 32); ctx->gpr[6] = F(keys); ctx->gpr[7] = F(max); hk_mopp_query(ctx); ctx->gpr[1] = was; return HR(3);
}
int hk_tree_box(spu_context* ctx) { return hk_ret(ctx, hk_touched(ctx, HR(3), HR(4), HR(5), HR(6))); }

/* --- transforms --- */
static void hk_transpose(uint8_t* ls, uint32_t to, uint32_t from) {
    u128 a = HQ(from), b = HQ(from + 16), c = HQ(from + 32); for (int i = 0; i < 3; i++) { u128 v; v._u32[0] = a._u32[i]; v._u32[1] = b._u32[i]; v._u32[2] = c._u32[i]; v._u32[3] = 0; HSQ(to + 16 * i, v); }
}
static void hk_invert(uint8_t* ls, uint32_t to, uint32_t from) { u128 t[4]; hk_transpose(ls, to, from); hk_load(ls, to, t); HSQ(to + 48, hk_turn(t, spu_fs(F(0), HQ(from + 48)))); }
int hk_transposed(spu_context* ctx) { hk_transpose(ctx->ls, HR(3), HR(4)); return 1; }            /* F458 */
int hk_inverted(spu_context* ctx) { hk_invert(ctx->ls, HR(3), HR(4)); return 1; }                 /* F668 */
int hk_pointed(spu_context* ctx) { uint8_t* const ls = ctx->ls; u128 t[4]; hk_load(ls, HR(4), t); HSQ(HR(3), hk_point(t, HQ(HR(5)))); return 1; }     /* FB28 */
int hk_turned(spu_context* ctx) { uint8_t* const ls = ctx->ls; u128 t[4]; hk_load(ls, HR(4), t); HSQ(HR(3), hk_turn(t, HQ(HR(5)))); return 1; }       /* FBE0 */

/* --- a body that turns while it moves: { +0 body, +10 its places on the way, +110 how many, +120 at the start, +160 its inverse } --- */
static void hk_way_at(uint8_t* ls, uint32_t M, u128 t, uint32_t to) {
    const u128 a = F(spu_fm(spu_fs(t, F(HW(M + 0x4C))), F(HW(M + 0x5C)))._u32[0]), b = spu_fs(F(0x3F800000u), a), q = spu_fma(a, HQ(M + 0x70), spu_fm(b, HQ(M + 0x60))); u128 T[4], m = spu_fm(q, q);
    m = spu_fa(m, ROT(m, 2)); m = spu_fa(m, ROT(m, 1)); hk_matrix(ls, to, spu_fm(q, F(hk_unit(m)))); hk_load(ls, to, T); HSQ(to + 48, spu_fs(spu_fma(a, HQ(M + 0x50), spu_fm(b, HQ(M + 0x40))), hk_turn(T, HQ(M + 0x80))));
}
static void hk_way(uint8_t* ls, uint32_t M, uint32_t S) {               /* EBF0 */
    const u128 one = F(0x3F800000u), rate = F(HW(M + 0x5C)), when = F(HW(M + 0x4C)), turn = F(HW(M + 0x9C)), part = F(0x3EC90FDAu), mhalf = F(0xBF000000u); HS1(S, M); hk_invert(ls, S + 0x160, M); hk_way_at(ls, M, when, S + 0x120);
    HSQ(S + 0x110, F(0)); if (nj_feq(rate._u32[0], 0)) return;
    if (!HGT(turn, part)) { hk_copy(ls, S + 16, S + 0x120, 4); HSW(S + 0x4C, hk_div(one, spu_fma(spu_fm(turn, turn), mhalf, one))._u32[0]); HSQ(S + 0x110, F(1)); return; }
    const u128 per = hk_div(one, rate);
    if (!HGT(turn, F(0x3F490FDAu))) {
        hk_way_at(ls, M, spu_fma(per, F(0x3F000000u), when), S + 16); HSW(S + 0x4C, hk_div(one, spu_fma(spu_fm(spu_fm(turn, turn), F(0x3E800000u)), mhalf, one))._u32[0]); HSQ(S + 0x110, F(1)); return;
    }
    const u128 n = hk_div(spu_fa(turn, part), part), step = hk_div(one, n); u128 at = one; if (!HGT(n, one)) return;
    do { const uint32_t k = HW(S + 0x110), to = S + 16 + 64 * k; HSQ(S + 0x110, F(k + 1)); hk_way_at(ls, M, spu_fma(per, spu_fm(step, at), when), to); HSW(to + 60, 0x3F8A8C15u); at = spu_fa(at, F(0x40000000u)); } while (HGT(n, at));
}
int hk_way_make(spu_context* ctx) { hk_way(ctx->ls, HR(3), HR(4)); return 1; }
static void hk_way_box(uint8_t* ls, uint32_t S, uint32_t box, uint32_t out) {        /* E9F8: a box on that way */
    const u128 half = F(0x3F000000u), lo0 = HQ(box), hi0 = HQ(box + 16), c = spu_fma(half, lo0, spu_fm(half, hi0)), e = spu_fm(spu_fs(hi0, lo0), half); const uint32_t D = HW(S), n = HW(S + 0x110); u128 t[4];
    hk_load(ls, S + 0x160, t); const u128 p = hk_point(t, c), mid = HQ(D + 0x80), d = spu_fs(p, mid); hk_load(ls, S + 0x120, t); const u128 q = hk_point(t, p); u128 hi = hk_max(c, q), lo = hk_min(c, q);
    for (uint32_t i = 0; (int32_t)n > (int32_t)i; i++) { hk_load(ls, S + 16 + 64 * i, t); const u128 v = hk_point(t, spu_fma(d, HL(t[3], 3), mid)); lo = hk_min(lo, v); hi = hk_max(hi, v); }
    const u128 ee = hk_dot(e, e), len = F(ee._u32[0] ? spu_fm(ee, F(hk_unit(ee)))._u32[0] : 0), m = spu_fma(len, F(HW(D + 0x9C)), e), more = hk_min(len, m);
    hi = spu_fa(hi, more); lo = spu_fs(lo, more); HSQ(out + 16, hi); HSQ(out, lo);          /* then with the box itself, but it is usually the same place: gone by now */
    HSQ(out, hk_min(HQ(box), lo)); HSQ(out + 16, hk_max(HQ(box + 16), hi));
}
int hk_way_boxed(spu_context* ctx) { hk_way_box(ctx->ls, HR(3), HR(4), HR(5)); return 1; }

/* 13370: the children of B (a mesh) that A may touch in this step, sorted, ~0 last; ask: +20 tolerance, +B0 the step, +D0 .. */
static int32_t hk_candidates(spu_context* ctx, uint32_t A, uint32_t B, uint32_t T, uint32_t q, uint32_t ask, uint32_t kept, uint32_t keys, uint32_t max) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 352), lr = ctx->gpr[0], half = F(0x3F000000u), zero = F(0); const uint32_t sp = HR(1), box = sp + 32, ma = HW(A + 32), mb = HW(B + 32); u128 t[4]; hk_load(ls, mb, t);
    u128 go = hk_back(t, HQ(q)), lo, hi, ext; const u128 tol = F(HW(ask + 32)); int32_t n;
    if (HW(HW(ask + 0xD0) + 16)) {
        const u128 rb = F(HW(mb + 0x9C)), ra = F(HW(ma + 0x9C)), more = spu_fm(spu_fm(rb, rb), F(HW(mb + 0xA0))), big = F(HW(ma + 0xA0)); hk_aabb(ctx, HW(A), T, spu_fma(tol, half, spu_fma(spu_fa(rb, ra), big, more))._u32[0], box, 0x134A0);
        const u128 c = hk_back(t, spu_fs(HQ(ma + 0x50), HQ(mb + 0x30))), r = F(spu_fa(more, spu_fma(tol, half, big))._u32[0]);
        lo = hk_max(HQ(box), spu_fs(c, r)); hi = hk_min(HQ(box + 16), spu_fa(c, r)); ext = spu_fs(hi, lo);
        if (HGT(rb, zero)) go = spu_fma(hk_cross(spu_fs(c, HQ(mb + 0x80)), HQ(mb + 0x90)), F(spu_fm(HQ(ask + 0xB0), F(HW(mb + 0x5C)))._u32[0]), go);
        hi = spu_fa(hi, nj_sel(go, zero, spu_fcgt(zero, go))); lo = spu_fa(lo, nj_sel(zero, go, spu_fcgt(zero, go)));
    } else { hk_aabb(ctx, HW(A), T, spu_fm(tol, half)._u32[0], box, 0x1372C); lo = HQ(box); hi = HQ(box + 16); ext = spu_fs(hi, lo); }
    if (kept) {                                                     /* the box of last time, if this one is still in it */
        const u128 l = spu_fcgt(HQ(kept), lo), h = spu_fcgt(hi, HQ(kept + 16)); if (!(l._u32[0] | l._u32[1] | l._u32[2] | h._u32[0] | h._u32[1] | h._u32[2])) { n = -1; goto out; }
        const u128 g = spu_fm(ext, F(0x3ECCCCCCu)), two = F(0xC0000000u), up = spu_fm(nj_sel(zero, go, spu_fcgt(zero, go)), two), down = spu_fm(nj_sel(go, zero, spu_fcgt(zero, go)), two), r = F(spu_fm(tol, half)._u32[0]);
        hi = spu_fa(spu_fa(hi, r), hk_min(up, g)); lo = spu_fa(spu_fs(lo, r), hk_max(down, spu_fs(zero, g))); HSQ(kept + 16, hi); HSQ(kept, lo);
    }
    HSQ(box + 16, hi); HSQ(box, lo); n = (int32_t)hk_touched(ctx, HW(B), box, keys, max);
    if (!((int32_t)max > n)) {
        ctx->gpr[8] = F(keys); ctx->gpr[9] = F(max); hk_pure(ctx, HW(0x26750), 0x13830, ask, A, B, HW(B), box); n = (int32_t)HR(3); if ((int32_t)max - 1 <= n) n = (int32_t)max - 1;
    }
    if (n > 1) hk_sort_keys(ls, keys, 0, n - 1);
    HSW(keys + 4 * (uint32_t)n, ~0u);
out: ctx->gpr[1] = was; ctx->gpr[0] = lr; return n;
}
int hk_candidate_keys(spu_context* ctx) { return hk_ret(ctx, (uint32_t)hk_candidates(ctx, HR(3), HR(4), HR(5), HR(6), HR(7), HR(8), HR(9), HR(10))); }

/* 13840: a body against a mesh */
int hk_mesh_agent(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t I = HR(3), data = HR(5), out = HR(7), K = HW(0x27800); const u128 was = hk_frame(ctx, 176), lr = ctx->gpr[0]; const uint32_t sp = HR(1); hk_stamp(ctx, 0x262A0);
    HS1(0x27800, K + 4096); hk_invert(ls, sp + 32, I + 64); const int32_t n = hk_candidates(ctx, HW(I), HW(I + 16), sp + 32, I + 0xA0, HW(I + 32), 0, K, 1024);
    const uint32_t holder = hk_holder(ctx, HW(HW(I + 16)));
    ctx->gpr[3] = F(data); ctx->gpr[4] = F(data + HW(I + 0x90)); ctx->gpr[5] = F(I); ctx->gpr[6] = F(holder); ctx->gpr[7] = F(n < 0 ? 0 : K); ctx->gpr[8] = F(out); hk_track_child(ctx);
    hk_stamp(ctx, 0x25B30); HS1(0x27800, K); ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_ret(ctx, data + 16);
}
/* 24FE8: which boxes of two sorted lists overlap: pairs of their keys to out. A box: { x y z key }, { X Y Z .. }, whole numbers */
static uint32_t hk_overlaps(uint8_t* ls, uint32_t a, int32_t na, uint32_t b, int32_t nb, uint32_t out, uint32_t max, uint32_t over) {
    uint32_t o = out; const uint32_t end = out + 8 * max;
#define APART(p, q) (((int32_t)(HW((q) + 20) - HW((p) + 4)) | (int32_t)(HW((p) + 20) - HW((q) + 4)) | (int32_t)(HW((q) + 24) - HW((p) + 8)) | (int32_t)(HW((p) + 24) - HW((q) + 8))) < 0)
#define RUN(one, many, ka, kb) do { const uint32_t to_ = HW((one) + 16); if (to_ > HW(many)) { uint32_t p_ = many; do { if (!APART(p_, one)) { if (end > o) { HSW(o, HW(ka)); HSW(o + 4, HW(kb)); o += 8; } else HSW(over, HW(over) + 1); } p_ += 32; } while (to_ > HW(p_)); } } while (0)
    for (;;) {
        if (HW(a) > HW(b)) { RUN(b, a, p_ + 12, b + 12); if (--nb <= 0) break; b += 32; }
        else { RUN(a, b, a + 12, p_ + 12); if (--na <= 0) break; a += 32; }
    }
    return (uint32_t)((int32_t)(o - out) >> 3);
}
int hk_overlap_pairs(spu_context* ctx) { return hk_ret(ctx, hk_overlaps(ctx->ls, HR(3), (int32_t)HR(4), HR(5), (int32_t)HR(6), HR(7), HR(8), HR(9))); }
/* 13E70: the boxes of all of a mesh's children, as they were made with it (16 bits off by up to 255 << n) */
/* B238: the boxes of a storage's children (+18 list of 16 bytes each, +1C how many, +50 which are on), fetched two at a time; all: the box of all */
static int32_t hk_boxes_of(spu_context* ctx, uint32_t s, uint32_t ask, uint32_t S, uint32_t swept, uint32_t M, uint32_t tol, uint32_t all, uint32_t out) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 432), lr = ctx->gpr[0], low = HQ(0x277D0), high = HQ(0x26520); const uint32_t n = HW(s + 28), box = HR(1) + 32, K = HW(0x27800); uint32_t at = out + 16 * n, cur = K, old = K + 320; int32_t found = 0;
    if (n) hk_dma(ctx, at, HW(s + 24) & ~15u, 16 * n, 0x40);
    HS1(0x27800, K + 640); HSQ(K + 0x130, F(0)); HSQ(K + 0x270, F(1)); HSQ(all, F(0x7F7FFFEDu)); HSQ(all + 16, spu_fs(F(0), F(0x7F7FFFEDu)));
    for (uint32_t i = 0; (int32_t)n >= 0 && i <= n; i++) {
        if (i < n) {
            if (i > 255 || HW(s + 0x50 + 4 * (i >> 5)) >> (i & 31) & 1) {
                hk_dma(ctx, cur, HW(at) & ~15u, 256, 0x40); HSQ(cur + 0x110, F(1)); HS1(cur + 0x120, out); HSQ(cur + 0x100, F(i)); out += 32;
            } else HSQ(cur + 0x110, F(0));
            at += 16;
        }
        if (i) {
            spu_wrch(ctx, MFC_WrTagMask, nj_splat(1u << (HW(old + 0x130) & 31)));
            if (HW(old + 0x110)) {
                hk_aabb(ctx, old, M, tol, box, 0xB4E4); if (swept) hk_way_box(ls, S, box, box);
                const u128 lo = HQ(box), hi = HQ(box + 16), scale = HQ(ask + 0x80); const uint32_t e = HW(old + 0x120); found++;
                HSQ(all, hk_min(HQ(all), lo)); HSQ(all + 16, hk_max(HQ(all + 16), hi));
                HSQ(e, hk_w(spu_cflts(hk_min(hk_max(spu_fm(spu_fa(lo, HQ(ask + 0x60)), scale), low), high), 173), HW(old + 0x100)));
                HSQ(e + 16, spu_cflts(hk_min(hk_max(spu_fm(spu_fa(hi, HQ(ask + 0x70)), scale), low), high), 173));
            }
        }
        const uint32_t t = cur; cur = old; old = t;
    }
    HS1(0x27800, K); ctx->gpr[1] = was; ctx->gpr[0] = lr; return found;
}
int hk_storage_boxes(spu_context* ctx) { return hk_ret(ctx, (uint32_t)hk_boxes_of(ctx, HR(3), HR(4), HR(5), HR(6), HR(7), HR(8), HR(9), HR(10))); }
static int32_t hk_child_boxes(spu_context* ctx, uint32_t A, uint32_t holder, uint32_t ask, uint32_t out, uint32_t limit) {
    uint8_t* const ls = ctx->ls; const uint32_t swept = HW(HW(ask + 0xD0) + 16), many = HW(holder + 28); const u128 was = hk_frame(ctx, 592), lr = ctx->gpr[0]; const uint32_t sp = HR(1); int32_t n; int sorted = 0;
    if (HW(A + 48) || !HW(A + 0xA4) || HW(A + 0x80) > HW(A + 0x90)) {
        if (swept) { uint32_t up = A; while (HW(up + 48)) up = HW(up + 48); hk_way(ls, HW(up + 32), sp + 64); }
        (void)limit; n = hk_boxes_of(ctx, holder, ask, sp + 64, swept, HW(A + 32), HW(ask + 32), sp + 32, out);
    } else {
        n = nj_h(ls, A + 0xA0); if (n) hk_dma(ctx, out, HW(A + 0xA4) & ~15u, 32 * (uint32_t)n, 0x40);
        hk_wait14(ctx);
        for (uint32_t i = 0; ; ) {
            const uint32_t e = out + 32 * i;
            if (swept) { const uint32_t s = HB(e + 15) & 63; for (uint32_t k = 0; k < 3; k++) { HSW(e + 4 * k, HW(e + 4 * k) - (s > 31 ? 0 : (uint32_t)HB(e + 12 + k) << s)); HSW(e + 16 + 4 * k, HW(e + 16 + 4 * k) + (s > 31 ? 0 : (uint32_t)HB(e + 28 + k) << s)); } }
            HSW(e + 12, i); i++; if ((int32_t)many <= (int32_t)i || i == ~0u) break;
        }
        for (int32_t i = 0; i < n; i++) {                       /* +1F says which comes first in the sorted list */
            uint32_t k = HB(out + 32 * i + 31); if (k == (uint32_t)i) continue;
            u128 e = HQ(out + 32 * i), f = HQ(out + 32 * i + 16);
            for (;;) { const uint32_t to = out + 32 * k; const u128 g = HQ(to), h = HQ(to + 16); HSQ(to, e); HSQ(to + 16, f); e = g; f = h; if (k == (uint32_t)i) break; k = h._u32[3] & 255; if (k == (uint32_t)i) { HSQ(out + 32 * i, e); HSQ(out + 32 * i + 16, f); break; } }
        }
        sorted = n <= 255 && !swept;
    }
    if (!sorted && n > 1) hk_sort_boxes(ls, out, 0, n - 1);
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return n;
}
int hk_children_boxed(spu_context* ctx) { return hk_ret(ctx, (uint32_t)hk_child_boxes(ctx, HR(3), HR(4), HR(5), HR(6), HR(7))); }
/* 14238: two meshes: the boxes of the children that may touch, which of them overlap, and the track over those pairs */
int hk_meshes_agent(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t I = HR(3), data = HR(5), out = HR(7), a = HW(I), b = HW(I + 16), ask = HW(I + 32), ka = HW(HW(a) + 12), kb = HW(HW(b) + 12), kinds = HW(ask);
    const uint32_t A = (HW(kinds + 4 * ka + 0x200) >> 9 ^ 1) & 1, B = (HW(kinds + 4 * kb + 0x200) >> 9 ^ 1) & 1; const u128 was = hk_frame(ctx, 5280), lr = ctx->gpr[0]; const uint32_t sp = HR(1); uint32_t flip = A; hk_stamp(ctx, 0x262D0);
    if (A && ka != 10 || B && kb != 10) { hk_stamp(ctx, 0x25B30); goto out; }
    if (!A && !B) {                                             /* neither says which is to be put into the other's tree */
        const uint32_t x = !HW(a + 48) && HW(a + 0xA4) ? 1 : 0, y = !HW(b + 48) && HW(b + 0xA4) ? 1 : 0; flip = x;
        if (x == y) {
            const uint32_t sa = HW(HW(a) + 12) == 11 ? hk_holder(ctx, HW(a)) : 0, s2 = HW(HW(b) + 12) == 11 ? hk_holder(ctx, HW(b)) : 0; const int p = sa && HW(sa + 12) == 10, q = s2 && HW(s2 + 12) == 10;
            if (!p) { if (!q) goto out; flip = 0; } else flip = q ? !((int32_t)HW(sa + 28) > (int32_t)HW(s2 + 28)) : 1;
        }
    }
    {
        const uint32_t ha = hk_holder(ctx, HW(a)), hb = hk_holder(ctx, HW(b)), K = HW(0x27800), at = K + 8192; uint32_t one, first = at, hold, mine = a; int32_t n; HS1(0x27800, at);
        if (A && B) { const uint32_t many = HW(ha + 28); HS1(0x27800, at + ((32 * many + 255) & ~127u)); n = hk_child_boxes(ctx, a, ha, ask, at, many); hold = hb; one = b; }
        else {
            const uint32_t keys = sp + 32 + 752, box = sp + 48; uint32_t from; hk_stamp(ctx, 0x262F0);
            if (flip) { hk_invert(ls, box, I + 64); n = hk_candidates(ctx, a, b, box, I + 0xA0, ask, 0, keys, 1024); hold = ha; from = hb; one = a; mine = b; }
            else { u128 v = HQ(I + 0xA0); HSQ(box, hk_flip(v)); n = hk_candidates(ctx, b, a, I + 64, box, ask, 0, keys, 1024); hold = hb; from = ha; one = b; mine = a; }
            first = HW(0x27800); if (n > 251) { n = 252; HS1(0x27800, first + 8192); } else HS1(0x27800, first + ((32 * (uint32_t)(n + 4) + 127) & ~127u));
            hk_stamp(ctx, 0x26300); const uint32_t swept = HW(HW(ask + 0xD0) + 16); if (swept) { uint32_t up = mine; while (HW(up + 48)) up = HW(up + 48); hk_way(ls, HW(up + 32), sp + 368); }
            const u128 low = HQ(0x277D0), high = HQ(0x26520);
            for (int32_t i = 0; i < n; i++) {
                const uint32_t key = HW(keys + 4 * i); hk_pure(ctx, KIND(from, 32), 0x145B8, from, key, sp + 112, HR(6), HR(7)); hk_aabb(ctx, HR(3), HW(mine + 32), HW(ask + 32), box, 0x145F4); if (swept) hk_way_box(ls, sp + 368, box, box);
                const u128 scale = HQ(ask + 0x80), x = spu_fm(spu_fa(HQ(box), HQ(ask + 0x60)), scale), y = spu_fm(spu_fa(HQ(box + 16), HQ(ask + 0x70)), scale); const uint32_t e = first + 32 * i;
                HSQ(e, hk_w(spu_cflts(hk_min(hk_max(x, low), high), 173), key)); HSQ(e + 16, spu_cflts(hk_min(hk_max(y, low), high), 173));
            }
            hk_stamp(ctx, 0x26320); if (n > 1) hk_sort_boxes(ls, first, 0, n - 1);
        }
        const uint32_t many = HW(hold + 28); uint32_t buf; int32_t m = 0; hk_don(ctx, 1, 0x110F8, n ? 0x14730 : 0x14D50, 8192, HR(4), HR(5), HR(6), HR(7)); buf = HR(3);
        if (n) m = hk_child_boxes(ctx, one, hold, ask, buf, many);
        for (int32_t i = 0; i < 4; i++) { HSW(first + 32 * (n + i), ~0u); HSW(buf + 32 * (m + i), ~0u); }
        HSW(sp + 32, 0); const int own = a == mine; const uint32_t pairs = own ? hk_overlaps(ls, first, n, buf, m, K, 1023, sp + 32) : hk_overlaps(ls, buf, m, first, n, K, 1023, sp + 32);
        hk_don(ctx, 0, 0x11280, 0x14820, HR(3), HR(4), HR(5), HR(6), HR(7));
        HS1(0x27800, first); hk_stamp(ctx, 0x26330); if ((int32_t)pairs > 1) hk_sort_pairs(ls, K, 0, (int32_t)pairs - 1);
        HSW(K + 8 * pairs, ~0u); HSW(K + 8 * pairs + 4, ~0u); const int32_t most = (int16_t)n * (int16_t)m + 1; if (most <= 1023) HS1(0x27800, K + ((8 * (uint32_t)most + 127) & ~127u));
        hk_stamp(ctx, 0x262C0); ctx->gpr[3] = F(data); ctx->gpr[4] = F(data + HW(I + 0x90)); ctx->gpr[5] = F(I); ctx->gpr[6] = F(ha); ctx->gpr[7] = F(hb); ctx->gpr[8] = F(K); ctx->gpr[9] = F(out); hk_track_children(ctx);
        HS1(0x27800, K); hk_stamp(ctx, 0x25B30);
    }
out: ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_ret(ctx, data + 16);
}
/* the cache, and plain transfers that wait */
int hk_cache_get(spu_context* ctx) { return hk_ret(ctx, hk_line(ctx, HR(3), HR(4), 14)); }          /* 10D78 */
int hk_fetch(spu_context* ctx) { hk_dma(ctx, HR(3), HR(4) & ~15u, HR(5), 0x40); spu_wrch(ctx, MFC_WrTagMask, nj_splat(1u << (HR(7) & 31))); return 1; }        /* 11300 */
int hk_store(spu_context* ctx) { hk_dma(ctx, HR(4), HR(3) & ~15u, HR(5), 0x20); spu_wrch(ctx, MFC_WrTagMask, nj_splat(1u << (HR(7) & 31))); return 1; }        /* 113A0 */
