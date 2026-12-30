/* What was left of the physics tasks' small functions: shapes set somewhere (moved: +20 a transform, child at +60; shifted: +20, child
 * at +30), points of a triangle and a box, a product of transforms, and how the ray queue splits and ends its jobs. Part of spu_nj_hk_impl.h. */
static void hk_times(uint8_t* ls, uint32_t to, uint32_t a, uint32_t b) {                      /* 0F6F0: a after b */
    u128 A[4], B[4]; hk_load(ls, a, A); hk_load(ls, b, B); for (int i = 3; i >= 0; i--) HSQ(to + 16 * i, i == 3 ? spu_fa(hk_turn(A, B[3]), A[3]) : hk_turn(A, B[i]));
}
int hk_product(spu_context* ctx) { hk_times(ctx->ls, HR(3), HR(4), HR(5)); return 1; }
int hk_child_moved(spu_context* ctx) { hk_get(ctx, HR(3), HR(3) + 96); return 1; }             /* 0BCC0 */
int hk_child_shifted(spu_context* ctx) { hk_get(ctx, HR(3), HR(3) + 48); return 1; }           /* 0C3E8 */
int hk_box_moved(spu_context* ctx) {                          /* 0BF30 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), T = HR(4), tol = HR(5), out = HR(6); const u128 was = hk_frame(ctx, 144), lr = ctx->gpr[0]; const uint32_t m = HR(1) + 32;
    hk_times(ls, m, T, s + 32); hk_get(ctx, s, s + 96); hk_aabb(ctx, s + 96, m, tol, out, HA(0xBFD8)); ctx->gpr[1] = was; ctx->gpr[0] = lr; return 1;
}
int hk_box_ball(spu_context* ctx) {                           /* 0DCE0: a sphere's box, tolerance in r5 */
    uint8_t* const ls = ctx->ls; const uint32_t T = HR(4), out = HR(6); const u128 r = nj_splat(spu_fa(ctx->gpr[5], F(HW(HR(3) + 16)))._u32[0]);
    HSQ(out, spu_fs(HQ(T + 48), r)); HSQ(out + 16, spu_fa(HQ(T + 48), r)); return 1;
}
int hk_box_shifted(spu_context* ctx) {                        /* 0C840 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), T = HR(4), tol = HR(5), out = HR(6); const u128 was = hk_frame(ctx, 96), lr = ctx->gpr[0]; u128 t[4];
    hk_get(ctx, s, s + 48); hk_aabb(ctx, s + 48, T, tol, out, HA(0xC8D8)); hk_load(ls, T, t); const u128 d = hk_turn(t, HQ(s + 32));
    HSQ(out + 16, spu_fa(HQ(out + 16), d)); HSQ(out, spu_fa(HQ(out), d)); ctx->gpr[1] = was; ctx->gpr[0] = lr; return 1;
}
int hk_mid_moved(spu_context* ctx) {                          /* 0BFF0 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4); const u128 was = hk_frame(ctx, 64), lr = ctx->gpr[0], r3 = ctx->gpr[3]; u128 t[4]; hk_get(ctx, s, s + 96);
    hk_pure(ctx, KIND(s + 96, 12), HA(0xC070), s + 96, to, 0, 0, 0); hk_load(ls, s + 32, t); HSQ(to, hk_point(t, HQ(to))); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = r3; return 1;
}
int hk_mid_hull(spu_context* ctx) { uint8_t* const ls = ctx->ls; HSQ(HR(4), HQ(HR(3) + 48)); return 1; }        /* 0CAC8 */
/* every point, for the box of a turning one: the child's, and where they are */
int hk_all_moved(spu_context* ctx) {                          /* 0C218 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4), c = s + 96; const u128 was = hk_frame(ctx, 240), lr = ctx->gpr[0]; u128 t[4];
    hk_get(ctx, s, c); hk_pure(ctx, KIND(c, 20), HA(0xC2B8), c, to, 0, 0, 0); const uint32_t p = HR(3); hk_pure(ctx, KIND(c, 16), HA(0xC308), c, 0, 0, 0, 0); hk_load(ls, s + 32, t);
    for (int32_t i = (int32_t)HR(3) - 1; ; i--) { const u128 v = HQ(p + 16 * i); HSQ(to + 16 * i, hk_w(hk_point(t, v), v._u32[3])); if (i <= 0) break; }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_ret(ctx, to);
}
int hk_all_shifted(spu_context* ctx) {                        /* 0C6D0 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4), c = s + 48; const u128 was = hk_frame(ctx, 176), lr = ctx->gpr[0];
    hk_get(ctx, s, c); hk_pure(ctx, KIND(c, 20), HA(0xC770), c, to, 0, 0, 0); const uint32_t p = HR(3); hk_pure(ctx, KIND(c, 16), HA(0xC7C0), c, 0, 0, 0, 0);
    for (int32_t i = 0, n = (int32_t)HR(3); i < n; i++) HSQ(to + 16 * i, spu_fa(HQ(p + 16 * i), HQ(s + 32)));
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_ret(ctx, to);
}
int hk_all_box(spu_context* ctx) {                            /* 0B9B0 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4); const u128 e = hk_w(HQ(s + 32), HW(s + 16)); for (uint32_t i = 0; i < 8; i++) HSQ(to + 16 * i, spu_fm(e, HQ(HA(0x25BB0) + 16 * i))); return hk_ret(ctx, to);
}
int hk_all_sphere(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(4); HSQ(to, hk_w(F(0), HW(HR(3) + 16))); return hk_ret(ctx, to); }                /* 0DC00 */
int hk_all_triangle(spu_context* ctx) {                       /* 0DDF8 */
    uint8_t* const ls = ctx->ls; const uint32_t s = HR(3), to = HR(4), w = HW(s + 16); const int thick = HB(s + 23) != 0; u128 p[3]; for (int i = 0; i < 3; i++) p[i] = HQ(s + 32 + 16 * i);
    const u128 more = HQ(s + 80); for (int i = 0; i < 3; i++) { HSQ(to + 16 * i, hk_w(p[i], w)); if (thick) HSQ(to + 48 + 16 * i, hk_w(spu_fa(p[i], more), w)); }
    return hk_ret(ctx, to);
}
int hk_count_sphere(spu_context* ctx) { return hk_ret(ctx, 1); }
/* 11060: a ray job goes to a worker: its first part, if there is more in it than one takes. The rest stays in the queue. */
int hq_job_pop(spu_context* ctx) {
    static const struct { uint8_t most, n, size; } K[7] = { { 12, 20, 80 }, { 12, 20, 64 }, { 36, 44, 48 }, { 16, 24, 32 }, { 0, 0, 0 }, { 32, 40, 64 }, { 12, 20, 48 } };        /* 40 .. 46; the list lies before its length */
    uint8_t* const ls = ctx->ls; const uint32_t j = HR(5), o = HR(6); hk_copy(ls, o, j, 8); const uint32_t k = HH(j) - 40u; if (k > 6 || !K[k].size) return hk_give(ctx, 0);
    const uint32_t most = HW(j + K[k].most), n = HW(j + K[k].n); if ((int32_t)n <= (int32_t)most) return hk_give(ctx, 0);
    HSW(o + K[k].n, most); HSW(j + K[k].n, n - most); HSW(j + K[k].n - 4, HW(j + K[k].n - 4) + most * K[k].size); return hk_give(ctx, 1);
}
/* 10EF8: one is done: the last one of its batch tells the PPU */
int hq_job_done(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t j = HR(5), ea = HW(j + 8), k = HH(j) - 40u; const u128 was = hk_frame(ctx, 80); const uint32_t at = ea ? HR(1) + 32 : 0;
    if (ea) { hk_dma(ctx, at, ea & ~15u, 16, 0x40); hk_fence(ctx, 14); }
    if (k <= 6) { const uint32_t v = k == 4 ? HW(at) + HW(j + 36) + 0xFFF0BDC0u : HW(at) - 1; HSW(at, v); if (!v) hk_sem_up(ctx, HW(j + 4), 1); }
    if (ea) { hk_dma(ctx, at, ea & ~15u, 4, 0x20); hk_fence(ctx, 14); }
    ctx->gpr[1] = was; return hk_give(ctx, 1);
}
/* 0F1C0: array { data, size, capacity | 80000000: data not its own } in main memory := r3's { size, .. +20 data } of
 * r8 bytes each; up to r7 elements go to r5 (of which the address is r6) instead */
int hk_array_put(spu_context* ctx) {
    uint8_t* const ls = ctx->ls;
    const uint32_t src = HR(3), dst = HR(4), n = HW(src), cap = HW(dst + 8), bytes = n * HR(8), from = HW(src + 0x20); const int32_t room = (int32_t)HR(7);
    if ((int32_t)n <= room && room > 0) {
        const int own = (int32_t)cap >= 0; if (own && (g_hk_rec || SPU_NAT_MODE(g_nat_hkc) != 1)) return 0;                                /* gives back its own memory: compared runs leave it to the lifted code */
        const int32_t w = (int32_t)(bytes + 3) >> 2;
        HSW(dst + 4, n);
        for (int32_t i = 0; i < w; i++) HSW(HR(5) + 4 * i, HW(from + 4 * i));
        const uint32_t to = HR(6); if (own) { const u128 was = hk_frame(ctx, 176), lr = ctx->gpr[0]; hk_do(ctx, 0x101B8, 0xF430, HW(0x277E0), HW(dst), (cap & 0x3FFFFFFFu) * HR(8), 23, HR(7)); ctx->gpr[1] = was; ctx->gpr[0] = lr; HSW(dst + 8, (uint32_t)room | 0x80000000u); }
        HSW(dst, to);
    } else {
        if ((int32_t)n > (int32_t)(cap & 0x3FFFFFFFu)) {                 /* has to grow */
            if (g_hk_rec || SPU_NAT_MODE(g_nat_hkc) != 1) return 0;
            const uint32_t each = HR(8), r7 = HR(7); uint32_t more = cap & 0x3FFFFFFFu; const u128 was = hk_frame(ctx, 176), lr = ctx->gpr[0];
            if ((int32_t)cap >= 0) hk_do(ctx, 0x101B8, 0xF2D0, HW(0x277E0), HW(dst), more * each, 23, r7);
            do more += more ? more : 1; while ((int32_t)n > (int32_t)more);
            hk_do(ctx, 0x107C0, 0xF308, HW(0x277E0), more * each, 23, 23, r7); HSW(dst, HR(3)); HSW(dst + 8, more); ctx->gpr[1] = was; ctx->gpr[0] = lr;
        }
        HSW(dst + 4, n);
        const uint32_t size = (bytes + 15) & ~15u; if (size) hk_dma(ctx, from, HW(dst) & ~0xFu, size, 0x20);
    }
    return 1;                                        /* the lifted code leaves r3 to chance */
}
