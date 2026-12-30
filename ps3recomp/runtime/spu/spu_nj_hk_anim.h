/* The animation task (A93FC5F2): Havok's sampling of spline animations, blending, mapping one skeleton to
 * another, driving bodies to a pose. Included by spu_nj_hk_impl.h after spu_nj_hk_gjk.h, whose vectors it uses.
 * A bone is { +0 place, +10 turn, +20 scale }, 48 bytes. A skeleton: +4 parents, +C bones, +10 how many. */
#define AN_HEAP 0x15710u
#define ONE4 F(0x3F800000u)
#define HALF4 F(0x3F000000u)
NJ_I u128 an_w3(u128 v, u128 w) { v._u32[3] = w._u32[3]; return v; }
NJ_I u128 an_half(u128 q, u128 v) {                      /* half of v turned by q */
    const u128 w = HL(q, 3), k = spu_fma(w, w, F(0xBF000000u));
    return spu_fma(w, hk_cross(q, v), spu_fma(HL(hk_dot(q, v), 0), q, spu_fm(v, k)));
}
NJ_I u128 an_turn(u128 q, u128 v) { const u128 h = an_half(q, v); return spu_fa(h, h); }
NJ_I u128 an_qmul(u128 a, u128 b) {
    const u128 m = spu_fm(a, b), d = HL(hk_dot(a, b), 0);
    return an_w3(spu_fma(a, HL(b, 3), spu_fma(b, HL(a, 3), hk_cross(a, b))), spu_fs(m, d));
}
NJ_I u128 an_conj(u128 q) { return hk_u(_mm_xor_si128(hk_m(q), _mm_set_epi32(0, (int)0x80000000u, (int)0x80000000u, (int)0x80000000u))); }
NJ_I u128 an_dot4(u128 a, u128 b) { const u128 m = spu_fm(a, b), s = spu_fa(m, ROT(m, 2)); return spu_fa(s, ROT(s, 1)); }
NJ_I u128 an_rsq(u128 v) { const u128 r = hk_rsq(v); return spu_fma(spu_fnms(v, spu_fm(r, r), ONE4), spu_fm(r, HALF4), r); }
NJ_I u128 an_unit(u128 v, u128 dd) { return dd._u32[0] ? spu_fm(v, HL(an_rsq(dd), 0)) : spu_fm(v, F(0)); }
NJ_I u128 an_rec(u128 v) { const u128 r = spu_fi(v, spu_frest(v)); return spu_fma(spu_fnms(r, v, ONE4), r, r); }
/* in, as seen by the bone p, in the space p is in */
NJ_I void an_mul(uint8_t* ls, uint32_t out, uint32_t p, uint32_t in) {
    const u128 q = HQ(p + 16), s = spu_fm(HQ(p + 32), HQ(in + 32)), t = spu_fa(HQ(p), an_turn(q, HQ(in))), r = an_qmul(q, HQ(in + 16));
    HSQ(out, t); HSQ(out + 32, s); HSQ(out + 16, r);
}
/* the other way: in seen from p */
typedef struct { u128 t, q, s; } an_bone;
NJ_I an_bone an_inverse(u128 t, u128 q, u128 s) {
    const u128 w = HL(q, 3), k = spu_fma(w, w, F(0xBF000000u)), h = spu_fma(w, hk_cross(t, q), spu_fma(HL(hk_dot(q, t), 0), q, spu_fm(t, k)));
    an_bone b; b.t = spu_fs(F(0), spu_fa(h, h)); b.q = an_conj(q); b.s = hk_w(an_rec(hk_w(s, 0x3F800000u)), 0); return b;
}
NJ_I void an_by(uint8_t* ls, uint32_t out, const an_bone* p, uint32_t in) {
    const u128 t = spu_fa(p->t, an_turn(p->q, HQ(in))), s = spu_fm(p->s, HQ(in + 32)), q = an_qmul(p->q, HQ(in + 16));
    HSQ(out, t); HSQ(out + 32, s); HSQ(out + 16, q);
}
NJ_I int32_t an_h(const uint8_t* ls, uint32_t a) { return (int16_t)nj_h(ls, a); }
NJ_I uint32_t an_parents(const uint8_t* ls, uint32_t skel) { return HW(skel + 4); }

