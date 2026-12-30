/* spu_nj_mixer.h's body; included by spu_njob.c only.
 *
 * One pass mixes a block of W(MX_N) samples. For every voice: how many source samples the block
 * needs (mx_frames), get them (mx_fetch), 16 bit to float at the output's rate (mx_decode), the
 * volume envelope (mx_envelope, mx_apply), then gains, effects and into the bus (mx_voice). */
#include "spu_ms.h"
spu_nat g_nat_mixer = { "MIXER", -1 };

enum {  /* local store. Voice header at 35A00 (0x490 bytes), voice state at 3B000 (0x930 bytes) */
    MX_N = 0x35800, MX_LOWLAT = 0x397C0, MX_NORAMP = 0x17530, MX_ALTGAIN = 0x39790, MX_PROFILE = 0x35810,
    MX_GOT = 0x175C0, MX_PUT = 0x175B0,                 /* bytes moved, for statistics */
    MX_MIX = 0x174B0,                                   /* -> the bus being mixed, 8 channels */
    MX_CHAN = 0x3BBC0, MX_NOTE = 0x3B980,               /* the voice's number; a byte for each: 1 looped, 2 silent, 3 ended */
    MX_STREAMS = 0x3588C, MX_STREAM_DATA = 0x35890,     /* main memory: records of 48 bytes; their buffers, 3 of 0x900 bytes each */
    VH_CHANNELS = 0x35A21, VH_FADING = 0x35A24, VH_FORMAT = 0x35CD0, VH_RATE = 0x35CA8, VH_DELAY = 0x35CCC,
    VH_LENGTH = 0x35C8C, VH_LOOPLEN = 0x35C90, VH_DATA = 0x35C98, VH_LOOP = 0x35CA0, VH_STREAM = 0x35D68,
    VH_POINTS = 0x35B58, VH_NPOINTS = 0x35C64, VH_SUSTAIN = 0x35C68, VH_ENVTYPE = 0x35C6C, VH_FADELEN = 0x35C60, VH_VOLUME = 0x35C70, VH_ENVPOS = 0x35C78, VH_RELEASE = 0x35B60,
    VS_LAST = 0x3B808, VS_POS = 0x3B81C, VS_ENV = 0x3B820, VS_FADE = 0x3B830, VS_FRACTION = 0x3B838, VS_ENDED = 0x3B840, VS_QUIET = 0x3B844, VS_PHASE = 0x3B8E8,
    MX_VOLUMES = 0x3BB80, MX_GAINS = 0x1F800,           /* the envelope's four values; last block's gains */
    MX_ONE = 0x1D800, MX_SUM = 0x19800, MX_ROOM = 0x1B800, MX_CHANNELS = 0x21800
};
#define W(a) nj_w(ls, a)
#define SW(a, v) nj_sw(ls, a, v)
#define F(a) sn_f(nj_w(ls, a))
#define SF(a, v) nj_sw(ls, a, sn_u((v) + 0.0f))
static void mx_count(uint8_t* ls, uint32_t at, uint32_t n) { SW(at, W(at) + n); }
static void mx_get(spu_context* ctx, uint32_t at, uint32_t ea, uint32_t size) { mfc_do_transfer(ctx, at, ea, size, 0x40); }
static void mx_put(spu_context* ctx, uint32_t at, uint32_t ea, uint32_t size) { mfc_do_transfer(ctx, at, ea, size, 0x20); }
/* the lifted loops do 128 bytes a pass */
static void mx_zero(uint8_t* ls, uint32_t at, int32_t quads) { if (quads > 0) memset(ls + (at & 0x3FFF0u), 0, 16u * (((uint32_t)quads + 7u) & ~7u)); }
static void mx_move(uint8_t* ls, uint32_t to, uint32_t from, int32_t quads) { if (quads > 0) memcpy(ls + to, ls + from, 16u * (((uint32_t)quads + 7u) & ~7u)); }
static uint32_t mx_sp(const spu_context* ctx) { return ctx->gpr[1]._u32[0] & 0x3FFF0u; }
/* the settings the game uses; the others never ran and are left to the lifted code */
static int mx_ok(const uint8_t* ls) {
    const uint32_t n = W(MX_N);
    return W(MX_LOWLAT) && !W(MX_NORAMP) && !W(MX_ALTGAIN) && !W(MX_PROFILE) && n >= 64 && n <= 1024 && !(n & 63) && g_spu_native_rz_active;
}

/* how many source samples one block takes at the voice's rate */
static int mx_frames(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; if (!mx_ok(ls)) return 0;
    const uint32_t n = W(MX_N), rate = W(VH_RATE); if (rate > 0x5DC00) return 0;
    const float exact = sn_f(0x37AEC33Eu) * (float)(int32_t)rate * (float)(int32_t)n;
    float want = exact; uint32_t r;
    if (rate == 48000) { r = n; want = (float)(int32_t)n; }
    else if (rate == 96000) { r = 2 * n; want = (float)(int32_t)(2 * n); }
    else r = (uint32_t)(int32_t)exact;
    float left = want - (float)(int32_t)r;
    if (rate == 24000) { r = n / 2; left = 0; }
    if (rate == 12000) { r = n / 4; left = 0; }
    left += F(VS_FRACTION);
    if (left > 1.0f) { r++; left -= 1.0f; if (r == 0x401 && W(VH_FORMAT) - 3u < 4u) r = 0x400; }
    SF(VS_FRACTION, left);
    ctx->gpr[3] = nj_splat(r); return 1;
}

/* ---- source samples ---- */
/* any address, any length. Like the original it also moves what lies behind the data */
static void mx_copy(spu_context* ctx, uint32_t dst, uint32_t ea, uint32_t size) {
    uint8_t* const ls = ctx->ls;
    const uint32_t head = dst & 15u, base = dst & ~15u, to = head ? base + 16 : dst, lead = ea & 15u, len = (lead + size + 15u) & ~15u;
    const uint32_t shift = lead + (to - dst), all = 16u * (((size >> 4) + 8u) & ~7u);
    if ((int32_t)len < 0 || to + len > 0x40000u || base + shift + all > 0x40000u) return;
    uint8_t keep[16]; memcpy(keep, ls + base, 16);
    for (uint32_t i = 0; i < len; i += 0x4000) mx_get(ctx, to + i, (ea & ~15u) + i, len - i < 0x4000 ? len - i : 0x4000);
    mx_count(ls, MX_GOT, len);
    if (shift) memmove(ls + base, ls + base + shift, all);
    memcpy(ls + base, keep, head);
}
static void mx_note(uint8_t* ls, uint8_t what) { ls[(W(MX_CHAN) + MX_NOTE) & 0x3FFFFu] = what; }
static void mx_ended(uint8_t* ls, uint32_t pos) { SW(VS_ENDED, 1); SW(VS_POS, pos); mx_note(ls, 3); }
static int mx_empty(const uint8_t* ls, uint32_t ptr64) { return !(W(ptr64) | W(ptr64 + 4)); }
/* go on by some bytes in a sample held in memory, round the loop if it has one */
static void mx_advance_sample(uint8_t* ls, uint32_t bytes) {
    const uint32_t len = W(VH_LENGTH), loop = W(VH_LOOPLEN); uint32_t pos = W(VS_POS) + bytes;
    if (mx_empty(ls, VH_DATA) || !len) { mx_ended(ls, 0); return; }
    if (len > pos) { SW(VS_POS, pos); return; }
    if (mx_empty(ls, VH_LOOP) || !loop) { mx_ended(ls, len); return; }
    pos -= len; if (pos > loop) pos = (pos - 1) % loop + 1;
    SW(VS_POS, pos); mx_note(ls, 1);
}
/* a stream's record: +0 in use, +6 no more data comes, +8 three "filled" marks, +14 lengths, +20 current
 * buffer, +28 position in it, +32 three first bytes, +38 three ends */
