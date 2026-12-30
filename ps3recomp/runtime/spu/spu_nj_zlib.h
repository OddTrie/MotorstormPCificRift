/* The decompressor (Edge Zlib, spu_0002), included by spu_nj_hk_impl.h: a whole block (037A0), the copies
 * from and to main memory, and the task around them. */
/* Codes of up to 15 bits, lowest bit first: ones of up to 10 bits come straight from the table (symbol * 16 + bits),
 * longer ones are found by their place among the codes of the same length. */
typedef struct { uint16_t fast[1024], count[16], sym[288]; } zl_codes;
static int zl_make(zl_codes* t, const uint8_t* len, uint32_t n) {
    uint32_t at[16], code = 0, next[16]; int32_t left = 1;
    memset(t->fast, 0, sizeof t->fast); memset(t->count, 0, sizeof t->count);
    for (uint32_t i = 0; i < n; i++) t->count[len[i]]++;
    t->count[0] = 0; at[0] = at[1] = 0; next[0] = 0;
    for (int i = 1; i < 16; i++) { left = 2 * left - t->count[i]; if (left < 0) return 0; if (i > 1) at[i] = at[i - 1] + t->count[i - 1]; next[i] = code = (code + t->count[i - 1]) << 1; }
    for (uint32_t i = 0; i < n; i++) if (len[i]) {
        const uint32_t l = len[i], c = next[l]++; t->sym[at[l]++] = (uint16_t)i;
        if (l <= 10) { uint32_t r = 0; for (uint32_t b = 0; b < l; b++) r |= (c >> b & 1) << (l - 1 - b); for (; r < 1024; r += 1u << l) t->fast[r] = (uint16_t)(i << 4 | l); }
    }
    return left == 0 || n && t->count[1] == 1 && left == 0x4000;        /* complete, or a single code of one bit */
}
typedef struct { uint64_t acc; uint32_t have; const uint8_t *p, *end; } zl_bits;
NJ_I void zl_fill(zl_bits* b) {
    if (b->end - b->p >= 8) { uint64_t w; memcpy(&w, b->p, 8); b->acc |= w << b->have; b->p += (63 - b->have) >> 3; b->have |= 56; }
    else while (b->have <= 56 && b->p < b->end) { b->acc |= (uint64_t)*b->p++ << b->have; b->have += 8; }
}
NJ_I void zl_drop(zl_bits* b, uint32_t n) { b->acc >>= n; b->have -= n; }
NJ_I uint32_t zl_get(zl_bits* b, uint32_t n) { const uint32_t v = (uint32_t)b->acc & ((1u << n) - 1); zl_drop(b, n); return v; }
/* < 0: no such code */
NJ_I int32_t zl_symbol(zl_bits* b, const zl_codes* t) {
    const uint32_t f = t->fast[b->acc & 1023]; if (f) { zl_drop(b, f & 15); return (int32_t)(f >> 4); }
    int32_t code = 0, first = 0, at = 0;
    for (uint32_t l = 1; l < 16; l++) {
        code |= (int32_t)(b->acc >> (l - 1) & 1); const int32_t c = t->count[l];
        if (code - c < first) { zl_drop(b, l); return t->sym[at + code - first]; }
        at += c; first = (first + c) << 1; code <<= 1;
    }
    return -1;
}
/* 1: the whole output is there, and the data ended just then */
static int zl_inflate(uint8_t* out, uint32_t size, const uint8_t* in, uint32_t n) {
    static const uint16_t len_from[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 },
        far_from[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const uint8_t len_bits[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 },
        order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    zl_codes lit, dst; zl_bits b = { 0, 0, in, in + n }; uint8_t *o = out, *const end = out + size; uint32_t last;
#define SHORT() (b.have > 64)                                   /* read past the data's end (the count went below 0) */
    do {
        zl_fill(&b); last = zl_get(&b, 1); const uint32_t kind = zl_get(&b, 2); if (SHORT() || kind == 3) return 0;
        uint8_t len[320];
        if (kind == 0) {
            zl_drop(&b, b.have & 7); zl_fill(&b); const uint32_t c = zl_get(&b, 16), k = zl_get(&b, 16); if (SHORT() || (c ^ k) != 0xFFFF) return 0;
            b.p -= b.have >> 3; b.acc = 0; b.have = 0; if (c > (uint32_t)(b.end - b.p) || c > (uint32_t)(end - o)) return 0;
            memcpy(o, b.p, c); o += c; b.p += c; continue;
        }
        if (kind == 1) { memset(len, 8, 144); memset(len + 144, 9, 112); memset(len + 256, 7, 24); memset(len + 280, 8, 8); zl_make(&lit, len, 288); memset(len, 5, 32); zl_make(&dst, len, 32); }
        else {
            const uint32_t nl = zl_get(&b, 5) + 257, nd = zl_get(&b, 5) + 1, nc = zl_get(&b, 4) + 4; if (SHORT() || nl > 286 || nd > 30) return 0;
            uint8_t cl[19] = { 0 }; for (uint32_t i = 0; i < nc; i++) { zl_fill(&b); cl[order[i]] = (uint8_t)zl_get(&b, 3); }
            if (SHORT() || !zl_make(&lit, cl, 19)) return 0;
            for (uint32_t i = 0; i < nl + nd;) {
                zl_fill(&b); const int32_t s = zl_symbol(&b, &lit); if (s < 0) return 0;
                if (s < 16) { len[i++] = (uint8_t)s; continue; }
                uint8_t v = 0; uint32_t c; if (s == 16) { if (!i) return 0; v = len[i - 1]; c = 3 + zl_get(&b, 2); } else c = s == 17 ? 3 + zl_get(&b, 3) : 11 + zl_get(&b, 7);
                if (SHORT() || i + c > nl + nd) return 0; memset(len + i, v, c); i += c;
            }
            if (!len[256] || !zl_make(&lit, len, nl)) return 0;
            uint32_t any = 0; for (uint32_t i = 0; i < nd; i++) any |= len[nl + i]; if (!zl_make(&dst, len + nl, nd) && any) return 0;
        }
        for (;;) {
            zl_fill(&b); int32_t s = zl_symbol(&b, &lit);                          /* 56 bits: enough for a length and its distance */
            if (s < 0 || SHORT()) return 0;
            if (s < 256) { if (o == end) return 0; *o++ = (uint8_t)s; continue; }
            if (s == 256) break;
            if ((s -= 257) > 28) return 0;
            const uint32_t c = len_from[s] + zl_get(&b, len_bits[s]); const int32_t f = zl_symbol(&b, &dst); if (f < 0 || f > 29) return 0;
            const uint32_t far_ = far_from[f] + zl_get(&b, f < 4 ? 0 : (uint32_t)f / 2 - 1);
            if (SHORT() || far_ > (uint32_t)(o - out) || c > (uint32_t)(end - o)) return 0;
            if (far_ >= 16 && (uint32_t)(end - o) >= c + 16) for (uint32_t i = 0; i < c; i += 16) _mm_storeu_si128((__m128i*)(o + i), _mm_loadu_si128((const __m128i*)(o + i - far_)));
            else if (far_ == 1) memset(o, o[-1], c);
            else for (uint32_t i = 0; i < c; i++) o[i] = o[(int32_t)i - (int32_t)far_];
            o += c;
        }
    } while (!last);
#undef SHORT
    return o == end;
}
/* r3 output, r4 its size, r5 data, r6 its size; result 0. Anything but a good block is left to the lifted code. */
int zl_block(spu_context* ctx) {
    const uint32_t out = HR(3), size = HR(4), in = HR(5), n = HR(6);
    if (out > 0x40000 || size > 0x40000 - out || in > 0x40000 || n > 0x40000 - in || out < in + n && in < out + size || out < 0x36430 && out + size > 0x33F00 || HR(1) - 0x2000 < out + size && HR(1) > out) return 0;
    if (!zl_inflate(ctx->ls + out, size, ctx->ls + in, n)) return 0;
    hk_scratch(0x33F00, 0x2530);                    /* zlib's own state */
    return hk_ret(ctx, 0);
}
/* r3 to main memory at r4, r5 bytes */
int zl_put(spu_context* ctx) {
    if (HR(3) > 0x40000 || HR(5) > 0x40000 - HR(3)) return 0;
    if (HR(5)) bk_put(ctx, HR(4), ctx->ls + HR(3), HR(5)); return 1;
}
/* r3 from main memory at r4 (64 bits), r5 bytes */
int zl_fetch(spu_context* ctx) {
    const uint32_t ea = ctx->gpr[4]._u32[1];
    if (HR(7) != 0x40 || HR(3) & 127 || HR(4) || ea & 127 || HR(3) > 0x40000 || HR(5) > 0x40000 - HR(3) || HR(5) & 15) return 0;
    for (uint32_t at = 0; at < HR(5); at += 0x4000) hk_dma(ctx, HR(3) + at, ea + at, HR(5) - at < 0x4000 ? HR(5) - at : 0x4000, 0x40);
    return hk_ret(ctx, 0);
}
/* 3080, 3178: the task. It takes pieces from a queue { +0 where, +4 where to, +8 bytes, +C bytes unpacked, +10 how many are left to do and
 * bit 0: is packed, +14 event flag, +18 its bits, +1A bytes in front and +1C behind that are not wanted } and says when the last one is done. */
int zl_task(spu_context* ctx) {
    enum { DATA = 0xBD80, OPEN = 0x1BE00, LINE = 0x2BE80, ROOM = 0x10080, MOST = 0x10000 };
    if (!sk_start(ctx, 0x36640, 0xBC80)) return 0;
    uint8_t* const ls = ctx->ls; const uint32_t queue = HR(3); hk_frame(ctx, 336); const uint32_t c = HR(1) + 32, e = c + 16; ctx->gpr[0] = spu_link(0x3218);
    HSW(c, e); HSW(c + 8, 0);
    for (;;) {
        ctx->gpr[3] = sk_ea(queue); ctx->gpr[4] = F(c); ctx->gpr[5] = F(1); if (!sk_take(ctx)) mx_call(ctx, 0x95F8, 0x3218, queue, c, 1, 0, 0); if (HR(3)) sk_stop(ctx, "no piece", HR(3), queue);
        ctx->gpr[3] = sk_ea(queue); ctx->gpr[4] = F(c); if (!sk_taken(ctx)) mx_call(ctx, 0x94E0, 0x3228, queue, c, 0, 0, 0);
        const uint32_t from = HW(e), to = HW(e + 4), n = HW(e + 8), size = HW(e + 12), left = HW(e + 16), flag = HW(e + 20), bits = nj_h(ls, e + 24), front = nj_h(ls, e + 26), behind = nj_h(ls, e + 28), all = size + front + behind;
        if (front + behind > all) sk_stop(ctx, "a piece of no size", front, behind);
        if (all > MOST || n > MOST) {                           /* too much for here: bit by bit */
            const uint32_t more[] = { 0, DATA, ROOM, OPEN, ROOM }; for (uint32_t i = 1; i < 5; i++) ctx->gpr[7 + i] = F(more[i]);
            mx_call(ctx, 0x3998, 0x32E0, to, all, from, n, 0); if (HR(3)) sk_stop(ctx, "a long piece is damaged", HR(3), from);
        } else {
            const uint32_t skip = from & 127, bytes = (skip + n + 127) & ~127u, in = DATA + skip; uint32_t out = OPEN + ((to - front) & 127); if (bytes > ROOM) sk_stop(ctx, "a piece too long", bytes, n);
            ctx->gpr[3] = F(DATA); ctx->gpr[4] = sk_ea(from & ~127u); ctx->gpr[5] = F(bytes); ctx->gpr[7] = F(0x40); zl_fetch(ctx); hk_fence(ctx, 0);
            if (left & 1) { ctx->gpr[3] = F(out); ctx->gpr[4] = F(all); ctx->gpr[5] = F(in); ctx->gpr[6] = F(n); if (!zl_block(ctx)) mx_call(ctx, 0x37A0, 0x34C8, out, all, in, n, 0); if (HR(3)) sk_stop(ctx, "a piece is damaged", HR(3), from); }
            else if (n != all) sk_stop(ctx, "a piece of another size", n, all); else if (all) memmove(ls + out, ls + in, all);
            if (size) bk_put(ctx, to, ls + out + front, size); hk_fence(ctx, 0);
        }
        int last = 1; if (left & ~1u) { const uint32_t was = sk_less_one(ctx, LINE, left & ~1u) & 0x7FFFFFFFu; if (!was) sk_stop(ctx, "more pieces than there were", left, 0); last = was == 1; }
        if (last && flag) { const uint32_t r = sk_flag_set(ctx, flag, bits); if (r) sk_stop(ctx, "nobody to tell", r, flag); }
        if (sk_ask(ctx, 3) & 2) sk_ask(ctx, 1);                 /* others want to run */
    }
}