/* --- sampling --- */
NJ_I u128 an_uq(const uint8_t* ls, uint32_t a) { u128 v; for (int i = 0; i < 4; i++) v._u32[i] = nj_uw(ls, a + 4 * (uint32_t)i); return v; }
/* 0B988: a point on the spline: degree p (2 or 3), 2p knots from k[0] on, p + 1 points */
static u128 an_spline(u128 u, int p, const uint32_t* k, const u128* pt) {
    if (p == 1) { const u128 L = spu_fs(u, F(k[0])), a = HL(spu_fm(L, hk_div(ONE4, spu_fa(L, spu_fs(F(k[1]), u)))), 0); return spu_fma(a, pt[1], spu_fm(spu_fs(ONE4, a), pt[0])); }      /* 0B918: a line */
    u128 L, R, N = ONE4, r; for (int i = 0; i < 4; i++) { L._u32[i] = k[p - 3 + i]; R._u32[i] = k[p + i]; }
    u = HL(u, 0); L = spu_fa(u, spu_fs(F(0), L)); R = spu_fs(R, u); L = ROT(L, 2);
    for (int j = 1; j <= p; j++) {
        const u128 d = spu_fa(R, L), e = spu_fi(d, spu_frest(d)), T = spu_fm(N, spu_fma(spu_fnms(e, d, ONE4), e, e));
        const u128 back = hk_u(_mm_shuffle_epi32(hk_m(hk_w(spu_fm(L, T), 0)), _MM_SHUFFLE(2, 1, 0, 3)));
        L = hk_u(_mm_shuffle_epi32(hk_m(L), _MM_SHUFFLE(2, 1, 0, 3)));
        N = spu_fma(R, T, back); N._u32[j] = back._u32[j];
    }
    r = F(0); for (int i = p; i >= 0; i--) r = spu_fma(pt[i], HL(N, i), r);
    return r;
}
/* 0B3B0: the knots around quantized time t. Returns which span; *at goes past the knots; 0 points: not a kind we know */
static int an_knots(const uint8_t* ls, uint32_t* at, uint32_t t, u128 frame, int* n, int* p, uint32_t* k) {
    const uint32_t a = *at + 3; const int N = (int)nj_h(ls, *at), P = nj_b(ls, *at + 2); int span = N;
    if (P < 1 || P > 3 || N < P) return -1;
    if (nj_b(ls, a + (uint32_t)N + 1) > t) {
        if (nj_b(ls, a) >= t && !(t > nj_b(ls, a))) span = P;
        else {
            int lo = P, hi = N + 1, mid = (P + N + 1) / 2, left = 512;
            for (;;) {
                if (!--left) return -1;
                if (nj_b(ls, a + (uint32_t)mid) > t) hi = mid;
                else { lo = mid; if (nj_b(ls, a + (uint32_t)mid + 1) > t) break; }
                mid = (lo + hi) / 2;
            }
            span = mid;
        }
    }
    for (int i = 0; i < 2 * P; i++) k[i] = spu_fm(spu_cuflt(F(nj_b(ls, a + (uint32_t)(span - P + i) + 1)), 155), frame)._u32[0];
    *at = a + (uint32_t)(P + N + 2); *n = N; *p = P; return span;
}
/* 0BB60: a place or a scale: which lanes are given (1 2 4), which move (10 20 40), the rest is `same` */
static int an_vector(const uint8_t* ls, uint32_t* at, u128 time, uint32_t t, u128 frame, uint32_t mask, uint32_t wide, u128 same, u128* out) {
    const uint32_t given = mask & 15, moves = mask >> 4 & 7, rest = ~mask >> 4 & ~mask & 15; int n = 0, p = 0, span = 0; uint32_t knot[12] = { 0 };
    static const uint8_t many[8] = { 0, 1, 1, 2, 1, 2, 2, 3 }; u128 pt[4], fix = F(0), lo = F(0), hi = F(0);
    if (given & 8 || mask & 128 || wide > 1) return 0;
    if (mask & 0xF0) { span = an_knots(ls, at, t, frame, &n, &p, knot + 4); if (span < 0) return 0; }
    uint32_t a = (*at + 3) & ~3u;
    for (int i = 0; i < 3; i++) {
        if (given >> i & 1) { fix._u32[i] = HW(a); a += 4; }
        else if (moves >> i & 1) { lo._u32[i] = HW(a); hi._u32[i] = HW(a + 4); a += 8; }
    }
    if (!(mask & 0xF0)) {
        for (int i = 0; i < 4; i++) if (given >> i & 1) out->_u32[i] = fix._u32[i]; else if (rest >> i & 1) out->_u32[i] = same._u32[i];
        *at = a; return 1;
    }
    const uint32_t size = many[moves] << wide; a = (a + 1) & ~1u;
    uint32_t q = a + (uint32_t)(span - p) * size;
    for (int j = 0; j <= p; j++) {
        u128 v = F(0), g = F(0);
        for (int i = 0; i < 3; i++) if (moves >> i & 1) { if (wide) { v._u32[i] = nj_h(ls, q); q += 2; } else v._u32[i] = nj_b(ls, q++); }
        g = spu_fma(hk_div(spu_cuflt(v, 155), F(wide ? 0x477FFF00u : 0x437F0000u)), spu_fs(hi, lo), lo);
        for (int i = 0; i < 4; i++) if (given >> i & 1) g._u32[i] = fix._u32[i]; else if (rest >> i & 1) g._u32[i] = same._u32[i];
        pt[j] = g;
    }
    *out = an_spline(time, p, knot + 4, pt); *at = a + (uint32_t)(n + 1) * size; return 1;
}
/* 13830: a turn in five bytes: three times 12 bits, which one is missing, its sign */
static u128 an_turn40(const uint8_t* ls, uint32_t a) {
    const uint32_t b0 = nj_b(ls, a), b1 = nj_b(ls, a + 1), b2 = nj_b(ls, a + 2), b3 = nj_b(ls, a + 3), b4 = nj_b(ls, a + 4), k = b4 >> 4 & 3;
    u128 v; v._u32[0] = (b1 << 8 | b0) & 0xFFF; v._u32[1] = (b2 << 8 | b1) >> 4; v._u32[2] = (b4 << 8 | b3) & 0xFFF; v._u32[3] = 0;
    v = spu_fma(spu_cuflt(v, 155), F(0x39B51B96u), F(0xBF3504F3u));
    const u128 r = spu_fs(ONE4, hk_dot(v, v)), c = spu_fm(r, an_rsq(r)); u128 q; uint32_t from = 0;
    for (uint32_t i = 0; i < 4; i++) q._u32[i] = i == k ? c._u32[0] ^ (b4 & 64) << 25 : v._u32[from++];
    return q;
}
static int an_rotation(const uint8_t* ls, uint32_t* at, u128 time, uint32_t t, u128 frame, uint32_t mask, uint32_t kind, u128* out) {
    if (!(mask & 0xF0)) {
        if (!(mask & 15)) { *out = hk_w(F(0), 0x3F800000u); return 1; }
        if (kind != 1) return 0;
        *out = an_turn40(ls, *at); *at += 5; return 1;
    }
    int n, p; uint32_t knot[12] = { 0 }; if (kind != 1) return 0;
    const int span = an_knots(ls, at, t, frame, &n, &p, knot + 4); u128 pt[4]; if (span < 0) return 0;
    for (int j = 0; j <= p; j++) pt[j] = an_turn40(ls, *at + 5u * (uint32_t)(span - p + j));
    *out = an_spline(time, p, knot + 4, pt); *at += 5u * (uint32_t)(n + 1); return 1;
}
/* 0C308: a whole animation at frame r3 + r4: r5 bones to r6 */
int an_sample(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t c = HR(9), anim = HW(c), n = HR(5); uint32_t out = HR(6), masks = nj_b(ls, c + 20) + HW(c + 12);
    if (HR(7) || (int32_t)n < 0) return 0;
    const u128 at = hk_div(spu_fa(spu_cuflt(F(HR(3)), 155), F(HR(4))), spu_csflt(F(HW(anim + 36) - 1), 155)), when = spu_fm(at, F(HW(anim + 12))), per = F(HW(anim + 56));
    int32_t block = (int32_t)spu_cflts(spu_fm(when, per), 173)._u32[0], last = (int32_t)HW(anim + 40) - 1;
    if (block < 0) block = 0;
    if (block > last) block = last;
    const u128 time = spu_fnms(spu_csflt(F((uint32_t)block), 155), F(HW(anim + 52)), when), frame = F(HW(anim + 60)), noplace = HQ(0x156A0), noscale = HQ(0x156C0);
    const uint32_t t = spu_cfltu(spu_fm(spu_fm(per, time), spu_csflt(F(HW(anim + 44) - 1), 155)), 173)._u32[0]; uint32_t a = masks + HW(anim + 48);
    for (uint32_t i = 0; i < n; i++, masks += 4, out += 48) {
        const uint32_t kinds = nj_b(ls, masks), mt = nj_b(ls, masks + 1), mr = nj_b(ls, masks + 2), ms = nj_b(ls, masks + 3); u128 v = HQ(out);
        if (!mt) v = noplace; else if (!an_vector(ls, &a, time, t, frame, mt, kinds & 3, noplace, &v)) return 0;
        HSQ(out, v); a = (a + 3) & ~3u;
        if (!an_rotation(ls, &a, time, t, frame, mr, kinds >> 2 & 15, &v)) return 0;
        HSQ(out + 16, v); a = (a + 3) & ~3u; v = HQ(out + 32);
        if (!ms) v = noscale; else if (!an_vector(ls, &a, time, t, frame, ms, kinds >> 6, noscale, &v)) return 0;
        HSQ(out + 32, v); a = (a + 3) & ~3u;
    }
    return 1;
}