static int32_t mx_sh(const uint8_t* ls, uint32_t a) { return (int16_t)nj_h(ls, a); }
static void mx_advance(spu_context* ctx, uint32_t bytes) {
    uint8_t* const ls = ctx->ls; const uint32_t format = W(VH_FORMAT);
    if (format == 3) return;
    if (format != 7) { mx_advance_sample(ls, bytes); return; }
    const uint32_t rec = (mx_sp(ctx) - 0x600) & ~0x7Fu, ea = W(MX_STREAMS) + 48 * W(VH_STREAM);
    mx_get(ctx, rec, ea, 48); mx_count(ls, MX_GOT, 48);
    uint32_t cur = W(rec + 20); if (cur == 0xFFFFFFFFu || !nj_h(ls, rec)) return;
    for (int32_t left = (int32_t)bytes / (int32_t)ls[VH_CHANNELS], turns = 0; left && turns < 0x10000; turns++) {
        const uint32_t r = rec + 2 * cur;
        if (!nj_h(ls, r + 8)) { if (nj_h(ls, rec + 6) != 1) break; SW(VS_ENDED, 1); mx_note(ls, 3); }
        const int32_t from = mx_sh(ls, r + 32), end = mx_sh(ls, r + 38), pos = (int32_t)W(rec + 28);
        int32_t step = end - (pos + from); if (step > left) step = left;
        SW(rec + 28, (uint32_t)(pos + step));
        if (end <= pos + step + from) {                                  /* this buffer is used up */
            const uint32_t len = (uint32_t)mx_sh(ls, r + 14);
            SW(0x3B914, W(0x3B914) + 1); nj_sh(ls, r + 8, 0); SW(rec + 28, 0);
            SW(0x3B908, len); SW(0x3B918, W(0x3B918) + len);
            cur = cur + 1 > 2 ? 0 : cur + 1;
        }
        left -= step;
    }
    SW(rec + 20, cur); mx_put(ctx, rec, ea, 48); mx_count(ls, MX_PUT, 48);
}
/* a sample held in memory: from the voice's position on, looped, or silence behind its end */
static void mx_sample(spu_context* ctx, uint32_t bytes, uint32_t dst) {
    uint8_t* const ls = ctx->ls; const uint32_t len = W(VH_LENGTH), pos = W(VS_POS), data = W(VH_DATA + 4), loop = W(VH_LOOP + 4), looplen = W(VH_LOOPLEN);
    if (mx_empty(ls, VH_DATA) || !len) { mx_zero(ls, dst, (int32_t)(bytes + 127) >> 4); return; }
    if (pos + bytes <= len) { mx_copy(ctx, dst, data + pos, bytes); return; }
    uint32_t n = len - pos; mx_copy(ctx, dst, data + pos, n);
    if (mx_empty(ls, VH_LOOP) || !looplen) {
        const uint32_t end = dst + n, pad = -end & 15u; memset(ls + end, 0, pad);
        mx_zero(ls, end + pad, (int32_t)(bytes - n + 127) >> 4); return;
    }
    int32_t left = (int32_t)(bytes - n);
    if (left <= (int32_t)looplen) { mx_copy(ctx, dst + n, loop, (uint32_t)left); return; }
    for (int whole = 0; left > 0; whole = !whole) {
        const int32_t room = (int32_t)(whole ? len : looplen), step = room > left ? left : room;
        left -= step; mx_copy(ctx, dst + n, whole ? data : loop, (uint32_t)step); n += (uint32_t)step;
    }
}
static int mx_fetch(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t count = ctx->gpr[3]._u32[0], dst = ctx->gpr[4]._u32[0], ch = ls[VH_CHANNELS], format = W(VH_FORMAT);
    if (!mx_ok(ls) || count > 0x1000 || !ch || ch > 8 || W(VH_RATE) > 0x5DC00 || (format > 2 && format != 7) || (dst & 15) || dst > 0x30000 || (W(0x3B818) && W(VH_DELAY))) return 0;
    uint32_t bytes = format < 2 ? 2 * count * ch + 8 * ch : format == 2 ? 4 * count * ch + 16 * ch : 0;
    if (bytes > 0xC000) return 0;
    if (format == 7) {
        if (ch > 2 || 2 * count + 64 > 0x1000) return 0;
        const uint32_t rec = (mx_sp(ctx) - 0x600) & ~0x7Fu, ea = W(MX_STREAMS) + 48 * W(VH_STREAM);
        mx_get(ctx, rec, ea, 48); mx_count(ls, MX_GOT, 48);
        uint32_t cur = W(rec + 20), pos = W(rec + 28);
        if (cur == 0xFFFFFFFFu || !nj_h(ls, rec)) { memset(ls + dst, 0, 0x4000); return 1; }
        uint32_t from[2]; for (uint32_t c = 0; c < 2; c++) from[c] = W(MX_STREAM_DATA) + 0x1B00 * W(VH_STREAM + 4 * c);
        memset(ls + dst, 0, 0x1000 * ch);
        uint32_t left = 2 * count + 64, done = 0;
        for (int turns = 0; left; turns++) {
            const uint32_t r = rec + 2 * cur;
            if (!nj_h(ls, r + 8)) {                       /* nothing there yet: silence (over what mx_copy moved) */
                const uint32_t odd = done & 15u, quads = (done - odd) >> 4;
                for (uint32_t c = 0; c < ch; c++) { memset(ls + dst + done + 0x1000 * c, 0, odd); memset(ls + ((dst + done + odd + 0x1000 * c) & ~15u), 0, 16 * quads); }
                break;
            }
            const int32_t avail = mx_sh(ls, r + 38) - mx_sh(ls, r + 32) - (int32_t)pos;
            const uint32_t step = (int32_t)left > avail ? (uint32_t)avail : left;
            for (uint32_t c = 0; c < ch; c++) mx_copy(ctx, dst + done + 0x1000 * c, from[c] + 0x900 * cur + pos + (uint32_t)mx_sh(ls, r + 32), step);
            left -= step; done += step; pos = 0; cur = cur + 1 > 2 ? 0 : cur + 1;
            if (turns > 64) break;
        }
        mx_put(ctx, rec, ea, 48); mx_count(ls, MX_PUT, 48);
    }
    if (W(VS_ENDED)) mx_zero(ls, dst, (int32_t)((bytes >> 2) + 31) >> 2);
    else if (bytes) mx_sample(ctx, bytes, dst);
    return 1;
}

/* ---- 16 bit to float, at the output's rate ---- */
static __m128i mx_pick(const uint8_t* p, __m128i which) { return _mm_unpacklo_epi64(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p), which), _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(p + 16)), which)); }
static __m256 mx_s16(const uint8_t* p) {
    const __m128i v = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p), _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14));
    return _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(v)), _mm256_set1_ps(1.0f / 32768.0f));
}
static int mx_decode(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t to = ctx->gpr[3]._u32[0], in = ctx->gpr[4]._u32[0], count = ctx->gpr[5]._u32[0];
    const uint32_t ch = ls[VH_CHANNELS], format = W(VH_FORMAT);
    if (!mx_ok(ls) || !count || count > 0x1000 || !ch || ch > 8 || (format > 2 && format != 7) || (ch > 2 && format != 7) || ((to | in) & 15) || to > 0x40000 - 0x1000 * ch || in > 0x40000 - 0x1000 * ch || !(to >= in + 0x1000 * ch || in >= to + 0x1000 * ch)) return 0;
    const uint32_t n = W(MX_N), some = (count + 24) * ch; if (some > 0x1000 * ch) return 0;
    const float step = sn_f(0x37AEC33Eu) * (float)(int32_t)W(VH_RATE);
    const int resample = n != count && n / 2 != count && n / 4 != count;
    if (resample) for (uint32_t c = 0; c < ch; c++) {
        const float p = F(VS_PHASE + 4 * c);
        if (nj_key(sn_u(p)) < 0 || nj_key(sn_u(step)) < 0 || !(p < 16.0f) || !(step * (float)n < 1900.0f)) return 0;
    }
    if (format == 1) for (uint32_t i = 0; i < 16 * (((some >> 3) + 7) & ~7u); i += 2) { const uint8_t t = ls[to + i]; ls[to + i] = ls[to + i + 1]; ls[to + i + 1] = t; }
    if (format == 2) {
        for (uint32_t i = 0; i < 8 * (((some >> 2) + 7) & ~7u); i += 8) {
            const u128 a = spu_cflts(nj_q(ls, in + 2 * i), 0x8E);
            for (uint32_t k = 0; k < 4; k++) nj_sh(ls, in + i + 2 * k, a._u32[k] >> 16);
        }
        mx_move(ls, to, in, (int32_t)some >> 3);
    }
    if (format != 7) {                                       /* channels apart */
        const uint32_t quads = (count + 24) >> 3;
        if (ch == 1) mx_move(ls, in, to, (int32_t)quads);
        else for (uint32_t i = 0; i < ((quads + 3) & ~3u); i++) {
            const uint8_t* s = ls + to + 32 * i;
            const __m128i l = mx_pick(s, _mm_setr_epi8(0, 1, 4, 5, 8, 9, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1)), r = mx_pick(s, _mm_setr_epi8(2, 3, 6, 7, 10, 11, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1));
            _mm_storeu_si128((__m128i*)(ls + in + 16 * i), l); _mm_storeu_si128((__m128i*)(ls + in + 0x1000 + 16 * i), r);
        }
    }
    const uint32_t wide = format == 2 ? 2 : 1;
    for (uint32_t c = 0; c < ch; c++) {
        const uint32_t s = in + 0x1000 * c, d = to + 0x1000 * c, end = s + 2 * (count - 1);
        if (!resample) {
            if (n == count) { nj_sh(ls, VS_LAST + 2 * c, nj_h(ls, end)); for (uint32_t i = 0; i < n; i += 8) sn_st(ls + d + 4 * i, mx_s16(ls + s + 2 * i)); }
            else if (n / 2 != count) {                       /* a quarter: three between every two */
                for (uint32_t i = 0; i < n / 4; i++) {
                    const float a = (float)(int16_t)nj_h(ls, s + 2 * i) * (1.0f / 32768.0f), d = ((float)(int16_t)nj_h(ls, s + 2 * i + 2) * (1.0f / 32768.0f) - a) * 0.25f, dd = d + d;
                    SF(to + 0x1000 * c + 16 * i, a); SF(to + 0x1000 * c + 16 * i + 4, d + a); SF(to + 0x1000 * c + 16 * i + 8, dd + a); SF(to + 0x1000 * c + 16 * i + 12, d + dd + a);
                }
                nj_sh(ls, VS_LAST + 2 * c, nj_h(ls, end));
            }
            else {                                       /* half the rate: a sample halfway between every two */
                for (uint32_t i = 0; i < n / 2; i += 8) {
                    const __m256 a = mx_s16(ls + s + 2 * i), m = _mm256_mul_ps(_mm256_add_ps(a, mx_s16(ls + s + 2 * i + 2)), _mm256_set1_ps(0.5f));
                    const __m256 lo = _mm256_unpacklo_ps(a, m), hi = _mm256_unpackhi_ps(a, m);
                    sn_st(ls + d + 8 * i, _mm256_permute2f128_ps(lo, hi, 0x20)); sn_st(ls + d + 8 * i + 32, _mm256_permute2f128_ps(lo, hi, 0x31));
                }
                nj_sh(ls, VS_LAST + 2 * c, nj_h(ls, end));
            }
            SW(VS_PHASE + 4 * c, 0); mx_advance(ctx, 2 * wide * count);
        } else {
            nj_sh(ls, s - 2, nj_h(ls, VS_LAST + 2 * c));
            const __m128 st = _mm_set1_ps(step), st4 = _mm_mul_ps(st, _mm_set1_ps(4.0f));
            float p[4]; p[0] = F(VS_PHASE + 4 * c) + 7.0f; for (int i = 1; i < 4; i++) p[i] = step + p[i - 1];
            __m128 ph[4]; ph[0] = _mm_loadu_ps(p); for (int i = 1; i < 4; i++) ph[i] = _mm_add_ps(ph[i - 1], st4);
            rs_calc(ls, ls + d, s - 16, n / 16, ph, st4);
            const float at = _mm_cvtss_f32(ph[0]); const int32_t whole = (int32_t)at;
            mx_advance(ctx, (uint32_t)(whole - 7) * 2 * wide);
            SF(VS_PHASE + 4 * c, at - (float)whole); nj_sh(ls, VS_LAST + 2 * c, nj_h(ls, end));
        }
    }
    return 1;
}

