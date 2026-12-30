/* The movie player's (Bink, spu_0000) hot functions, included by spu_nj_hk_impl.h: reading a block's
 * coefficients and the per-row lists from the bit stream, and the 8x8 transforms. */
#define HB(a) ls[(a) & 0x3FFFFu]
#define HSH(a, v) nj_sh(ls, a, (uint32_t)(v))

/* The bit stream: words, lowest bit first. In local store { bits left over, next word's address, how many bits
 * are left over (0..31) }; here up to 64 bits are held. */
typedef struct { uint64_t acc; uint32_t have, p, mask; const uint8_t* ls; } bk_bits;
NJ_I bk_bits bk_open(const uint8_t* ls, uint32_t st) { return (bk_bits){ nj_w(ls, st), nj_w(ls, st + 8), nj_w(ls, st + 4), 0x3FFFCu, ls }; }
NJ_I void bk_close(bk_bits b, uint8_t* ls, uint32_t st) {
    b.p -= 4 * (b.have >> 5); b.have &= 31;
    nj_sw(ls, st, (uint32_t)(b.acc & ((1ull << b.have) - 1))); nj_sw(ls, st + 4, b.p); nj_sw(ls, st + 8, b.have);
}
NJ_I void bk_fill(bk_bits* b) { if (b->have <= 32) { uint32_t w; memcpy(&w, b->ls + (b->p & b->mask), 4); b->acc |= (uint64_t)__builtin_bswap32(w) << b->have; b->have += 32; b->p += 4; } }
NJ_I uint32_t bk_get(bk_bits* b, uint32_t n) { bk_fill(b); const uint32_t v = (uint32_t)(b->acc & ((1ull << n) - 1)); b->acc >>= n; b->have -= n; return v; }
/* a number of n bits and, but for 0, its sign */
NJ_I int32_t bk_signed(bk_bits* b, uint32_t n) { const int32_t v = (int32_t)bk_get(b, n); return v && bk_get(b, 1) ? -v : v; }
/* would reading n more bits need a word past the stream's end? */
NJ_I int bk_over(const bk_bits* b, uint32_t n, uint32_t end) {
    return b->p >= end && n > (b->have & 31) && (int32_t)(b->p - 4 * (b->have >> 5)) >= (int32_t)end;
}

/* A block's coefficients, bit plane by bit plane, into a cleared block. The list holds places still to look at, as
 * place * 4 + kind: 0 sixteen places, 1 twelve of them, 2 four places, 3 one. */
static const uint8_t bk_scan[64] = { 0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15, 20, 21, 28, 29, 22, 23, 30, 31, 16, 17, 24, 25, 32, 33, 40, 41,
    34, 35, 42, 43, 48, 49, 56, 57, 50, 51, 58, 59, 18, 19, 26, 27, 36, 37, 44, 45, 38, 39, 46, 47, 52, 53, 60, 61, 54, 55, 62, 63 };
static bk_bits bk_read_coefs(bk_bits b, int16_t block[64]) {
    uint8_t list[256]; int start = 100, end = 106;
    list[100] = 16; list[101] = 96; list[102] = 176; list[103] = 7; list[104] = 11; list[105] = 15;
#define VALUE(c) do { int32_t v_; if (!bits) v_ = 1 - 2 * (int32_t)bk_get(&b, 1); \
        else { const uint32_t r_ = bk_get(&b, bits + 1); v_ = (int32_t)((r_ & (one - 1)) | one); if (r_ & one) v_ = -v_; } block[bk_scan[(c) & 63]] = (int16_t)v_; } while (0)
    for (int bits = (int)bk_get(&b, 4) - 1; bits >= 0; bits--) {
        const uint32_t one = 1u << bits; int at = start;
        while (at < end) {
            const uint32_t e = list[at]; if (!e) { at++; continue; }
            bk_fill(&b); const uint32_t go = b.acc & 1; b.acc >>= 1; b.have--; if (!go) { at++; continue; }
            uint32_t c = e >> 2;
            switch (e & 3) {
            case 1: list[at] = (uint8_t)(4 * c + 2); for (int i = 0; i < 3; i++) list[end++] = (uint8_t)(4 * (c += 4) + 2); break;
            case 3: VALUE(c); list[at++] = 0; break;
            default:
                if (e & 3) list[at++] = 0; else list[at] = (uint8_t)(4 * c + 17);
                for (int i = 0; i < 4; i++, c++) if (bk_get(&b, 1)) list[--start] = (uint8_t)(4 * c + 3); else VALUE(c);
            }
        }
    }
#undef VALUE
    return b;
}
/* 120A8: the same in local store */
int bk_coefs(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t to = HR(3) & 0x3FFFFu, st = HR(4); int16_t c[64] = { 0 };
    if (to & 15 || to > 0x3FF80u) return 0;
    bk_close(bk_read_coefs(bk_open(ls, st), c), ls, st);
    for (int i = 1; i < 64; i++) HSH(to + 2 * i, c[i]);
    return 1;
}

/* A list in the bundle r3 { +0 read from, +4 written to, +8 / +C bits of a first value and whether it has a sign,
 * +10 the 16 symbols, +20 bits looked at, +24 code table, +28 bits of a count, +2C largest count, +30 memory }: only
 * when all of it was used. r4 the bit stream, r5 its end. */
