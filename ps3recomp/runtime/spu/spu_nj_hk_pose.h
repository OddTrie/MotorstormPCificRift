/* The animation task (A93FC5F2) from the outside in: 07298 sets up its memory, 06FC0 gets jobs until all is done.
 * Job 61 (05D50) blends the poses of several animations, job 62 (03958) drives a ragdoll to an animated pose and blends the
 * bodies' pose back in. Included by spu_nj_hk_impl.h after spu_nj_hk_anim.h and the job queue.
 * The original fetches ahead into two buffers by turns; what it leaves in local memory is the same here. */
static uint32_t an_go(spu_context* ctx, int (*fn)(spu_context*), uint32_t guest, uint32_t link, const uint32_t* a) {      /* native, or else the lifted code; its result */
    const u128 sp = ctx->gpr[1], lr = ctx->gpr[0]; for (int i = 0; i < 9; i++) ctx->gpr[3 + i] = F(a[i]);
    if (!fn || !fn(ctx)) { for (int i = 0; i < 9; i++) ctx->gpr[3 + i] = F(a[i]); ctx->gpr[1] = sp; hk_pure(ctx, guest, link, a[0], a[1], a[2], a[3], a[4]); }
    ctx->gpr[1] = sp; ctx->gpr[0] = lr; return HR(3);
}
#define AN_GO(fn, guest, link, ...) an_go(ctx, fn, guest, link, (const uint32_t[9]){ __VA_ARGS__ })
enum { AN_MIRROR = 4, AN_SPLINE }; static const uint32_t an_kinds[5] = { 0xA7A8, 0x9E18, 0xD038, 0xA9D0, 0xC308 };        /* what samples each kind of animation */
#define AN_ONE 0x156A0u                                      /* the bone at the origin */
#define R128(n) (((n) + 127) & ~127u)
#define R16(n) (((n) + 15) & ~15u)
static uint32_t an_alloc(uint8_t* ls, uint32_t n) { const uint32_t t = HW(AN_HEAP); HS1(AN_HEAP, t + n); return t; }
static void an_get(spu_context* ctx, uint32_t to, uint32_t ea, uint32_t n) { hk_dma(ctx, to, ea & ~15u, n, 0x40); }
static void an_put(spu_context* ctx, uint32_t from, uint32_t ea, uint32_t n) { hk_dma(ctx, from, ea & ~15u, n, 0x20); }
static void an_get_long(spu_context* ctx, uint32_t to, uint32_t ea, uint32_t n) {        /* 100A8 */
    int32_t left = (int32_t)n; do { const uint32_t k = left > 16384 ? 16384u : (uint32_t)left; an_get(ctx, to, ea, k); left -= (int32_t)k; to += k; ea += k; } while (left > 0);
}
int an_fetch_long(spu_context* ctx) { an_get_long(ctx, HR(3), HR(4), HR(5)); return 1; }