/* ---- volume envelope: four values a block ---- */
static int mx_envelope(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; if (!mx_ok(ls)) return 0;
    const uint32_t part = W(MX_N) / 4, points = W(VH_NPOINTS); if (points > 64) return 0;
    if (W(VS_ENV + 8) == 0xBEEF) SW(VS_ENV + 8, W(VH_RELEASE));
    int32_t t = spu_cflts(nj_splat(W(VS_ENV + 12)), 173)._s32[0];
    const float fade = spu_cuflt(nj_splat(W(VH_FADELEN)), 155)._f32[0];
#define AT(i) W(VH_POINTS + 8 * (i))
#define VALUE(i) F(VH_POINTS + 4 + 8 * (i))
    for (uint32_t k = 0; k < 4; k++) {
        if (!points) SW(VH_VOLUME, 0x3F800000);
        else if (W(VS_ENV) == W(VS_ENV + 4)) SW(VH_VOLUME, W(VH_POINTS + 8 * points - 12));      /* at its end */
        else {
            uint32_t next = W(VS_ENV + 4), len = W(VS_ENV + 8);
            const float a = VALUE(W(VS_ENV)), b = VALUE(next), l = (float)(int32_t)len; float v = a;
            if (len) {
                float d = (b - a) * (float)t;
                if (W(VH_ENVTYPE) == 1) d *= 1.0f - sn_f(sn_div(nj_splat(sn_u((float)((int32_t)len - t))), nj_splat(sn_u(l))));
                v = a + sn_f(sn_div(nj_splat(sn_u(d + 0.0f)), nj_splat(sn_u(l))));
            }
            SF(VH_VOLUME, v); SW(VH_ENVPOS + 16, W(VH_VOLUME));
            t += (int32_t)part;
            for (int turns = 0; (int32_t)len <= t && turns < 4096; turns++) {                     /* on to the next section */
                uint32_t from = next, to = next + 1; t -= (int32_t)len;
                if (to == points) {
                    from = W(VH_SUSTAIN); to = W(VH_ENVPOS);
                    if (from == to) {
                        SW(VS_ENV + 8, 1); SW(VS_ENV, to); SW(VS_ENV + 4, to); SW(VH_VOLUME, W(VH_POINTS + 8 * points - 12)); SW(VH_VOLUME + 4, to); t = 0;
                        break;
                    }
                }
                len = AT(to); SW(VH_VOLUME + 4, to); SW(VS_ENV + 8, len); SW(VS_ENV, from); SW(VS_ENV + 4, to); next = to;
            }
        }
        if (ls[VH_FADING]) {
            const float f = F(VS_FADE) + 128.0f; SF(VS_FADE, f);
            SF(VS_FADE + 4, f > fade ? 0.0f : 1.0f - sn_f(sn_div(nj_splat(sn_u(f + 0.0f)), nj_splat(sn_u(fade)))));
        }
        SF(VH_VOLUME, F(VS_FADE + 4) * F(VH_VOLUME));
        if (!nj_key(W(VS_FADE + 4))) mx_note(ls, 2);
        SW(MX_VOLUMES + 4 * k, W(VH_VOLUME));
    }
#undef AT
#undef VALUE
    SF(VS_ENV + 12, (float)t); SW(VS_FADE + 12, W(VH_VOLUME));
    ctx->gpr[3] = nj_splat(4); return 1;
}
static int mx_apply(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t at = ctx->gpr[3]._u32[0], ch = ls[VH_CHANNELS], part = W(MX_N) / 4;
    if (!mx_ok(ls) || !W(0x3BC18) || (part & 31) || (at & 15) || ch > 8 || at > 0x40000 - 0x1000 * ch) return 0;
    for (uint32_t c = 0; c < ch; c++) for (uint32_t k = 0; k < 4; k++) {
        const __m256 g = _mm256_set1_ps(F(MX_VOLUMES + 4 * k)); uint8_t* p = ls + at + 0x1000 * c + 4 * part * k;
        for (uint32_t i = 0; i < 4 * part; i += 32) sn_st(p + i, _mm256_mul_ps(sn_ld(p + i), g));
    }
    SW(0x3B90C, ch ? W(MX_VOLUMES + 12) : W(0x3B90C)); return 1;
}

/* ---- effects ---- */
static void mx_call(spu_context* ctx, uint32_t fn, uint32_t link, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    ctx->gpr[3] = nj_splat(a); ctx->gpr[4] = nj_splat(b); ctx->gpr[5] = nj_splat(c); ctx->gpr[6] = nj_splat(d); ctx->gpr[7] = nj_splat(e);
    ctx->pc = fn; ctx->gpr[0] = spu_link(link);
    const int32_t image = (int32_t)ctx->image_id;
    ctx->host_depth++; spu_indirect_branch(ctx); spu_drain_call(ctx, link); ctx->host_depth--;
    spu_img_restore(ctx, image);
}
/* the effect programs: modules of 0xC0 bytes each at 39800, with up to 15 ids at +0, at +60 where each
 * one's program starts, at +120 where in that the function is that describes it, at +184 how many */
static int mx_module(const uint8_t* ls, uint32_t id, uint32_t* slot) {
    int m = -1; const uint32_t all = W(0x35970);
    for (uint32_t i = 0; i < all && i < 9; i++) for (uint32_t k = 0, n = W(0x398B8 + 0xC0 * i); k < n && k < 46; k++) if (W(0x39800 + 0xC0 * i + 4 * k) == id) { m = (int)i; *slot = k; }
    return m;
}
typedef struct { uint32_t off, state, signal, room, quiet, flag, whole, list, pass; } mx_chain;
static int mx_chain_ok(const uint8_t* ls, const mx_chain* c) {
    uint32_t k;
    for (uint32_t i = 0; i < 8; i++) if (!nj_b(ls, c->off + i) && W(c->list + 4 * i) != 0xFFFFFFFFu && mx_module(ls, W(c->list + 4 * i), &k) < 0) return 0;
    return 1;
}
/* up to eight effects one after the other. whole: one channel in, one out, from buffer to buffer;
 * else eight channels where they are, each effect with a set of channels in and out for each instance.
 * Returns where the sound is. */
static uint32_t mx_run_chain(spu_context* ctx, const mx_chain* c) {
    uint8_t* const ls = ctx->ls; const u128 sp = ctx->gpr[1]; const uint32_t fr = sp._u32[0] - 560, info = fr + 0x30, n = W(MX_N), len = 4 * n;
    uint32_t in = c->signal, out = c->room, any = 0; int first = 1, tables = 0;
    ctx->gpr[1] = nj_splat(fr);
    SW(info + 8, c->quiet); SW(info + 12, 0x6088); SW(info + 16, 0x5A78); SW(info + 20, W(0x174C0)); SW(info + 28, 0x16240); SW(info + 40, 1); SW(info + 44, n);
    for (uint32_t i = 0; i < 8; i++) {
        const uint32_t id = W(c->list + 4 * i), state = c->state + 0x100 * i; uint32_t slot = 0;
        if (nj_b(ls, c->off + i) || id == 0xFFFFFFFFu) continue;
        if (!tables) { mx_get(ctx, W(0x174C0), W(0x3BC00), 4096); tables = 1; }
        const uint32_t m = (uint32_t)mx_module(ls, id, &slot), rec = 0x39800 + 0xC0 * m + 4 * slot;
        if (W(0x35EA0) != m) { mx_get(ctx, 0x35F00, W(0x35968) + 0x3000 * m, 0x3000); SW(0x35EA0, m); }
        const uint32_t about = W(rec + 60) + 0x35F00 + W(rec + 120);
        ctx->gpr[8] = nj_splat(about); mx_call(ctx, about, 0x3CF8, fr + 0x20, 0, 0, 0, 0);
        const uint32_t reset = W(fr + 0x20), process = W(fr + 0x24);
        ls[(info + 24) & 0x3FFFFu] = (uint8_t)first;
        if (W(state + 0xFC) == 1 && reset) { mx_call(ctx, reset, 0x3EB0, state, c->room + 0x2000, info, 0, 0); SW(state + 0xFC, 0); }
        first = 0;
        if (W(fr + 0x28) != c->pass) continue;
        if (c->whole) {
            SW(info, 0xFFFFFFFFu); SW(info + 32, 0); SW(info + 36, 0);
            if (process) { mx_call(ctx, process, 0x45E0, in, out, state, c->room + 0x2000, info); any += ctx->gpr[3]._u32[0]; }
            const uint32_t t = in; in = out; out = t;
            const u128 q = nj_q(ls, info + 32);
            for (uint32_t k = 0; k < 4; k++) { SW(0x3BBD0 + 4 * k, W(0x3BBD0 + 4 * k) + q._u32[k]); SW(0x397D0 + 4 * k, W(0x397D0 + 4 * k) + q._u32[(k + 1) & 3]); }
            continue;
        }
        for (uint32_t k = 0; k < 8; k++) {
            const uint32_t sets = W(0x3BD00) + 8 * i + k, from = nj_b(ls, sets + 0xB58), to = nj_b(ls, sets + 0xB98);
            if (!(from | to)) continue;
            if (!from) memset(ls + out, 0, len);
            int one = 1;
            for (uint32_t j = 0; j < 8; j++) if (from >> j & 1) {
                const uint8_t* s = ls + in + j * len;
                if (one) memcpy(ls + out, s, len); else for (uint32_t a = 0; a < len; a += 32) sn_st(ls + out + a, _mm256_add_ps(sn_ld(s + a), sn_ld(ls + out + a)));
                one = 0;
            }
            SW(info, k); SW(info + 32, 0); SW(info + 36, 0); ls[(info + 4) & 0x3FFFFu] = (uint8_t)from; ls[(info + 5) & 0x3FFFFu] = (uint8_t)to;
            if (process) { mx_call(ctx, process, 0x44E0, out, out + 0x1000, state, c->room + 0x2000, info); any += ctx->gpr[3]._u32[0]; }
            const u128 q = nj_q(ls, info + 32);
            for (uint32_t j = 0; j < 4; j++) { SW(0x3BBD0 + 4 * j, W(0x3BBD0 + 4 * j) + q._u32[j]); SW(0x397D0 + 4 * j, W(0x397D0 + 4 * j) + q._u32[(j + 1) & 3]); }
            for (uint32_t j = 0; j < 8; j++) if (to >> j & 1) memcpy(ls + in + j * len, ls + out + 0x1000, len);
        }
    }
    if (any) SW(c->flag, 1);
    if (tables) mx_put(ctx, W(0x174C0), W(0x3BC00), 4096);
    ctx->gpr[1] = sp; return in;
}
static int mx_effects(spu_context* ctx) {
    const u128* g = ctx->gpr; const mx_chain c = { g[3]._u32[0], g[4]._u32[0], g[5]._u32[0], g[6]._u32[0], g[7]._u32[0], g[8]._u32[0], g[9]._u32[0], g[10]._u32[0], g[11]._u32[0] };
    if (!mx_ok(ctx->ls) || !mx_chain_ok(ctx->ls, &c)) return 0;
    ctx->gpr[3] = nj_splat(mx_run_chain(ctx, &c)); return 1;
}