typedef struct { bk_bits b; uint32_t n, to; } bk_list;
NJ_I int bk_begin(uint8_t* ls, uint32_t bundle, uint32_t st, uint32_t shift, bk_list* l) {      /* -1: nothing to do; 0: an empty or a broken list */
    if (HW(bundle) != HW(bundle + 4)) return -1;
    l->b = bk_open(ls, st); l->to = HW(bundle + 0x30); l->n = bk_get(&l->b, HW(bundle + 0x28));
    return l->n && (int32_t)l->n <= (int32_t)(HW(bundle + 0x2C) >> shift);
}
NJ_I int bk_broken(uint8_t* ls, uint32_t bundle, uint32_t st, bk_list* l) { HSW(bundle, l->to + 4); HSW(bundle + 4, l->to); bk_close(l->b, ls, st); return 1; }
NJ_I void bk_fillb(uint8_t* ls, uint32_t to, uint32_t v, uint32_t n) { to &= 0x3FFFFu; memset(ls + to, (int)v, n < 0x40000u - to ? n : 0x40000u - to); }
#define CODE(v) do { bk_fill(&l.b); if (bk_over(&l.b, look, end)) return bk_broken(ls, bundle, st, &l); \
        const uint32_t k_ = HB(table + ((uint32_t)l.b.acc & mask)); l.b.acc >>= k_ >> 4; l.b.have -= k_ >> 4; v = HB(bundle + 16 + (k_ & 15)); } while (0)

/* 04B48: numbers with a sign */
int bk_numbers(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t bundle = HR(3), st = HR(4), end = HR(5); bk_list l;
    const int ok = bk_begin(ls, bundle, st, 0, &l); if (ok <= 0) return ok < 0 ? 1 : bk_broken(ls, bundle, st, &l);
    HSW(bundle, l.to); HSW(bundle + 4, l.to + l.n);
    if (bk_get(&l.b, 1)) bk_fillb(ls, l.to, (uint32_t)bk_signed(&l.b, 4), l.n);
    else {
        const uint32_t look = HW(bundle + 0x20), table = HW(bundle + 0x24), mask = 0xFFFFFFFFu >> (32 - look & 31);
        for (uint32_t i = 0; i < l.n; i++) { uint32_t v; CODE(v); if (v && bk_get(&l.b, 1)) v = 0u - v; HB(l.to + i) = (uint8_t)v; }
    }
    bk_close(l.b, ls, st); return 1;
}
/* 04FF8: kinds of block; 12 and up repeat the last one */
int bk_kinds(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t bundle = HR(3), st = HR(4), end = HR(5); bk_list l;
    const int ok = bk_begin(ls, bundle, st, 0, &l); if (ok <= 0) return ok < 0 ? 1 : bk_broken(ls, bundle, st, &l);
    HSW(bundle, l.to); HSW(bundle + 4, l.to + l.n);
    if (bk_get(&l.b, 1)) bk_fillb(ls, l.to, bk_get(&l.b, 4), l.n);
    else {
        const uint32_t look = HW(bundle + 0x20), table = HW(bundle + 0x24), mask = 0xFFFFFFFFu >> (32 - look & 31);
        uint32_t last = 0, to = l.to, left = l.n;
        while (left) {
            uint32_t v; CODE(v);
            if ((int8_t)v < 12) { HB(to) = (uint8_t)v; last = v; to++; left--; continue; }
            const uint32_t times = HB(0x19670 + v - 12); if (times > left) break;
            bk_fillb(ls, to, last, times); to += times; left -= times;
        }
    }
    bk_close(l.b, ls, st); return 1;
}
#undef CODE
/* 05A38: halfwords, each the one before plus a difference; eight differences share a size */
int bk_steps(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t bundle = HR(3), st = HR(4), end = HR(5); bk_list l;
    const int ok = bk_begin(ls, bundle, st, 1, &l); if (ok <= 0) return ok < 0 ? 1 : bk_broken(ls, bundle, st, &l);
    const uint32_t size = HW(bundle + 8);
    int32_t v = HW(bundle + 0xC) ? bk_signed(&l.b, size - 1) : (int32_t)bk_get(&l.b, size);
    HSH(l.to, v); HSW(bundle, l.to); HSW(bundle + 4, l.to + 2 * l.n);
    for (uint32_t to = l.to + 2, left = l.n - 1; left; ) {
        const uint32_t n = left > 8 ? 8 : left;
        bk_fill(&l.b); if (bk_over(&l.b, 4, end)) return bk_broken(ls, bundle, st, &l);
        const uint32_t wide = bk_get(&l.b, 4);
        for (uint32_t i = 0; i < n; i++, to += 2) { if (wide) v += bk_signed(&l.b, wide); HSH(to, v); }
        left -= n;
    }
    bk_close(l.b, ls, st); return 1;
}