/* --- a matrix taken apart: 0E9A0 --- */
typedef struct { u128 r[3]; } an_m3;
NJ_I an_m3 an_m3mul(const an_m3* a, const an_m3* b) {        /* 11398: each row of b by a */
    an_m3 o; for (int i = 0; i < 3; i++) o.r[i] = spu_fma(HL(b->r[i], 2), a->r[2], spu_fma(HL(b->r[i], 1), a->r[1], spu_fm(HL(b->r[i], 0), a->r[0]))); return o;
}
NJ_I int an_m3same(const an_m3* a, const an_m3* b, u128 tol) {       /* 112C8 */
    tol = HL(tol, 0); for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) if (HGT(hk_abs(HL(spu_fs(a->r[i], b->r[i]), k)), tol)) return 0;
    return 1;
}
static void an_m3back(an_m3* m, u128 tol) {                  /* 111C0 and 11168: the inverse, turned over; one that has none is only turned over */
    const u128 a = hk_cross(m->r[1], m->r[2]), b = hk_cross(m->r[2], m->r[0]), c = hk_cross(m->r[0], m->r[1]), det = HL(hk_dot(m->r[0], a), 0); tol = HL(tol, 0);
    if (HGT(hk_abs(det), spu_fm(spu_fm(tol, tol), tol))) { const u128 k = HL(spu_fma(an_rec(det), ONE4, F(0)), 0); m->r[0] = spu_fm(a, k); m->r[1] = spu_fm(b, k); m->r[2] = spu_fm(c, k); return; }
    const an_m3 o = *m; for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) m->r[i]._u32[k] = o.r[k]._u32[i];
}
static uint32_t an_split(spu_context* ctx, uint32_t out, uint32_t in) {      /* 0DCA0: { place, turn, scale } of a matrix; whether that is all there is to it */
    uint8_t* const ls = ctx->ls; const uint32_t t = HR(1) - 128; const u128 tol = F(HW(0x15588)), top = F(0x3A83126Eu); an_m3 m, q, was; int neg;
    for (int i = 0; i < 3; i++) m.r[i] = hk_w(HQ(in + 16 * (uint32_t)i), 0);
    const u128 place = hk_w(HQ(in + 48), 0x3F800000u); q = m;
    for (int n = 1;; n++) {
        was = q; an_m3 b = q; an_m3back(&b, tol); for (int i = 0; i < 3; i++) q.r[i] = spu_fm(spu_fa(was.r[i], b.r[i]), HALF4);
        if (n == 30 || an_m3same(&q, &was, tol)) break;
    }
    an_m3 u; for (int i = 0; i < 3; i++) u.r[i] = an_unit(q.r[i], hk_dot(q.r[i], q.r[i]));
    neg = HGT(F(0), hk_dot(u.r[0], hk_cross(u.r[1], u.r[2]))); if (neg) u.r[0] = spu_fm(u.r[0], F(0xBF800000u));
    for (uint32_t i = 0; i < 3; i++) HSQ(t + 16 * i, u.r[i]);
    u128 r = an_quat(ls, t); r = an_unit(r, an_dot4(r, r)); hk_matrix(ls, t, an_conj(r)); an_m3 c; for (uint32_t i = 0; i < 3; i++) c.r[i] = HQ(t + 16 * i);
    const an_m3 s = an_m3mul(&c, &m); u128 scale = F(0); an_m3 d, one; for (int i = 0; i < 3; i++) { scale._u32[i] = s.r[i]._u32[i]; one.r[i] = F(0); one.r[i]._u32[i] = 0x3F800000u; }
    const u128 per = an_rec(scale); for (int i = 0; i < 3; i++) { d.r[i] = F(0); d.r[i]._u32[i] = per._u32[i]; }
    const an_m3 skew = an_m3mul(&d, &s); const uint32_t all = (uint32_t)an_m3same(&skew, &one, top);
    HSQ(out, place); HSQ(out + 16, r); HSQ(out + 32, scale); return all << 24;
}
int an_take_apart(spu_context* ctx) { return hk_ret(ctx, an_split(ctx, HR(3), HR(4))); }

/* --- a pose { +0 skeleton, +4 bones seen from their parents, +10 bones in the model, +1C what is out of date of each: 1 the first, 2 the second; +28 no 2s, +29 no 1s } --- */
static void an_pose_model(uint8_t* ls, uint32_t o) {         /* 08BD0 */
    if (nj_b(ls, o + 40)) return;
    const uint32_t skel = HW(o); const int32_t n = (int32_t)HW(skel + 16);
    for (uint32_t i = 0; (int32_t)i < n; i++) {
        const uint32_t f = HW(o + 28) + 4 * i; if (!(HW(f) & 2)) continue;
        const uint32_t in = HW(o + 4) + 48 * i, model = HW(o + 16), to = model + 48 * i; const int32_t b = an_h(ls, an_parents(ls, skel) + 2 * i);
        if (b == -1) { const u128 t = HQ(in), q = HQ(in + 16), s = HQ(in + 32); HSQ(to, t); HSQ(to + 32, s); HSQ(to + 16, q); } else an_mul(ls, to, model + 48 * (uint32_t)b, in);
        HSW(f, HW(f) & ~2u);
    }
    HB(o + 40) = 1;
}
static uint32_t an_pose_write(uint8_t* ls, uint32_t o) {     /* 08E38: the bones in the model, about to be changed */
    an_pose_model(ls, o); const int32_t n = (int32_t)HW(HW(o) + 16); for (uint32_t i = 0; (int32_t)i < n; i++) HSW(HW(o + 28) + 4 * i, 1);
    HB(o + 41) = 0; HB(o + 40) = 1; return o + 16;
}
int an_model_get(spu_context* ctx) { const uint32_t o = HR(3); an_pose_model(ctx->ls, o); return hk_ret(ctx, o + 16); }          /* 08E68 */
int an_model_set(spu_context* ctx) { return hk_ret(ctx, an_pose_write(ctx->ls, HR(3))); }