/* ---- a voice into its bus ---- */
static u128 mx_x(uint32_t a, uint32_t b) { return nj_splat(sn_u(sn_f(a) * sn_f(b) + 0.0f)); }
static int mx_voice(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const u128* g = ctx->gpr; const u128 sp = g[1];
    const uint32_t pass = g[3]._u32[0], last = g[4]._u32[0], bus = g[6]._u32[0], voice = g[7]._u32[0], start = g[8]._u32[0];
    const uint32_t n = W(MX_N), len = 4 * n, ch = ls[VH_CHANNELS], mix = W(MX_MIX), fr = sp._u32[0] - 832, gains = W(0x35980) + 0x240 * voice;
    const mx_chain c = { 0x35CBA, 0x3B000, MX_SUM, MX_ROOM, W(VS_QUIET) + (W(VS_ENDED) != 0), fr + 0xE0, 1, 0x35A00, pass };
    if (!mx_ok(ls) || pass != 1 || !last || ch > 8 || bus > 31 || (mix & 15) || mix < 0x22800 || mix > 0x35800 - 8 * len || !mx_chain_ok(ls, &c)) return 0;
    const int routed = W(0x35D64) == 1;
    SW(fr + 0xE0, 0);
    mx_get(ctx, MX_GAINS, gains, 0x240); mx_count(ls, MX_GOT, 0x240 + 0x800);
    for (uint32_t i = 0; i < ch; i++) {
        mx_move(ls, MX_ONE, MX_CHANNELS + 0x1000 * i, (int32_t)n >> 2);
        if (start) SW(0x3B818, 0);
        const uint32_t g0 = W(i ? 0x35E10 + 4 * i : 0x35CB4), was = MX_GAINS + 0x120 + 4 * i;
        if (!i) memset(ls + MX_SUM, 0, len);
        ms_gain(ls, nj_splat(g0), nj_splat(W(was)), MX_ONE, MX_SUM, (int32_t)n); SW(was, g0);
        if (ls[0x35CB9] || !routed) continue;                /* the dry sound, straight into the bus */
        for (uint32_t b = 0; b < 8; b++) {
            const uint32_t to = W(0x35A58 + 32 * i + 4 * b), at = MX_GAINS + 0x20 + 32 * i + 4 * b, old = W(at);
            if (start) SW(at, to);
            ms_gain(ls, mx_x(to, W(0x35CD8 + 4 * bus)), mx_x(old, W(MX_GAINS + 0x140 + 4 * bus)), MX_ONE, mix + b * len, (int32_t)n);
        }
        SW(MX_GAINS + 0x140 + 4 * bus, W(0x35CD8 + 4 * bus));
    }
    if (W(VS_ENDED)) SW(VS_QUIET, W(VS_QUIET) + 1);
    const int fx = !ls[0x35CCA]; uint32_t dec = 0, sound = MX_SUM;
    if (fx) {
        mx_put(ctx, MX_GAINS, gains, 0x240); mx_count(ls, MX_PUT, 0x240 + 0x800);
        dec = spu_rdch(ctx, SPU_RdDec)._u32[0];
        ctx->gpr[1] = nj_splat(fr); sound = mx_run_chain(ctx, &c); ctx->gpr[1] = sp;
        dec -= spu_rdch(ctx, SPU_RdDec)._u32[0];
        mx_get(ctx, MX_GAINS, gains, 0x240); mx_count(ls, MX_GOT, 0x240 + 0x800);
    }
    if (W(VS_ENDED) && !W(fr + 0xE0)) mx_note(ls, 2);        /* over, and no effect still sounds */
    mx_count(ls, MX_PUT, len);
    if (!ls[0x35CB8] && ch && routed) {                      /* the sound with effects */
        for (uint32_t b = 0; b < 8; b++) {
            const uint32_t to = W(0x35A38 + 4 * b), at = MX_GAINS + 4 * b, old = W(at);
            if (start) SW(at, to);
            ms_gain(ls, mx_x(to, W(0x35D8C + 4 * bus)), mx_x(old, W(MX_GAINS + 0x1C0 + 4 * bus)), sound, mix + b * len, (int32_t)n);
        }
        SW(MX_GAINS + 0x1C0 + 4 * bus, W(0x35D8C + 4 * bus));
    }
    mx_put(ctx, MX_GAINS, gains, 0x240); mx_count(ls, MX_PUT, 0x240);
    ctx->gpr[3] = nj_splat(dec); return 1;                   /* the time the effects took */
}
/* ---- compressed streams ----
 * Every stream in use gets its empty buffers filled again: compressed bytes from main memory, through
 * the decoder (a program of its own, loaded here), out to the stream's buffers. */