/* The transform: columns, then rows, eight at a time. */
typedef int32_t bk_v __attribute__((vector_size(32))); typedef uint8_t bk_8 __attribute__((vector_size(8))); typedef uint8_t bk_64 __attribute__((vector_size(64)));
#define BK_PASS(s, d) do { \
        const bk_v a0 = s[0] + s[4], a1 = s[0] - s[4], a2 = s[2] + s[6], a3 = ((s[2] - s[6]) * 2896 >> 11) - a2, a4 = s[3] + s[5], a5 = s[5] - s[3], a6 = s[1] + s[7], a7 = s[1] - s[7]; \
        const bk_v b0 = a4 + a6, b1 = (a5 + a7) * 3784 >> 11, b2 = (a5 * -5352 >> 11) + b1 - b0, b3 = ((a6 - a4) * 2896 >> 11) - b2, b4 = (a7 * 2217 >> 11) - b1 + b3; \
        const bk_v e0 = a0 + a2, e1 = a1 + a3, e2 = a1 - a3, e3 = a0 - a2; \
        d[0] = e0 + b0; d[1] = e1 + b2; d[2] = e2 + b3; d[3] = e3 - b4; d[4] = e3 + b4; d[5] = e2 - b3; d[6] = e1 - b2; d[7] = e0 - b0; } while (0)
static void bk_transform(const int16_t* c, const uint8_t* table, uint8_t out[64]) {        /* out: rows of bytes */
    bk_v s[8], t[8], u[8]; int32_t q[8];
    for (int y = 0; y < 8; y++, c += 8) {
        memcpy(q, table + 32 * y, 32); for (int x = 0; x < 8; x++) q[x] = (int32_t)__builtin_bswap32((uint32_t)q[x]);
        s[y] = (bk_v){ c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7] } * (bk_v){ q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7] } >> 11;
    }
    BK_PASS(s, t);
#define SH(a, b, ...) __builtin_shufflevector(a, b, __VA_ARGS__)
    for (int i = 0; i < 4; i++) { u[2 * i] = SH(t[2 * i], t[2 * i + 1], 0, 8, 2, 10, 4, 12, 6, 14); u[2 * i + 1] = SH(t[2 * i], t[2 * i + 1], 1, 9, 3, 11, 5, 13, 7, 15); }
    for (int k = 0; k < 8; k += 4) for (int i = 0; i < 2; i++) { s[k + i] = SH(u[k + i], u[k + 2 + i], 0, 1, 8, 9, 4, 5, 12, 13); s[k + 2 + i] = SH(u[k + i], u[k + 2 + i], 2, 3, 10, 11, 6, 7, 14, 15); }
    for (int i = 0; i < 4; i++) { u[i] = SH(s[i], s[i + 4], 0, 1, 2, 3, 8, 9, 10, 11); u[i + 4] = SH(s[i], s[i + 4], 4, 5, 6, 7, 12, 13, 14, 15); }
    BK_PASS(u, t);
    bk_8 o[8]; for (int i = 0; i < 8; i++) o[i] = __builtin_convertvector((t[i] + 127) >> 8 & 255, bk_8);
    bk_64 m; memcpy(&m, o, 64);
    m = SH(m, m, 0, 8, 16, 24, 32, 40, 48, 56, 1, 9, 17, 25, 33, 41, 49, 57, 2, 10, 18, 26, 34, 42, 50, 58, 3, 11, 19, 27, 35, 43, 51, 59,
               4, 12, 20, 28, 36, 44, 52, 60, 5, 13, 21, 29, 37, 45, 53, 61, 6, 14, 22, 30, 38, 46, 54, 62, 7, 15, 23, 31, 39, 47, 55, 63);
    memcpy(out, &m, 64);
#undef SH
}
static void bk_transform_ls(const uint8_t* ls, uint32_t coefs, uint32_t table, uint8_t out[64]) {
    int16_t c[64]; memcpy(c, ls + coefs, 128); for (int i = 0; i < 64; i++) c[i] = (int16_t)__builtin_bswap16((uint16_t)c[i]);
    bk_transform(c, ls + table, out);
}
#define BK_FITS(a, n) ((a) + (n) <= 0x40000u)
/* 0FB60: r3 pixels, r4 their stride, r5 coefficients, r6 which table */
int bk_block(spu_context* ctx) {
    uint8_t* const ls = ctx->ls, o[64]; const uint32_t to = HR(3), by = HR(4), c = HR(5), q = 0x1A7C0 + (HR(6) << 8);
    if (c & 15 || !BK_FITS(c, 128) || !BK_FITS(q, 256) || by > 0x4000 || !BK_FITS(to, 8 * by + 16)) return 0;
    bk_transform_ls(ls, c, q, o); for (int y = 0; y < 8; y++) memcpy(ls + to + y * by, o + 8 * y, 8);
    return 1;
}
/* 0FB88: the same at twice the size */
int bk_block_twice(spu_context* ctx) {
    uint8_t* const ls = ctx->ls, o[64]; const uint32_t to = HR(3), by = HR(4), c = HR(5), q = 0x1A7C0 + (HR(6) << 8);
    if (c & 15 || to & 3 || by & 3 || !BK_FITS(c, 128) || !BK_FITS(q, 256) || by > 0x4000 || !BK_FITS(to, 16 * by + 16)) return 0;
    bk_transform_ls(ls, c, q, o);
    for (int y = 0; y < 8; y++) { uint8_t w[16]; for (int x = 0; x < 16; x++) w[x] = o[8 * y + x / 2]; memcpy(ls + to + 2 * y * by, w, 16); memcpy(ls + to + (2 * y + 1) * by, w, 16); }
    return 1;
}
/* 101F8: the same added to the pixels r7 (stride r8) */
int bk_block_add(spu_context* ctx) {
    uint8_t* const ls = ctx->ls, o[64]; const uint32_t to = HR(3), by = HR(4), c = HR(5), q = 0x197C0 + (HR(6) << 8), from = HR(7), step = HR(8);
    if (c & 15 || !BK_FITS(c, 128) || !BK_FITS(q, 256) || by > 0x4000 || step > 0x4000 || !BK_FITS(to, 8 * by + 16) || !BK_FITS(from, 8 * step + 16)) return 0;
    bk_transform_ls(ls, c, q, o);
    for (int y = 0; y < 8; y++) { bk_8 p, d; memcpy(&p, ls + from + y * step, 8); memcpy(&d, o + 8 * y, 8); p += d; memcpy(ls + to + y * by, &p, 8); }
    return 1;
}
/* 038C8: r5 halfwords r4 */
int bk_fill_h(spu_context* ctx) { uint8_t* const ls = ctx->ls; for (uint32_t i = 0; i < HR(5); i++) HSH(HR(3) + 2 * i, HR(4)); return 1; }