/* 11A28: the bodies { +0 which pose was, +18 how many .. } on their way to a pose */
static void an_drive(spu_context* ctx, uint32_t D, uint32_t dt, uint32_t pose, uint32_t root, uint32_t tell) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 112); const uint32_t a = HR(1) + 48, map = HW(D + 0x34), skel = HW(map + 0x1C), heap = HW(AN_HEAP);
    HSW(D + 0x24, HW(D + 0x10) == HW(D + 0x18) ? HW(D + 12) : 0); hk_copy(ls, a, root, 3); HSW(a + 52, HW(D + 0x28));
    if (HW(map + 12) != HW(skel + 16)) {
        const uint32_t t = an_alloc(ls, R128(48 * HW(D + 0x18)));
        for (uint32_t i = 0; (int32_t)i < (int32_t)HW(skel + 16); i++) { const int32_t b = (int32_t)HW(HW(map + 16) + 4 * i); if (b >= 0) hk_copy(ls, t + 48 * (uint32_t)b, pose + 48 * i, 3); }
        pose = t;
    }
    HSW(a + 48, pose); AN_GO(an_keyframe, 0x11CE8, 0x11CE4, dt, a, D + 0x18, HW(D), tell); if (HW(AN_HEAP) != heap) HS1(AN_HEAP, heap);
    ctx->gpr[1] = was;
}
int an_drive_to(spu_context* ctx) { const u128 r3 = ctx->gpr[3], lr = ctx->gpr[0]; an_drive(ctx, HR(3), HR(4), HR(5), HR(6), HR(7)); ctx->gpr[3] = r3; ctx->gpr[0] = lr; return 1; }

