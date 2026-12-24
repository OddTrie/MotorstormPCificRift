/* Native port of the Edge Zlib SPU task's inflate_fast (image 2, LS 0x8240).
 *
 * The lifted SPU code is zlib 1.2.3 inflate_fast(strm, start) with z_stream,
 * inflate_state and code tables in LS, all big-endian. This runs the same
 * algorithm natively on LS. Leaves the same post-conditions as the lifted
 * code (next_in/avail_in/next_out/avail_out, state->hold/bits, mode, msg).
 *
 * inflate_table (0x7990) is native too. PS3_EDGEZLIB_HLE=0 runs the lifted code.
 *
 * PS3_EDGEZLIB_HLE=1  use the native port
 * PS3_EDGEZLIB_HLE=2  validate: run the native port on an LS copy, run the
 *                     lifted code for real, compare LS at its exit (0x8750)
 */
#ifndef EDGEZLIB_HLE_H
#define EDGEZLIB_HLE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>

static int edgezlib_hle_mode(void)
{
    static volatile int mode = -1;
    int m = mode;
    if (m < 0) {
        const char* e = getenv("PS3_EDGEZLIB_HLE");
        m = (e && *e) ? atoi(e) : 1;  /* default ON: validated 94k calls, 0 mismatches */
        mode = m;
        if (m) fprintf(stderr, "[edgezlib] inflate_fast HLE mode %d\n", m);
    }
    return m;
}

#define EZ_M(a)  ((uint32_t)(a) & SPU_LS_MASK)

/* EDGEZLIB_FAST=1 (default off): bulk match copies when neither range wraps LS. */
static int edgezlib_fast_mode(void)
{
    static volatile int f = -1;
    int m = f;
    if (m < 0) {
        const char* e = getenv("EDGEZLIB_FAST");
        m = (e && *e) ? atoi(e) : 1; /* default on 2026-11-28; EDGEZLIB_FAST=0 off */
        f = m;
        if (m) fprintf(stderr, "[edgezlib] fast copy on\n");
    }
    return m;
}