/* 0E700: a whole frame's pictures. Works from main memory to main memory; of the SPU's program only its tables are
 * used (quantisers, codes, patterns). Whatever does not look like the movies this was checked with is left to the
 * lifted code, which then does all of it again (nothing but the pictures has been written by then). */
typedef struct { uint32_t cur, end, dead, bits, size, cap, sign, look, table; uint8_t sym[16]; union { uint8_t b[16384]; int16_t h[8192]; } d; } bk_bundle;
enum { BK_KIND, BK_SUB, BK_COLOR, BK_PATTERN, BK_X, BK_Y, BK_INTRA, BK_INTER, BK_RUN, BK_BUNDLES };
typedef struct { bk_bundle of[BK_BUNDLES]; uint8_t high[16][16]; uint32_t hlook[16], htable[16], last; uint8_t* strip; uint32_t room; } bk_work;
static uint32_t bk_tree(const uint8_t* ls, bk_bits* b, uint8_t sym[16], uint32_t* look) {          /* 06498: a code and the order of its 16 symbols */
    const uint32_t n = bk_get(b, 4); *look = HB(0x19660 + n);
    if (!n) for (int i = 0; i < 16; i++) sym[i] = (uint8_t)i;
    else if (bk_get(b, 1)) {
        uint32_t len = bk_get(b, 3), had = 0; for (uint32_t i = 0; i <= len; i++) { sym[i] = (uint8_t)bk_get(b, 4); had |= 1u << sym[i]; }
        for (int i = 0; i < 16 && len < 15; i++) if (!(had >> i & 1)) sym[++len] = (uint8_t)i;
    } else {
        uint8_t a[2][16]; const uint32_t len = bk_get(b, 2); int in = 0; for (int i = 0; i < 16; i++) a[0][i] = (uint8_t)i;
        for (uint32_t i = 0; i <= len; i++, in ^= 1) {
            const uint32_t size = 1u << i; const uint8_t* from = a[in]; uint8_t* to = a[in ^ 1];
            for (uint32_t t = 0; t < 16; t += 2 * size, from += 2 * size) {
                uint32_t x = 0, y = 0; while (x < size && y < size) *to++ = bk_get(b, 1) ? from[size + y++] : from[x++];
                while (x < size) *to++ = from[x++];
                while (y < size) *to++ = from[size + y++];
            }
        }
        memcpy(sym, a[in], 16);
    }
    return HW(0x19240 + 4 * n) + 0x19280;
}
NJ_I uint32_t bk_code(const uint8_t* ls, bk_bits* b, const uint8_t* sym, uint32_t look, uint32_t table) {
    bk_fill(b); const uint32_t k = HB(table + ((uint32_t)b->acc & ((1u << look) - 1))); b->acc >>= k >> 4; b->have -= k >> 4; return sym[k & 15];
}
/* the start of a list: its length, or 0 when nothing is to be read (-1: broken) */
static int bk_count(bk_bundle* u, bk_bits* b, uint32_t shift) {
    if (u->dead || u->cur != u->end) return 0;
    const uint32_t n = bk_get(b, u->bits); if (!n) { u->dead = 1; return 0; }
    if (n > u->cap >> shift) return -1;
    u->cur = 0; u->end = n; return (int)n;
}
static int bk_lists(const uint8_t* ls, bk_work* k, bk_bits* b) {             /* what a row of blocks begins with */
    int n; uint32_t v;
    for (int i = BK_KIND; i <= BK_SUB; i++) {
        bk_bundle* const u = &k->of[i]; if ((n = bk_count(u, b, 0)) < 0) return 0; if (!n) continue;
        if (bk_get(b, 1)) { memset(u->d.b, (int)bk_get(b, 4), (size_t)n); continue; }
        uint32_t last = 0;
        for (int at = 0; at < n; ) {
            v = bk_code(ls, b, u->sym, u->look, u->table); if (v < 12) { u->d.b[at++] = (uint8_t)(last = v); continue; }
            const int times = HB(0x19670 + v - 12); if (times > n - at) return 0;
            memset(u->d.b + at, (int)last, (size_t)times); at += times;
        }
    }
    { bk_bundle* const u = &k->of[BK_COLOR]; if ((n = bk_count(u, b, 0)) < 0) return 0;
      if (n) {
          const int same = (int)bk_get(b, 1); uint32_t h = k->last;
          for (int i = 0; i < (same ? 1 : n); i++) { h = bk_code(ls, b, k->high[h], k->hlook[h], k->htable[h]); u->d.b[i] = (uint8_t)(h << 4 | bk_code(ls, b, u->sym, u->look, u->table)); }
          if (same) memset(u->d.b, u->d.b[0], (size_t)n);
          k->last = h;
      } }
    { bk_bundle* const u = &k->of[BK_PATTERN]; if ((n = bk_count(u, b, 0)) < 0) return 0;
      for (int i = 0; i < n; i++) { v = bk_code(ls, b, u->sym, u->look, u->table); u->d.b[i] = (uint8_t)(v | bk_code(ls, b, u->sym, u->look, u->table) << 4); } }
    for (int i = BK_X; i <= BK_Y; i++) {
        bk_bundle* const u = &k->of[i]; if ((n = bk_count(u, b, 0)) < 0) return 0; if (!n) continue;
        if (bk_get(b, 1)) { memset(u->d.b, bk_signed(b, 4), (size_t)n); continue; }
        for (int j = 0; j < n; j++) { v = bk_code(ls, b, u->sym, u->look, u->table); if (v && bk_get(b, 1)) v = 0u - v; u->d.b[j] = (uint8_t)v; }
    }
    for (int i = BK_INTRA; i <= BK_INTER; i++) {
        bk_bundle* const u = &k->of[i]; if ((n = bk_count(u, b, 1)) < 0) return 0; if (!n) continue;
        int32_t s = u->sign ? bk_signed(b, u->size - 1) : (int32_t)bk_get(b, u->size); u->d.h[0] = (int16_t)s;
        for (int j = 1; j < n; ) {
            const uint32_t wide = bk_get(b, 4);
            for (int e = n - j > 8 ? 8 : n - j; e; e--) { if (wide) s += bk_signed(b, wide); u->d.h[j++] = (int16_t)s; }
        }
    }
    { bk_bundle* const u = &k->of[BK_RUN]; if ((n = bk_count(u, b, 0)) < 0) return 0;
      if (n) { if (bk_get(b, 1)) memset(u->d.b, (int)bk_get(b, 4), (size_t)n); else for (int i = 0; i < n; i++) u->d.b[i] = (uint8_t)bk_code(ls, b, u->sym, u->look, u->table); } }
    return 1;
}
NJ_I void bk_twice(uint8_t* to, uint32_t pitch, const uint8_t o[64]) {
    typedef uint8_t v16 __attribute__((vector_size(16)));
    for (int y = 0; y < 8; y++, to += 2 * pitch) { bk_8 a; memcpy(&a, o + 8 * y, 8); const v16 w = __builtin_shufflevector(a, a, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7); memcpy(to, &w, 16); memcpy(to + pitch, &w, 16); }
}
static void bk_put(spu_context* ctx, uint32_t ea, uint8_t* from, uint32_t size) {
    extern void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
    hk_put_seen(ea, size);
    for (uint32_t at = 0; at < size; at += 0x4000) { const uint32_t n = size - at < 0x4000 ? size - at : 0x4000; if (g_film_n) rsx_film_put(ea + at, n); mfc_put_coherent(ctx, ea + at, from + at, vm_base + ea + at, n); if (g_spu_put_hook) g_spu_put_hook(ea + at, n); }
}
#define BK_NO() do { static volatile long t_; if (__atomic_add_fetch(&t_, 1, __ATOMIC_RELAXED) == 1) fprintf(stderr, "[bink] left to the lifted code at line %d\n", __LINE__); return 0; } while (0)
static int bk_plane(spu_context* ctx, bk_work* k, bk_bits* bits, uint32_t limit, uint32_t out, uint32_t ref, uint32_t w, uint32_t h, uint32_t pitch, int first, uint32_t* skipped) {
    static const struct { uint8_t half, size, times, sign; } is[BK_BUNDLES] = { { 0, 4, 1 }, { 1, 4, 1 }, { 0, 8, 64 }, { 0, 8, 8 }, { 0, 5, 1, 1 }, { 0, 5, 1, 1 }, { 0, 11, 1 }, { 0, 11, 1, 1 }, { 0, 4, 48 } };
    const uint8_t* const ls = ctx->ls; bk_bits b = *bits;
    if (!w || !h || (w | h | pitch) & 7 || w > pitch || w > 1920 || h > 1200 || pitch > 4096 || out & 15 || pitch & 15 || out < 0x10000u || out + (uint64_t)h * pitch > 0xC0000000u || ref < 0x10000u || ref + (uint64_t)h * pitch > 0xC0000000u
        || (out < ref + h * pitch && ref < out + h * pitch)) BK_NO();
    if (k->room < 16 * pitch) { free(k->strip); if (!(k->strip = (uint8_t*)calloc(1, 16 * pitch + 64))) { k->room = 0; BK_NO(); } k->room = 16 * pitch; }
    for (int i = 0; i < BK_BUNDLES; i++) {
        bk_bundle* const u = &k->of[i]; const uint32_t n = (w >> is[i].half >> 3) * is[i].times + 512, big = is[i].size > 8 ? is[i].size : 8;
        u->cur = u->end = u->dead = 0; u->bits = 32 - (uint32_t)__builtin_clz(n - 1); u->size = is[i].size; u->sign = is[i].sign; u->cap = ((big * 512 >> 3) + (big * n >> 3) + 15) & ~15u;
        if (u->cap > 16384) u->cap = 16384;
    }
    k->last = 0;
#define TREE(i) k->of[i].table = bk_tree(ls, &b, k->of[i].sym, &k->of[i].look)
    TREE(BK_KIND); TREE(BK_SUB); for (int i = 0; i < 16; i++) k->htable[i] = bk_tree(ls, &b, k->high[i], &k->hlook[i]);
    TREE(BK_COLOR); TREE(BK_PATTERN); TREE(BK_X); TREE(BK_Y); TREE(BK_RUN);
#undef TREE
    bk_bundle *const kind = &k->of[BK_KIND], *const sub = &k->of[BK_SUB], *const color = &k->of[BK_COLOR], *const pat = &k->of[BK_PATTERN], *const mx = &k->of[BK_X], *const my = &k->of[BK_Y], *const run = &k->of[BK_RUN];
    const uint32_t last = ref + h * pitch; uint32_t skips = 0;
#define TAKE(u, n) ({ bk_bundle* const u_ = (u); const uint32_t c_ = u_->cur; if (c_ + (n) > u_->end) BK_NO(); u_->cur = c_ + (n); c_; })
#define COEFS(l, tab) do { int16_t c_[64] __attribute__((aligned(32))) = { 0 }; const uint32_t i_ = TAKE(&k->of[l], 1); c_[0] = k->of[l].d.h[i_]; b = bk_read_coefs(b, c_); \
        bk_transform(c_, ls + (tab) + (bk_get(&b, 4) << 8), o); } while (0)
    for (uint32_t y = 0; y < h; y += 8) {
        if (!bk_lists(ls, k, &b) || b.p > limit) BK_NO();
        uint8_t* const row = k->strip + (y & 8) * pitch;
        for (uint32_t x = 0; x < w; x += 8) {
            uint8_t o[64], *const to = row + x; const uint32_t here = ref + y * pitch + x, t = kind->d.b[TAKE(kind, 1)];
            switch (t) {
            case 0: if (first) BK_NO(); skips++; for (int i = 0; i < 8; i++) memcpy(to + i * pitch, vm_base + here + i * pitch, 8); break;
            case 1: {
                if (w - x < 16) BK_NO();
                x += 8; if (y & 8 || sub->cur >= sub->end) break;
                const uint32_t s = sub->d.b[sub->cur++]; if (s - 3 > 6) break;
                if (h - y < 16) BK_NO();
                switch (s) {
                case 3: {
                    const uint32_t way = 0x1B820 + (bk_get(&b, 4) << 6); uint32_t i = 0;
                    do {
                        const uint32_t n = run->d.b[TAKE(run, 1)] + 1; if (i + n > 64) BK_NO();
                        if (bk_get(&b, 1)) { const uint8_t c = color->d.b[TAKE(color, 1)]; for (uint32_t e = i + n; i < e; i++) o[HB(way + i) & 63] = c; }
                        else { const uint32_t c = TAKE(color, n); for (uint32_t j = 0; j < n; j++, i++) o[HB(way + i) & 63] = color->d.b[c + j]; }
                    } while (i < 63);
                    if (i == 63) o[HB(way + 63) & 63] = color->d.b[TAKE(color, 1)];
                } break;
                case 5: COEFS(BK_INTRA, 0x1A7C0); break;
                case 6: memset(o, color->d.b[TAKE(color, 1)], 64); break;
                case 8: { const uint32_t c = TAKE(color, 2), p = TAKE(pat, 8); for (int i = 0; i < 64; i++) o[i] = color->d.b[c + (pat->d.b[p + i / 8] >> (i & 7) & 1)]; } break;
                case 9: memcpy(o, color->d.b + TAKE(color, 64), 64); break;
                default: BK_NO();                               /* 4, 7: none seen */
                }
                bk_twice(to, pitch, o);
            } break;
            case 2: case 7: {
                const uint32_t i = TAKE(my, 1); if (i != TAKE(mx, 1)) BK_NO();
                if (first) break;
                const uint32_t from = here + (uint32_t)((int8_t)my->d.b[i] * (int32_t)pitch) + (uint32_t)(int32_t)(int8_t)mx->d.b[i];
                if (from < ref || from + 7 * pitch + 8 > last) BK_NO();
                if (t == 2) { for (int j = 0; j < 8; j++) memcpy(to + j * pitch, vm_base + from + j * pitch, 8); break; }
                COEFS(BK_INTER, 0x197C0);
                for (int j = 0; j < 8; j++) { bk_8 p, d; memcpy(&p, vm_base + from + j * pitch, 8); memcpy(&d, o + 8 * j, 8); p += d; memcpy(to + j * pitch, &p, 8); }
            } break;
            case 5: COEFS(BK_INTRA, 0x1A7C0); for (int j = 0; j < 8; j++) memcpy(to + j * pitch, o + 8 * j, 8); break;
            case 6: { const uint8_t c = color->d.b[TAKE(color, 1)]; for (int j = 0; j < 8; j++) memset(to + j * pitch, c, 8); } break;
            case 8: {
                const uint32_t c = TAKE(color, 2), p = TAKE(pat, 8); const uint64_t one = 0x0101010101010101ull, c0 = color->d.b[c] * one, c1 = color->d.b[c + 1] * one;
                for (int j = 0; j < 8; j++) { uint64_t m = pat->d.b[p + j] * one & 0x8040201008040201ull; m = ((m + 0x7F7F7F7F7F7F7F7Full | m) >> 7 & one) * 255; m = (c0 & ~m) | (c1 & m); memcpy(to + j * pitch, &m, 8); }
            } break;
            case 9: { const uint32_t c = TAKE(color, 64); for (int j = 0; j < 8; j++) memcpy(to + j * pitch, color->d.b + c + 8 * j, 8); } break;
            default: BK_NO();                                   /* 3 a run, 4 a residue: none seen */
            }
        }
        if (y & 8) bk_put(ctx, out + (y - 8) * pitch, k->strip, 16 * pitch); else if (y + 8 >= h) bk_put(ctx, out + y * pitch, k->strip, 8 * pitch);
    }