/* --- blending --- */
/* 07A70: adds a layer { +0 bones, +4 last, +8 how many in the pose, +C weight, +10 weights, +14 which bones } to r4, its weights to r5 */
int an_add(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t m = HR(3), to = HR(4), sum = HR(5), which = HW(m + 20), last = HW(m + 4), from = HW(m), each = HW(m + 16);
    const int32_t many = (int32_t)HW(m + 8); const u128 all = F(HW(m + 12));
    if (!which || (int32_t)last < 0) return 0;
    for (uint32_t i = 0; i != last + 1; i++) {
        const int32_t b = an_h(ls, which + 2 * i); if (b < 0 || b >= many) continue;
        const u128 w = spu_fm(each ? spu_fm(spu_cuflt(F(nj_b(ls, each + i)), 155), F(0x3B808080u)) : ONE4, all);
        const uint32_t d = to + 48 * (uint32_t)b, s = from + 48 * i;
        HSQ(d, spu_fma(HQ(s), w, HQ(d))); HSQ(d + 32, spu_fma(HQ(s + 32), w, HQ(d + 32)));
        const u128 q = HQ(s + 16), o = HQ(d + 16);
        HSQ(d + 16, spu_fma(q, HGT(F(0), an_dot4(o, q)) ? spu_fs(F(0), w) : w, o));
        HSW(sum + 4 * (uint32_t)b, spu_fa(F(HW(sum + 4 * (uint32_t)b)), w)._u32[0]);
    }
    return 1;
}
/* 0DD48: r5 bones divided by their weights, turns made unit length */
int an_settle(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t at = HR(3), sum = HR(4), n = HR(5); if ((int32_t)n < 0) return 0;
    for (uint32_t i = 0; i < n; i++) { const u128 r = an_rec(F(HW(sum + 4 * i))); HSQ(at + 48 * i + 32, spu_fm(HQ(at + 48 * i + 32), r)); HSQ(at + 48 * i, spu_fm(HQ(at + 48 * i), r)); }
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t a = at + 48 * i + 16; const u128 q = HQ(a), dd = an_dot4(q, q);
        HSQ(a, i < (n & ~3u) ? spu_fm(q, HL(an_rsq(HL(dd, 0)), 0)) : an_unit(q, dd));
    }
    return 1;
}
/* 081C8 / 08340: bones seen from their parents to bones in the model; no parent: r5 */
int an_to_model(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t up = HR(4), root = HR(5), in = HR(6), out = HR(7);
    for (int32_t i = 0; i < (int32_t)HR(3); i++) { const int32_t p = an_h(ls, up + 2 * (uint32_t)i); an_mul(ls, out + 48 * (uint32_t)i, p == -1 ? root : out + 48 * (uint32_t)p, in + 48 * (uint32_t)i); }
    return 1;
}
/* 08630: and back */
int an_to_local(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t up = HR(4), root = HR(5), in = HR(6), out = HR(7); if (in == out) return 0;
    for (int32_t i = 0; i < (int32_t)HR(3); i++) {
        const int32_t b = an_h(ls, up + 2 * (uint32_t)i); const uint32_t p = b == -1 ? root : in + 48 * (uint32_t)b;
        const an_bone v = an_inverse(HQ(p), HQ(p + 16), HQ(p + 32)); an_by(ls, out + 48 * (uint32_t)i, &v, in + 48 * (uint32_t)i);
    }
    return 1;
}
/* 088C0: the same for a pose's bones that are marked (+1C, bit 0) */
int an_pose_local(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t o = HR(3); if (nj_b(ls, o + 41)) return 1;
    const uint32_t skel = HW(o); const int32_t n = (int32_t)HW(skel + 16);
    for (uint32_t i = 0; (int32_t)i < n; i++) {
        const uint32_t f = HW(o + 28) + 4 * i; if (!(HW(f) & 1)) continue;
        const uint32_t to = HW(o + 4) + 48 * i, model = HW(o + 16), in = model + 48 * i; const int32_t b = an_h(ls, an_parents(ls, skel) + 2 * i);
        if (b == -1) { const u128 t = HQ(in), q = HQ(in + 16), s = HQ(in + 32); HSQ(to, t); HSQ(to + 32, s); HSQ(to + 16, q); }
        else { const uint32_t p = model + 48 * (uint32_t)b; const an_bone v = an_inverse(HQ(p), HQ(p + 16), HQ(p + 32)); an_by(ls, to, &v, in); }
        HSW(f, HW(f) & ~1u);
    }
    ls[(o + 41) & 0x3FFFF] = 1; return 1;
}
/* 08350: bones that keep their length: their places from their parents' */
static void an_keep(uint8_t* ls, uint32_t skel, uint32_t in, uint32_t out) {
    const int32_t n = (int32_t)HW(skel + 16);
    for (uint32_t i = 0; (int32_t)i < n; i++) {
        if (!nj_b(ls, HW(HW(skel + 12) + 4 * i) + 4)) continue;
        const int32_t p = an_h(ls, an_parents(ls, skel) + 2 * i); const uint32_t up = out + 48 * (uint32_t)p;
        HSQ(out + 48 * i, p == -1 ? HQ(in + 48 * i) : spu_fa(an_turn(HQ(up + 16), HQ(in + 48 * i)), HQ(up)));
    }
}
int an_keep_length(spu_context* ctx) { an_keep(ctx->ls, HR(3), HR(4), HR(5)); return 1; }
NJ_I u128 an_apply(const uint8_t* ls, uint32_t bone, u128 v) { return spu_fa(an_turn(HQ(bone + 16), spu_fm(v, HQ(bone + 32))), HQ(bone)); }
int an_point(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); HSQ(to, an_apply(ls, HR(4), HQ(HR(5)))); return 1; }    /* 0E920 */