/* --- job 62 --- */
static uint32_t an_part(spu_context* ctx, uint32_t ea, uint32_t room, uint32_t size) { const uint32_t t = an_alloc(ctx->ls, room); an_get(ctx, t, ea, size); return t; }
static void an_list(spu_context* ctx, uint32_t at, uint32_t each, int both) {        /* { where, how many, room } fetched */
    uint8_t* const ls = ctx->ls; const uint32_t n = HW(at + 4), size = R16(each * n); HSW(at, an_part(ctx, HW(at), R128(size), size)); if (both) HSW(at + 8, n);
}
static uint32_t an_mapper(spu_context* ctx, uint32_t ea) {
    uint8_t* const ls = ctx->ls; const uint32_t m = an_part(ctx, ea, 128, 64); an_list(ctx, m + 0x10, 64, 1); an_list(ctx, m + 0x1C, 112, 1);
    const uint32_t n = HW(m + 0x2C), size = R16(2 * n); HSW(m + 0x28, an_part(ctx, HW(m + 0x28), R128(size), size)); HSW(m + 0x30, n); return m;
}
static void an_names(spu_context* ctx, uint32_t skel) { uint8_t* const ls = ctx->ls; for (uint32_t i = 0; (int32_t)i < (int32_t)HW(skel + 0x10); i++) { const uint32_t e = HW(skel + 12) + 4 * i; HSW(e, an_part(ctx, HW(e), 128, 16)); } }
int an_ragdoll_job(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t P = HR(3); const u128 r3 = ctx->gpr[3], lr = ctx->gpr[0], was = hk_frame(ctx, 560), heap = HQ(AN_HEAP);
    const uint32_t from = an_part(ctx, HW(P + 0x10), 128, 64), root = an_part(ctx, HW(P + 0x14), 128, 64), S = an_mapper(ctx, HW(P + 0x20));
    const uint32_t A = an_part(ctx, HW(S + 8), 128, 48), B = an_part(ctx, HW(S + 12), 128, 48);
    HSW(A + 4, an_part(ctx, HW(A + 4), 128, R16(2 * HW(A + 0x10)))); { const uint32_t z = R16(2 * HW(B + 0x10)); HSW(B + 4, an_part(ctx, HW(B + 4), R128(z), z)); }
    { const uint32_t z = R16(4 * HW(A + 0x10)); HSW(A + 12, an_part(ctx, HW(A + 12), R128(z), z)); } { const uint32_t z = R16(4 * HW(B + 0x10)); HSW(B + 12, an_part(ctx, HW(B + 12), R128(z), z)); }
    an_names(ctx, A); an_names(ctx, B); HSW(S + 8, A); HSW(S + 12, B);
    const uint32_t M = an_mapper(ctx, HW(P + 0x1C)); HSW(M + 8, B); HSW(M + 12, A);
    const uint32_t O = an_alloc(ls, 160), I = O + 32; an_get(ctx, I, HW(P + 0x18), 48); { const uint32_t z = 48 * HW(B + 0x10); HSW(B + 0x14, an_part(ctx, HW(B + 0x14), R128(z), z)); } HSW(O + 0x1C, B);
    const uint32_t bodies = HW(I + 12), C = an_part(ctx, HW(P + 0x2C), 128 * bodies, 128 * bodies); HSW(O + 8, C); HSW(O + 12, bodies);
    { const uint32_t n = HW(I + 0x24), z = R16(4 * n); HSW(O + 0x10, an_part(ctx, HW(I + 0x20), R128(z), z)); HSW(O + 0x14, n); HSW(O + 0x18, n); }
    const uint32_t D = an_alloc(ls, 256), X = D + 128; an_get(ctx, X, HW(P + 0x24), 80);
    { const uint32_t n = HW(X + 4), z = 48 * n; HSW(D, an_part(ctx, HW(X), R128(z), z)); HSW(D + 4, n); HSW(D + 8, n); }
    { const uint32_t n = HW(X + 0x10), z = R16(4 * n); HSW(D + 12, an_part(ctx, HW(X + 12), R128(z), z)); HSW(D + 0x10, n); HSW(D + 0x14, n); }
    HSW(D + 0x18, bodies); HSW(D + 0x1C, C); { const uint32_t z = R16(2 * bodies); HSW(D + 0x20, an_part(ctx, HW(X + 0x20), R128(z), z)); }
    { const uint32_t n = HW(X + 0x2C), z = 64 * n; HSW(D + 0x28, an_part(ctx, HW(X + 0x28), R128(z), z)); HSW(D + 0x2C, n); HSW(D + 0x30, n); } HSW(D + 0x34, O);
    { const uint32_t n = HW(X + 0x3C), z = R16(2 * n); HSW(D + 0x38, an_alloc(ls, R128(z))); an_get(ctx, HW(D + 12), HW(X + 12), z); HSW(D + 0x3C, n); HSW(D + 0x40, n); }        /* into the list before it: so does the original */
    const uint32_t Y = an_part(ctx, HW(P + 0x28), 128, 64), ea4 = HW(Y + 4), ea10 = HW(Y + 0x10), ea1c = HW(Y + 0x1C); HSW(Y, A); an_list(ctx, Y + 4, 48, 1); an_list(ctx, Y + 0x10, 48, 1); an_list(ctx, Y + 0x1C, 4, 1);
    const uint32_t n = HW(B + 0x10), up = HW(B + 4), rest = HW(B + 0x14), z = 48 * n, weights = an_part(ctx, HW(P + 0x30), R128(R16(4 * n)), R16(4 * n));
    const uint32_t K = an_alloc(ls, 256); an_split(ctx, K, from); an_split(ctx, K + 128, root);
    /* the animated pose as one of the ragdoll */
    const uint32_t p1 = an_alloc(ls, R128(z)); AN_GO(an_to_model, 0x81C8, 0x8340, n, up, AN_ONE, rest, p1);
    an_pose_model(ls, Y); AN_GO(an_map, 0x8E98, 0x4C00, S, HW(Y + 0x10), rest, p1, 2);
    const uint32_t p2 = an_alloc(ls, R128(z)); if ((int32_t)n > 0) hk_copy(ls, p2, p1, 3 * n);
    const uint32_t p3 = an_alloc(ls, R128(z)); AN_GO(an_to_local, 0x8630, 0x8810, n, up, AN_ONE, p1, p3);
    const uint32_t tell = an_alloc(ls, R128(48 * HW(O + 12))); an_drive(ctx, D, HW(P + 0x38), p3, K + 128, tell);
    /* the bodies' own pose, by how much each bone follows it */
    const uint32_t p4 = an_alloc(ls, R128(z)); AN_GO(an_ragdoll_from, 0x11828, 0x4D00, O, p4, K);
    const uint32_t p5 = an_alloc(ls, R128(z)); AN_GO(an_to_local, 0x8630, 0x8810, n, up, AN_ONE, p4, p5);
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++) {
        const uint32_t a = p3 + 48 * i, b = p5 + 48 * i; const u128 w = F(HW(weights + 4 * i)), v = spu_fs(ONE4, w), aq = HQ(a + 16), bq = HQ(b + 16);
        HSQ(a, spu_fma(w, HQ(b), spu_fm(v, HQ(a)))); HSQ(a + 32, spu_fma(w, HQ(b + 32), spu_fm(v, HQ(a + 32))));
        const u128 q = spu_fma(aq, v, spu_fm(bq, HGT(F(0), an_dot4(aq, bq)) ? spu_fs(F(0), w) : w)); HSQ(a + 16, an_unit(q, an_dot4(q, q)));
    }
    AN_GO(an_to_model, 0x81C8, 0x8340, n, up, AN_ONE, p3, p1);
    AN_GO(an_pose_local, 0x88C0, 0x8BB8, Y); const uint32_t own = HW(Y + 4), out = HW(an_pose_write(ls, Y)); AN_GO(an_map, 0x8E98, 0x5000, M, p1, own, out, 2);
    an_put(ctx, C, HW(P + 0x2C), 128 * bodies); an_put(ctx, HW(D + 0x28), HW(X + 0x28), 64 * HW(X + 0x2C)); an_put(ctx, HW(Y + 4), ea4, 48 * HW(Y + 8)); an_put(ctx, HW(Y + 0x10), ea10, 48 * HW(Y + 0x14));
    an_put(ctx, HW(Y + 0x1C), ea1c, R16(4 * HW(Y + 0x20))); an_put(ctx, p2, HW(P + 0x34), z); hk_fence(ctx, 2);
    HSQ(AN_HEAP, heap); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}

