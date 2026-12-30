/* The collision task's agent for two convex shapes (190D8), included by spu_nj_hk_impl.h.
 * A manifold keeps the contacts of a pair as pairs of features, a corner, edge or face of each shape:
 *   +0 +10 how many different points of A and of B   +20 how many contacts   +130 where the points' ids are (halfwords)
 *   +30.. contacts of 64 bytes: +0 +10 points of A and of B in it, +20 its id, +30 four bytes: which points, times 16
 * The pair's own memory: +0 ids of the closest points, +8 +9 how many, +B 10: a triangle's edge was looked at,
 *   +C +D +E as +0 +10 +20 above, +10 the contacts in 8 bytes, then the ids.
 * O: +0 the next contact to write (48 bytes: +0 place, +10 normal and distance, +20 id), +10 what the contact manager wants.
 * While placing contacts V holds: +0 the points as they are now, +100 normal, +110 +120 radii, +130 how far, +140 least length */
#define MF(k) (M + 48 + 64 * (uint32_t)(k))
static void hk_copy(uint8_t* ls, uint32_t to, uint32_t from, int quads) { for (int i = 0; i < quads; i++) HSQ(to + 16 * i, HQ(from + 16 * i)); }
/* the last contact takes the place of k, and the ids move down */
static void hk_mf_down(uint8_t* ls, uint32_t M, int by) {
    const uint32_t p = HW(M + 0x130), np = p - 8 * (uint32_t)by, all = HW(M) + HW(M + 16); HSW(M + 0x130, np);
    for (int32_t i = 0, k = (int32_t)(all - 1) >> 1; i <= k; i++) HSW(np + 4 * i, HW(p + 4 * i));
}
/* 1F630: points no contact uses any more go */
static void hk_mf_tidy(uint8_t* ls, uint32_t M) {
    const uint32_t n = HW(M + 32), nA = HW(M), all = nA + HW(M + 16), ids = HW(M + 0x130); uint8_t used[16] = { 0 }; uint32_t map[17] = { 0 }, k = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t e = MF(i), c = HW(e) + HW(e + 16); used[HB(e + 48) >> 4] = 1; used[HB(e + 49) >> 4] = 1;
        if ((int32_t)c > 2) used[HB(e + 50) >> 4] = 1; if (c == 4) used[HB(e + 51) >> 4] = 1;
    }
    for (uint32_t i = 0; (int32_t)i < (int32_t)all && i < 16; i++) { map[i] = 16 * k; if (used[i]) { nj_sh(ls, ids + 2 * k, nj_h(ls, ids + 2 * i)); k++; } }
    const uint32_t a = map[nA & 15] >> 4; HS1(M, a); HS1(M + 16, (k - a) & 255);
    for (uint32_t i = 0; i < n; i++) for (int b = 0; b < 4; b++) HB(MF(i) + 48 + b) = (uint8_t)map[HB(MF(i) + 48 + b) >> 4];
}
static void hk_mf_drop(uint8_t* ls, uint32_t M, uint32_t k) { const uint32_t n = HW(M + 32) - 1; HS1(M + 32, n & 255); hk_copy(ls, MF(k), MF(n), 4); hk_mf_down(ls, M, 1); }
/* 1FD80: no contacts any more */
static void hk_mf_clear(spu_context* ctx, uint32_t M, uint32_t cb, uint32_t arg) {
    uint8_t* const ls = ctx->ls; HSW(M + 0x130, HW(M + 0x130) - 8 * HW(M + 32));
    for (uint32_t i = 0; i < HW(M + 32); i++) { const uint32_t id = HW(MF(i) + 32); if (id != 0xFFFF) hk_do(ctx, 0x7318, 0x1FE20, cb, id, arg, HR(6), HR(7)); }
    HS1(M + 32, 0); HS1(M + 16, 0); HS1(M, 0);
}
/* 1F9B8: is there a contact of these points? It becomes the first. */
static int hk_mf_find(uint8_t* ls, uint32_t M, uint32_t mem) {
    const uint32_t n = HW(M + 32), a = HB(mem + 8), b = HB(mem + 9), ids = HW(M + 0x130);
#define ID(e, i) nj_h(ls, ids + (HB((e) + 48 + (i)) >> 3))
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t e = MF(k); if (HW(e) != a || HW(e + 16) != b || nj_h(ls, mem) != ID(e, 0) || nj_h(ls, mem + 2) != ID(e, 1)) continue;
        if (a + b > 2 && nj_h(ls, mem + 4) != ID(e, 2)) continue;
        if (a + b > 3 && nj_h(ls, mem + 6) != ID(e, 3)) continue;
        if (k) for (int i = 0; i < 4; i++) { const u128 q = HQ(e + 16 * i); HSQ(e + 16 * i, HQ(MF(0) + 16 * i)); HSQ(MF(0) + 16 * i, q); }
        return 1;
    }
    if (a == 1 || b == 1) for (uint32_t k = 0; k < n; k++) {             /* the same corner against another feature: that one is gone */
        const uint32_t e = MF(k);
        if ((a == 1 && HW(e) == 1 && nj_h(ls, mem) == ID(e, 0)) || (b == 1 && HW(e + 16) == 1 && nj_h(ls, mem + 2 * a) == ID(e, HW(e)))) { HS1(e, 0); HS1(e + 16, 0); return 0; }
    }