/* 0E4A0: a matrix's turn as a quaternion */
static u128 an_quat(const uint8_t* ls, uint32_t m) {
#define M(r, c) F(HW(m + 16 * (r) + 4 * (c)))
    const u128 a = M(0, 0), b = M(1, 1), c = M(2, 2), trace = spu_fa(spu_fa(a, b), c); u128 q;
    if (HGT(trace, F(0))) {
        const u128 s = hk_sqrt(spu_fa(trace, ONE4)), r = hk_div(HALF4, s);
        q._u32[0] = spu_fm(r, spu_fs(M(1, 2), M(2, 1)))._u32[0]; q._u32[1] = spu_fm(r, spu_fs(M(2, 0), M(0, 2)))._u32[0];
        q._u32[2] = spu_fm(r, spu_fs(M(0, 1), M(1, 0)))._u32[0]; q._u32[3] = spu_fm(s, HALF4)._u32[0]; return q;
    }
    static const uint8_t next[3] = { 1, 2, 0 }; int i = HGT(b, a) ? 1 : 0; if (HGT(c, i ? b : a)) i = 2;
    const int j = next[i], k = next[j];
    const u128 s = hk_sqrt(spu_fa(spu_fs(M(i, i), spu_fa(M(j, j), M(k, k))), ONE4)), r = hk_div(HALF4, s);
    q._u32[i] = spu_fm(s, HALF4)._u32[0]; q._u32[3] = spu_fm(r, spu_fs(M(j, k), M(k, j)))._u32[0];
    q._u32[j] = spu_fm(r, spu_fa(M(i, j), M(j, i)))._u32[0]; q._u32[k] = spu_fm(r, spu_fa(M(i, k), M(k, i)))._u32[0]; return q;
#undef M
}
int an_quaternion(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); HSQ(to, an_quat(ls, HR(4))); return 1; }