static void mx_save_voice(spu_context* ctx, uint32_t voice) {
    uint8_t* const ls = ctx->ls; const uint32_t ea = W(0x35918) + 0x930 * voice;
    for (uint32_t i = 0x80; i < 0x880; i += 0x100) mx_put(ctx, 0x3B000 + i, ea + i, 0x80);
    mx_put(ctx, 0x3B800, ea + 0x800, 0x130); mx_count(ls, MX_PUT, 0x400 + 0x130);
}
static void mx_load_voice(spu_context* ctx, uint32_t voice) {
    uint8_t* const ls = ctx->ls;
    mx_get(ctx, 0x35A00, W(0x3590C) + 0x490 * voice, 0x490); mx_get(ctx, 0x3B000, W(0x35918) + 0x930 * voice, 0x930); mx_count(ls, MX_GOT, 0x490 + 0x930);
}
/* a voice that waits for its start and isn't to be stopped */
static int mx_waits(const uint8_t* ls) { return ls[0x35A20] - 1u > 1u || (W(0x3B818) == 1 && W(0x3B910) == 1 && ls[0x35A20] != 2); }
static int mx_load_decoder(spu_context* ctx, uint32_t at, uint32_t ea) {
    uint8_t* const ls = ctx->ls; mx_get(ctx, at, ea, 0x80);
    const uint32_t from = W(at + 4), size = (W(at + 12) & ~0x7Fu) + 0x80;
    SW(0x3BBB0, at + W(at + 16) - W(at + 8)); if (size > 0x12800) return 0;
    for (uint32_t i = 0; i < size; i += 0x4000) mx_get(ctx, at + i, from + i, size - i < 0x4000 ? size - i : 0x4000);
    mx_get(ctx, 0x35880, W(0x35904), 0x80); mx_count(ls, MX_GOT, 0x100 + size); return 1;
}
static uint32_t mx_unpack(spu_context* ctx, uint32_t from, uint32_t fr, uint32_t link) {
    u128* g = ctx->gpr; g[8] = nj_splat(0x34C00); g[9] = nj_splat(0x33000); g[10] = nj_splat(0x34380); g[11] = nj_splat(0x34180); g[12] = nj_splat(0x35F18); g[13] = nj_splat(0);
    mx_call(ctx, nj_w(ctx->ls, 0x3BBB0), link, from, fr + 0x20, fr + 0x30, 0x2B800, 0x33880);
    return g[3]._u32[0];
}
static int mx_streams(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const u128 sp = ctx->gpr[1]; const uint32_t fr = sp._u32[0] - 0x300, rec = 0x35F00; int loaded = 0;
    if (!mx_ok(ls)) return 0;
    if (!W(0x35904)) return 1;
    mx_get(ctx, 0x35880, W(0x35904), 0x80); mx_count(ls, MX_GOT, 0x80);
    ctx->gpr[1] = nj_splat(fr);
    for (uint32_t s = 0; (int32_t)W(0x35880) > (int32_t)s; s++) {
        const uint32_t ea = W(MX_STREAMS) + 48 * s;
        mx_get(ctx, rec, ea, 48); mx_count(ls, MX_GOT, 48);
        if (W(rec) != 0x10000 || nj_h(ls, rec + 6)) continue;
        const uint32_t voice = (uint32_t)mx_sh(ls, rec + 4); mx_load_voice(ctx, voice);
        if (!loaded) { if (!mx_load_decoder(ctx, 0x19800, W(0x35964))) break; loaded = 1; }
        SW(fr + 0x40, W(MX_STREAM_DATA) + 0x1B00 * s); SW(fr + 0x44, W(MX_STREAM_DATA) + 0x1B00 * W(VH_STREAM + 4));
        if (mx_waits(ls)) continue;
        const uint32_t ch = ls[VH_CHANNELS];
        if (W(rec + 20) == 0xFFFFFFFFu) SW(rec + 20, 0);
        uint32_t empty = 0; for (uint32_t i = 0; i < 3; i++) empty += !nj_h(ls, rec + 8 + 2 * i);
        if (!empty) continue;
        const uint32_t pos = W(VS_POS), len = W(VH_LENGTH); const int loops = W(VH_LOOPLEN) && !mx_empty(ls, VH_LOOP);
        if (mx_empty(ls, VH_DATA) || (len <= pos && !loops)) { nj_sh(ls, rec + 6, 1); mx_put(ctx, rec, ea, 48); mx_count(ls, MX_PUT, 48); continue; }
        for (uint32_t c = 0; c < ch; c++) mx_get(ctx, 0x33000 + 0x1380 * c, W(0x35888) + 0x1380 * W(VH_STREAM + 4 * c), 0x1380);
        mx_count(ls, MX_GOT, 0x1380 * ch);
        /* the bytes: what is left, then the loop's start */
        const int32_t want = (int32_t)(empty << 11), left = (int32_t)(len - pos), first = want > left ? left : want;
        int32_t have = first, looped = -1, used = 0; const int32_t begin = pos ? -1 : 0;
        mx_copy(ctx, 0x31800, W(VH_DATA + 4) + pos, (uint32_t)first);
        if (want != first && loops) {
            const int32_t more = want - first > (int32_t)W(VH_LOOPLEN) ? (int32_t)W(VH_LOOPLEN) : want - first;
            looped = first; have = first + more; mx_copy(ctx, 0x31800 + (uint32_t)first, W(VH_LOOP + 4), (uint32_t)more);
        }
        for (uint32_t b = 0; b < empty; b++) {
            uint32_t cur = W(rec + 20); for (int i = 0; i < 3 && nj_h(ls, rec + 8 + 2 * cur); i++) cur = cur + 1 == 3 ? 0 : cur + 1;
            const uint32_t r = rec + 2 * cur; nj_sh(ls, r + 14, 0); nj_sh(ls, r + 38, 0);
            if (have <= used) break;
            /* where the sample or its loop starts, the decoder may need a frame to warm up, and samples are dropped */
            const uint32_t skip = looped == used ? nj_h(ls, 0x35E0E) : begin == used ? nj_h(ls, 0x35E0C) : 0;
            uint32_t out = 1;
            if (looped == used ? nj_h(ls, 0x35E12) : begin == used ? nj_h(ls, 0x35E10) : 0) {
                out = mx_unpack(ctx, 0x31800 + (uint32_t)used, fr, 0x8168);
                if (out != 0xFFFFFFFFu) { used += (int32_t)W(fr + 0x20); nj_sh(ls, r + 14, nj_h(ls, r + 14) + W(fr + 0x20)); }
            }
            if (out && out != 0xFFFFFFFFu) {
                out = mx_unpack(ctx, 0x31800 + (uint32_t)used, fr, 0x81F0);
                if (out != 0xFFFFFFFFu) { used += (int32_t)W(fr + 0x20); nj_sh(ls, r + 14, nj_h(ls, r + 14) + W(fr + 0x20)); }
            }
            if (out == 0xFFFFFFFFu) { ls[(voice + MX_NOTE) & 0x3FFFFu] = 5; continue; }
            const int32_t n = (int32_t)W(fr + 0x30); if (!out || n <= 0) continue;
            for (uint32_t c = 0; c < ch; c++) mx_put(ctx, out + 0x1000 * c, W(fr + 0x40 + 4 * c) + 0x900 * cur, (uint32_t)n);
            mx_count(ls, MX_PUT, (uint32_t)n * ch);
            nj_sh(ls, r + 38, (uint32_t)n); nj_sh(ls, r + 8, 1); nj_sh(ls, r + 32, skip);
        }
        for (uint32_t c = 0; c < ch; c++) mx_put(ctx, 0x33000 + 0x1380 * c, W(0x35888) + 0x1380 * W(VH_STREAM + 4 * c), 0x1380);
        mx_count(ls, MX_PUT, 0x1380 * ch);
        const int32_t rest = (int32_t)(W(VH_LENGTH) - W(VS_POS));
        if (rest > used) SW(VS_POS, W(VS_POS) + (uint32_t)used);
        else if (loops) { SW(VS_POS, (uint32_t)(used - rest)); ls[(voice + MX_NOTE) & 0x3FFFFu] = 1; }
        else { SW(VS_POS, W(VS_POS) + (uint32_t)used); nj_sh(ls, rec + 6, 1); }
        mx_save_voice(ctx, voice);
        mx_put(ctx, rec, ea, 48); mx_count(ls, MX_PUT, 48); mx_get(ctx, rec, ea, 48); mx_count(ls, MX_GOT, 48);
    }
    ctx->gpr[1] = sp; return 1;
}

/* ---- busses ----
 * A bus record, 0xC40 bytes: eight effects' state of 256 bytes, +800 their ids, +820 / +824 two mutes,
 * +828 / +928 gains of every channel into every other after / before the effects, +A28 pan, +A2C / +A30
 * side inputs, +A34 effects switched off, +A48 / +A49 what the side inputs are for, +A4A no effects,
 * +A54 / +AD4 how loud every other bus comes in after / before its effects, +B58 / +B98 (see mx_run_chain).
 * Main memory holds two mixes for every bus: after its effects, and before them. */