/* --- job 61 --- */
static int32_t an_last(const uint8_t* ls, uint32_t which, uint32_t each, uint32_t room, uint32_t n) {     /* 076C0: the last track that matters */
    const int32_t end = (int32_t)n - 1; if (!which) return end > (int32_t)room - 1 ? (int32_t)room - 1 : end;
    for (int32_t i = end; i >= 0; i--) { const int32_t b = an_h(ls, which + 2 * (uint32_t)i); if (b >= 0 && room > (uint32_t)b && (!each || nj_b(ls, each + (uint32_t)i))) return i; }
    return -1;
}
int an_last_track(spu_context* ctx) { return hk_ret(ctx, (uint32_t)an_last(ctx->ls, HR(3), HR(4), HR(5), HR(6))); }
/* 073C0: a layer of numbers, like an_add */
static void an_floats(uint8_t* ls, uint32_t m, uint32_t to, uint32_t sum) {
    const uint32_t which = HW(m + 20), from = HW(m), each = HW(m + 16); const int32_t last = (int32_t)HW(m + 4); const u128 all = F(HW(m + 12));
    for (int32_t i = 0; i <= last; i++) {
        int32_t b = i; if (which) { b = an_h(ls, which + 2 * (uint32_t)i); if (b < 0 || b >= (int32_t)HW(m + 8)) continue; }
        const u128 w = spu_fm(each ? spu_fm(spu_csflt(F(nj_b(ls, each + (uint32_t)i)), 155), F(0x3B808080u)) : ONE4, all); const uint32_t d = to + 4 * (uint32_t)b, s = sum + 4 * (uint32_t)b;
        HSW(d, spu_fma(w, F(HW(from + 4 * (uint32_t)i)), F(HW(d)))._u32[0]); if (which || sum) HSW(s, spu_fa(F(HW(s)), w)._u32[0]);
    }
}
int an_add_floats(spu_context* ctx) { an_floats(ctx->ls, HR(3), HR(4), HR(5)); return 1; }
/* 077C0: a layer on top of the pose: what it is turned and moved by, by its weight */
static void an_on_top(uint8_t* ls, uint32_t m, uint32_t to) {
    const uint32_t which = HW(m + 20), from = HW(m), each = HW(m + 16); const int32_t last = (int32_t)HW(m + 4), many = (int32_t)HW(m + 8); const u128 all = F(HW(m + 12));
    for (int32_t i = 0; i <= last; i++) {
        const int32_t b = an_h(ls, which + 2 * (uint32_t)i); if (b < 0 || b >= many) continue;
        const u128 w = spu_fm(each ? spu_fm(spu_csflt(F(nj_b(ls, each + (uint32_t)i)), 155), F(0x3B808080u)) : ONE4, all), v = spu_fs(ONE4, w); const uint32_t d = to + 48 * (uint32_t)b, s = from + 48 * (uint32_t)i;
        const u128 t = HQ(d), q = HQ(d + 16), sq = HQ(s + 16), r = an_qmul(sq, q);
        HSQ(d + 32, spu_fma(w, spu_fm(HQ(s + 32), HQ(d + 32)), spu_fm(v, HQ(d + 32)))); HSQ(d, spu_fma(w, spu_fa(HQ(s), an_turn(sq, t)), spu_fm(v, t)));
        const u128 o = spu_fma(q, v, spu_fm(r, HGT(F(0), an_dot4(q, r)) ? spu_fs(F(0), w) : w)); HSQ(d + 16, an_unit(o, an_dot4(o, o)));
    }
}
int an_add_top(spu_context* ctx) { an_on_top(ctx->ls, HR(3), HR(4)); return 1; }