/* 0E4A8: from a to b by t along the arc */
NJ_I u128 an_sin(u128 x) {
    const u128 q = spu_fm(x, F(0x3F22F983u)), half = F((q._u32[0] & 0x80000000u) | 0x3F000000u), n = spu_cflts(spu_fa(q, half), 173), f = spu_csflt(n, 155);
    const u128 r = spu_fnms(f, F(0x33A22168u), spu_fnms(f, F(0x3FC90FD9u), x)), rr = spu_fm(r, r);
    u128 v = n._u32[0] & 1 ? spu_fma(spu_fma(spu_fma(rr, F(0xBAB24992u), F(0x3D2AA035u)), rr, F(0xBEFFFFDFu)), rr, ONE4)
                           : spu_fma(spu_fma(spu_fma(rr, F(0xB94C8C6Du), F(0x3C088342u)), rr, F(0xBE2AAAA1u)), spu_fm(rr, r), r);
    return n._u32[0] & 2 ? hk_neg(v) : v;
}
static u128 an_slerp(u128 a, u128 b, u128 t) {
    u128 c = an_dot4(a, b), sign = ONE4, o; t = HL(t, 0); c = HL(c, 0); if (HGT(F(0), c)) { c = hk_neg(c); sign = F(0xBF800000u); }
    if (!HGT(F(0x3F7FBE76u), c)) o = spu_fma(b, spu_fm(sign, t), spu_fm(a, spu_fs(ONE4, t)));
    else {
        u128 angle;
        if (HGT(ONE4, hk_abs(c))) {
            const u128 x = hk_abs(c), s = hk_sqrt(spu_fs(ONE4, x)), xx = spu_fm(x, x);
            const u128 lo = spu_fma(spu_fma(spu_fma(x, F(0xBD4D8392u), F(0x3DB63A9Eu)), x, F(0xBE5BBFCAu)), x, F(0x3FC90FDAu));
            const u128 hi = spu_fma(spu_fma(spu_fma(x, F(0xBAA57A2Cu), F(0x3BDA90C5u)), x, F(0xBC8BFC66u)), x, F(0x3CFD10F8u)), p = spu_fma(hi, spu_fm(xx, xx), lo);
            angle = c._u32[0] >> 31 ? spu_fnms(s, p, F(0x40490FDAu)) : spu_fm(s, p);
        } else angle = HGT(c, F(0)) ? F(0) : F(0x40490FDAu);
        const u128 part = spu_fm(angle, t), r = hk_div(ONE4, hk_sqrt(spu_fnms(c, c, ONE4)));
        o = spu_fma(b, spu_fm(sign, spu_fm(r, an_sin(part))), spu_fm(a, spu_fm(r, an_sin(spu_fs(angle, part)))));
    }
    return an_unit(o, an_dot4(o, o));
}
int an_between(spu_context* ctx) { uint8_t* const ls = ctx->ls; const uint32_t to = HR(3); HSQ(to, an_slerp(HQ(HR(4)), HQ(HR(5)), F(HR(6)))); return 1; }

