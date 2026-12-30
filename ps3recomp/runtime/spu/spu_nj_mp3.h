/* Native frame decode of the MP3 job (jobmod_576019.., music and streams), function LS B758:
 * everything from the frame's side info to the samples, with the decoder of mp3_dec.h.
 * r3 state  r4 samples out (big-endian floats, interleaved)  r5 room  r6 -> bytes written
 * r7 1 = floats  r9 r11 r12 -> counts about ancillary data
 * The native decoder's own state lives where the lifted one kept its subbands and overlap
 * (+10380 .. +24204), so it travels with the stream and the game's reset clears it. */
#ifndef SPU_NJ_MP3_H
#define SPU_NJ_MP3_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
#include "mp3_dec.h"
typedef struct { uint32_t magic; int res_n, ov_sb[2], voff; uint8_t res[512]; float overlap[2][32][18], v[2][1024]; } nm3_keep;
_Static_assert(sizeof(nm3_keep) <= 24204 - 10380, "state too large");
#define NM3_MAGIC 0x4E4D5033u
NJ_I void nm3_load(mp3d_state* s, const uint8_t* from) {
    nm3_keep k; memcpy(&k, from, sizeof k);
    if (k.magic != NM3_MAGIC || (uint32_t)k.res_n > 512u || (k.voff & ~1023)) { mp3d_reset(s); return; }
    s->res_n = k.res_n; memcpy(s->res, k.res, sizeof k.res); memcpy(s->ov_sb, k.ov_sb, sizeof k.ov_sb); s->voff = k.voff;
    memcpy(s->overlap, k.overlap, sizeof k.overlap); memcpy(s->v, k.v, sizeof k.v);
}
NJ_I void nm3_save(const mp3d_state* s, uint8_t* to) {
    nm3_keep k; const int n = s->res_n < 511 ? s->res_n : 511;
    k.magic = NM3_MAGIC; k.res_n = n; memset(k.res, 0, sizeof k.res); memcpy(k.res, s->res + s->res_n - n, n);
    memcpy(k.ov_sb, s->ov_sb, sizeof k.ov_sb); k.voff = s->voff; memcpy(k.overlap, s->overlap, sizeof k.overlap); memcpy(k.v, s->v, sizeof k.v);
    memcpy(to, &k, sizeof k);
}
/* 1 = decoded: samples in pcm. The frame is at the stream's read position. */
static int nm3_frame(const uint8_t* ls, uint32_t st, const uint8_t* keep_in, uint8_t* keep_out, uint32_t* pcm, int* nch) {
    const uint32_t b = nj_w(ls, st + 9076), size = nj_w(ls, b + 8), at = nj_w(ls, b + 28), base = nj_w(ls, b + 36), bits = nj_w(ls, b + 124) - nj_w(ls, b + 24);
    uint8_t f[1456]; static SPU_THREAD_LOCAL mp3d_state s;
    if ((at | bits) & 7u || bits > 8 * 1441 || !size || (size & (size - 1)) || nj_w(ls, st + 24204) || nj_w(ls, st + 24208) || nj_w(ls, st + 24212)) return 0;
    for (uint32_t i = 0; i < bits >> 3; i++) f[i] = ls[(base + (((at >> 3) + i) & (size - 1))) & 0x3FFFFu];
    memset(f + (bits >> 3), 0, 8);
    nm3_load(&s, keep_in);
    memset(pcm, 0, 1152 * 8);
    if (mp3d_decode_to(&s, f, (int)(bits >> 3), 0, pcm, nch) < 0) return 0;
    nm3_save(&s, keep_out);
    return 1;
}
static __attribute__((noinline)) int nj_mp3_frame(uint8_t* ls, u128* r) {
    const uint32_t st = r[0]._u32[0] & 0x3FFFFu, out = r[1]._u32[0] & 0x3FFFFu, b = nj_w(ls, st + 9076);
    uint32_t pcm[1152 * 2]; int nch;
    if (r[4]._u32[0] == 0 || st + 24220 > 0x40000u || out + 9216 > 0x40000u || nj_w(ls, b + 60) != 3) return 0;
    if (!nm3_frame(ls, st, ls + st + 10380, ls + st + 10380, pcm, &nch)) return 0;
    const uint32_t bytes = 4608u * (uint32_t)nch;
    if (bytes > r[2]._u32[0]) return 0;
    memcpy(ls + out, pcm, bytes);
    /* past the frame */
    const uint32_t d = nj_w(ls, b + 124) - nj_w(ls, b + 24);
    nj_sw(ls, b + 24, nj_w(ls, b + 124)); nj_sw(ls, b + 16, nj_w(ls, b + 16) - d); nj_sw(ls, b + 28, (nj_w(ls, b + 28) + d) & (nj_w(ls, b + 12) - 1));
    if (r[3]._u32[0]) nj_sw(ls, r[3]._u32[0], bytes);
    if (r[6]._u32[0]) nj_sw(ls, r[6]._u32[0], 0);
    if (r[8]._u32[0]) nj_sw(ls, r[8]._u32[0], 0);
    if (r[9]._u32[0]) nj_sw(ls, r[9]._u32[0], 0);
    memset(r, 0, 16);
    return 1;
}
/* SPU_MP3=2: the lifted code decodes; the native result is compared as samples, not bits.
 * Its state is kept here, found again by the lifted decoder's own filter memory. */
int nm3_compare(spu_context* ctx, void (SPU_FN *lifted)(spu_context*));
#define SPU_NMP3(ctx, self) do { const int m_ = SPU_NAT_MODE(g_nat_mp3); if (m_ && (m_ == 2 ? nm3_compare(ctx, self) : spu_nfunc_run(ctx, &g_nat_mp3, m_, nj_mp3_frame, self, 1))) SPU_RET(ctx); } while (0)
#else
#define SPU_NMP3(ctx, self) ((void)0)
#endif
#endif