/* 0A9D0: an animation played the other way round, left for right: 0B130 for each bone.
 * m: +8 a bone's other side, +C which bones, +30 +60 +90 middles, +C0 how, +D0 +150 +190 mirrors */
static void an_flip(uint8_t* ls, uint32_t bone, uint32_t m) {        /* 0AE10 */
    const u128 t = HQ(bone), q = HQ(bone + 16), a = HQ(m), b = HQ(m + 16), c = HQ(m + 32);
#define BY(v) spu_fma(HL(v, 2), c, spu_fma(HL(v, 1), b, spu_fm(HL(v, 0), a)))
    HSQ(bone, BY(t)); HSQ(bone + 16, hk_w(BY(q), nj_b(ls, m + 48) ? q._u32[3] ^ 0x80000000u : q._u32[3]));
}
static void an_flip_around(spu_context* ctx, uint32_t bone, uint32_t m, uint32_t mid) {      /* 0AE68 */
    uint8_t* const ls = ctx->ls; const uint32_t t = HR(1) - 64; const an_bone v = an_inverse(HQ(mid), HQ(mid + 16), HQ(mid + 32)); an_by(ls, t, &v, bone); an_flip(ls, t, m); an_mul(ls, bone, mid, t);
}
static void an_mirror(spu_context* ctx, uint32_t m, uint32_t map, uint32_t bone, int32_t h, int flag) {
    uint8_t* const ls = ctx->ls; const int32_t other = an_h(ls, HW(m + 8) + 2 * (uint32_t)h), up = an_h(ls, map + 2 * (uint32_t)h);
    if (!nj_b(ls, m + 0xC0)) {
        if (flag) an_flip(ls, bone, m + 208);
        else if (up == -1) an_flip_around(ctx, bone, m + 336, m + 48);
        else if (an_h(ls, map + 2 * (uint32_t)up) == -1) an_flip_around(ctx, bone, m + 208, m + 96);
        else if (!nj_b(ls, HW(m + 12) + (uint32_t)h) || h == other) an_flip(ls, bone, m + 208);
        else an_flip_around(ctx, bone, m + 400, m + 144);
        return;
    }
    if (!flag && up == -1) { an_flip_around(ctx, bone, m + 336, m + 48); return; }
    if (h == other) { an_flip(ls, bone, m + 208); return; }
    if (an_h(ls, map + 2 * (uint32_t)other) == up) {
        const u128 v = HQ(bone), a = HQ(m + 208), b = HQ(m + 224), c = HQ(m + 240); HSQ(bone, BY(v)); HSQ(bone + 16, an_qmul(HQ(m + 0x1D0), HQ(bone + 16))); return;
    }
#undef BY
    HSQ(bone, hk_neg(HQ(bone)));  HSW(bone + 12, HW(bone + 12) ^ 0x80000000u);
}
int an_sample_mirrored(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t n = HR(5), out = HR(6), c = HR(9); const uint32_t a[9] = { HR(3), HR(4), n, out, HR(7), HR(8), c + 72, HR(10) - 6, HR(11) }; if (HW(HW(c + 72) + 8) != AN_SPLINE) return 0;
    const u128 r3 = ctx->gpr[3], lr = ctx->gpr[0], was = hk_frame(ctx, 224); an_go(ctx, an_sample, 0xC308, 0xAAA0, a);
#define AT(o) (HW(c + (o)) + nj_b(ls, c + (o) + 8))
    const uint32_t m = AT(12), map = AT(24), track = AT(0), how = AT(60); HSW(m + 8, AT(36)); HSW(m + 12, AT(48));
#undef AT
    for (uint32_t i = 0; i < n; i++) an_mirror(ctx, m, map, out + 48 * i, an_h(ls, track + 2 * i), nj_b(ls, how + 48) != 0);
    ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}

/* an animation: { +0 +4 the time, +8 weight, +10 bones' names, how many, +18 numbers' names, how many, +20 on top?, +24 kind, +A0 how many blocks,
 * +A4 bones' weights, size, +AC numbers' weights, size; +28 blocks { where, size }, +C0 where to put it all } */