/* --- the way from bone `from` up to bone `to`, topmost first: 08090. An array { data, how many, room } --- */
static int an_path(uint8_t* ls, uint32_t skel, int32_t to, int32_t from, uint32_t arr, uint32_t* found) {
    int16_t way[256]; int n = 0; int32_t b = from;
    while (b != to && b > 0) { if (n == 255) return 0; way[n++] = (int16_t)b; b = an_h(ls, an_parents(ls, skel) + 2 * (uint32_t)b); }
    way[n++] = (int16_t)to; *found = b >= 0 ? 1u << 24 : 0;
    const uint32_t data = HW(arr), have = HW(arr + 4);
    if ((int32_t)have < 0 || have + (uint32_t)n > (HW(arr + 8) & 0x3FFFFFFFu)) return 0;
    for (uint32_t i = have; i--; ) nj_sh(ls, data + 2 * (i + (uint32_t)n), nj_h(ls, data + 2 * i));
    for (int i = 0; i < n; i++) nj_sh(ls, data + 2 * (uint32_t)i, (uint16_t)way[n - 1 - i]);
    HSW(arr + 4, have + (uint32_t)n); return 1;
}
int an_way(spu_context* ctx) { uint32_t f; return an_path(ctx->ls, HR(3), (int16_t)HR(4), (int16_t)HR(5), HR(6), &f) ? hk_ret(ctx, f) : 0; }

/* 08E98: a pose of one skeleton (r4) made one of another (r6; its rest pose is r5) */
int an_map(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t m = HR(3), A = HR(4), rest = HR(5), out = HR(6), mode = HR(7), clock = HW(0x15740), skel = HW(m + 12), heap = HW(AN_HEAP);
    const u128 heapq = HQ(AN_HEAP);
    if (mode == 1 || HW(clock + 0x30) > HW(clock + 0x10)) return 0;
    for (uint32_t i = 0, e = HW(m + 16); (int32_t)i < (int32_t)HW(m + 20); i++, e += 64)
        an_mul(ls, out + 48 * (uint32_t)an_h(ls, e + 2), A + 48 * (uint32_t)an_h(ls, e), e + 16);
    const int32_t chains = (int32_t)HW(m + 32);
    for (int32_t c = 0; c < chains; c++) {
        const uint32_t e = HW(m + 28) + 112 * (uint32_t)c, endA = A + 48 * (uint32_t)an_h(ls, e + 2); const int32_t start = an_h(ls, e + 4), end = an_h(ls, e + 6);
        const uint32_t top = out + 48 * (uint32_t)start; int32_t way[256], n = 0, b = end;
        an_mul(ls, top, A + 48 * (uint32_t)an_h(ls, e), e + 16);
        { int32_t up[256]; while (b != start && b > 0) { if (n == 255) goto lifted; up[n++] = b; b = an_h(ls, an_parents(ls, skel) + 2 * (uint32_t)b); }
          up[n++] = start; if (n > end - start + 1) goto lifted;
          for (int i = 0; i < n; i++) nj_sh(ls, heap + 2 * (uint32_t)i, (uint16_t)(way[i] = up[n - 1 - i])); }
        u128 v = HQ(rest + 48 * (uint32_t)end);
        for (int k = n - 2; k > 0; k--) v = an_apply(ls, rest + 48 * (uint32_t)way[k], v);
        v = an_apply(ls, top, v);
        const u128 o = HQ(top), goal = spu_fa(HQ(endA), an_turn(HQ(endA + 16), HQ(e + 64))), d = spu_fs(v, o), g = spu_fs(goal, o);
        const u128 x = an_unit(d, hk_dot(d, d)), y = an_unit(g, hk_dot(g, g)), cosine = hk_dot(x, y); u128 q = hk_w(F(0), 0x3F800000u);
        if (!HGT(cosine, F(0x3F7FFF58u))) {
            if (HGT(F(0xBF7FBE76u), cosine)) goto lifted;
            const u128 w = hk_sqrt(spu_fm(spu_fa(HL(cosine, 0), ONE4), HALF4)); q = hk_w(spu_fm(hk_cross(x, y), hk_div(HALF4, w)), w._u32[0]);
        }
        HSQ(top + 16, an_qmul(q, HQ(top + 16)));
        for (int k = 1; k < n - 1; k++) an_mul(ls, out + 48 * (uint32_t)way[k], out + 48 * (uint32_t)way[k - 1], rest + 48 * (uint32_t)way[k]);
        HS1(AN_HEAP, heap);
    }
    if (nj_b(ls, m + 52)) for (uint32_t i = 0; (int32_t)i < (int32_t)HW(m + 44); i++) {
        const uint32_t b = (uint32_t)an_h(ls, HW(m + 40) + 2 * i), from = rest + 48 * b, to = out + 48 * b; const int32_t p = an_h(ls, an_parents(ls, skel) + 2 * b);
        if (p == -1) { HSQ(to, HQ(from)); HSQ(to + 32, HQ(from + 32)); HSQ(to + 16, HQ(from + 16)); } else an_mul(ls, to, out + 48 * (uint32_t)p, from);
    }
    if (mode == 2) an_keep(ls, skel, rest, out);
    return 1;
lifted: HSQ(AN_HEAP, heapq); return 0;                  /* what it wrote is written again */
}