#undef COEFS
#undef TAKE
    b.p -= 4 * (b.have >> 5); b.have = 0; b.acc = 0; *bits = b; *skipped = skips; return 1;     /* the rest of the last word is not used */
}
int bk_frame(spu_context* ctx) {
    static SPU_THREAD_LOCAL bk_work* k; uint8_t* const ls = ctx->ls; const uint32_t f = HR(3), at = HR(6), ring = HR(8), flags = HR(10); const int first = HR(7) != 0;
    if (HR(4) || HR(11) & 0x100000u || flags & 0x8200u) BK_NO();
    if (!k && !(k = (bk_work*)calloc(1, sizeof *k))) return 0;
    const uint32_t now = HW(f + 0x14); if (now > 1) BK_NO();
    const uint32_t old = f + 48 * now, neu = HW(f + 48 * (now ^ 1) + 0x1C) ? f + 48 * (now ^ 1) : old, w = HW(f + 4), h = HW(f + 8), w2 = HW(f + 12), h2 = HW(f + 16), blocks = w * h >> 6, limit = HW(ring + 4) + 8;
    uint32_t p = at - HW(ring + 0x14) + HW(ring + 0x10), least = 0xFFFFFFFFu, n; if (!blocks || p & 3 || p < 0x10000u || p > limit) BK_NO();
    uint32_t len; memcpy(&len, vm_base + p, 4); len = __builtin_bswap32(len);
    bk_bits b = { 0, 0, p + 4, ~3u, vm_base };
    if (!bk_plane(ctx, k, &b, limit, HW(neu + 0x1C), HW(old + 0x1C), w, h, HW(old + 0x20), first, &n)) return 0;
    if (n < least) least = n;
    if (!(flags & 0x20000u)) {
        b = (bk_bits){ 0, 0, p + len, ~3u, vm_base }; if (b.p & 3) BK_NO();
        if (!bk_plane(ctx, k, &b, limit, HW(neu + 0x28), HW(old + 0x28), w2, h2, HW(old + 0x2C), first, &n)) return 0;
        if (4 * n < least) least = 4 * n;
        if (!bk_plane(ctx, k, &b, limit, HW(neu + 0x34), HW(old + 0x34), w2, h2, HW(old + 0x38), first, &n)) return 0;
        if (4 * n < least) least = 4 * n;
    }
    return hk_ret(ctx, (blocks - least) * 100 / blocks);
}