static uint32_t mx_mix_ea(const uint8_t* ls, uint32_t i) { return W(0x35938) + i * 32 * W(MX_N); }
static void mx_get_mix(spu_context* ctx, uint32_t at, uint32_t i) { uint8_t* ls = ctx->ls; const uint32_t n = 16 * W(MX_N), ea = mx_mix_ea(ls, i); mx_get(ctx, at, ea, n); mx_get(ctx, at + n, ea + n, n); mx_count(ls, MX_GOT, 2 * n); }
static void mx_put_mix(spu_context* ctx, uint32_t at, uint32_t i) { uint8_t* ls = ctx->ls; const uint32_t n = 16 * W(MX_N), ea = mx_mix_ea(ls, i); mx_put(ctx, at, ea, n); mx_put(ctx, at + n, ea + n, n); mx_count(ls, MX_PUT, 2 * n); }
/* nothing in the busses that never came up: checked before any of the work */
static int mx_busses_ok(const uint8_t* ls) {
    const uint32_t last = W(0x35930), recs = W(0x35924), order = W(0x3593C), bits = W(0x35944);
    if (last > 31 || W(MX_N) != 512 || !mfc_ea_range_committed(recs, 0xC40 * (last + 1)) || !mfc_ea_range_committed(order, 1024)) return 0;
    for (uint32_t i = 0; i <= last; i++) {
        const uint8_t* r = vm_base + recs + 0xC40 * i;
        if (sn_w(r + 0xA28) != 0x3F800000u || (!(bits >> i & 1) && (r[0xA48] | r[0xA49]))) return 0;
        for (uint32_t k = 0; k <= last; k++) if (vm_base[order + 32 * i + k] && (i ? bits >> i & 1 : 1) != (bits >> k & 1)) return 0;
    }
    return 1;
}
static void mx_gains(spu_context* ctx, uint32_t at, uint32_t i, int put) {
    uint8_t* ls = ctx->ls; const uint32_t ea = W(0x35984) + 0x340 * i;
    if (put) mx_put(ctx, at, ea, 0x340); else mx_get(ctx, at, ea, 0x340);
    mx_count(ls, put ? MX_PUT : MX_GOT, 0x340);
}
/* one bus: channels to channels, its effects, channels to channels again */
static uint32_t mx_bus(spu_context* ctx, uint32_t in, uint32_t rec, uint32_t base, uint32_t i, uint32_t pass) {
    uint8_t* const ls = ctx->ls; const u128 sp = ctx->gpr[1]; const uint32_t gains = base + 0x19400, out = base + 0x2000, all = 32 * W(MX_N), last = W(0x35930);
    mx_gains(ctx, gains, i, 0); memset(ls + out, 0, all);
    ms_matrix(ls, 0x928, gains + 0x200, in, out, !W(rec + 0x824));
    mx_put_mix(ctx, out, i); mx_gains(ctx, gains, i, 1);
    uint32_t t = spu_rdch(ctx, SPU_RdDec)._u32[0], sound = in;
    if (!ls[rec + 0xA4A]) {
        const mx_chain c = { rec + 0xA34, rec, in, out, 0, 0, 0, rec + 0x800, pass };
        ctx->gpr[1] = nj_splat(sp._u32[0] - 368); sound = mx_run_chain(ctx, &c); ctx->gpr[1] = sp;
    }
    t -= spu_rdch(ctx, SPU_RdDec)._u32[0];
    memset(ls + out, 0, all); mx_gains(ctx, gains, i, 0);
    ms_matrix(ls, 0x828, gains + 0x100, sound, out, !W(rec + 0x820));
    mx_gains(ctx, gains, i, 1);
    if (i) { mx_put_mix(ctx, out, i + last + 1); return t; }
    mx_get_mix(ctx, in, 0);                                                   /* the main bus: what went in stays in */
    for (uint32_t a = 0; a < all; a += 32) sn_st(ls + out + a, _mm256_add_ps(sn_ld(ls + in + a), sn_ld(ls + out + a)));
    mx_put_mix(ctx, out, 0); return t;
}
static int mx_busses(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const u128 sp = ctx->gpr[1]; const uint32_t base = ctx->gpr[3]._u32[0], fr = sp._u32[0] - 4784, rec = (fr + 0x9F) & ~0x7Fu;
    if (!mx_ok(ls) || !mx_busses_ok(ls) || base != 0x19800) return 0;
    const uint32_t in = base + 0x400, after = base + 0x8400, before = base + 0x10400, gains = base + 0x19400, n = W(MX_N), len = 4 * n, last = W(0x35930), bits = W(0x35944), voices = W(0x19790);
    uint8_t done[32] = { 0 };                                                  /* 1 has sound, 2 silent */
    ctx->gpr[1] = nj_splat(fr); SW(MS_BUSSES, rec);
    mx_get(ctx, base, W(0x3593C), 0x400); mx_count(ls, MX_GOT, 0x400);
    for (uint32_t left = last + 1, went = 1; left && went;) {
        went = 0;
        for (uint32_t i = 0; i <= last; i++) {
            const uint8_t* const from = ls + base + 32 * i; int ready = !done[i];
            for (uint32_t k = 0; k <= last; k++) ready &= !from[k] || done[k];
            if (!ready) continue;
            const uint32_t t0 = spu_rdch(ctx, SPU_RdDec)._u32[0]; uint32_t fx = 0, own = 0; int fresh = 1, any = 0;
            mx_get(ctx, rec, W(0x35924) + 0xC40 * i, 0xC40); mx_count(ls, MX_GOT, 0xC40);
            if (ls[0x359A0 + i]) { mx_get_mix(ctx, in, i); fresh = 0; any = 1; }                    /* voices */
            mx_get(ctx, gains, W(0x35984) + 0x340 * i, 0x340); mx_count(ls, MX_GOT, 0x340 + 0x800);
            for (uint32_t k = 0; k <= last; k++) {                                            /* other busses */
                const uint32_t way = from[k]; if (!way || done[k] == 2) continue;
                mx_get_mix(ctx, after, k); mx_get_mix(ctx, before, k + last + 1);
                for (uint32_t w = 0; w < 2; w++) if (way >> w & 1) {
                    const uint32_t to = W(rec + (w ? 0xAD4 : 0xA54) + 4 * k), at = gains + (w ? 0x80 : 0) + 4 * k; uint32_t was = W(at);
                    for (uint32_t c = 0; c < 8; c++, was = to) {
                        if (fresh) memset(ls + in + c * len, 0, len);
                        ms_gain(ls, nj_splat(to), nj_splat(was), (w ? before : after) + c * len, in + c * len, (int32_t)n);
                    }
                    SW(at, to); fresh = 0;
                }
                fresh = 0; any = 1;
            }
            int effects = 0; for (uint32_t k = 0; k < 8; k++) effects |= W(rec + 0x800 + 4 * k) != 0xFFFFFFFFu;
            if (any || effects) {
                if (!any) memset(ls + in, 0, 8 * len);
                mx_gains(ctx, gains, i, 1); mx_count(ls, MX_PUT, 0x800);
                fx = mx_bus(ctx, in, rec, after, i, bits >> i & 1); own = 40 * fx;
                if (!ls[rec + 0xA4A]) { for (uint32_t k = 0x80; k < 0x880; k += 0x100) mx_put(ctx, rec + k, W(0x35924) + 0xC40 * i + k, 0x80); mx_count(ls, MX_PUT, 0x80); }
                done[i] = 1;
            } else if (!i) {
                memset(ls + after, 0, 8 * len); mx_put_mix(ctx, after, 0); mx_put_mix(ctx, after, last + 1); done[0] = 1;
            } else done[i] = 2;
            const uint32_t t = t0 - spu_rdch(ctx, SPU_RdDec)._u32[0];
            SW(0x35EB0, W(0x35EB0) + t); SW(0x39EA0 + 8 * voices + 4 * i, 40 * (t - fx)); SW(0x39F20 + 8 * voices + 4 * i, own);
            left--; went = 1;
        }
    }
    ctx->gpr[1] = sp; return 1;
}
/* eight channels one after the other to frames of eight samples */
static int mx_frames_out(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t in = ctx->gpr[3]._u32[0], out = ctx->gpr[4]._u32[0], n = W(MX_N), len = 4 * n;
    if (!mx_ok(ls) || ((in | out) & 15) || in > 0x40000 - 8 * len || out > 0x40000 - 8 * len || (in < out + 8 * len && out < in + 8 * len)) return 0;
    for (uint32_t i = 0; i < n; i += 8) {
        __m256 v[8]; for (uint32_t c = 0; c < 8; c++) v[c] = sn_ld(ls + in + c * len + 4 * i);
        sn_turn(v); for (uint32_t c = 0; c < 8; c++) sn_st(ls + out + 32 * (i + c), v[c]);
    }
    return 1;
}