/* 11548: the bones' places from their bodies (128 bytes each, matrix at +20): the ragdoll's pose */
static int an_from_bodies(uint8_t* ls, uint32_t o, uint32_t out) {
    const uint32_t skel = HW(o + 28); const int32_t n = (int32_t)HW(skel + 16);
    for (uint32_t i = 0; (int32_t)i < n; i++, out += 48) {
        const int32_t b = (int32_t)HW(HW(o + 16) + 4 * i); const uint32_t body = b < 0 ? 0 : HW(o + 8) + 128 * (uint32_t)b; if (!body) return 0;
        HSQ(out + 16, an_quat(ls, body + 32)); HSQ(out, HQ(body + 80));
        u128 s = ONE4; int32_t k = (int32_t)i; const uint32_t rest = HW(skel + 20);
        while (k != -1) { s = spu_fm(s, HQ(rest + 48 * (uint32_t)k + 32)); k = an_h(ls, an_parents(ls, skel) + 2 * (uint32_t)k); }
        HSQ(out + 32, s);
    }
    return 1;
}
int an_ragdoll(spu_context* ctx) { return an_from_bodies(ctx->ls, HR(3), HR(4)); }
int an_ragdoll_from(spu_context* ctx) {                  /* 11828: seen from r5 */
    uint8_t* const ls = ctx->ls; const uint32_t o = HR(3), out = HR(4), p = HR(5); if (!an_from_bodies(ls, o, out)) return 0;
    const an_bone v = an_inverse(HQ(p), HQ(p + 16), HQ(p + 32)); const int32_t n = (int32_t)HW(HW(o + 28) + 16);
    for (uint32_t i = 0; (int32_t)i < n; i++) an_by(ls, out + 48 * i, &v, out + 48 * i);
    return 1;
}

/* 11CE8: Havok's key-framing of a ragdoll: the bodies' speeds that take them to a pose within the time r3.
 * r4 { +0 where the pose is, +30 the pose, +34 last time's targets }, r5 { bones, bodies, parents, which settings },
 * r6 settings of 48 bytes, r7 how hard it is for each bone */