static void an_blocks(spu_context* ctx, uint32_t h, int here) {      /* fetches them; here: they have come */
    uint8_t* const ls = ctx->ls; uint32_t p = HW(h + 0xC0);
#define PIECE(cond, at, size) if (cond) { const uint32_t z = R16(size); if (here) HSW(at, p); else an_get(ctx, p, HW(at), z); p += z; }
    PIECE((int32_t)HW(h + 0x14) > 0, h + 0x10, 2 * HW(h + 0x14)) PIECE((int32_t)HW(h + 0x1C) > 0, h + 0x18, 2 * HW(h + 0x1C))
    PIECE(here ? (int32_t)HW(h + 0xA8) > 0 : HW(h + 0xA4) != 0, h + 0xA4, HW(h + 0xA8)) PIECE((int32_t)HW(h + 0xB0) > 0, h + 0xAC, HW(h + 0xB0))
#undef PIECE
    for (uint32_t k = 0, e = h + 0x28; (int32_t)k < (int32_t)HW(h + 0xA0); k++, e += 12) { if (here) HSW(e, p); else an_get_long(ctx, p, HW(e), HW(e + 4)); p += HW(e + 4); }
}
int an_blend_job(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t P = HR(3), many = HW(P + 0x20); if (!many) return 1;
    const u128 r3 = ctx->gpr[3], lr = ctx->gpr[0], was = hk_frame(ctx, 704), heap = HQ(AN_HEAP); const uint32_t sp = HR(1), b0 = heap._u32[0], n = HW(P + 0x14), nf = HW(P + 0x18), room = R128(HW(P + 4));
    HS1(AN_HEAP, b0 + 512); uint32_t cur = b0 + 208, other = b0; HSW(b0 + 0xC0, an_alloc(ls, room)); HSW(cur + 0xC0, an_alloc(ls, room));
    uint32_t first = 0; if (HW(P + 8) && HGT(F(HW(P + 12)), F(0))) first = an_part(ctx, HW(P + 8), R128(48 * n), 48 * n);
    an_get(ctx, cur, HW(P + 0x1C), 192); an_blocks(ctx, cur, 0);
    const uint32_t A = an_alloc(ls, R128(48 * n)), N = an_alloc(ls, R128(4 * nf)), T = an_alloc(ls, R128(48 * HW(P + 0x24))), U = an_alloc(ls, R128(4 * HW(P + 0x28))), W = an_alloc(ls, R128(4 * n)), V = an_alloc(ls, R128(4 * nf));
    for (uint32_t i = 0; (int32_t)i < (int32_t)n; i++) { for (uint32_t k = 0; k < 3; k++) HSQ(A + 48 * i + 16 * k, F(0)); HSW(W + 4 * i, 0); }
    for (uint32_t i = 0; (int32_t)i < (int32_t)nf; i++) { HSW(N + 4 * i, 0); HSW(V + 4 * i, 0); }
    int settled = 0;
    for (uint32_t i = 0; i < many; i++) {
        if (i + 1 < many) { an_get(ctx, other, HW(P + 0x1C) + 192 * (i + 1), 192); an_blocks(ctx, other, 0); }
        const uint32_t h = cur, m = sp + 32; an_blocks(ctx, h, 1); const uint32_t top = nj_b(ls, h + 0x20); const int skip = HGT(F(HW(0x15588)), F(HW(h + 8)));
        HSQ(m, F(0)); HSW(m + 4, 0xFFFFFFFFu); HSW(m + 12, 0x3F800000u); HSW(m + 16, 0); HSW(m + 20, 0);
        if (!skip) {
            const int32_t last = an_last(ls, HW(h + 0x10), HW(h + 0xA4), n, HW(h + 0x14)), lastn = an_last(ls, HW(h + 0x18), HW(h + 0xAC), nf, HW(h + 0x1C)); const uint32_t kind = HW(h + 0x24);
            const uint32_t a[9] = { HW(h), HW(h + 4), (uint32_t)last + 1, T, (uint32_t)lastn + 1, U, h + 0x28, HW(h + 0xA0), 0 };
            if (kind - 1 <= 4) an_go(ctx, kind == AN_SPLINE ? an_sample : kind == AN_MIRROR ? an_sample_mirrored : NULL, an_kinds[kind - 1], 0x6B68, a);
            HSW(m, T); HSW(m + 4, (uint32_t)last); HSW(m + 8, n); HSW(m + 12, HW(h + 8)); HSW(m + 16, HW(h + 0xA4)); HSW(m + 20, HW(h + 0x10));
            if (!top) AN_GO(an_add, 0x7A70, 0x6E10, m, A, W);
            const uint32_t f = sp + 64; HSW(f, U); HSW(f + 4, (uint32_t)lastn); HSW(f + 8, nf); HSW(f + 12, HW(h + 8)); HSW(f + 16, HW(h + 0xAC)); HSW(f + 20, HW(h + 0x18)); an_floats(ls, f, N, V);
        }
        if ((i + 1 == many && !top) || (!settled && top == 1)) {     /* all that are to be mixed have been */
            if (first) for (uint32_t k = 0; (int32_t)k < (int32_t)n; k++) {
                const u128 w = F(HW(W + 4 * k)), most = F(HW(P + 12)); if (HGT(w, most)) continue;
                const u128 d = spu_fs(most, w); const uint32_t to = A + 48 * k, in = first + 48 * k; const u128 q = HQ(to + 16), o = HQ(in + 16);
                HSQ(to, spu_fma(HQ(in), d, HQ(to))); HSQ(to + 32, spu_fma(HQ(in + 32), d, HQ(to + 32))); HSQ(to + 16, spu_fma(o, HGT(F(0), an_dot4(q, o)) ? spu_fs(F(0), d) : d, q)); HSW(W + 4 * k, spu_fa(d, w)._u32[0]);
            }
            AN_GO(an_settle, 0xDD48, 0x6A18, A, W, n);
            for (uint32_t k = 0; (int32_t)k < (int32_t)nf; k++) { const u128 w = F(HW(V + 4 * k)); HSW(N + 4 * k, hk_div(F(HW(N + 4 * k)), HGT(w, F(0)) ? w : ONE4)._u32[0]); }
            settled = 1;
        }
        if (!skip && top == 1) an_on_top(ls, sp + 32, A);
        cur = other; other = h;
    }
    const uint32_t up = HW(P + 0x10);
    if (up) { const uint32_t at = HW(AN_HEAP), from = up & ~15u, z = R16(up + 2 * n) - from; an_get(ctx, at, from, z); AN_GO(an_to_model, 0x81C8, 0x8340, n, at + 2 * ((up - from) >> 2), AN_ONE, A, A); }
    if ((int32_t)n > 0) an_put(ctx, A, HW(P + 0x2C), 48 * n);
    if ((int32_t)nf > 0) an_put(ctx, N, HW(P + 0x30), 4 * nf);
    hk_fence(ctx, 3); HSQ(AN_HEAP, heap); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}