/* ---- a whole block: voices that start, streams, every bus's voices, the busses, out ---- */
/* what a voice's last gains are set to when it starts: no ramp */
static int mx_start(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t voice = ctx->gpr[3]._u32[0], g = 0x21800; if (!mx_ok(ls)) return 0;
    mx_get(ctx, g, W(0x35980) + 0x240 * voice, 0x240); mx_get(ctx, 0x35A00, W(0x3590C) + 0x490 * voice, 0x490); mx_count(ls, MX_GOT, 0x240 + 0x490);
    memmove(ls + g, ls + 0x35A38, 0x20); memmove(ls + g + 0x20, ls + 0x35A58, 0x100);
    SW(g + 0x120, W(0x35CB4)); memmove(ls + g + 0x124, ls + 0x35E14, 28);
    memmove(ls + g + 0x140, ls + 0x35CD8, 0x80); memmove(ls + g + 0x1C0, ls + 0x35D8C, 0x80);
    mx_put(ctx, g, W(0x35980) + 0x240 * voice, 0x240); mx_count(ls, MX_PUT, 0x800 + 0x240); return 1;
}
/* natively, or the lifted function for what the native one doesn't know */
static u128 mx_do(spu_context* ctx, int (*fn)(spu_context*), uint32_t pc, uint32_t link, uint32_t a, uint32_t b, uint32_t c) {
    ctx->gpr[3] = nj_splat(a); ctx->gpr[4] = nj_splat(b); ctx->gpr[5] = nj_splat(c);
    if (!fn || !fn(ctx)) mx_call(ctx, pc, link, a, b, c, ctx->gpr[6]._u32[0], ctx->gpr[7]._u32[0]);
    return ctx->gpr[3];
}
static void mx_new_voices(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t sp = ctx->gpr[1]._u32[0], v0 = 0x1D800, st = v0 + 0x800, one = 0x3F800000;
    for (uint32_t v = 0; (int32_t)v < (int32_t)W(0x35908); v++) {
        const uint32_t what = ls[0x19800 + v]; if (!what) continue;
        mx_get(ctx, v0, W(0x35918) + 0x930 * v, 0x930); mx_count(ls, MX_GOT, 0x930);
        if (what & 1) {
            memset(ls + st, 0, 0x130); SW(st + 0x18, 1); SW(st + 0xD0, 0x400); SW(st + 0x10C, 0x437F0000); SW(st + 0x34, one);
        }
        if (what & 2) {
            mx_do(ctx, mx_start, 0x7280, 0x9208, v, 0, 0);
            memset(ls + st + 8, 0, 16); SW(st + 0x18, 1); SW(st + 0x1C, 0); SW(st + 0x20, 0); SW(st + 0x2C, 0); SW(st + 0x38, 0); SW(st + 0x40, 0); SW(st + 0x44, 0);
            SW(st + 0x110, 1); SW(st + 0x114, 0); SW(st + 0x118, 0);
        }
        if (what & 4) { SW(st + 0x20, 0); SW(st + 0x24, 1); SW(st + 0x28, 0xBEEF); SW(st + 0x2C, 0); SW(st + 0x30, 0); SW(st + 0x34, one); }
        if (what & 8) {                                        /* its streams' records */
            mx_get(ctx, 0x35880, W(0x35904), 0x80); mx_get(ctx, 0x35A00, W(0x3590C) + 0x490 * v, 0x490); mx_count(ls, MX_GOT, 0x80 + 0x490);
            SW(sp + 0xB0, W(VH_STREAM)); SW(sp + 0xB4, W(VH_STREAM + 4)); const uint32_t ch = ls[VH_CHANNELS];
            for (uint32_t c = 0; c < ch; c++) mx_get(ctx, 0x21800 + 48 * c, W(MX_STREAMS) + 48 * W(sp + 0xB0 + 4 * c), 48);
            for (uint32_t c = 0; c < ch; c++) {
                const uint32_t r = 0x21800 + 48 * c;
                nj_sh(ls, r, 1); nj_sh(ls, r + 2, c); nj_sh(ls, r + 4, v); memset(ls + r + 6, 0, 14); SW(r + 20, 0xFFFFFFFFu); SW(r + 24, 1); SW(r + 28, 0);
            }
            for (uint32_t c = 0; c < ch; c++) mx_put(ctx, 0x21800 + 48 * c, W(MX_STREAMS) + 48 * W(sp + 0xB0 + 4 * c), 48);
            mx_count(ls, MX_GOT, 48 * ch); mx_count(ls, MX_PUT, 48 * ch);
        }
        mx_put(ctx, st, W(0x35918) + 0x930 * v + 0x800, 0x130); mx_count(ls, MX_PUT, 0x130);
    }
}
/* one voice into bus b */
static void mx_play(spu_context* ctx, uint32_t v, uint32_t b, uint32_t t0) {
    uint8_t* const ls = ctx->ls; const uint32_t voices = W(0x19790), format = W(VH_FORMAT); (void)t0;
    if (format != 7 && W(VS_POS) > W(VH_LENGTH)) SW(VS_POS, W(VH_LENGTH));
    const uint32_t to = W(0x35D58); if (W(0x35974) & to) return;
    ls[0x359A0 + b] = 1; uint32_t first = 1;
    if (to & ~(1u << b)) {                                     /* into several busses: work of the first one only */
        for (uint32_t k = 0; k < b; k++) first &= !(to >> k & 1);
        if (first) { const uint32_t at = W(0x19780); SW(0x3B848, at); SW(0x19780, at + ls[VH_CHANNELS] + 1); SW(0x39E08, W(0x39E08) + 1); }
    } else SW(0x39E08, W(0x39E08) + 1);
    const uint32_t start = spu_rdch(ctx, SPU_RdDec)._u32[0];
    uint32_t count = mx_do(ctx, mx_frames, 0xC3B8, 0x9C7C, 0, 0, 0)._u32[0];
    mx_do(ctx, mx_fetch, 0x14848, 0x9CE0, count, format - 2u < 6u ? 0x19800 : 0x21800, 0);
    if (format == 3) for (uint32_t c = 0; c < ls[VH_CHANNELS]; c++) mx_call(ctx, 0x34E8, 0xA160, 0x19800, 0x21800, (uint32_t)((int32_t)count / 28 + 2), c, 0);
    if (format - 4u < 3u) {
        if (W(VS_ENDED) == 1) count = 0x400;
        ctx->gpr[8] = nj_splat(0x3B000); ctx->gpr[9] = nj_splat(0x35900); mx_call(ctx, W(0x3BC80), 0x9D50, 0x19800, 0x21800, 0x29800, count, 0x35A00);
    }
    mx_do(ctx, mx_decode, 0xD7C8, 0x9D68, 0x21800, 0x19800, count);
    mx_do(ctx, mx_envelope, 0x4B98, 0x9D6C, 0, 0, 0);
    if (!ls[0x35CCB]) mx_do(ctx, mx_apply, 0x4D38, 0xA590, 0x21800, 0, 0);
    else if (ls[VH_FADING]) ls[MX_NOTE + v] = 2;
    ctx->gpr[6] = nj_splat(b); ctx->gpr[7] = nj_splat(v); ctx->gpr[8] = nj_splat(1);
    const uint32_t fx = mx_do(ctx, mx_voice, 0xEF98, 0x9DE0, W(0x35944) >> b & 1, 1, 1)._u32[0];
    mx_save_voice(ctx, v);
    const uint32_t t = start - spu_rdch(ctx, SPU_RdDec)._u32[0];
    SW(0x35EB0, W(0x35EB0) + t); SW(0x39EA0 + 4 * v, 40 * (t - fx)); SW(0x39EA0 + 4 * voices + 4 * v, 40 * fx);
}
static int mx_block(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const u128 sp = ctx->gpr[1]; const uint32_t info = (sp._u32[0] + 0x9F) & ~0x7Fu, n = W(MX_N);
    if (!mx_ok(ls) || n != 512 || W(0x35914) || W(0x35908) > 512 || W(0x19790) > 512 || (W(MX_MIX) & 127) || W(MX_MIX) - 0x25800u > 0xC000 || !mx_busses_ok(ls)) return 0;
    memset(ls + 0x35EB0, 0, 16); memset(ls + 0x359A0, 0, 32); memset(ls + 0x39E08, 0, 0x84); memset(ls + 0x19780, 0, 16);
    mx_get(ctx, 0x39800, W(0x3596C), 0xC0 * W(0x35970)); mx_get(ctx, 0x19800, W(0x3591C) + (W(0x35910) << 9), 0x200); mx_count(ls, MX_GOT, 0xC0 * W(0x35970) + 0x200);
    mx_new_voices(ctx);
    mx_do(ctx, mx_streams, 0x7890, 0x9388, 0, 0, 0);
    if ((int32_t)W(0x35970) > 0) { mx_get(ctx, 0x35F00, W(0x35968), 0x3000); mx_count(ls, MX_GOT, 0x3000); SW(0x35EA0, 0); } else SW(0x35EA0, 0xFFFFFFFFu);
    const uint32_t last = W(0x35930), voices = W(0x19790);
    for (uint32_t b = 0; b <= last; b++) {
        int32_t left = (int32_t)W(0x39700 + 4 * b); memset(ls + W(MX_MIX), 0, 32 * n);
        for (uint32_t v = 0; v < voices && left > 0; v++) {
            if (!(ls[0x38F00 + 0x40 * b + (v >> 3)] >> (v & 7) & 1)) continue;
            left--; nj_sq(ls, MX_CHAN, nj_splat(v)); SW(0x39E20 + 4 * b, W(0x39E20 + 4 * b) + 1);
            SW(info, v); mx_put(ctx, info, W(0x35934), 16); mx_count(ls, MX_PUT, 16);          /* "working on this one" */
            mx_load_voice(ctx, v); if (!mx_waits(ls)) mx_play(ctx, v, b, 0);
        }
        if (ls[0x359A0 + b]) mx_put_mix(ctx, W(MX_MIX), b);
        SW(info, 0xFFFFFFFFu); mx_put(ctx, info, W(0x35934), 16); mx_count(ls, MX_PUT, 16);
    }
    mx_get(ctx, 0x19800, W(0x35978), 0x40); mx_count(ls, MX_GOT, 0x40);
    for (uint32_t v = 0; v < W(0x35908); v++) if (ls[0x19800 + (v >> 3)] >> (v & 7) & 1) ls[MX_NOTE + v] = 2;
    mx_do(ctx, mx_busses, 0x117D8, 0x9828, 0x19800, 0, 0);
    mx_get_mix(ctx, W(MX_MIX), 0); mx_count(ls, MX_GOT, 0x4000);
    mx_do(ctx, mx_frames_out, 0x87B8, 0xA5A8, W(MX_MIX), 0x21800, 0);
    const uint32_t notes = (voices + 127) & 0xFF80; mx_put(ctx, MX_NOTE, W(0x35920), notes); mx_count(ls, MX_PUT, notes + 0x4000);
    if (W(0x35954) & 1) { mx_put(ctx, 0x21800, W(0x35928) + (W(0x35948) << 14), 0x4000); mx_count(ls, MX_PUT, 0x4000); }
    else {                                                     /* into the ring the system plays from, two blocks of 256 */
        const uint32_t at = W(0x3594C), next = at + 1 == W(0x35950) ? 0 : at + 1, size = W(0x3595C) << 10;
        mx_put(ctx, 0x21800, W(0x35958) + at * size, 0x2000); mx_put(ctx, 0x23800, W(0x35958) + next * size, 0x2000); mx_count(ls, MX_PUT, 0x4000);
    }
    ctx->gpr[1] = sp; return 1;
}
#undef W
#undef SW
#undef F
#undef SF