NJ_I u128 an_limit(u128 v, uint32_t most, u128* got) {
    const u128 mm = spu_fm(F(most), F(most)), dd = hk_dot(v, v); *got = dd;
    return HGT(dd, mm) ? spu_fm(v, HL(spu_fm(F(most), hk_div(ONE4, hk_sqrt(dd))), 0)) : v;
}
NJ_I u128 an_snap(uint8_t* ls, u128 way, u128 per, u128 have, uint32_t gain, uint32_t most, uint32_t reach, uint32_t tell, int more) {
    u128 v = spu_fm(spu_fms(way, per, have), F(gain)); const u128 mm = spu_fm(F(most), F(most)), dd = hk_dot(v, v);
    if (HGT(dd, mm)) {
        const u128 r = spu_fm(spu_fm(HL(per, 0), F(reach)), F(gain)), rr = spu_fm(r, r);
        v = HGT(rr, dd) ? spu_fm(v, HL(hk_sqrt(hk_div(mm, dd)), 0)) : spu_fm(v, HL(hk_div(spu_fm(r, F(most)), dd), 0));
    }
    if (tell) { u128 k = hk_div(dd, mm); if (more) k = spu_fa(F(HW(tell)), k); HSW(tell, k._u32[0]); }
    return v;
}
NJ_I u128 an_angle(u128 to, u128 from) {                 /* the turn between two, as a vector, the short way */
    const u128 h = spu_fma(to, HL(from, 3), spu_fnms(from, HL(to, 3), hk_cross(from, to))), v = spu_fa(h, h);
    return HGT(F(0), an_dot4(to, from)) ? spu_fs(F(0), v) : v;
}
int an_keyframe(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t root = HR(4), S = HR(5), set = HR(6), tell = HR(7), tmp = HW(AN_HEAP), pose = HW(root + 0x30), was = HW(root + 0x34);
    const int32_t n = (int32_t)HW(S); const u128 per = HL(hk_div(ONE4, F(HR(3))), 0), scale = HQ(0x156E0);
    const uint32_t bodies = HW(S + 4), up = HW(S + 8), use = HW(S + 12);
#define SET(i) (use ? set + 48 * HW(use + 4 * (i)) : set)
    for (uint32_t i = 0; (int32_t)i < n; i++) {          /* the targets: +0 the body's middle, +30 the bone */
        const uint32_t in = pose + 48 * i, t = tmp + 96 * i, body = bodies + 128 * i; const int32_t p = an_h(ls, up + 2 * i);
        an_mul(ls, t + 48, p > -1 ? tmp + 96 * (uint32_t)p + 48 : root, in);
        u128 q = HQ(t + 64), at = HQ(t + 48); const u128 w = F(HW(SET(i)));
        if (HGT(w, F(0)) && p > -1) {
            const uint32_t b = bodies + 128 * (uint32_t)p; const u128 bq = an_quat(ls, b + 32), to = spu_fa(HQ(b + 80), an_turn(bq, HQ(in)));
            q = an_slerp(q, an_qmul(bq, HQ(in + 16)), w); at = spu_fma(w, to, spu_fm(spu_fs(ONE4, w), at));
        }
        HSQ(t, spu_fa(at, an_turn(q, HQ(body + 16)))); HSQ(t + 16, q); HSQ(t + 32, scale);
    }
    for (uint32_t i = 0; (int32_t)i < n; i++) {
        const uint32_t t = tmp + 96 * i, s = was + 64 * i, body = bodies + 128 * i, k = SET(i), told = tell ? tell + 4 * i : 0; u128 dd;
#define K(o) F(HW(k + (o)))
        const u128 keep = spu_fs(ONE4, K(4)), place = HQ(t), old = HQ(s + 32), v = spu_fm(spu_fs(place, HQ(s)), per);
        HSQ(s, place); HSQ(s + 32, v);
        u128 a = spu_fma(spu_fs(v, old), K(8), spu_fm(HQ(body + 96), keep)); a = spu_fma(spu_fs(v, a), K(12), a);
        a = spu_fa(a, an_limit(spu_fm(spu_fms(spu_fs(place, HQ(body)), per, a), K(16)), HW(k + 20), &dd));
        const int snap = nj_key(HW(k + 28)) != 0;
        if (snap) a = spu_fa(a, an_snap(ls, spu_fs(spu_fa(an_turn(HQ(t + 64), HQ(body + 16)), HQ(t + 48)), HQ(body)), per, a, HW(k + 28), HW(k + 32), HW(k + 40), told, 0));
        HSQ(body + 96, a);
        const u128 bq = an_quat(ls, body + 32), q = HQ(t + 16), before = HQ(s + 16), oldw = HQ(s + 48), w = spu_fm(an_angle(q, before), per);
        HSQ(s + 16, q); HSQ(s + 48, w);
        a = spu_fma(spu_fs(w, oldw), K(8), spu_fm(HQ(body + 112), keep)); a = spu_fma(spu_fs(w, a), K(12), a);
        a = spu_fa(a, an_limit(spu_fm(spu_fms(an_angle(q, bq), per, a), K(16)), HW(k + 24), &dd));
        if (snap) a = spu_fa(a, an_snap(ls, an_angle(HQ(t + 64), bq), per, a, HW(k + 28), HW(k + 36), HW(k + 44), told, 1));
        HSQ(body + 112, a);
#undef K
    }
#undef SET
    return 1;
}