#undef ID
    return 0;
}
/* 20A30: the contacts from i on, placed anew; those too far apart or off their features go */
static void hk_mf_place(spu_context* ctx, uint32_t M, uint32_t V, uint32_t i, uint32_t O, uint32_t cb) {
    uint8_t* const ls = ctx->ls; const uint32_t n = HW(M + 32); uint32_t end = n; const u128 N = HQ(V + 0x100), one = F(0x3F800000u), zero = F(0); if (n <= i) return;
#define DD(a, b) hk_dot(a, b)._u32[0]
#define NEG(v) HGT(zero, F(v))
    for (; i < end; i++) {
        const uint32_t e = MF(i), out = HW(O), t = 4 * HW(e) + HW(e + 16) - 5; u128 v[4], d, p, nn = N; int ok = 0;
        for (int k = 0; k < 4; k++) v[k] = HQ(V + HB(e + 48 + k));
        switch (t) {
        case 0: d = spu_fs(v[0], v[1]); p = v[0]; ok = !HGT(hk_dot(d, d), HQ(V + 0x140)); break;
        case 1: {
            const u128 a = spu_fs(v[0], v[1]), b = spu_fs(v[2], v[1]), c = spu_fs(v[2], v[0]); const uint32_t s0 = DD(c, b), s1 = DD(a, b);
            if (HGT(zero, spu_fm(hk_dot(b, b), HQ(V + 0x140))) || NEG(s0) || NEG(s1)) break;
            const u128 sum = spu_fa(F(s0), F(s1)), r = spu_fi(sum, spu_frest(sum)), w = F(spu_fma(F(s0), spu_fma(spu_fnms(r, sum, one), r, r), zero)._u32[0]);
            d = spu_fs(v[0], spu_fma(w, v[2], spu_fm(spu_fs(one, w), v[1]))); p = v[0]; ok = 1; break; }
        case 4: {
            const u128 a = spu_fs(v[2], v[0]), b = spu_fs(v[1], v[0]), c = spu_fs(v[1], v[2]); const uint32_t s0 = DD(c, b), s1 = DD(a, b);
            if (HGT(zero, spu_fm(hk_dot(b, b), HQ(V + 0x140))) || NEG(s0) || NEG(s1)) break;
            const u128 sum = spu_fa(F(s0), F(s1)), r = spu_fi(sum, spu_frest(sum)), w = F(spu_fma(F(s0), spu_fma(spu_fnms(r, sum, one), r, r), zero)._u32[0]);
            p = spu_fma(w, v[0], spu_fm(spu_fs(one, w), v[1])); d = spu_fs(p, v[2]); ok = 1; break; }
        case 5: {
            const u128 a = spu_fs(v[1], v[0]), b = spu_fs(v[3], v[2]), c = hk_cross(a, b), x = spu_fs(v[0], v[2]), y = spu_fs(v[1], v[3]), bc = hk_cross(b, c), ac = hk_cross(a, c);
            const uint32_t s0 = DD(x, bc), s1 = DD(x, ac), s2 = DD(y, bc), s3 = DD(y, ac); const int m = NEG(s0) << 3 | NEG(s1) << 2 | NEG(s2) << 1 | NEG(s3); if (m != 3 && m != 12) break;
            const u128 f = spu_fs(F(s0), F(s2)), g = spu_fs(F(s1), F(s3)), rf = spu_fi(f, spu_frest(f)), rg = spu_fi(g, spu_frest(g));
            const u128 s = spu_fma(F(s0), spu_fma(spu_fnms(rf, f, one), rf, rf), zero), w = spu_fma(F(s1), spu_fma(spu_fnms(rg, g, one), rg, rg), zero);
            p = spu_fma(s, v[1], spu_fm(spu_fs(one, s), v[0])); d = spu_fs(p, spu_fma(w, v[3], spu_fm(spu_fs(one, w), v[2]))); ok = 1; break; }
        case 2: case 8: {                                                       /* a corner over a triangle */
            const u128 c = t == 2 ? v[0] : v[3], *const q = t == 2 ? v + 1 : v;
            const u128 e0 = spu_fs(q[0], q[2]), e1 = spu_fs(q[2], q[1]), e2 = spu_fs(q[1], q[0]), n0 = hk_cross(e1, e0), u = spu_fm(n0, F(hk_unit(hk_dot(n0, n0))));
            const uint32_t s0 = DD(hk_cross(spu_fs(c, q[1]), e1), u), s1 = DD(hk_cross(spu_fs(c, q[2]), e0), u), s2 = DD(hk_cross(spu_fs(c, q[0]), e2), u);
            if (!NEG(s0) || !NEG(s1) || !NEG(s2)) break;
            if (t == 2) { d = spu_fs(c, q[0]); p = c; } else { d = spu_fs(q[0], c); p = spu_fma(u, F(DD(d, u)), c); }
            nn = NEG(DD(N, u)) ? spu_fs(zero, u) : u; ok = 1; break; }
        default: break;
        }
        if (ok) {
            const u128 s = F(DD(nn, d)), rb = HQ(V + 0x120), gap = spu_fs(s, spu_fa(HQ(V + 0x110), rb));
            if (HGT(HQ(V + 0x130), gap)) {
                HSQ(out + 16, hk_w(nn, gap._u32[0])); HSQ(out, spu_fma(nn, F(spu_fs(rb, s)._u32[0]), p)); HS1(out + 32, HW(e + 32)); HS1(O, HW(O) + 48); continue;
            }
        }
        if (HW(e + 32) != 0xFFFF) hk_do(ctx, 0x7318, 0x20C98, cb, HW(e + 32), HW(O + 16), HR(6), HR(7));
        end--; hk_copy(ls, e, MF(end), 4); i--;
    }
    if (n <= end) return;
    HS1(M + 32, end & 255); hk_mf_down(ls, M, (int)(n - end)); hk_mf_tidy(ls, M);
}
/* 203C8: four contacts already: which one goes for the new one (base[4])? 4: the new one, 5: that is all of them */
static uint32_t hk_mf_spare(const uint8_t* ls, uint32_t base) {
    u128 P[5]; u128 dd[4], lo = F(0x7F7FFFEDu), hi = F(0); int near_ = 0, far_ = 0, used[5] = { 0 }; const u128 gap = F(HW(base + 220));
    for (int i = 0; i < 5; i++) P[i] = HQ(base + 48 * i);
    for (int i = 0; i < 4; i++) { const u128 v = spu_fs(P[4], P[i]); dd[i] = hk_dot(v, v); if (HGT(lo, dd[i])) { lo = dd[i]; near_ = i; } if (HGT(dd[i], hi)) { hi = dd[i]; far_ = i; } }
    used[far_] = 1; int k = 4; u128 best = spu_fm(hi, F(0x3F866666u));
    for (int i = 0; i < 5; i++) if (!used[i]) { const u128 v = spu_fs(P[far_], P[i]), l = hk_dot(v, v); if (HGT(l, best)) { best = l; k = i; } }
    used[k] = 1; const u128 e = spu_fs(P[far_], P[k]); k = 0; best = F(0);
    for (int i = 0; i < 5; i++) if (!used[i]) { const u128 v = hk_cross(spu_fs(P[i], P[far_]), e), l = hk_dot(v, v); if (HGT(l, best)) { best = l; k = i; } }
    used[k] = 1; const u128 q = P[k]; k = 0; best = F(0);
    for (int i = 0; i < 5; i++) if (!used[i]) { const u128 v = spu_fs(q, P[i]), l = hk_dot(v, v); if (HGT(l, best)) { best = l; k = i; } }
    used[k] = 1;
    if (!used[4]) {
        const u128 less = spu_fs(gap, F(HW(base + 48 * near_ + 28)));
        if (HGT(F(0), less) && HGT(spu_fm(less, spu_fm(less, F(0x44038000u))), lo)) {
            const u128 eps = F(0x3089705Fu); uint32_t at = 4; u128 most = F(0x3CF98AE3u);
            for (int i = 0; i < 4; i++) { const u128 g = spu_fs(F(HW(base + 48 * i + 28)), gap), s = spu_fma(g, g, eps); if (HGT(s, spu_fm(most, dd[i]))) { most = hk_div(s, spu_fa(dd[i], eps)); at = i; } }
            return at;
        }
    }
    for (int i = 0; i < 5; i++) if (!used[i]) return (uint32_t)i;
    return 5;
}
/* 1FE80: a new contact, of the points at mem. 4: there was room, 5: not taken, else: where in this frame's contacts it is */
typedef struct { uint32_t a, b, s, O, mem, c, base, cb; } hk_new;
static uint32_t hk_mf_id(spu_context* ctx, const hk_new* w, uint32_t link) { ctx->gpr[8] = F(w->mem); ctx->gpr[9] = F(w->c); hk_do(ctx, 0x7D48, link, w->cb, w->a, w->b, w->s, w->O); return HR(3) & 0xFFFF; }
static uint32_t hk_mf_add(spu_context* ctx, uint32_t M, const hk_new* w, uint32_t flag) {
    uint8_t* const ls = ctx->ls; const uint32_t c = w->c, mem = w->mem; uint32_t id = 0xFFFF, at = 4;
    if (HW(M + 32) == 4) {
        at = hk_mf_spare(ls, w->base); if (at == 4) return 5; const uint32_t k = at == 5 ? 0 : at;
        hk_do(ctx, 0x7318, at == 5 ? 0x20870 : 0x207FC, w->cb, HW(MF(k) + 32), HW(w->O + 16), HR(6), HR(7)); hk_copy(ls, MF(k), k ? MF(0) : MF(1), 4); at = k;
        hk_mf_tidy(ls, M); id = hk_mf_id(ctx, w, 0x208C8);
        if (id == 0xFFFF) { hk_copy(ls, MF(0), MF(3), 4); HS1(M + 32, (HW(M + 32) - 1) & 255); hk_mf_down(ls, M, 1); hk_copy(ls, w->base + 48 * k, w->base + 144, 2); HS1(w->base + 48 * k + 32, HW(w->base + 176)); return 6; }
        HS1(c + 32, id); hk_copy(ls, w->base + 48 * k, c, 2); HS1(w->base + 48 * k + 32, id);
    } else {
        if (!flag || HB(mem + 9) == 3) { id = hk_mf_id(ctx, w, 0x1FF2C); if (id == 0xFFFF) return 5; }
        HS1(c + 32, id); const uint32_t p = HW(M + 0x130), all = HW(M) + HW(M + 16), n = HW(M + 32); HSW(M + 0x130, p + 8);
        for (int32_t k = (int32_t)(all - 1) >> 1; k >= 0; k--) HSW(p + 8 + 4 * k, HW(p + 4 * k));
        hk_copy(ls, MF(n), MF(0), 4); HS1(M + 32, (n + 1) & 255);
    }
    const uint32_t e = MF(0), a = HB(mem + 8), b = HB(mem + 9), ids = HW(M + 0x130); uint32_t more = 0;
    HS1(e, a); HS1(e + 32, id); HSW(e + 48, 0); HS1(e + 16, b);
    for (uint32_t i = 0; i < a; i++) {
        const uint32_t h = nj_h(ls, mem + 2 * i), n = HW(M); uint32_t j = 0; while (j < n && nj_h(ls, ids + 2 * j) != h) j++;
        if (j == n) { for (uint32_t t = n + HW(M + 16); t > j; t--) nj_sh(ls, ids + 2 * t, nj_h(ls, ids + 2 * t - 2)); nj_sh(ls, ids + 2 * j, h); HS1(M, n + 1); more += 16; }
        HB(e + 48 + i) = (uint8_t)(j << 4);
    }
    if (more) for (uint32_t k = 1; k < HW(M + 32); k++) { const uint32_t f = MF(k), from = HW(f), n = HW(f + 16); for (uint32_t i = from; i < from + n; i++) HB(f + 48 + i) = (uint8_t)(HB(f + 48 + i) + more); }
    for (uint32_t i = 0; i < b; i++) {
        const uint32_t h = nj_h(ls, mem + 2 * (a + i)), all = HW(M) + HW(M + 16); uint32_t j = HW(M); while (j < all && nj_h(ls, ids + 2 * j) != h) j++;
        if (j == all) { nj_sh(ls, ids + 2 * j, h); HS1(M + 16, HW(M + 16) + 1); }
        HB(e + 48 + a + i) = (uint8_t)(j << 4);
    }
    return at;
}
/* the points of all contacts, where they are now */
static void hk_mf_points(spu_context* ctx, uint32_t I, uint32_t M, uint32_t V, u128 normal) {
    uint8_t* const ls = ctx->ls; const uint32_t a = HW(I), b = HW(I + 16), sa = HW(a), sb = HW(b); const u128 tol = HQ(HW(I + 32) + 0x20);
    const u128 ra = F(HW(sa + 16)), rb = F(HW(sb + 16)), l = spu_fa(spu_fa(tol, ra), rb);
    HSQ(V + 0x130, tol); HSQ(V + 0x100, normal); HSQ(V + 0x110, ra); HSQ(V + 0x120, rb); HSQ(V + 0x140, spu_fm(l, l)); if (!HW(M + 32)) return;
    const uint32_t ids = HW(M + 0x130), n = HW(M), m = HW(M + 16); u128 t[4]; const hk_image* const im = hk_im(ctx);
    hk_points(ctx, im, sa, ids, (int32_t)n, V); hk_load(ls, HW(a + 32), t); for (uint32_t i = 0; i < n; i++) HSQ(V + 16 * i, hk_point(t, HQ(V + 16 * i)));
    const uint32_t W = V + 16 * n; hk_points(ctx, im, sb, ids + 2 * n, (int32_t)m, W); hk_load(ls, HW(b + 32), t); for (uint32_t i = 0; i < m; i++) HSQ(W + 16 * i, hk_point(t, HQ(W + 16 * i)));
}
/* 1CCE0: closest points, and the contact they make */
static void hk_convex_step(spu_context* ctx, uint32_t I, uint32_t mem, uint32_t M, uint32_t sep, uint32_t O) {
    uint8_t* const ls = ctx->ls; const u128 was = hk_frame(ctx, 848), lr = ctx->gpr[0]; const uint32_t sp = HR(1), pair = sp + 128, a = HW(I), b = HW(I + 16), s = HW(I + 32), cb = HW(I + 48);
    const uint32_t sa = HW(a), sb = HW(b), where = sp + 32, normal = sp + 48; int weld = 0;
    HSQ(pair, F(I + 64)); HSQ(pair + 16, F(HW(a + 32))); HSQ(pair + 32, F(sa)); HSQ(pair + 48, F(sb)); HSQ(pair + 64, HQ(s + 32)); HB(mem + 11) &= (uint8_t)~16;
    ctx->gpr[3] = F(pair); ctx->gpr[4] = F(mem); ctx->gpr[5] = F(sep); ctx->gpr[6] = F(where); hk_closest(ctx);
    if (HR(3) == 1) { if (HW(M + 32)) hk_mf_clear(ctx, M, cb, HW(O + 16)); goto done; }
    HSQ(normal, HQ(sep));
    if (HW(sb + 12) == 4) {
        hk_arg(ls, where, HQ(where), 12); hk_arg(ls, normal, HQ(normal), 16); ctx->gpr[8] = F(sa); ctx->gpr[9] = F(HW(a + 32)); ctx->gpr[10] = F(normal);
        hk_do(ctx, HW(0x27108), 0x1D038, sb, mem + 2 * HB(mem + 8), mem + 9, where, HW(b + 32)); weld = 1;
    } else if (HW(sa + 12) == 4 && HB(sa + 22) != 6) {
        const u128 v = HQ(normal); hk_arg(ls, where, HQ(where), 12); hk_arg(ls, normal, hk_flip(v), 16); ctx->gpr[8] = F(sb); ctx->gpr[9] = F(HW(b + 32)); ctx->gpr[10] = F(normal);
        hk_do(ctx, HW(0x27108), 0x1D198, sa, mem, mem + 8, where, HW(a + 32)); HSQ(normal, hk_flip(HQ(normal))); weld = 1;
    }
    hk_args_done(); if (weld) { if (!HR(3)) { hk_mf_clear(ctx, M, cb, HW(O + 16)); goto done; } if (HR(3) == 1) HB(mem + 11) |= 16; }
    {
        const int found = hk_mf_find(ls, M, mem); const uint32_t base = HW(O);
        if ((int32_t)HW(M + 32) > found) { const uint32_t V = sp + 208; hk_mf_points(ctx, I, M, V, HQ(normal)); hk_mf_place(ctx, M, V, (uint32_t)found, O, cb); }
        const uint32_t c = HW(O); HSQ(c, HQ(where)); HSQ(c + 16, HQ(normal));
        if (found) { HS1(c + 32, HW(M + 0x50)); HS1(O, HW(O) + 48); goto done; }
        const uint32_t lim = HW(s + 0xD0); if (!nj_gt(HW(lim + (HB(mem + 8) + HB(mem + 9) == 4 ? 4 : 8)), HW(sep + 12))) goto done;
        const hk_new w = { a, b, s, O, mem, c, base, cb }; const uint32_t got = hk_mf_add(ctx, M, &w, HB(s + 244));
        if (got == 6) HS1(O, HW(O) - 48);
        else if (got == 4) {
            if (HW(c + 32) == 0xFFFF) {
                const uint32_t id = hk_mf_id(ctx, &w, 0x1D3E4); HS1(c + 32, id);
                if (id == 0xFFFF) { hk_mf_drop(ls, M, 0); hk_mf_tidy(ls, M); goto done; }
                HS1(M + 0x50, id);
            }
            HS1(O, HW(O) + 48);
        }
    }
done: ctx->gpr[1] = was; ctx->gpr[0] = lr;
}
static void hk_toi(spu_context* ctx, uint32_t I, u128 f, u128 far_, u128 near_, uint32_t mem, uint32_t sep, uint32_t O);
int hk_convex_agent(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t I = HR(3), hdr = HR(4), mem = HR(5), sep = HR(6), O = HR(7); const u128 was = hk_frame(ctx, 1008), lr = ctx->gpr[0];
    const uint32_t M = HR(1) + 96, V = HR(1) + 416, c = mem + 12, x = mem + 16; hk_stamp(ctx, 0x26370);
    u128 far_ = HQ(I + 0x80); const uint32_t n = HB(c + 2), lim = HW(HW(I + 32) + 0xD0); HSQ(M, F(HB(c))); HSQ(M + 16, F(HB(c + 1))); HSQ(M + 32, F(n)); HSW(M + 0x130, x + 8 * n);
    for (uint32_t i = 0; i < n; i++) { HSQ(MF(i), F(HB(x + 8 * i))); HSQ(MF(i) + 16, F(HB(x + 8 * i + 1))); HSQ(MF(i) + 32, F(nj_h(ls, x + 8 * i + 2))); HSW(MF(i) + 48, HW(x + 8 * i + 4)); }
    int step = 1;
    if (HW(lim + 16)) {
        uint32_t a = HW(I), b = HW(I + 16); while (HW(a + 48)) a = HW(a + 48); while (HW(b + 48)) b = HW(b + 48);
        const u128 ta = HQ(a + 0x50), tb = HQ(b + 0x50), t = HGT(ta, tb) ? tb : ta, gap = F(HW(sep + 12));
#define LEAST(k) ({ const u128 p_ = spu_fm(t, F(HW(k))), q_ = spu_fma(t, F(HW((k) + 4)), gap); HGT(p_, q_) ? q_ : p_; })
        const u128 least = LEAST(lim + 32);
        if (HGT(least, far_)) { const u128 l2 = LEAST(lim + 48); hk_toi(ctx, I, t, least, l2, mem, sep, O); step = 2; }
    }
    if (step == 1 && HGT(far_, F(HW(lim + 12))) && !(HB(mem + 11) & 16)) {      /* far apart: only the contacts there are */
        HSW(sep + 12, far_._u32[0]); if (HW(M + 32)) { hk_mf_points(ctx, I, M, V, HQ(sep)); hk_mf_place(ctx, M, V, 0, O, HW(I + 48)); }
    } else hk_convex_step(ctx, I, mem, M, sep, O);
    const uint32_t k = HW(M + 32); HB(hdr + 2) = (uint8_t)k; HB(c) = (uint8_t)HW(M); HB(c + 1) = (uint8_t)HW(M + 16); HB(c + 2) = (uint8_t)k;
    for (uint32_t i = 0; (int32_t)i < (int32_t)k; i++) { HB(x + 8 * i) = (uint8_t)HW(MF(i)); HB(x + 8 * i + 1) = (uint8_t)HW(MF(i) + 16); nj_sh(ls, x + 8 * i + 2, HW(MF(i) + 32)); HSW(x + 8 * i + 4, HW(MF(i) + 48)); }
    hk_stamp(ctx, 0x25E60); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->gpr[3] = F(mem + ((2 * (4 * HB(c + 2) + HB(c) + HB(c + 1)) + 31) & ~15u)); return 1;
}
