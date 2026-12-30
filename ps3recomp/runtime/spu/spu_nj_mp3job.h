/* The MP3 job (jobmod_576019..) around its frame decoder (spu_nj_mp3.h): one job feeds a stream's decoder with what
 * was read of the file, decodes a frame and writes the samples, the decoder and a line of numbers back. The decoder is
 * made by the stream's first job, in the memory the job brings along, and lives there from then on.
 * Included by spu_nj_hk_impl.h.
 * The stream's object D { +0 decoder, +4 encoder (unused), +8 what the header said (unused), +10 first and last sample,
 * +14 whether to cut there, +2418 bytes, +2424 at its end }; the decoder's O { +0 .. what it tells, +34 bits P, +C8 the
 * frame decoder S }; bits { +8 bytes, +C bits, +10 bits in it, +14 where to write, +18 bits read of this frame, +1C where
 * to read, +24 the ring }, P's also { +2C header H, +7C the frame's bits, +84 what headers must have, +90 how it is }. */
enum { MJ_JOB = 0x1DA10, MJ_BLANK = 0x1DA30, MJ_BLANK_END = 0x1FC00, MJ_FROM = 0x1DA40, MJ_BYTES = 0x1DA30, MJ_KIND = 0x1DA50, MJ_TAKEN = 0x1DA60, MJ_SAMPLES = 0x1DA70, MJ_REST = 0x1DA80,
       MJ_TAG_OUT = 0x1DA90, MJ_TAG_KEEP = 0x1DAA0, MJ_CHANNELS = 0x1DAC0, MJ_RATE = 0x1DAD0, MJ_WAY = 0x1DB30, MJ_OUT_EA = 0x1DB40, MJ_KEEP_EA = 0x1DB50, MJ_SECOND = 0x1DB60, MJ_TAIL = 0x1DB80,
       MJ_MADE = 0x1FB80, MJ_D = 0x1FB90, MJ_IN = 0x1FBA0, MJ_OUT = 0x1FBB0, MJ_TAIL_TO = 0x1FBC0, MJ_KEEP = 0x1FBD0, MJ_TOP = 0x1FBE0,
       MJ_LOST = (int)0x81010001, MJ_NOT = (int)0x81010002, MJ_MORE = (int)0x81010003, MJ_END = (int)0x81010004 };