/* --- the task --- */
int an_job_pop(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t j = HR(5); if (HH(j) - 60u <= 2) hk_copy(ls, HR(6), j, 8); return hk_give(ctx, 0); }          /* 0D8C0: whole jobs, never parts */
int an_jobs_all(spu_context* ctx) {                          /* 06FC0 */
    uint8_t* const ls = ctx->ls; const uint32_t q = HR(3), dont_wait = HR(4); const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 336); const uint32_t J = (HR(1) + 159) & ~127u;
    HSW(q + 92, 0xD8C0); HSW(q + 96, 0xD8B8); HSW(q + 100, 0); uint32_t end = hk_next(ctx, q, 3, 0, J, dont_wait);
    while (!end) {
        const uint32_t k = HH(J); if (k < 60 || k > 62) { end = 1; break; }
        AN_GO(k == 61 ? an_blend_job : k == 62 ? an_ragdoll_job : NULL, k == 61 ? 0x5D50 : k == 62 ? 0x3958 : 0x3248, k == 61 ? 0x70B8 : k == 62 ? 0x7148 : 0x71F8, J);
        hk_sem_up(ctx, HW(J + (k == 61 ? 52 : k == 62 ? 60 : 16)), 1); end = hk_next(ctx, q, 3, J, J, 1);
    }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, end);
}
int an_task_run(spu_context* ctx) {                          /* 07298 */
    uint8_t* const ls = ctx->ls; const uint32_t a = HR(3), mem = HR(4), size = HR(5), notes = HW(a + 8); const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 384); const uint32_t sp = HR(1), Q = (sp + 159) & ~127u;
    HSQ(0x15730, F(sp + 288)); HSQ(AN_HEAP, F(mem)); HSQ(0x15720, F(mem + size)); HSW(sp + 288, 0); an_get(ctx, Q, HW(a + 4), 128); hk_fence(ctx, 14);
    AN_GO(hk_notes_begin, 0xFE20, 0x7340, notes, 2); AN_GO(an_jobs_all, 0x6FC0, 0x7350, Q, 1); AN_GO(hk_notes_end, 0xFF48, 0x7358, notes);
    hk_sem_up(ctx, HW(Q + 0x70), 1); ctx->gpr[1] = was; ctx->gpr[0] = lr; return 1;
}