/* --- the movie's sound: a block of samples from the bit stream (13CA8) --- */
/* out[k] = sum over j of x[j] cos(pi j (2k + 1) / 2n), n a power of two: as a complex transform of n / 2 */
NJ_I float bk_f(const uint8_t* ls, uint32_t a) { const uint32_t w = nj_w(ls, a); float f; memcpy(&f, &w, 4); return f; }
typedef struct { uint32_t n; double c[4097], s[4097], re[2048], im[2048]; uint16_t rev[2048]; } bk_wave;
static void bk_cosines(bk_wave* w, uint32_t n, const float* x, float* out) {
    const uint32_t h = n / 2;                                                     /* c, s: the circle in 4n steps, its first half */
    if (w->n != n) {
        w->n = n; for (uint32_t i = 0; i <= 2 * n; i++) { const double a = 3.14159265358979323846 * i / (2.0 * n); w->c[i] = cos(a); w->s[i] = sin(a); }
        for (uint32_t i = 0, r = 0; i < h; i++) { w->rev[i] = (uint16_t)r; uint32_t b = h >> 1; while (b && r & b) { r ^= b; b >>= 1; } r |= b; }
    }
    for (uint32_t j = 0; j < h; j++) {
        /* x made into the spectrum of a real signal, its two halves folded into one of n / 2 */
        const uint32_t k = j + h; const double a = x[j], b = j ? x[n - j] : 0, c = x[k], d = x[n - k], sc = j ? 0.5 : 1;
        const double ar = sc * (a * w->c[j] + b * w->s[j]), ai = sc * (a * w->s[j] - b * w->c[j]), cr = 0.5 * (c * w->c[k] + d * w->s[k]), ci = 0.5 * (c * w->s[k] - d * w->c[k]);
        const double er = ar + cr, ei = ai + ci, dr = ar - cr, di = ai - ci, tr = w->c[4 * j], ti = w->s[4 * j];
        const uint32_t to = w->rev[j]; w->re[to] = er - (dr * ti + di * tr); w->im[to] = ei + (dr * tr - di * ti);
    }
    for (uint32_t m = 1; m < h; m *= 2) for (uint32_t g = 0; g < m; g++) {
        const uint32_t t = g * (2 * n / m); const double c = w->c[t], s = w->s[t];
        for (uint32_t i = g; i < h; i += 2 * m) {
            const double r = w->re[i + m] * c - w->im[i + m] * s, q = w->re[i + m] * s + w->im[i + m] * c;
            w->re[i + m] = w->re[i] - r; w->im[i + m] = w->im[i] - q; w->re[i] += r; w->im[i] += q;
        }
    }
    for (uint32_t i = 0; i < h; i++) { const uint32_t e = 2 * i, o = e + 1; out[e < h ? 2 * e : 2 * n - 1 - 2 * e] = (float)w->re[i]; out[o < h ? 2 * o : 2 * n - 1 - 2 * o] = (float)w->im[i]; }
}
NJ_I int16_t bk_sample(float v, float scale) { double t = (double)v * scale * 65536.0; t = t > 2147483647.0 ? 2147483647.0 : t < -2147483648.0 ? -2147483648.0 : t; return (int16_t)((int32_t)t >> 16); }
/* state: size of a block in samples, scale, bytes in it, bytes blended with the block before it, channels, "first block",
 * bands, output, that block's end, ..; +40 bit 0: cosines (the other kind was never seen); +48 where each band ends */