#define MJ_SAME 0xFFFE0C00u                                     /* what all headers of a stream share */
static uint32_t mj_new(uint8_t* ls, uint32_t size) { const uint32_t at = HW(MJ_TOP); HS1(MJ_TOP, at + size); return at; }
static void mj_zero(uint8_t* ls, uint32_t at, uint32_t size) { memset(ls + (at & 0x3FFFFu), 0, size); }
/* --- bits --- */
static void mj_empty(uint8_t* ls, uint32_t b) { for (uint32_t i = 16; i <= 28; i += 4) HSW(b + i, 0); HB(b + 32) = 0; HB(b + 41) = 1; }
static void mj_skip(uint8_t* ls, uint32_t b, uint32_t n) { HSW(b + 24, HW(b + 24) + n); HSW(b + 16, HW(b + 16) - n); HSW(b + 28, (HW(b + 28) + n) & (HW(b + 12) - 1)); }
static uint32_t mj_word(uint8_t* ls, uint32_t b) {              /* 32 bits */
    const uint32_t at = HW(b + 28), ring = HW(b + 36), m = HW(b + 8) - 1; uint64_t v = 0;
    for (uint32_t i = 0; i < 5; i++) v = v << 8 | HB(ring + (((at >> 3) + i) & m));
    mj_skip(ls, b, 32); return (uint32_t)(v >> (8 - (at & 7)));
}
static uint32_t mj_feed(uint8_t* ls, uint32_t b, uint32_t from, uint32_t n) {
    const int32_t left = (int32_t)(HW(b + 12) - HW(b + 16)), room = (left >= 0 ? left : left + 7) >> 3; uint32_t done = 0;
    if ((int32_t)n > room) n = (uint32_t)room;
    while ((int32_t)n > 0) {
        const uint32_t size = HW(b + 8), to = HW(b + 20), k = size - to < n ? size - to : n;
        memmove(ls + ((HW(b + 36) + to) & 0x3FFFFu), ls + (from & 0x3FFFFu), k);
        HSW(b + 16, HW(b + 16) + 8 * k); HSW(b + 20, (to + k) & (size - 1)); from += k; done += k; n -= k;
    }
    return done;
}
/* --- a frame's header H { +4 .. its bits, +3C good, +40 version, +44 channels, +48 rate, +4C bits a second, +50 bits of the frame, +54 milliseconds } --- */
static int32_t mj_ratio(int32_t a, int32_t b) { return b ? a / b : 0; }
static uint32_t mj_header(uint8_t* ls, uint32_t H, uint32_t h) {
    const uint32_t mpeg1 = h >> 19 & 1, layer = 4 - (h >> 17 & 3), bits = h >> 12 & 15, rate = h >> 10 & 3, mode = h >> 6 & 3, pad = h >> 9 & 1, id = h >> 20 & 1;
    if (h >> 21 != 2047 || layer != 3 || bits == 15 || !bits || rate == 3 || (!id && mpeg1)) { mj_zero(ls, H + 4, 84); return 0; }
    HSW(H + 4, h >> 21); HSW(H + 8, id); HSW(H + 12, mpeg1); HSW(H + 16, layer); HSW(H + 20, !(h >> 16 & 1)); HSW(H + 24, bits); HSW(H + 28, rate); HSW(H + 32, pad); HSW(H + 36, h >> 8 & 1);
    HSW(H + 40, mode); HSW(H + 44, h >> 4 & 3); HSW(H + 48, h >> 3 & 1); HSW(H + 52, h >> 2 & 1); HSW(H + 56, h & 3); HSW(H + 60, 1);
    const uint32_t version = mpeg1 ? 0 : id ? 1 : 2, hz = HW(0x1CC80 + 4 * (4 * version + rate)), per = HW(0x1CE30 + 4 * (3 * version + layer - 1)), unit = HW(0x1CE20 + 4 * (layer - 1));
    const uint32_t bps = 1000 * HW(0x1CCB0 + 4 * (15 * layer + (version ? 45 : 0) + bits) - 60);
    HSW(H + 64, version); HSW(H + 68, mode == 3 ? 1 : 2); HSW(H + 72, hz); HSW(H + 76, bps);
    HSW(H + 80, unit * ((uint32_t)mj_ratio((int32_t)((uint32_t)mj_ratio((int32_t)bps, (int32_t)unit) * per), (int32_t)hz) + pad));
    const u128 by = spu_csflt(F(hz), 155), n = spu_fm(spu_csflt(F(per), 155), F(0x447A0000u)), r = spu_fi(by, spu_frest(by)), q = spu_fm(n, r);
    HSW(H + 84, spu_fma(spu_fnms(q, by, n), r, q)._u32[0]); return 1;
}
/* --- finding frames: what was read of one that turns out wrong or short is given back --- */
static uint32_t mj_back(uint8_t* ls, uint32_t P, uint32_t was) {
    const int32_t n = (int32_t)HW(P + 24);
    if (n > 0) { HSW(P + 24, 0); HSW(P + 16, HW(P + 16) + n); HSW(P + 28, (HW(P + 28) - n) & (HW(P + 12) - 1)); }
    return was;
}
static uint32_t mj_next(uint8_t* ls, uint32_t P) {              /* 10B38: the next frame has to be here */
    HSW(P + 140, 0); HSW(P + 24, 0); const uint32_t h = mj_word(ls, P);
    if ((h & MJ_SAME) != HW(P + 132) || !mj_header(ls, P + 44, h)) return mj_back(ls, P, MJ_NOT);
    const int32_t size = (int32_t)HW(P + 124), have = (int32_t)HW(P + 16);
    if (size > have + 32) return mj_back(ls, P, MJ_MORE);
    if (HW(P + 136)) {                                          /* soon after the first: is another one behind it? */
        if (size <= have) { if (size > 32) mj_skip(ls, P, (uint32_t)size - 32); if ((mj_word(ls, P) & MJ_SAME) != HW(P + 132)) return mj_back(ls, P, MJ_NOT); }
        if (HW(P + 136)) HSW(P + 136, HW(P + 136) - 1);
    }
    return mj_back(ls, P, 0);
}
static uint32_t mj_first(uint8_t* ls, uint32_t P) {             /* 10F08: look for two frames of a kind */
    HSW(P + 24, 0);
    while ((int32_t)HW(P + 16) > 31) {
        const uint32_t h = mj_word(ls, P);
        if (mj_header(ls, P + 44, h)) {
            const int32_t size = (int32_t)HW(P + 124); if (size > (int32_t)HW(P + 16)) return mj_back(ls, P, MJ_LOST);
            if (size > 32) mj_skip(ls, P, (uint32_t)size - 32);
            if (!((mj_word(ls, P) ^ h) & MJ_SAME)) { HSW(P + 132, h & MJ_SAME); HSW(P + 136, 10); return mj_back(ls, P, 0); }
        }
        HSW(P + 140, HW(P + 140) + 1); const int32_t n = (int32_t)HW(P + 24) - 1;     /* one bit further */
        if (n > 0) { HSW(P + 16, HW(P + 16) + n); HSW(P + 28, (HW(P + 28) - n) & (HW(P + 12) - 1)); }
        HSW(P + 24, 0);
    }
    return MJ_LOST;
}
static uint32_t mj_find(uint8_t* ls, uint32_t P) {              /* 11428 */
    const uint32_t was = HW(P + 144); if (was == (uint32_t)MJ_END) return was;
    const int on = !was || was == (uint32_t)MJ_MORE;             /* (bits come from the job: P has no source of its own, +4) */
    uint32_t now = (int32_t)HW(P + 16) <= 31 ? on ? MJ_MORE : MJ_LOST : on ? mj_next(ls, P) : mj_first(ls, P);
    if (HB(P + 32) && (now == (uint32_t)MJ_LOST || now == (uint32_t)MJ_MORE)) now = MJ_END;
    HSW(P + 144, now); return now;
}
/* --- the frame decoder S and the rest of O --- */
static void mj_quiet(uint8_t* ls, uint32_t S, int all) {        /* 0B668: forget what was heard */
    mj_empty(ls, S + 9080); if (!all) return;
    mj_zero(ls, S + 48 + 220, 4608); mj_zero(ls, S + 4884, 4096); HSW(S + 4880, 32); mj_zero(ls, S + 10380, 3 * 4608);
}
static void mj_tell(uint8_t* ls, uint32_t O, uint32_t how) {    /* 11EA8 */
    const uint32_t H = O + 96, ch = HW(H + 68), hz = HW(H + 72);
    HSW(O, HW(H + 16)); HSW(O + 4, HW(H + 64)); HSW(O + 8, HW(H + 76)); HSW(O + 12, HW(H + 24)); HSW(O + 16, ch); HSW(O + 20, hz); HSW(O + 24, HW(O + 26472) ? 1 : ch);
    HSW(O + 28, spu_rotma(F(hz), F(0u - HW(O + 26464)))._u32[0]); HSW(O + 32, HW(O + 26468) ? 8 : 16); HSW(O + 36, HW(H + 80)); HSW(O + 40, HW(H + 84));
    HSW(O + 44, how == 0x41010001u); HSW(O + 48, how == 0x41010002u);
}
static uint32_t mj_object(const uint8_t* ls, uint32_t h, uint32_t tag) { return h && HW(h) == HW(tag) ? HW(h + 4) : 0; }        /* 15258 */
/* 153D8: a frame of decoder r3: r4 samples, r5 room, r6 -> bytes, r7 r8 the frame's own bytes and -> how many, r9 r10 r11 */
int mj_decode(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t O = mj_object(ls, HR(3), 0x1D7D0), out = HR(4), got = HR(6); if (!O) return 0;
    const u128 lr = ctx->gpr[0], a[5] = { ctx->gpr[7], ctx->gpr[8], ctx->gpr[9], ctx->gpr[10], ctx->gpr[11] }, was = hk_frame(ctx, 368);
    if (got) HSW(got, 0);
    uint32_t how = mj_find(ls, O + 52);
    if ((how & 0xC0000000u) == 0x40000000u || !(how & 0xC0000000u)) {
        if (out) { for (int i = 0; i < 5; i++) ctx->gpr[8 + i] = a[i]; mx_call(ctx, 0xB758, 0x121C0, O + 200, out, HR(5), got, 1); how = HR(3); }
        mj_tell(ls, O, how);
    } else if (how == (uint32_t)MJ_END) HB(O + 26476) = 1;
    else if (how == (uint32_t)MJ_NOT) mj_quiet(ls, O + 200, 1);
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, how);
}
/* 15D10: a stream's object to *r3 */
int mj_make(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t to = HR(3), kind = HR(4), D = mj_new(ls, 9356);
    HSW(to, D); HSW(D + 8, 0); HSW(D + 12, 0); HSW(D + 16, 0); HSW(D + 20, 0); HSW(D + 9244, 0); HSW(D + 9248, 0); HSW(D + 9252, 0); HSW(D + 9256, 1); mj_zero(ls, D + 9260, 96);
    /* the encoder nobody asks for */
    uint32_t h = mj_new(ls, 8), o; HSW(h, HW(0x1D7E0)); o = mj_new(ls, 232); HB(o) = 0; HB(o + 1) = 0; HSW(o + 68, 0); HSW(o + 72, ~0u); HSW(o + 112, 0); mj_zero(ls, o + 4, 28); HSW(h + 4, o); HSW(D + 4, h);
    /* the decoder */
    h = mj_new(ls, 8); HSW(h, HW(0x1D7D0)); o = mj_new(ls, 26480); mj_zero(ls, o, 52);
    const uint32_t P = o + 52, S = o + 200, N = S + 9080;
    HSW(P, 0x1CC58); HSW(P + 4, 0); HSW(P + 8, 8192); HSW(P + 12, 65536); HSW(P + 36, mj_new(ls, 8192)); HB(P + 40) = 1; mj_empty(ls, P);
    HSW(P + 44, 0x1CC78); mj_zero(ls, P + 48, 84); HSW(P + 144, MJ_LOST); HSW(P + 132, 0); HSW(P + 136, 0); HSW(P + 140, 0);
    HSW(S, 0x1C938); HSW(S + 4, 0x169B8); HSW(S + 8, 0); HSW(S + 12, 0x16878); HSW(S + 20, S + 4); HSW(S + 24, 0x16898); HSW(S + 28, 1); HSW(S + 32, 0); HSW(S + 36, 0x16898); HSW(S + 40, 0); HSW(S + 44, 0);
    HSW(S + 48 + 216, S + 9040); HSW(S + 48 + 4828, 0); HSW(S + 4880 + 4100, S + 9040); HSW(S + 4880 + 4104, 0); HSW(S + 4880 + 4108, 0); HSW(S + 4880 + 4112, 0);
    HSW(S + 8996, N); mj_zero(ls, S + 9000, 12); HB(S + 9012) = 1; mj_zero(ls, S + 9013, 4); mj_zero(ls, S + 9020, 16); HSW(S + 9036, 1); HSW(S + 9076, P);
    HSW(N, 0x16858); HSW(N + 4, 0); HSW(N + 8, 2048); HSW(N + 12, 16384); HSW(N + 36, S + 24216); HB(N + 40) = 0;
    HSW(S + 24204, 0); HSW(S + 24208, 0); HSW(S + 24212, 0); HSW(o + 26464, 0); HSW(o + 26468, 0); HSW(o + 26472, 0); HB(o + 26476) = 0; mj_quiet(ls, S, 1); HSW(h + 4, o); HSW(D, h);
    /* first and last sample */
    HSW(D + 20, 1); h = mj_new(ls, 24); HSW(D + 16, h); mj_zero(ls, h, 24); HSW(h + 8, 1);
    if (!kind) return hk_give(ctx, 0);
    mj_zero(ls, D + 24, 9216); HSW(D + 9240, 9216); h = mj_new(ls, 8228); mj_zero(ls, h, 8228); HSW(D + 8, h); HSW(h + 8036, 1); HSW(h + 8060, kind); HSW(h + 6900 + 1052, ~0u); HSW(D + 9248, 1);
    return hk_give(ctx, 0);
}
/* --- the job --- */
static uint32_t mj_cut(uint8_t* ls, uint32_t q, uint32_t n, uint32_t ch, uint32_t out) {       /* only from the first to the last sample; returns how many words */
    if (HW(q + 8)) { HSW(q + 12, HW(q)); HSW(q + 8, 0); }
    if (HW(q + 20) == 1 || !ch) return 0;
    n /= ch; const uint32_t all = HW(q + 4), at = HW(q + 16), skip = HW(q + 12), last = all <= n + at; uint32_t k;
    if (!last && n <= skip) { HSW(q + 12, skip - n); return 0; }
    k = last ? all - at : n - skip; memmove(ls + (out & 0x3FFFFu), ls + ((out + 4 * skip * ch) & 0x3FFFFu), 4 * k * ch);
    if (last) { HSW(q + 20, 1); HSW(q + 16, all); } else { HSW(q + 16, at + k); HSW(q + 12, 0); }
    return k * ch;
}
static uint32_t mj_frame(spu_context* ctx) {                    /* 04588 */
    uint8_t* const ls = ctx->ls; const uint32_t D = HW(MJ_D), out = HW(MJ_OUT), tail = HW(MJ_TAIL_TO), channels = HW(MJ_CHANNELS); uint32_t how, words;
    HS1(MJ_KIND, HW(MJ_WAY) && HW(MJ_RATE) != 48000 && HW(MJ_RATE) != 44100 ? 0 : 2); HS1(MJ_REST, 0);
    if (HW(D + 9252)) return 15;
    const uint32_t O = mj_object(ls, HW(D), 0x1D7D0); if (O) HS1(MJ_TAKEN, mj_feed(ls, O + 52, HW(MJ_IN) + HW(MJ_FROM), HW(MJ_BYTES)));
    for (int i = (int32_t)channels > 2 && HW(MJ_SECOND) ? 0 : 1; i < 2; i++) {
        ctx->gpr[8] = F(MJ_REST); ctx->gpr[9] = F(HW(D + 20)); ctx->gpr[10] = F(HW(D + 16)); ctx->gpr[11] = F(HW(D + 16) + 4);
        mx_call(ctx, 0x153D8, i ? 0x4750 : 0x46B0, HW(D), i ? out : out + 17408, 9216, MJ_MADE, MJ_TAIL); how = HR(3);
        if (how >> 30 == 3) return 8;
        if (!i) { HSW(D + 9240, HW(MJ_MADE)); HSW(D + 9244, how); HSW(D + 9248, 0); }
    }
    if (how - 0x81010003u <= 1) { HSW(D + 9252, 1); if (!HW(D + 8)) return 15; mx_call(ctx, 0x152B8, 0x47CC, HW(D), MJ_TAIL, MJ_REST, 0, 0); }
    words = HW(MJ_MADE) >> 2;
    if (HW(D + 20) && (int32_t)channels <= 2 && HW(HW(D + 16) + 4) + 1 > 1) words = mj_cut(ls, HW(D + 16), words, channels, out);
    HS1(MJ_SAMPLES, words);
    if (tail) { if (HW(D + 9252) == 1 || how == (uint32_t)MJ_NOT) HS1(MJ_REST, 0); else memmove(ls + (tail & 0x3FFFFu), ls + MJ_TAIL, HW(MJ_REST)); }
    HS1(MJ_KIND, 0); if (HW(D + 8)) memmove(ls + ((out + 9216) & 0x3FFFFu), ls + MJ_TAIL, 8192);
    return 0;
}
static void mj_put(spu_context* ctx, uint32_t at, uint32_t ea, uint32_t size, uint32_t tag) {
    for (size = (size + 15) & ~15u; size; ) { const uint32_t n = size > 16384 ? 16384 : size; spu_wrch(ctx, MFC_TagID, nj_splat(tag)); hk_dma(ctx, at, ea, n, 0x20); at += n; ea += n; size -= n; }
}
static void mj_send(spu_context* ctx, uint32_t how) {           /* 04368: the numbers, then samples and decoder */
    uint8_t* const ls = ctx->ls; const uint32_t to = HW(MJ_KEEP) - 1024, D = HW(MJ_D), q = HW(D + 8), out = HW(MJ_OUT), ea = HW(MJ_OUT_EA), tag = HW(MJ_TAG_OUT);
#define SAY(at, v) HSW(to + (at), spu_csflt(F(v), 155)._u32[0])
    SAY(0, how); SAY(4, HW(MJ_TAKEN)); SAY(8, HW(MJ_SAMPLES)); SAY(12, HW(MJ_KIND)); SAY(16, HW(MJ_REST)); HSW(to + 20, D); SAY(24, q ? HW(q + 7944) : 0); SAY(28, q ? HW(q + 7948) : 0);
    SAY(32, HW(MJ_MADE)); SAY(36, HW(D + 9240));
#undef SAY
    mj_put(ctx, out, ea, 4 * HW(MJ_SAMPLES), tag); if ((int32_t)HW(MJ_CHANNELS) > 2) mj_put(ctx, out + 9216, ea + 9216, HW(D + 9240) + 8192, tag);
    mj_put(ctx, to, HW(MJ_KEEP_EA), 0xB110, HW(MJ_TAG_KEEP)); hk_fence(ctx, tag); hk_fence(ctx, HW(MJ_TAG_KEEP)); ctx->int_enable = 1;
}
/* 04588: the frame and what is sent back */
int mj_play(spu_context* ctx) { const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 192); const uint32_t how = mj_frame(ctx); mj_send(ctx, how); ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, how); }
/* 16040: the job from its start: r3 what the kernel offers { +34 a buffer, +44 .. } */
int mj_job(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t job = HR(3);
    if (HR(4) || HW(0x1DA00) != ~0u || HW(0x1DA0C)) return 0;    /* nothing to run before or after */
    const uint32_t began = spu_rdch(ctx, SPU_RdDec)._u32[0]; const u128 lr = ctx->gpr[0]; HSQ(MJ_JOB, ctx->gpr[3]); HSQ(MJ_JOB + 16, F(0)); mj_zero(ls, MJ_BLANK, MJ_BLANK_END - MJ_BLANK);
    const u128 was = hk_frame(ctx, 320); uint32_t v[2], tag[2];
    for (uint32_t i = 0; i < 2; i++) { ctx->int_enable = 0; mx_call(ctx, HW(job + 52), i ? 0x51D8 : 0x51A4, 0, 1 + i, 0, 1, 0); tag[i] = HR(3) & 0xFFFF; v[i] = ctx->gpr[3]._u32[1] >> 16 << 2; ctx->int_enable = 1; }
    const uint32_t d = v[0] + 8192; HS1(MJ_TAG_KEEP, tag[0]); HS1(MJ_TAG_OUT, tag[1]); HS1(MJ_IN, v[0]); HS1(MJ_OUT, v[1]); HS1(MJ_TOP, v[0] + 9216); HS1(MJ_KEEP, v[0] + 9216);
    HS1(MJ_OUT_EA, HW(d + 88)); HS1(MJ_KEEP_EA, HW(d + 92)); HS1(MJ_SECOND, HW(d + 84)); HS1(MJ_JOB + 16, 1); const uint32_t D = HW(d + 52);
    ctx->int_enable = 0; mx_call(ctx, HW(job + 68), 0x52B4, job + 68, 0, 0, 0, 0); ctx->int_enable = 1;
    if (!D) { mx_call(ctx, 0x15D10, 0x4330, MJ_D, 6, 0, 0, 0); HS1(0x1DB70, 0x01000000); }
    else { HS1(MJ_D, D); HS1(MJ_TOP, HW(MJ_KEEP) + 0xCEEC); }
    HS1(MJ_WAY, HW(d + 28)); HS1(0x1DAB0, HW(d + 16)); HS1(MJ_CHANNELS, HW(d + 36)); HS1(MJ_RATE, HW(d + 24)); HS1(0x1DAE0, HW(d + 56)); HS1(0x1DAF0, HW(d + 32)); HS1(0x1DB00, HW(d + 64)); HS1(0x1DB10, HW(d + 68)); HS1(0x1DB20, HW(d + 72));
    const uint32_t O = HW(MJ_D); if (HW(d + 28) == 2) { const uint32_t q = HW(O + 8); HSW(q + 7944, HW(d + 76)); HSW(q + 7948, HW(d + 80)); } else HSW(O + 8, 0);
    HS1(MJ_FROM, HW(d + 40)); HS1(MJ_BYTES, HW(d + 44));
    mj_send(ctx, mj_frame(ctx)); ctx->gpr[1] = was; ctx->gpr[0] = lr; ctx->int_enable = 0;
    return hk_give(ctx, began - spu_rdch(ctx, SPU_RdDec)._u32[0]);
}
