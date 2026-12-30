/* The movie player's program as a whole, 3078: takes a frame, has its picture and its sound unpacked (bk_frame, bk_sound in
 * spu_nj_bink.h), says how long that took. Included by spu_nj_hk_impl.h after spu_nj_spurs.h.
 * r4 where its commands are: +0 the event flag it waits on, +4 how far they go, +8 a second program { ls, main, size },
 * +14 the commands { frame | what << 1, .. }; +80 the answers, in the same way.
 * A frame: +20 flags, +24 +C4 +D0 +10C numbers for the picture, +BC its state, +E0 streams, +FC 1: there is a picture, +100 where the
 * file's part is, +104 its size, +114 sounds, +118 their places (384 bytes each), +11C which stream each is, +120 .. */
#define BW(a, v) nj_sw(ls, a, v)
enum { BT_S = 0x1C100, BT_V = 0x1C400, BT_RD = 0x1C580, BT_A = 0x1C600, BT_IO = 0x1C6C0, BT_T = 0x1C800, BT_OUT = 0x24800, BT_IN = 0x2C800, BT_LIST = 0x34000 };
static uint32_t bt_time(uint32_t from, uint32_t to) { return (uint32_t)((uint64_t)(from - to) * 0xD1B71759u >> 48); }        /* the clock runs down; ms */
static uint32_t bt_get(spu_context* ctx, uint32_t to, uint32_t ea, uint32_t size) {
    to += ea & 127; size = (size + 15) & ~15u;
    for (uint32_t i = 0; i < size; i += 0x4000) mfc_do_transfer(ctx, to + i, ea + i, size - i < 0x4000 ? size - i : 0x4000, 0x40);
    return to;
}
static uint32_t bt_word(uint32_t ea) { uint32_t v; memcpy(&v, vm_base + ea, 4); return __builtin_bswap32(v); }
/* 13700: stream v, bytes long, at p, the frame's sound i: unpacked into the ring it is played from */
static void bt_sound(spu_context* ctx, uint32_t f, uint32_t i, uint32_t bytes, uint32_t p, uint32_t from, uint32_t to) {
    uint8_t* const ls = ctx->ls; const uint32_t own = 384 * i + HW(f + 280), stop = p + 4 + bytes; uint32_t left = bt_word(p);
    if (!left) return;
    const uint32_t A = bt_get(ctx, BT_A, own, 32), ea = HW(A + 20), T = bt_get(ctx, BT_T, ea, HW(A + 4) - 128), end = HW(A + 16);
    uint32_t was[4]; for (int k = 0; k < 4; k++) was[k] = HW(T + 28 + 4 * k);
    if (HW(A + 4) > 0x8080u) { sk_stop(ctx, "sound state", HW(A + 4), own); return; }
    BW(T + 44, ea); for (int k = 0; k < 4; k++) BW(T + 48 + 4 * k, was[k]);
    for (int k = 1; k < 4; k++) BW(T + 28 + 4 * k, was[k] - ea + T);
    BW(T + 28, BT_OUT); const int32_t gone = (int32_t)(HW(A + 24) - HW(A)); const uint32_t room = (HW(A + 8) - (uint32_t)(gone < 0 ? gone + (int32_t)HW(A + 8) : gone)) & ~15u, most = room > 16 ? room - 16 : room;
    p += 4;
    while (left) {
        if (p > to || p < from) return;
        const uint32_t base = p & ~15u, many = stop - base; bt_get(ctx, BT_IN - (base & 127), base, many < 0x4000 ? many : 0x4000);
        const uint32_t at = BT_IN + (p & 15); ctx->gpr[3] = F(T); ctx->gpr[4] = F(BT_IO); ctx->gpr[5] = F(BT_IO + 4); ctx->gpr[6] = F(at); ctx->gpr[7] = F(BT_IO + 8); ctx->gpr[8] = F(BT_IN + (many < 0x4000 ? many : 0x4000));
        if (!bk_sound(ctx)) return;
        p += HW(BT_IO + 8) - at; uint32_t n = HW(BT_IO + 4), out = HW(BT_IO); if (n > left) n = left; left -= n; if (n > most) n = most;
        n &= ~15u; const uint32_t w = HW(A), tail = end - w;
        if (n > tail) { if (tail) { bk_put(ctx, w, ls + out, tail); n -= tail; out += tail; } if (n) bk_put(ctx, HW(A + 12), ls + out, n); BW(A, HW(A + 12) + n); }
        else { if (n) bk_put(ctx, w, ls + out, n); BW(A, w + n); }
    }
    for (int k = 0; k < 4; k++) BW(T + 28 + 4 * k, was[k]);
    if (was[2] - ea) bk_put(ctx, ea, ls + T, was[2] - ea);
    bk_put(ctx, own, ls + A, 16);
}
static uint32_t bt_one(spu_context* ctx, uint32_t ea, uint32_t what) {          /* 3970 */
    uint8_t* const ls = ctx->ls; const uint32_t f = bt_get(ctx, BT_S, ea, 328), sounds = HW(f + 276), state = HW(f + 188);
    if (sounds > 512) { sk_stop(ctx, "sounds", sounds, ea); return 0; }
    if (sounds && what & 2 && !HW(HW(0x1BE88)) && HW(0x1BE90)) for (uint32_t i = 0; i < HW(0x1BE90); i += 0x4000) { const uint32_t n = HW(0x1BE90) - i; mfc_do_transfer(ctx, HW(0x1BE88) + i, HW(0x1BE8C) + i, n < 0x4000 ? n : 0x4000, 0x40); }
    const uint32_t list = sounds ? bt_get(ctx, BT_LIST, HW(f + 284), 4 * sounds) : 0, v = state ? bt_get(ctx, BT_V, state, 120) : 0;
    const uint32_t t0 = spu_rdch(ctx, SPU_RdDec)._u32[0], first = HW(f + 256), from = first & ~127u, to = (first + HW(f + 260) + 127) & ~127u; uint32_t p = first, out = 0;
    for (; (int32_t)out < (int32_t)HW(f + 224); out++) {
        if (p > to || p < from) break;
        const uint32_t bytes = bt_word(p); p += 4;
        if (what & 2 && bytes) for (uint32_t i = 0; i < sounds; i++) if (HW(list + 4 * i) == out) { bt_sound(ctx, f, i, bytes, p, from, to); break; }
        p += bytes;
    }
    const uint32_t t1 = spu_rdch(ctx, SPU_RdDec)._u32[0], heard = bt_time(t0, t1);
    if (HW(f + 252) && v) {
        const uint32_t flags = HW(f + 32); uint32_t F_ = flags; int go = 1;
        if (flags & 0x8000) go = !(what & 2); else { if (!(what & 1)) F_ |= 0x200; if (!(what & 2)) F_ = (F_ | 0x20000) & 0xFFEFFFFF; }
        out = F_;
        if (go && p <= to && p >= from) {
            BW(BT_RD, from); BW(BT_RD + 4, to); BW(BT_RD + 16, 0); BW(BT_RD + 20, 0);
            ctx->gpr[3] = F(v); ctx->gpr[4] = F(HW(f + 208)); ctx->gpr[5] = F(HW(f + 196)); ctx->gpr[6] = F(p); ctx->gpr[7] = F(HW(f + 268)); ctx->gpr[8] = F(BT_RD); ctx->gpr[9] = F(f + 288); ctx->gpr[10] = F(F_); ctx->gpr[11] = F(HW(f + 36));
            if (!bk_frame(ctx)) ctx->gpr[3] = F(0);
            out = HR(3);
        }
    }
    const uint32_t seen = bt_time(t1, spu_rdch(ctx, SPU_RdDec)._u32[0]), most = HW(0x18F84);
    return (seen > most ? most : seen) << 14 | (heard > 127 ? 127 : heard) << 7 | out;
}
int bk_task(spu_context* ctx) {
    const u128 arg = ctx->gpr[4]; if (!sk_start(ctx, 0x1C0D0, 0x1BD80)) return 0;
    uint8_t* const ls = ctx->ls; const uint32_t box = arg._u32[1], got = 0x3FF00; const u128 frame = ctx->gpr[1]; hk_frame(ctx, 1200); (void)frame;
    HSQ(0x1BE10, spu_shlqbyi(arg, 4)); mfc_do_transfer(ctx, 0x1BE80, box, 128, 0x40); BW(0x1BE84, 0); BW(0x1BF00, 0);
    spu_wrch(ctx, SPU_WrDec, spu_rdch(ctx, SPU_RdDec)); uint32_t next = 0, said = 0;
    for (;;) {
        while (HW(0x1BE84) == next) {
            BW(got, 0xFFFF0000u); const uint32_t r = sk_flag_wait(ctx, HW(0x1BE80), got, 1, 1);
            if (r) { if (ctx->status == SPU_STATUS_STOPPED_BY_STOP || r != 0x8041090Au) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) < 4) fprintf(stderr, "[bink] the wait gave %08X\n", r); } if (ctx->status == SPU_STATUS_STOPPED_BY_STOP) return 1; }
            else mfc_do_transfer(ctx, 0x1BE80, box, 128, 0x40);
        }
        const uint32_t c = HW(0x1BE94 + 4 * (next & 15)); next += 2; if (!c) break;
        const uint32_t r = bt_one(ctx, c & ~7u, c >> 1 & 3), i = said & 15;
        BW(0x1BF04 + 4 * i, c & ~7u); BW(0x1BF04 + 4 * (i + 1), r); said += 2; BW(0x1BF00, said); mfc_put_coherent(ctx, box + 128, ls + 0x1BF00, vm_base + box + 128, 128);
        { extern void (*g_spu_put_hook)(uint32_t ea, uint32_t size); if (g_spu_put_hook) g_spu_put_hook(box + 128, 128); }
    }
    BW(0x2FD0, 0); sk_ask(ctx, 0); return 1;
}
#undef BW