int bk_sound(spu_context* ctx) {
    typedef struct { bk_wave w; float x[4096], y[2][4096]; } work; static SPU_THREAD_LOCAL work* k; uint8_t* const ls = ctx->ls;
    const uint32_t S = HR(3), from = HR(6), end = HR(8), n = HW(S), bytes = HW(S + 8), blend = HW(S + 12), channels = HW(S + 16), bands = HW(S + 24), out = HW(S + 28), last = HW(S + 32);
    if (!(HW(S + 64) & 1) || end <= from || from & 3 || !channels || channels > 2 || n < 16 || n > 4096 || n & (n - 1) || !bands || bands > 27 || !HW(S + 72) || bytes != 2 * n * channels || blend > bytes || out & 15 || last & 1) BK_NO();
    if (!k && !(k = (work*)calloc(1, sizeof *k))) return 0;
    bk_bits b = { 0, 0, from, 0x3FFFC, ls }; bk_get(&b, 2);
#define MORE(c) do { if (bk_over(&b, (c), end)) BK_NO(); } while (0)
    for (uint32_t ch = 0; ch < channels; ch++) {
        float q[28], *const x = k->x, now = 0; uint32_t band = 0, at = 2;
        for (int i = 0; i < 2; i++) {
            MORE(29); const uint32_t v = bk_get(&b, 29); const float f = (float)((v >> 5) & 0x7FFFFF) * bk_f(ls, 0x19130 + 4 * (v & 31)); x[i] = v & 0x10000000u ? -f : f;
        }
        for (uint32_t i = 0; i < bands; i++) { MORE(8); const uint32_t v = bk_get(&b, 8); q[i] = bk_f(ls, 0x18FB0 + 4 * (v < 95 ? v : 95)); }
        while (at < n) {
            MORE(1); uint32_t to = at + 8; if (bk_get(&b, 1)) { MORE(4); to = at + 8 * (uint32_t)HB(0x19190 + bk_get(&b, 4)); }
            MORE(4); const uint32_t width = bk_get(&b, 4); if (to > n) to = n;
            if (!width) {
                memset(x + at, 0, 4 * (to - at)); at = to;
                while (band < bands && 2 * HW(S + 72 + 4 * band) < to) now = q[band++];
            } else for (; at < to; at++) {
                if (band < bands && 2 * HW(S + 72 + 4 * band) == at) now = q[band++];
                MORE(width); const uint32_t v = bk_get(&b, width);
                if (v) { MORE(1); x[at] = (bk_get(&b, 1) ? -now : now) * (float)v; } else x[at] = 0;
            }
        }
        bk_cosines(&k->w, n, x, k->y[ch]);
    }
#undef MORE
    const float scale = bk_f(ls, S + 4); const uint32_t used = b.p - 4 * (b.have >> 5) - from;
    for (uint32_t i = 0; i < n; i++) for (uint32_t ch = 0; ch < channels; ch++) HSH(out + 2 * (i * channels + ch), bk_sample(k->y[ch][i], scale));
    if (HW(S + 20)) HSW(S + 20, 0);
    else for (uint32_t i = 0, c = blend >> 1; i < c; i++)
        HSH(out + 2 * i, (uint32_t)((int32_t)(int16_t)nj_h(ls, out + 2 * i) * (int32_t)i + (int32_t)(int16_t)nj_h(ls, last + 2 * i) * (int32_t)(c - i)) / c);
    memcpy(ls + last, ls + out + bytes - blend, blend); hk_near(out, bytes); hk_near(last, blend); hk_scratch(HW(S + 36) + 8, 64);
    if (HR(5)) HSW(HR(5), bytes - blend);
    if (HR(4)) HSW(HR(4), out);
    if (HR(7)) HSW(HR(7), from + used);
    return hk_ret(ctx, blend ? bytes - blend : 0x1FFFFFFF);
}