/* ---- running and comparing ---- */
static const struct { const char* name; int (*fn)(spu_context*); int result; } mx_kind[MX_KINDS] = {
    { "frames", mx_frames, 1 }, { "fetch", mx_fetch, 0 }, { "decode", mx_decode, 0 }, { "envelope", mx_envelope, 1 }, { "apply", mx_apply, 0 },
    { "effects", mx_effects, 1 }, { "voice", mx_voice, 0 }, { "streams", mx_streams, 0 }, { "busses", mx_busses, 0 }, { "out", mx_frames_out, 0 }, { "start", mx_start, 0 }, { "block", mx_block, 0 },
};
static int mx_native(spu_context* ctx, int kind, uint8_t* ls) {
    u128 keep[49]; uint8_t* const was = ctx->ls; memcpy(keep, &ctx->gpr[80], 48 * sizeof *keep); keep[48] = ctx->gpr[0];
    ctx->ls = ls; const int ok = mx_kind[kind].fn(ctx); ctx->ls = was; memcpy(&ctx->gpr[80], keep, 48 * sizeof *keep); ctx->gpr[0] = keep[48]; return ok;
}
/* local store and main memory now (the lifted code's) against the native run's: how many words differ */
static uint32_t mx_differ(spu_context* ctx, uint32_t* at, uint32_t* a, uint32_t* b, const char** where) {
    static const uint32_t pad[] = { 0x35EA4, MX_GOT + 4, MX_PUT + 4, 0x19784, 0x35EB4, 0x3BBB4 };      /* behind single words: whatever the registers held */
    for (unsigned i = 0; i < sizeof pad / sizeof *pad; i++) memcpy(t_buf + pad[i], ctx->ls + pad[i], 12);
    memcpy(t_buf + 0x35EB0, ctx->ls + 0x35EB0, 4); { const uint32_t v = nj_w(ctx->ls, 0x19790); memcpy(t_buf + 0x39EA0, ctx->ls + 0x39EA0, 0x100 + 8 * (v < 512 ? v : 0)); }      /* times */
    const uint32_t sp = ctx->gpr[1]._u32[0] & 0x3FFF0u, lo = sp - 0x4000, hi = sp + 0x20; uint32_t diff = 0; *where = "local store";
    for (uint32_t i = 0; i < 0x40000; i += 4) if (!(i >= lo && i < hi) && memcmp(t_buf + i, ctx->ls + i, 4) && !diff++) { *at = i; *a = nj_w(ctx->ls, i); *b = nj_w(t_buf, i); }
    for (int r = 0; r < t_sn.n; r++) for (uint32_t i = 0; i < t_sn.r[r].size; i += 4)
        if (memcmp(t_sn.is + t_sn.r[r].at + i, t_sn.r[r].p + i, 4) && !diff++) { *where = "main memory"; *at = (uint32_t)(t_sn.r[r].p + i - vm_base); *a = sn_w(t_sn.r[r].p + i); *b = sn_w(t_sn.is + t_sn.r[r].at + i); }
    return diff;
}
static void mx_watch(uint32_t ea, uint32_t size) { if (t_sn.on) sn_writes(vm_base + ea, size); }
int spu_mixer(spu_context* ctx, int mode, int kind, void (SPU_FN *lifted)(spu_context*)) {
    extern int g_dma_src_on; extern void (*g_spu_put_watch)(uint32_t, uint32_t);
    static SPU_THREAD_LOCAL unsigned turn[MX_KINDS]; static volatile long long cyc[MX_KINDS][2], num[MX_KINDS][2]; static volatile long shown[MX_KINDS], again;
    if (t_in) return 0;
    const char* const name = mx_kind[kind].name;
    if (mode == 1) return mx_native(ctx, kind, ctx->ls);
    if (mode == 3) {
        const int nat = ++turn[kind] & 1; const uint64_t t0 = __rdtsc();
        if (nat) { if (!mx_native(ctx, kind, ctx->ls)) return 0; } else { t_fx_mode = 1; run_lifted(ctx, lifted); t_fx_mode = 0; }
        const uint64_t dt = __rdtsc() - t0; spu_nat_time(&g_nat_mixer, nat, 1, dt);
        __atomic_add_fetch(&cyc[kind][nat], (long long)dt, __ATOMIC_RELAXED);
        if ((__atomic_add_fetch(&num[kind][nat], 1, __ATOMIC_RELAXED) & 4095) == 0 && nat) fprintf(stderr, "[mixer] %s lifted %lld native %lld cycles\n", name, cyc[kind][0] / (num[kind][0] + 1), cyc[kind][1] / num[kind][1]);
        return 1;
    }
    if (t_sn.on) return 0;
    g_spu_put_watch = mx_watch; g_dma_src_on = 1;
    if (!t_buf && !(t_buf = (uint8_t*)malloc(0x40000))) return 0;
    if (!t_sn.was && !(t_sn.was = (uint8_t*)malloc(2 * SN_LOG + 0x40000))) return 0;
    uint8_t* const ls0 = t_sn.was + 2 * SN_LOG; u128 regs[128]; memcpy(regs, ctx->gpr, sizeof regs); memcpy(ls0, ctx->ls, 0x40000);
    char code[sizeof ctx->resident_code]; memcpy(code, ctx->resident_code, sizeof code);
    int tries = 0; retry:
    t_sn.is = t_sn.was + SN_LOG; t_sn.on = 1; t_sn.n = 0; t_sn.used = 0;
    memcpy(t_buf, ctx->ls, 0x40000);
    t_fx_mode = 2; const int did = mx_native(ctx, kind, t_buf), full = t_sn.on == 2; t_fx_mode = 0; t_sn.on = 0;
    const u128 ret = ctx->gpr[3];
    for (int i = 0; i < t_sn.n; i++) memcpy(t_sn.is + t_sn.r[i].at, t_sn.r[i].p, t_sn.r[i].size);
    for (int i = t_sn.n; i-- > 0;) memcpy(t_sn.r[i].p, t_sn.was + t_sn.r[i].at, t_sn.r[i].size);
    memcpy(ctx->gpr, regs, sizeof regs); memcpy(ctx->resident_code, code, sizeof code); ctx->dcache_residency++;
    if (!did || full) { spu_nat_note(&g_nat_mixer, 0, full ? __LINE__ : 1000 + kind, 1); return 0; }
    run_lifted(ctx, lifted);
    uint32_t first = 0, a = 0, b = 0; const char* where; uint32_t diff = mx_differ(ctx, &first, &a, &b, &where);
    if (mx_kind[kind].result && ctx->gpr[3]._u32[0] != ret._u32[0] && !diff++) { where = "result"; a = ctx->gpr[3]._u32[0]; b = ret._u32[0]; }
    if (diff && !tries++) {                                  /* other threads may have changed something: once more */
        for (int i = t_sn.n; i-- > 0;) memcpy(t_sn.r[i].p, t_sn.was + t_sn.r[i].at, t_sn.r[i].size);
        memcpy(ctx->ls, ls0, 0x40000); memcpy(ctx->gpr, regs, sizeof regs); memcpy(ctx->resident_code, code, sizeof code); ctx->dcache_residency++;
        __atomic_add_fetch(&again, 1, __ATOMIC_RELAXED); goto retry;
    }
    if (diff && __atomic_add_fetch(&shown[kind], 1, __ATOMIC_RELAXED) <= 8) fprintf(stderr, "[mixer] %s: %u words differ, first in %s 0x%X lifted %08X native %08X (rate %u format %u channels %u)\n", name, diff, where, first, a, b, nj_w(ls0, VH_RATE), nj_w(ls0, VH_FORMAT), ls0[VH_CHANNELS]);
    if (__atomic_add_fetch(&num[kind][0], 1, __ATOMIC_RELAXED) % (kind < MX_STREAMING ? 4096 : 512) == 0) fprintf(stderr, "[mixer] %s: %lld compared, %ld different, %ld of all tried again\n", name, num[kind][0], shown[kind], again);
    spu_nat_note(&g_nat_mixer, diff != 0, 0, 1); return 1;
}
/* the block starts and ends in the middle of the mixer's main function: compared from hook to hook */
static SPU_THREAD_LOCAL int t_block; static SPU_THREAD_LOCAL uint64_t t_block_at; static SPU_THREAD_LOCAL u128 t_block_regs[80];
static int mx_block_native(spu_context* ctx, uint8_t* ls) {       /* writes logged, then taken back */
    char code[sizeof ctx->resident_code]; memcpy(code, ctx->resident_code, sizeof code); u128 regs[80]; memcpy(regs, ctx->gpr, sizeof regs);
    t_sn.is = t_sn.was + SN_LOG; t_sn.on = 1; t_sn.n = 0; t_sn.used = 0; t_fx_mode = 2;
    const int did = mx_native(ctx, MX_BLOCK, ls), full = t_sn.on == 2; t_fx_mode = 0; t_sn.on = 0;
    for (int i = 0; i < t_sn.n; i++) memcpy(t_sn.is + t_sn.r[i].at, t_sn.r[i].p, t_sn.r[i].size);
    for (int i = t_sn.n; i-- > 0;) memcpy(t_sn.r[i].p, t_sn.was + t_sn.r[i].at, t_sn.r[i].size);
    memcpy(ctx->gpr, regs, sizeof regs); memcpy(ctx->resident_code, code, sizeof code); ctx->dcache_residency++;
    return did && !full ? 1 : full ? -1 : 0;
}
int spu_mixer_block(spu_context* ctx, int mode) {
    extern int g_dma_src_on; extern void (*g_spu_put_watch)(uint32_t, uint32_t); static SPU_THREAD_LOCAL unsigned turn;
    if (t_in || t_block) return 0;
    if (mode == 1) return mx_native(ctx, MX_BLOCK, ctx->ls);
    if (mode == 3) {
        const uint64_t t = __rdtsc(); if (!(++turn & 1)) { t_in = 1; t_fx_mode = 1; t_block = 3; t_block_at = t; return 0; }
        if (!mx_native(ctx, MX_BLOCK, ctx->ls)) return 0;
        spu_nat_time(&g_nat_mixer, 1, 1, __rdtsc() - t); return 1;
    }
    g_spu_put_watch = mx_watch; g_dma_src_on = 1;
    if (!t_buf && !(t_buf = (uint8_t*)malloc(0x40000))) return 0;
    if (!t_sn.was && !(t_sn.was = (uint8_t*)malloc(2 * SN_LOG + 0x40000))) return 0;
    uint8_t* const ls0 = t_sn.was + 2 * SN_LOG; memcpy(ls0, ctx->ls, 0x40000); memcpy(t_buf, ctx->ls, 0x40000); memcpy(t_block_regs, ctx->gpr, sizeof t_block_regs);
    static int told; if (!told++) fprintf(stderr, "[mixer] interrupts %d, events %X\n", ctx->int_enable, ctx->event_mask);
    const int did = mx_block_native(ctx, t_buf);
    if (did != 1) { spu_nat_note(&g_nat_mixer, 0, did < 0 ? __LINE__ : 1000 + MX_BLOCK, 1); return 0; }
    t_in = 1; t_block = 2; return 0;
}
void spu_mixer_block_end(spu_context* ctx) {
    static volatile long shown, again, all; const int was = t_block; if (!was) return;
    t_block = 0; t_in = 0; t_fx_mode = 0;
    if (was == 3) { spu_nat_time(&g_nat_mixer, 0, 1, __rdtsc() - t_block_at); return; }
    uint32_t at = 0, a = 0, b = 0; const char* where; uint32_t diff = mx_differ(ctx, &at, &a, &b, &where);
    if (diff) {                                              /* once more from the same start, as other threads may have written meanwhile */
        u128 regs[80]; memcpy(regs, ctx->gpr, sizeof regs); uint8_t* const now = (uint8_t*)malloc(t_sn.used + 1); const int n = t_sn.n;
        for (int i = 0; i < n; i++) memcpy(now + t_sn.r[i].at, t_sn.r[i].p, t_sn.r[i].size);
        for (int i = n; i-- > 0;) memcpy(t_sn.r[i].p, t_sn.was + t_sn.r[i].at, t_sn.r[i].size);
        const uint32_t used = t_sn.used; memcpy(ctx->gpr, t_block_regs, sizeof t_block_regs); memcpy(t_buf, t_sn.was + 2 * SN_LOG, 0x40000);
        const int did = mx_block_native(ctx, t_buf); memcpy(ctx->gpr, regs, sizeof regs);
        if (did == 1 && t_sn.n == n && t_sn.used == used) { for (int i = 0; i < n; i++) memcpy(t_sn.r[i].p, now + t_sn.r[i].at, t_sn.r[i].size); diff = mx_differ(ctx, &at, &a, &b, &where); }
        else fprintf(stderr, "[mixer] block: second run wrote something else (%d, %d, %d)\n", did, n, t_sn.n);
        free(now); __atomic_add_fetch(&again, 1, __ATOMIC_RELAXED);
    }
    if (diff && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 12) fprintf(stderr, "[mixer] block: %u words differ, first in %s 0x%X lifted %08X native %08X\n", diff, where, at, a, b);
    if (__atomic_add_fetch(&all, 1, __ATOMIC_RELAXED) % 512 == 0) fprintf(stderr, "[mixer] block: %ld compared, %ld different, %ld tried again, %u bytes in %d pieces\n", all, shown, again, t_sn.used, t_sn.n);
    spu_nat_note(&g_nat_mixer, diff != 0, 0, 1);
}