static inline void ez_copy(uint8_t* ls, uint32_t* pout, uint32_t* pfrom, uint32_t n, int fast)
{
    uint32_t out = *pout, from = *pfrom;
    const uint32_t o = EZ_M(out), f = EZ_M(from);
    *pout = out + n; *pfrom = from + n;
    if (fast && o + n <= SPU_LS_SIZE && f + n <= SPU_LS_SIZE) {
        uint8_t* d = ls + o; const uint8_t* s = ls + f;
        if (f + n <= o || o + n <= f) { memcpy(d, s, n); return; }
        if (f < o) {
            const uint32_t dist = o - f;
            if (dist == 1) { memset(d, *s, n); return; }
            if (dist >= 8) {
                uint32_t i = 0;
                for (; i + 8 <= n; i += 8) { uint64_t t; memcpy(&t, s + i, 8); memcpy(d + i, &t, 8); }
                for (; i < n; i++) d[i] = s[i];
                return;
            }
        }
        for (uint32_t i = 0; i < n; i++) d[i] = s[i];
        return;
    }
    do { ls[EZ_M(out)] = ls[EZ_M(from)]; out++; from++; } while (--n);
}
static inline uint32_t ez_rd32(const uint8_t* ls, uint32_t a)
{
    const uint8_t* p = ls + EZ_M(a);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void ez_wr32(uint8_t* ls, uint32_t a, uint32_t v)
{
    uint8_t* p = ls + EZ_M(a);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* Same algorithm with a 64-bit bit buffer, table entries read as one word and
 * exact-length block copies. Used when no pointer wraps local store; returns 0
 * (nothing touched) otherwise. The loop stops where the plain one below stops:
 * its test only looks at the consumed bit position and `out`. EDGEZLIB_FAST=0 off. */
static inline uint32_t ez_be32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
static inline void ez_copy_fwd(uint8_t* d, const uint8_t* s, uint32_t n)   /* n >= 1; d after s, may overlap, or disjoint */
{
    const size_t dist = (size_t)(d - s);           /* s after d: huge, the ranges are disjoint */
    if (n >= 16 && dist >= 16) {
        uint32_t i = 0;
        for (; i + 16 <= n; i += 16) _mm_storeu_si128((__m128i*)(d + i), _mm_loadu_si128((const __m128i*)(s + i)));
        if (i < n) _mm_storeu_si128((__m128i*)(d + n - 16), _mm_loadu_si128((const __m128i*)(s + n - 16)));
    } else if (n >= 8 && dist >= 8) {
        uint32_t i = 0; uint64_t t;
        for (; i + 8 <= n; i += 8) { memcpy(&t, s + i, 8); memcpy(d + i, &t, 8); }
        if (i < n) { memcpy(&t, s + n - 8, 8); memcpy(d + n - 8, &t, 8); }
    } else if (n >= 4 && dist >= 4) {
        uint32_t i = 0, t;
        for (; i + 4 <= n; i += 4) { memcpy(&t, s + i, 4); memcpy(d + i, &t, 4); }
        if (i < n) { memcpy(&t, s + n - 4, 4); memcpy(d + n - 4, &t, 4); }
    } else for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static int edgezlib_inflate_fast64(uint8_t* ls, uint32_t strm, uint32_t start)
{
    enum { MSG_DIST_CODE = 0xBAA0, MSG_LEN_CODE = 0xBAC0, MSG_TOO_FAR = 0xBAE0 };
    if (strm + 48 > SPU_LS_SIZE) return 0;
    const uint32_t state = ez_be32(ls + strm + 28);
    if (state > SPU_LS_SIZE - 96) return 0;
    uint32_t in = ez_be32(ls + strm);
    const uint32_t avail_in = ez_be32(ls + strm + 4);
    uint32_t out = ez_be32(ls + strm + 12);
    const uint32_t avail_out = ez_be32(ls + strm + 16);
    const uint32_t wsize = ez_be32(ls + state + 40), whave = ez_be32(ls + state + 44);
    const uint32_t wr = ez_be32(ls + state + 48), window = ez_be32(ls + state + 52);
    uint64_t hold = ez_be32(ls + state + 56);
    uint32_t bits = ez_be32(ls + state + 60);
    const uint32_t lcode = ez_be32(ls + state + 76), dcode = ez_be32(ls + state + 80);
    const uint32_t lbits = ez_be32(ls + state + 84), dbits = ez_be32(ls + state + 88);
    const uint32_t produced = start - avail_out;        /* output written since inflate() began */
    if (avail_in < 5 || avail_in > SPU_LS_SIZE || in > SPU_LS_SIZE - 16 - avail_in ||
        avail_out < 257 || avail_out > SPU_LS_SIZE || out > SPU_LS_SIZE - avail_out || produced > out ||
        in < 8 || bits > 32 || (bits < 32 && hold >> bits) || lbits > 15 || dbits > 15 ||
        lcode > SPU_LS_SIZE - 0x2000 || dcode > SPU_LS_SIZE - 0x2000 ||
        (wsize && (wsize > SPU_LS_SIZE || window > SPU_LS_SIZE - wsize || wr > wsize || whave > wsize)) || (!wsize && whave))
        return 0;
    const uint8_t* const lt = ls + lcode; const uint8_t* const dt = ls + dcode;
    const uint32_t last = in + avail_in - 5, beg = out - produced, end = out + avail_out - 257;
    const uint32_t lmask = (1u << lbits) - 1, dmask = (1u << dbits) - 1;
    uint32_t mode = 0, msg = 0;

#define EZ_REFILL() do { uint64_t t_; memcpy(&t_, ls + in, 8); hold |= t_ << bits; in += (63 - bits) >> 3; bits |= 56; } while (0)
#define EZ_DROP(n)  do { hold >>= (n); bits -= (n); } while (0)
    while (last > in - (bits >> 3) && end > out) {
        EZ_REFILL();                                    /* 56+ bits: one length/distance pair needs 48 */
        uint32_t e = ez_be32(lt + 4u * (uint32_t)(hold & lmask));
        /* literals: two more fit in the same refill while both stop tests hold for them */
        if (e < 0x01000000u && out + 3 < end && in < last) {
            EZ_DROP((e >> 16) & 255); ls[out++] = (uint8_t)e;
            e = ez_be32(lt + 4u * (uint32_t)(hold & lmask));
            if (e >= 0x01000000u) continue;
            EZ_DROP((e >> 16) & 255); ls[out++] = (uint8_t)e;
            e = ez_be32(lt + 4u * (uint32_t)(hold & lmask));
            if (e >= 0x01000000u) continue;
            EZ_DROP((e >> 16) & 255); ls[out++] = (uint8_t)e;
            continue;
        }
        uint32_t op;
        for (;;) {
            EZ_DROP((e >> 16) & 255);
            op = e >> 24;
            if (op == 0 || (op & (16 | 64))) break;
            e = ez_be32(lt + 4u * ((e & 0xFFFF) + (uint32_t)(hold & ((1u << op) - 1))));
        }
        if (op == 0) { ls[out++] = (uint8_t)e; continue; }
        if (!(op & 16)) {
            if (op & 32) mode = 11; else { msg = MSG_LEN_CODE; mode = 27; }
            break;
        }
        uint32_t len = e & 0xFFFF;
        op &= 15;
        len += (uint32_t)(hold & ((1u << op) - 1)); EZ_DROP(op);
        e = ez_be32(dt + 4u * (uint32_t)(hold & dmask));
        for (;;) {
            EZ_DROP((e >> 16) & 255);
            op = e >> 24;
            if (op & (16 | 64)) break;
            e = ez_be32(dt + 4u * ((e & 0xFFFF) + (uint32_t)(hold & ((1u << op) - 1))));
        }
        if (!(op & 16)) { msg = MSG_DIST_CODE; mode = 27; break; }
        uint32_t dist = e & 0xFFFF;
        op &= 15;
        dist += (uint32_t)(hold & ((1u << op) - 1)); EZ_DROP(op);
        op = out - beg;
        if (dist > op) {                                /* starts in the window */
            op = dist - op;
            if (op > whave) { msg = MSG_TOO_FAR; mode = 27; break; }
            uint32_t from = wr == 0 ? wsize - op : wr < op ? wsize + wr - op : wr - op, run = wr != 0 && wr < op ? op - wr : op;
            while (len && op) {                         /* op: bytes still in the window, run: up to its end */
                uint32_t n = run < len ? run : len;
                ez_copy_fwd(ls + out, ls + window + from, n);
                out += n; len -= n; op -= n; from = 0; run = op;
            }
        }
        if (len) { ez_copy_fwd(ls + out, ls + out - dist, len); out += len; }
    }
#undef EZ_REFILL
#undef EZ_DROP
    const uint32_t back = bits >> 3; in -= back; bits &= 7;
    hold &= (1u << bits) - 1;
    ez_wr32(ls, strm + 0, in);
    ez_wr32(ls, strm + 12, out);
    ez_wr32(ls, strm + 4, 5 + (last - in));
    ez_wr32(ls, strm + 16, 257 + (end - out));
    ez_wr32(ls, state + 56, (uint32_t)hold);
    ez_wr32(ls, state + 60, bits);
    if (mode) ez_wr32(ls, state + 0, mode);
    if (msg) ez_wr32(ls, strm + 24, msg);
    return 1;
}

/* zlib 1.2.3 inflate_table (LS 0x7990): builds a decoding table from code lengths.
 * r3 type (0 codes, 1 lens, 2 dists), r4 lens, r5 codes, r6 &table, r7 &bits, r8 work.
 * Returns 0 when an argument is out of the expected range (run the lifted code). */
static int edgezlib_table_args_ok(const uint8_t* ls, const spu_context* ctx)
{
    const uint32_t n = ctx->gpr[5]._u32[0], lens = ctx->gpr[4]._u32[0], tp = ctx->gpr[6]._u32[0], bp = ctx->gpr[7]._u32[0], w = ctx->gpr[8]._u32[0];
    if (ctx->gpr[3]._u32[0] > 2 || n > 320 || lens > SPU_LS_SIZE - 1024 || (lens & 1) || tp > SPU_LS_SIZE - 16 || (tp & 3) ||
        bp > SPU_LS_SIZE - 16 || (bp & 3) || w > SPU_LS_SIZE - 1024 || (w & 1)) return 0;
    const uint32_t t = ez_be32(ls + tp), b = ez_be32(ls + bp);
    if (t > SPU_LS_SIZE - 0x2000 || (t & 3) || b > 15) return 0;
    for (uint32_t i = 0; i < n; i++) if (ls[lens + 2 * i] || ls[lens + 2 * i + 1] > 15) return 0;
    return 1;
}
static int edgezlib_inflate_table_ls(uint8_t* ls, uint32_t type, uint32_t lens, uint32_t codes, uint32_t tablep, uint32_t bitsp, uint32_t workp)
{
    static const uint16_t lbase[31] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258,0,0 };
    static const uint16_t lext[31] = { 16,16,16,16,16,16,16,16,17,17,17,17,18,18,18,18,19,19,19,19,20,20,20,20,21,21,21,21,16,201,196 };
    static const uint16_t dbase[32] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577,0,0 };
    static const uint16_t dext[32] = { 16,16,16,16,17,17,18,18,19,19,20,20,21,21,22,22,23,23,24,24,25,25,26,26,27,27,28,28,29,29,64,64 };
    enum { EZ_ENOUGH_LENS = 2048 - 592 };
    uint16_t count[16] = {0}, offs[16], work[320];
    uint8_t ln[320];
    const uint32_t tab = ez_be32(ls + tablep);
    uint32_t root = ez_be32(ls + bitsp), max, min;
#define EZ_CODE(op, bits, val) __builtin_bswap32(((uint32_t)(op) << 24) | ((uint32_t)(bits) << 16) | (uint32_t)(val))
#define EZ_PUT(i, c) do { const uint32_t c_ = (c); memcpy(ls + ((tab + 4u * (i)) & SPU_LS_MASK), &c_, 4); } while (0)
    for (uint32_t i = 0; i < codes; i++) { ln[i] = ls[lens + 2 * i + 1]; count[ln[i]]++; }
    for (max = 15; max >= 1; max--) if (count[max]) break;
    if (root > max) root = max;
    if (max == 0) {                                     /* no symbols: a table that forces an error */
        EZ_PUT(0, EZ_CODE(64, 1, 0)); EZ_PUT(1, EZ_CODE(64, 1, 0));
        ez_wr32(ls, tablep, tab + 8); ez_wr32(ls, bitsp, 1);
        return 0;
    }
    for (min = 1; min <= 15; min++) if (count[min]) break;
    if (root < min) root = min;
    int left = 1;
    for (int l = 1; l <= 15; l++) { left = left * 2 - count[l]; if (left < 0) return -1; }
    if (left > 0 && (type == 0 || max != 1)) return -1;
    offs[1] = 0;
    for (int l = 1; l < 15; l++) offs[l + 1] = (uint16_t)(offs[l] + count[l]);
    uint32_t nsym = 0;
    for (uint32_t i = 0; i < codes; i++) if (ln[i]) { work[offs[ln[i]]++] = (uint16_t)i; nsym++; }
    for (uint32_t i = 0; i < nsym; i++) { ls[workp + 2 * i] = (uint8_t)(work[i] >> 8); ls[workp + 2 * i + 1] = (uint8_t)work[i]; }

    uint32_t huff = 0, sym = 0, len = min, next = 0, curr = root, drop = 0, low = 0xFFFFFFFFu, used = 1u << root;
    const uint32_t mask = used - 1;
    if (type == 1 && used >= EZ_ENOUGH_LENS) return 1;
    for (;;) {
        const uint32_t w = work[sym]; uint32_t c;
        if (type == 0) c = EZ_CODE(0, len - drop, w);
        else if (type == 2) c = EZ_CODE(dext[w & 31] & 255, len - drop, dbase[w & 31]);
        else if (w < 256) c = EZ_CODE(0, len - drop, w);
        else if (w > 256) c = EZ_CODE(lext[(w - 257) & 31] & 255, len - drop, lbase[(w - 257) & 31]);
        else c = EZ_CODE(96, len - drop, 0);
        const uint32_t inc = 1u << (len - drop), fill = 1u << curr;
        for (uint32_t i = huff >> drop; i < fill; i += inc) EZ_PUT(next + i, c);
        min = fill;
        uint32_t incr = 1u << (len - 1);
        while (huff & incr) incr >>= 1;
        huff = incr ? (huff & (incr - 1)) + incr : 0;
        sym++;
        if (--count[len] == 0) { if (len == max) break; len = ln[work[sym]]; }
        if (len > root && (huff & mask) != low) {
            if (drop == 0) drop = root;
            next += min;
            curr = len - drop; left = 1 << curr;
            while (curr + drop < max) { left -= count[curr + drop]; if (left <= 0) break; curr++; left <<= 1; }
            used += 1u << curr;
            if (type == 1 && used >= EZ_ENOUGH_LENS) return 1;
            low = huff & mask;
            EZ_PUT(low, EZ_CODE(curr, root, next));
        }
    }
    uint32_t c = EZ_CODE(64, len - drop, 0);            /* incomplete code: fill what is left */
    while (huff) {
        if (drop && (huff & mask) != low) { drop = 0; len = root; next = 0; curr = root; c = EZ_CODE(64, len, 0); }
        EZ_PUT(next + (huff >> drop), c);
        uint32_t incr = 1u << (len - 1);
        while (huff & incr) incr >>= 1;
        huff = incr ? (huff & (incr - 1)) + incr : 0;
    }
#undef EZ_CODE
#undef EZ_PUT
    ez_wr32(ls, tablep, tab + 4 * used); ez_wr32(ls, bitsp, root);
    return 0;
}

/* reloc = 0: the image is linked at LS 0 (0x8240's `gpr5 - gpr4`). */
static void edgezlib_inflate_fast_ls(uint8_t* ls, uint32_t strm, uint32_t start)
{
    if (edgezlib_fast_mode() && edgezlib_inflate_fast64(ls, strm, start)) return;
    enum { MSG_DIST_CODE = 0xBAA0, MSG_LEN_CODE = 0xBAC0, MSG_TOO_FAR = 0xBAE0 };
    const uint32_t state = ez_rd32(ls, strm + 28);
    uint32_t in = ez_rd32(ls, strm + 0);
    const uint32_t avail_in = ez_rd32(ls, strm + 4);
    uint32_t out = ez_rd32(ls, strm + 12);
    const uint32_t avail_out = ez_rd32(ls, strm + 16);
    const uint32_t last = in + avail_in - 5;
    const uint32_t beg = out - (start - avail_out);
    const uint32_t end = out + avail_out - 257;
    const uint32_t wsize = ez_rd32(ls, state + 40);
    const uint32_t whave = ez_rd32(ls, state + 44);
    const uint32_t wr    = ez_rd32(ls, state + 48);
    const uint32_t window = ez_rd32(ls, state + 52);
    uint32_t hold = ez_rd32(ls, state + 56);
    uint32_t bits = ez_rd32(ls, state + 60);
    const uint32_t lcode = ez_rd32(ls, state + 76);
    const uint32_t dcode = ez_rd32(ls, state + 80);
    const uint32_t lmask = (1u << ez_rd32(ls, state + 84)) - 1;
    const uint32_t dmask = (1u << ez_rd32(ls, state + 88)) - 1;
    uint32_t op, len, dist, from, e;
    uint32_t mode = 0, msg = 0;
    const int fast = edgezlib_fast_mode();

#define EZ_B(a)     ls[EZ_M(a)]
#define EZ_PULL()   do { hold += (uint32_t)EZ_B(in) << bits; in++; bits += 8; } while (0)
#define EZ_COPY(n)  ez_copy(ls, &out, &from, (n), fast)
#define EZ_ENT(tab, i) (e = EZ_M((tab) + 4u * (i)))
#define EZ_OP    ls[e]
#define EZ_BITS  ls[e + 1]
#define EZ_VAL   (((uint32_t)ls[e + 2] << 8) | ls[e + 3])

    /* The lifted loop tests at the top of every iteration (unsigned) against
     * the bit-accurate input position ceil(pos/8) == in - (bits>>3). */
    while (last > in - (bits >> 3) && end > out) {
        if (bits < 15) { EZ_PULL(); EZ_PULL(); }
        EZ_ENT(lcode, hold & lmask);
    dolen:
        op = EZ_BITS; hold >>= op; bits -= op;
        op = EZ_OP;
        if (op == 0) {
            EZ_B(out) = (uint8_t)EZ_VAL; out++;
        } else if (op & 16) {
            len = EZ_VAL;
            op &= 15;
            if (op) {
                if (bits < op) EZ_PULL();
                len += hold & ((1u << op) - 1);
                hold >>= op; bits -= op;
            }
            if (bits < 15) { EZ_PULL(); EZ_PULL(); }
            EZ_ENT(dcode, hold & dmask);
        dodist:
            op = EZ_BITS; hold >>= op; bits -= op;
            op = EZ_OP;
            if (op & 16) {
                dist = EZ_VAL;
                op &= 15;
                if (bits < op) { EZ_PULL(); if (bits < op) EZ_PULL(); }
                dist += hold & ((1u << op) - 1);
                hold >>= op; bits -= op;
                op = out - beg;
                if (dist > op) {
                    op = dist - op;
                    if (op > whave) { msg = MSG_TOO_FAR; mode = 27; break; }
                    from = window;
                    if (wr == 0) {
                        from += wsize - op;
                        if (op < len) { len -= op; EZ_COPY(op); from = out - dist; }
                    } else if (wr < op) {
                        from += wsize + wr - op;
                        op -= wr;
                        if (op < len) {
                            len -= op; EZ_COPY(op);
                            from = window;
                            if (wr < len) { op = wr; len -= op; EZ_COPY(op); from = out - dist; }
                        }
                    } else {
                        from += wr - op;
                        if (op < len) { len -= op; EZ_COPY(op); from = out - dist; }
                    }
                    if (len) EZ_COPY(len);
                } else {
                    from = out - dist;
                    EZ_COPY(len);       /* len >= 3 here */
                }
            } else if ((op & 64) == 0) {
                EZ_ENT(dcode, EZ_VAL + (hold & ((1u << op) - 1)));
                goto dodist;
            } else { msg = MSG_DIST_CODE; mode = 27; break; }
        } else if ((op & 64) == 0) {
            EZ_ENT(lcode, EZ_VAL + (hold & ((1u << op) - 1)));
            goto dolen;
        } else if (op & 32) {
            mode = 11; break;
        } else { msg = MSG_LEN_CODE; mode = 27; break; }
    }

    len = bits >> 3; in -= len; bits -= len << 3;
    hold &= (1u << bits) - 1;
    ez_wr32(ls, strm + 0, in);
    ez_wr32(ls, strm + 12, out);
    ez_wr32(ls, strm + 4, 5 + (last - in));
    ez_wr32(ls, strm + 16, 257 + (end - out));
    ez_wr32(ls, state + 56, hold);
    ez_wr32(ls, state + 60, bits);
    if (mode) ez_wr32(ls, state + 0, mode);
    if (msg) ez_wr32(ls, strm + 24, msg);
#undef EZ_B
#undef EZ_PULL
#undef EZ_COPY
#undef EZ_ENT
#undef EZ_OP
#undef EZ_BITS
#undef EZ_VAL
}

/* Validation (mode 2): per-thread snapshot of the HLE result. */
static _Thread_local uint8_t* ez_val_buf;
static _Thread_local int ez_val_pending;
static volatile long ez_val_calls, ez_val_bad;

static void edgezlib_validate_begin(spu_context* ctx)
{
    if (!ez_val_buf) ez_val_buf = (uint8_t*)malloc(SPU_LS_SIZE);
    memcpy(ez_val_buf, ctx->ls, SPU_LS_SIZE);
    edgezlib_inflate_fast_ls(ez_val_buf, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
    ez_val_pending = 1;
}

static _Thread_local int ez_val_ret, ez_val_table;
static volatile long ez_val_tables, ez_val_skipped;

/* inflate_table entry (0x7990). 1 = done natively, the caller returns to the guest. */
static int edgezlib_table_enter(spu_context* ctx)
{
    const int m = edgezlib_hle_mode();
    if (!m || !edgezlib_fast_mode()) return 0;
    if (!edgezlib_table_args_ok(ctx->ls, ctx)) { if (m == 2) ez_val_skipped++; return 0; }
    uint8_t* ls = ctx->ls;
    if (m == 2) {
        if (!ez_val_buf) ez_val_buf = (uint8_t*)malloc(SPU_LS_SIZE);
        memcpy(ez_val_buf, ctx->ls, SPU_LS_SIZE); ls = ez_val_buf;
    }
    const int r = edgezlib_inflate_table_ls(ls, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0],
                                            ctx->gpr[6]._u32[0], ctx->gpr[7]._u32[0], ctx->gpr[8]._u32[0]);
    if (m == 2) { ez_val_ret = r; ez_val_pending = 1; ez_val_table = 1; return 0; }
    for (int i = 0; i < 4; i++) ctx->gpr[3]._u32[i] = (uint32_t)r;
    return 1;
}

static void edgezlib_validate_end(spu_context* ctx);
/* inflate_table exit (0x7B54), validation only. */
static void edgezlib_table_leave(spu_context* ctx)
{
    if (!ez_val_table) return;
    ez_val_table = 0;
    if ((int)ctx->gpr[3]._u32[0] != ez_val_ret)
        fprintf(stderr, "[edgezlib] VALIDATE MISMATCH table: returns %d, lifted %d\n", ez_val_ret, (int)ctx->gpr[3]._u32[0]);
    ez_val_tables++;
    edgezlib_validate_end(ctx);
}

static void edgezlib_validate_end(spu_context* ctx)
{
    if (!ez_val_pending) return;
    ez_val_pending = 0;
    long n = ++ez_val_calls;
    uint32_t first = 0xFFFFFFFF, lastd = 0, cnt = 0;
    const uint32_t sp = ctx->gpr[1]._u32[0] & SPU_LS_MASK;
    for (uint32_t i = 0; i < SPU_LS_SIZE; i++) {
        if (ez_val_buf[i] == ctx->ls[i]) continue;
        if (i >= 0xBC90 && i < 0xBCA0) continue;          /* lifted scratch qword */
        if (i < sp && i + 0x400 >= sp) continue;          /* below-stack scratch */
        if (first == 0xFFFFFFFF) first = i;
        lastd = i; cnt++;
    }
    if (cnt) {
        long b = ++ez_val_bad;
        if (b <= 20) {
            fprintf(stderr, "[edgezlib] VALIDATE MISMATCH call %ld: %u bytes differ, 0x%05X..0x%05X sp=0x%05X\n",
                    n, cnt, first, lastd, sp);
            int runs = 0;
            for (uint32_t i = first; i <= lastd && runs < 12; i++) {
                if (ez_val_buf[i] == ctx->ls[i]) continue;
                if (i >= 0xBC90 && i < 0xBCA0) continue;
                if (i < sp && i + 0x400 >= sp) continue;
                uint32_t j = i; while (j <= lastd && j - i < 16 && ez_val_buf[j] != ctx->ls[j]) j++;
                char hb[64], lb[64]; int hp = 0, lp = 0;
                for (uint32_t k = i; k < j && k - i < 8; k++) {
                    hp += snprintf(hb + hp, sizeof hb - hp, "%02X", ez_val_buf[k]);
                    lp += snprintf(lb + lp, sizeof lb - lp, "%02X", ctx->ls[k]);
                }
                fprintf(stderr, "[edgezlib]   @0x%05X len %u hle=%s lifted=%s\n", i, j - i, hb, lb);
                runs++; i = j;
            }
        }
    }
    if ((n & 1023) == 0)
        fprintf(stderr, "[edgezlib] validate: %ld calls (%ld tables, %ld table calls skipped), %ld mismatches\n", n, (long)ez_val_tables, (long)ez_val_skipped, (long)ez_val_bad);
}

#endif
