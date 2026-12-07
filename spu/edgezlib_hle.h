/* Native port of the Edge Zlib SPU task's inflate_fast (image 2, LS 0x8240).
 *
 * The lifted SPU code is zlib 1.2.3 inflate_fast(strm, start) with z_stream,
 * inflate_state and code tables in LS, all big-endian. This runs the same
 * algorithm natively on LS. Leaves the same post-conditions as the lifted
 * code (next_in/avail_in/next_out/avail_out, state->hold/bits, mode, msg).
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

/* reloc = 0: the image is linked at LS 0 (0x8240's `gpr5 - gpr4`). */
static void edgezlib_inflate_fast_ls(uint8_t* ls, uint32_t strm, uint32_t start)
{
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
        fprintf(stderr, "[edgezlib] validate: %ld calls, %ld mismatches\n", n, (long)ez_val_bad);
}

#endif
