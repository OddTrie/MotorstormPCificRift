/* MS_MP3_HLE=decode: host replacement for the flashMP3 codec the game's
 * Multistream SPU task calls at LS 0x19800 (our stand-in, marker "MP3HLE01"
 * at +0x20). No Sony code: the call contract was read from the game's own
 * caller (spu_0001 funcs 0x808C/0x81A8) and the decode is done by Windows'
 * built-in MP3 ACM codec.
 *
 * Contract (lr 0x8168 = stream init, lr 0x81F0 = decode one frame):
 *   r3 = LS address of input bytes, r4 = struct A, r5 = struct B
 *   out: A.word0 = input bytes consumed, B.word0 = PCM bytes per channel
 *        (0 = none), r3 = LS address of channel 0 PCM (channel c at +4096*c),
 *        0 = no output, -1 = error.
 *   B.word4 (r5+0x10) holds the input's main-memory EA: used to keep one
 *   decoder per stream (Layer III frames lean on earlier frames' bits).
 * PCM is 16-bit big-endian, 1152 samples (2304 bytes) per call. */
#ifndef MP3_HLE_H
#define MP3_HLE_H

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <msacm.h>
#include <math.h>
#pragma comment(lib, "msacm32.lib")
#include "mp3_dec.h"

#define MP3H_SLOTS   256  /* once boosts unlock a race runs ~120 streams at once; fewer slots thrash
                             (LRU evicts every stream each frame -> reset -> silent frame -> no SFX) */
#define MP3H_FRAME   1152
#define MP3H_FIFO    (MP3H_FRAME * 8)
#define MP3H_HIST    6              /* frames of history that fix the decoder state (MP3_CACHE) */
#define MP3H_OUT_LSA 0x1A000u          /* inside the codec overlay region (0x19800-0x2C000) */

typedef struct {
    int used, fresh, last_pcm; uint32_t ea_next, base; uint64_t stamp;
    int rate, ch;
    HACMSTREAM has; ACMSTREAMHEADER hdr; int prepared;
    uint8_t  src[2048];
    int16_t  dst[MP3H_FRAME * 2 * 4];
    int16_t  fifo[2][MP3H_FIFO]; int fifo_n;
    /* MP3_CACHE: the last MP3H_HIST frames (bytes and hashes), frames fed since the decoder
     * opened, and whether the ACM decoder has seen every one of them (not after a cache hit). */
    uint8_t  hist[MP3H_HIST][1448]; int hist_len[MP3H_HIST]; uint64_t hist_h[MP3H_HIST];
    int hist_n, nsince, synced;
    mp3d_state* nat; int nat_open, nat_off;   /* MS_MP3_NATIVE decoder; nat_off: fell back to ACM */
} mp3h_slot;

static mp3h_slot  g_mp3h[MP3H_SLOTS];
static SRWLOCK    g_mp3h_lock = SRWLOCK_INIT;
static uint64_t   g_mp3h_clock;
static long       g_mp3h_calls, g_mp3h_resets, g_mp3h_fail;

static uint32_t mp3h_rd32(const uint8_t* ls, uint32_t a) {
    a &= SPU_LS_MASK;
    return ((uint32_t)ls[a] << 24) | ((uint32_t)ls[a+1] << 16) | ((uint32_t)ls[a+2] << 8) | ls[a+3];
}
static void mp3h_wr32(uint8_t* ls, uint32_t a, uint32_t v) {
    a &= SPU_LS_MASK;
    ls[a] = (uint8_t)(v >> 24); ls[a+1] = (uint8_t)(v >> 16); ls[a+2] = (uint8_t)(v >> 8); ls[a+3] = (uint8_t)v;
}

/* MPEG audio frame header -> frame bytes, rate, channels; 0 if not a header. */
static int mp3h_header(const uint8_t* h, int* rate, int* ch) {
    static const int br1[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    static const int br2[16] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
    static const int sr[4]   = {44100,48000,32000,0};
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return 0;
    int ver = (h[1] >> 3) & 3, layer = (h[1] >> 1) & 3;
    if (ver == 1 || layer != 1) return 0;                 /* Layer III only */
    int bi = h[2] >> 4, si = (h[2] >> 2) & 3, pad = (h[2] >> 1) & 1;
    if (si == 3) return 0;
    int r = sr[si]; if (ver == 2) r /= 2; else if (ver == 0) r /= 4;
    int kbps = (ver == 3) ? br1[bi] : br2[bi];
    if (!kbps) return 0;
    *rate = r; *ch = ((h[3] >> 6) == 3) ? 1 : 2;
    return (ver == 3) ? 144000 * kbps / r + pad : 72000 * kbps / r + pad;
}

static void mp3h_close(mp3h_slot* s) {
    if (s->prepared) { s->hdr.cbSrcLength = sizeof s->src; s->hdr.cbDstLength = sizeof s->dst;
                       acmStreamUnprepareHeader(s->has, &s->hdr, 0); s->prepared = 0; }
    if (s->has) { acmStreamClose(s->has, 0); s->has = NULL; }
}

static int mp3h_open(mp3h_slot* s, int rate, int ch, int fsize) {
    mp3h_close(s);
    MPEGLAYER3WAVEFORMAT in; memset(&in, 0, sizeof in);
    in.wfx.wFormatTag = WAVE_FORMAT_MPEGLAYER3; in.wfx.nChannels = (WORD)ch;
    in.wfx.nSamplesPerSec = rate; in.wfx.nAvgBytesPerSec = fsize * rate / MP3H_FRAME;
    in.wfx.nBlockAlign = 1; in.wfx.cbSize = MPEGLAYER3_WFX_EXTRA_BYTES;
    in.wID = MPEGLAYER3_ID_MPEG; in.fdwFlags = MPEGLAYER3_FLAG_PADDING_OFF;
    in.nBlockSize = (WORD)fsize; in.nFramesPerBlock = 1; in.nCodecDelay = 0;
    WAVEFORMATEX out; memset(&out, 0, sizeof out);
    out.wFormatTag = WAVE_FORMAT_PCM; out.nChannels = (WORD)ch; out.nSamplesPerSec = rate;
    out.wBitsPerSample = 16; out.nBlockAlign = (WORD)(2 * ch); out.nAvgBytesPerSec = rate * 2 * ch;
    MMRESULT mr = acmStreamOpen(&s->has, NULL, (LPWAVEFORMATEX)&in, &out, NULL, 0, 0, ACM_STREAMOPENF_NONREALTIME);
    if (mr) { fprintf(stderr, "[mp3-hle] acmStreamOpen failed %u (rate %d ch %d)\n", mr, rate, ch);
              s->has = NULL; return 0; }
    memset(&s->hdr, 0, sizeof s->hdr);
    s->hdr.cbStruct = sizeof s->hdr; s->hdr.pbSrc = s->src; s->hdr.cbSrcLength = sizeof s->src;
    s->hdr.pbDst = (LPBYTE)s->dst; s->hdr.cbDstLength = sizeof s->dst;
    if (acmStreamPrepareHeader(s->has, &s->hdr, 0)) { mp3h_close(s); return 0; }
    s->prepared = 1; s->rate = rate; s->ch = ch; s->fifo_n = 0;
    s->hist_n = 0; s->nsince = 0; s->synced = 1;
    return 1;
}

/* B.word4 is the stream's 3-frame output ring in main memory; it is fixed per
 * stream (the game picks the frame within it via r80), so it keys the slot. */
static mp3h_slot* mp3h_slot_for(uint32_t ea, int fresh) {
    mp3h_slot* s = NULL;
    for (int i = 0; i < MP3H_SLOTS; i++) {
        mp3h_slot* t = &g_mp3h[i];
        if (!t->used) continue;
        if (ea == t->base) { s = t; break; }   /* one stream per ring EA (music = 5 mono streams) */
    }
    if (s && fresh) {   /* stream restart: reset this slot in place, don't evict another stream */
        mp3h_close(s); s->nat_open = s->nat_off = 0; s->fifo_n = 0; s->rate = s->ch = 0; g_mp3h_resets++;
        s->fresh = 1;
    }
    if (!s) {   /* new stream: take a free slot, else the least recently used */
        s = &g_mp3h[0];
        for (int i = 0; i < MP3H_SLOTS; i++) {
            if (!g_mp3h[i].used) { s = &g_mp3h[i]; break; }
            if (g_mp3h[i].stamp < s->stamp) s = &g_mp3h[i];
        }
        mp3h_close(s); s->nat_open = s->nat_off = 0; s->used = 1; s->fifo_n = 0; s->rate = s->ch = 0; s->base = ea; g_mp3h_resets++;
        s->fresh = 1;
    }
    s->stamp = ++g_mp3h_clock;
    return s;
}

/* MP3_CACHE=1 (off by default until checked): a Layer III frame's PCM depends only on its own
 * bytes and the decoder state, and that state comes from the last few frames (at most a
 * 511-byte bit reservoir, one granule of IMDCT overlap, the synthesis filter history). So a
 * frame decoded after the same MP3H_HIST frames gives the same PCM, and the many streams that
 * replay the same sounds (engines, loops) can reuse it. Key: this frame and the last
 * MP3H_HIST frames' bytes, how many frames the decoder has seen (below MP3H_HIST), rate and
 * channels. After a hit the ACM decoder has skipped frames, so the next miss reopens it and
 * replays the history first. MP3_CACHE_CHECK=1 (test): always decode, and count cached
 * frames whose PCM differs from the decoder's. */
#define MP3H_CACHE_N 4096
typedef struct { uint64_t key; int n, ch; int16_t pcm[MP3H_FRAME * 2]; } mp3h_centry;
static mp3h_centry* g_mp3c;
static long g_mp3c_hit, g_mp3c_miss, g_mp3c_resync, g_mp3c_chk, g_mp3c_bad;
static uint64_t mp3h_hash(const uint8_t* p, int n) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ (uint64_t)n;
}
/* Decode one frame with ACM; PCM (interleaved) left in s->dst, returns sample frames. */
static int mp3h_acm(mp3h_slot* s, const uint8_t* in, int fsize) {
    memcpy(s->src, in, fsize);
    s->hdr.cbSrcLength = fsize; s->hdr.cbDstLength = sizeof s->dst; s->hdr.cbDstLengthUsed = 0;
    if (acmStreamConvert(s->has, &s->hdr, ACM_STREAMCONVERTF_BLOCKALIGN)) { g_mp3h_fail++; return -1; }
    return (int)(s->hdr.cbDstLengthUsed / (2 * s->ch));
}

/* Decode one frame into the slot's FIFO. Returns bytes consumed. */
static int mp3h_feed(mp3h_slot* s, const uint8_t* in, int fsize, int rate, int ch) {
    static int silent = -1;   /* MP3_HLE_SILENT=1 (test only): no decode, silence out; measures the decoder's cost */
    if (silent < 0) { const char* e = getenv("MP3_HLE_SILENT"); silent = (e && e[0] == '1'); }
    if (silent) {
        s->rate = rate; s->ch = ch; s->last_pcm = MP3H_FRAME;
        for (int i = 0; i < MP3H_FRAME && s->fifo_n < MP3H_FIFO; i++, s->fifo_n++)
            s->fifo[0][s->fifo_n] = s->fifo[1][s->fifo_n] = 0;
        return fsize;
    }
    /* MS_MP3_NATIVE (default 1; 0 = ACM): decode with mp3_dec.h instead of ACM (output within 1 LSB of ACM on
     * race captures, ~35% less time per frame on the PC). Frames it doesn't handle switch
     * that stream to ACM until the stream restarts. */
    static int native = -1;
    if (native < 0) { const char* e = getenv("MS_MP3_NATIVE"); native = (e && *e) ? atoi(e) : 1; }
    if (native && !s->nat_off) {
        if (!s->nat) s->nat = (mp3d_state*)malloc(sizeof(mp3d_state));
        if (s->nat) {
            if (!s->nat_open || s->rate != rate || s->ch != ch) {
                mp3d_reset(s->nat); s->nat_open = 1; s->rate = rate; s->ch = ch; s->fifo_n = 0;
            }
            int16_t npcm[MP3H_FRAME * 2]; int oc = ch;
            const int nn = mp3d_decode(s->nat, in, fsize, npcm, &oc);
            if (nn >= 0) {
                s->last_pcm = nn;
                for (int i = 0; i < nn && s->fifo_n < MP3H_FIFO; i++, s->fifo_n++)
                    for (int c = 0; c < 2; c++)
                        s->fifo[c][s->fifo_n] = npcm[i * oc + (c < oc ? c : 0)];
                return fsize;
            }
        }
        s->nat_off = 1; s->nat_open = 0; s->rate = s->ch = 0; s->fifo_n = 0;
    }
    static int cmode = -1, cchk = 0, ck = MP3H_HIST;   /* ck: frames of history in the key and the replay */
    if (cmode < 0) {
        const char* e = getenv("MP3_CACHE"); cmode = (e && e[0] == '1');
        e = getenv("MP3_CACHE_CHECK"); cchk = (e && e[0] == '1');
        e = getenv("MP3_CACHE_K"); if (e && *e) { ck = atoi(e); if (ck < 1) ck = 1; if (ck > MP3H_HIST) ck = MP3H_HIST; }
        if (cmode && !g_mp3c) g_mp3c = (mp3h_centry*)calloc(MP3H_CACHE_N, sizeof *g_mp3c);
        if (!g_mp3c) cmode = 0;
    }
    {   /* MP3_DUMP=path (test data): every fed frame as slot u16, reopen u8, size u16, bytes */
        static FILE* df = (FILE*)-1;
        if (df == (FILE*)-1) { const char* e = getenv("MP3_DUMP"); df = (e && *e) ? fopen(e, "wb") : NULL; }
        if (df) {
            const uint16_t sl = (uint16_t)(s - g_mp3h), fz = (uint16_t)fsize;
            const uint8_t op = (!s->has || s->rate != rate || s->ch != ch) ? 1 : 0;
            fwrite(&sl, 2, 1, df); fwrite(&op, 1, 1, df); fwrite(&fz, 2, 1, df); fwrite(in, 1, fsize, df);
        }
    }
    if (!s->has || s->rate != rate || s->ch != ch)
        if (!mp3h_open(s, rate, ch, fsize)) { g_mp3h_fail++; return fsize; }
    if (fsize > (int)sizeof s->hist[0]) cmode = 0;   /* not a Layer III frame size we know; stay plain */
    const int16_t* pcm = s->dst; int n = -1;
    mp3h_centry* e = NULL; uint64_t key = 0;
    const uint64_t hc = mp3h_hash(in, fsize);
    if (cmode) {
        const int k = s->nsince < ck ? s->nsince : ck;
        key = hc * 0x9E3779B97F4A7C15ull ^ ((uint64_t)k << 56) ^ ((uint64_t)rate << 8) ^ (uint64_t)ch;
        for (int j = 0; j < k; j++) {   /* hist_n counts pushes; entry (hist_n-1-j) % H is j frames back */
            const int q = (s->hist_n - 1 - j) % MP3H_HIST;
            key = (key ^ s->hist_h[q]) * 0xBF58476D1CE4E5B9ull + (uint64_t)j;
        }
        if (!key) key = 1;
        e = &g_mp3c[key & (MP3H_CACHE_N - 1)];
        if (e->key == key && e->ch == ch && !cchk) { pcm = e->pcm; n = e->n; s->synced = 0; g_mp3c_hit++; }
    }
    if (n < 0) {
        if (!s->synced) {   /* the decoder skipped frames on cache hits: reopen and replay the history */
            const int k = s->nsince < ck ? s->nsince : ck;
            const int keep = s->nsince;
            uint8_t hb[MP3H_HIST][1448]; int hl[MP3H_HIST];
            for (int j = 0; j < k; j++) { const int q = (s->hist_n - k + j) % MP3H_HIST; hl[j] = s->hist_len[q]; memcpy(hb[j], s->hist[q], hl[j]); }
            const int hn = s->hist_n; uint64_t hh[MP3H_HIST]; memcpy(hh, s->hist_h, sizeof hh);
            mp3h_close(s);
            if (!mp3h_open(s, rate, ch, fsize)) { g_mp3h_fail++; return fsize; }
            for (int j = 0; j < k; j++) mp3h_acm(s, hb[j], hl[j]);
            s->hist_n = hn; memcpy(s->hist_h, hh, sizeof hh);
            for (int j = 0; j < k; j++) { const int q = (hn - k + j) % MP3H_HIST; memcpy(s->hist[q], hb[j], hl[j]); s->hist_len[q] = hl[j]; }
            s->nsince = keep; s->synced = 1; g_mp3c_resync++;
        }
        n = mp3h_acm(s, in, fsize);
        if (n < 0) return fsize;
        pcm = s->dst;
        if (cmode) {
            g_mp3c_miss++;
            if (n <= MP3H_FRAME) {
                if (cchk && e->key == key && e->ch == ch) {
                    g_mp3c_chk++;
                    if (e->n != n || memcmp(e->pcm, pcm, (size_t)n * ch * 2)) g_mp3c_bad++;
                }
                e->key = key; e->ch = ch; e->n = n; memcpy(e->pcm, pcm, (size_t)n * ch * 2);
            }
        }
    }
    if (cmode) {
        const int q = s->hist_n % MP3H_HIST;
        memcpy(s->hist[q], in, fsize); s->hist_len[q] = fsize; s->hist_h[q] = hc;
        s->hist_n++; if (s->nsince < 1000000) s->nsince++;
    }
    s->last_pcm = n;
    for (int i = 0; i < n && s->fifo_n < MP3H_FIFO; i++, s->fifo_n++)
        for (int c = 0; c < 2; c++)
            s->fifo[c][s->fifo_n] = pcm[i * ch + (c < ch ? c : 0)];
    return fsize;
}

/* Runs instead of the stand-in at pc 0x19800. Returns 1 if it handled the call. */
static int mp3_hle(spu_context* ctx) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("MS_MP3_HLE"); on = (e && !strcmp(e, "decode")) ? 1 : 0; }
    if (!on || memcmp(&ctx->ls[0x19820], "MP3HLE01", 8) != 0) return 0;

    uint8_t* ls = ctx->ls;
    uint32_t lr = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    uint32_t in = ctx->gpr[3]._u32[0] & SPU_LS_MASK;
    uint32_t a  = ctx->gpr[4]._u32[0] & SPU_LS_MASK & ~0xFu;
    uint32_t b  = ctx->gpr[5]._u32[0] & SPU_LS_MASK & ~0xFu;
    uint32_t ea = mp3h_rd32(ls, b + 0x10);
    int init = (lr == 0x8168);
    uint32_t consumed = 0, out_bytes = 0, ret = 0;

    LARGE_INTEGER t_a; QueryPerformanceCounter(&t_a);
    AcquireSRWLockExclusive(&g_mp3h_lock);
    long k = ++g_mp3h_calls;
    mp3h_slot* s = mp3h_slot_for(ea, init);
    if (init) {
        /* skip an ID3v2 tag if the stream starts with one */
        if (ls[in] == 'I' && ls[in+1] == 'D' && ls[in+2] == '3')
            consumed = 10 + (((ls[in+6] & 0x7F) << 21) | ((ls[in+7] & 0x7F) << 14)
                           | ((ls[in+8] & 0x7F) << 7) | (ls[in+9] & 0x7F));
        ret = 1;                                   /* "ok, go on" */
    } else {
        int rate = 0, ch = 0, fsize = mp3h_header(&ls[in], &rate, &ch);
        uint32_t skip = 0;
        while (!fsize && skip < 4096 && in + skip + 4 < SPU_LS_SIZE) {   /* resync */
            skip++; fsize = mp3h_header(&ls[in + skip], &rate, &ch);
        }
        if (fsize && in + skip + fsize <= SPU_LS_SIZE) {
            if (s->fresh) {   /* joined mid-chunk: prime on the chunk's earlier frames still in LS */
                uint32_t p = 0x31800;
                int r2, c2, f2;
                while (p < in + skip && (f2 = mp3h_header(&ls[p], &r2, &c2)) && p + f2 <= in + skip) {
                    mp3h_feed(s, &ls[p], f2, r2, c2); p += f2;
                }
                s->fifo_n = 0; s->fresh = 0;
            }
            consumed = skip + mp3h_feed(s, &ls[in + skip], fsize, rate, ch);
            /* one frame of output per call; zero-pad while the decoder primes */
            int outch = s->ch ? s->ch : 1;
            for (int c = 0; c < outch; c++) {
                uint32_t o = MP3H_OUT_LSA + 4096u * c;
                for (int i = 0; i < MP3H_FRAME; i++) {
                    int16_t v = (i < s->fifo_n) ? s->fifo[c][i] : 0;
                    ls[o + 2*i] = (uint8_t)((uint16_t)v >> 8); ls[o + 2*i + 1] = (uint8_t)v;
                }
            }
            int took = s->fifo_n < MP3H_FRAME ? s->fifo_n : MP3H_FRAME;
            for (int c = 0; c < 2; c++)
                memmove(s->fifo[c], s->fifo[c] + took, (s->fifo_n - took) * sizeof(int16_t));
            s->fifo_n -= took;
            out_bytes = MP3H_FRAME * 2; ret = MP3H_OUT_LSA;
        } else {
            consumed = skip;  /* no frame here: drop what was scanned, no output */
        }
    }
    s->ea_next = ea;
    if (k <= 40 || (k % 500) == 0) {
        extern uint8_t* vm_base;
        static uint32_t prev_dea = 0;
        int pk = 0, mpk = -1;
        if (ret == MP3H_OUT_LSA)
            for (int i = 0; i < MP3H_FRAME; i++) { int v = (int16_t)((ls[ret+2*i] << 8) | ls[ret+2*i+1]); if (v < 0) v = -v; if (v > pk) pk = v; }
        if (vm_base && prev_dea) { mpk = 0;
            for (int i = 0; i < MP3H_FRAME; i++) { const uint8_t* q = vm_base + prev_dea + 2*i; int v = (int16_t)((q[0] << 8) | q[1]); if (v < 0) v = -v; if (v > mpk) mpk = v; } }
        uint32_t r80 = ctx->gpr[80]._u32[0], r122 = ctx->gpr[122]._u32[0] & SPU_LS_MASK;
        uint32_t tb = mp3h_rd32(ls, r122 & ~3u);
        uint32_t dea = r80 * 2304u + tb;
        fprintf(stderr, "[mp3-hle] call#%ld %s ea=%08X in=%05X hdr=%02X%02X%02X%02X used=%u out=%u pcm=%d fifo=%d slot=%d resets=%ld fail=%ld cache hit=%ld miss=%ld resync=%ld chk=%ld bad=%ld pk=%d chans=%u r80=%u tab=%08X dea=%08X prevmem_pk=%d\n",
                k, init ? "init" : "dec ", ea, in, ls[in], ls[in+1], ls[in+2], ls[in+3],
                consumed, out_bytes, s->last_pcm, s->fifo_n, (int)(s - g_mp3h), g_mp3h_resets, g_mp3h_fail, g_mp3c_hit, g_mp3c_miss, g_mp3c_resync, g_mp3c_chk, g_mp3c_bad,
                pk, ls[0x35A21], r80, tb, dea, mpk);
        prev_dea = dea;
    }
    {   /* AUDIO_RATE: time spent in the HLE decoder, per 5 s */
        static int tm = -1; static LARGE_INTEGER f, w0; static double acc, mx; static long n;
        if (tm < 0) { tm = getenv("AUDIO_RATE") ? 1 : 0; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&w0); }
        if (tm) {
            LARGE_INTEGER t_b; QueryPerformanceCounter(&t_b);
            double us = (double)(t_b.QuadPart - t_a.QuadPart) * 1e6 / f.QuadPart;
            acc += us; n++; if (us > mx) mx = us;
            if ((t_b.QuadPart - w0.QuadPart) > 5 * f.QuadPart) {
                fprintf(stderr, "[mp3-time] calls=%ld busy=%.1fms/5s max=%.0fus\n", n, acc / 1000.0, mx);
                acc = mx = 0; n = 0; w0 = t_b;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_mp3h_lock);

    if ((k == 3000 || k == 6000) && getenv("MP3_SCAN")) {
        /* find copies of the tone frame anywhere in guest memory: s16be, s16le, f32be, f32le */
        extern uint8_t* vm_base;
        uint8_t pat[4][32]; int pl[4] = {32, 32, 32, 32};
        for (int i = 0; i < 16; i++) {
            int16_t v = (int16_t)(12000.0 * sin(6.283185307 * 1000.0 * (i + 1) / 48000.0));
            pat[0][2*i] = (uint8_t)((uint16_t)v >> 8); pat[0][2*i+1] = (uint8_t)v;
            pat[1][2*i] = (uint8_t)v; pat[1][2*i+1] = (uint8_t)((uint16_t)v >> 8);
        }
        for (int i = 0; i < 8; i++) {
            float f = (float)(int16_t)(12000.0 * sin(6.283185307 * 1000.0 * (i + 1) / 48000.0)) / 32768.0f;
            uint32_t u; memcpy(&u, &f, 4);
            for (int j = 0; j < 4; j++) { pat[2][4*i+j] = (uint8_t)(u >> (24 - 8*j)); pat[3][4*i+j] = (uint8_t)(u >> (8*j)); }
        }
        int hits = 0;
        for (uint64_t off = 0; off < 0x100000000ull && hits < 200; ) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery(vm_base + off, &mi, sizeof mi)) break;
            uint64_t rs = (uint64_t)((uint8_t*)mi.BaseAddress + mi.RegionSize - (vm_base + off));
            if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                const uint8_t* p = vm_base + off;
                for (uint64_t i = 0; i + 32 <= rs && hits < 200; i += 2)
                    for (int t = 0; t < 4; t++)
                        if (p[i] == pat[t][0] && p[i+1] == pat[t][1] && !memcmp(p + i, pat[t], pl[t])) {
                            uint64_t ea = off + i;
                            if (ea >= 0x13240000ull && ea < 0x13260000ull) continue;   /* skip the decoder output rings */
                            fprintf(stderr, "[mp3-scan] k=%ld type=%d ea=%08llX\n", k, t, (unsigned long long)ea); hits++;
                            i = (i | 0xFFEull);                                         /* one hit per 4 KB page */
                            break;
                        }
            }
            off += rs;
        }
        fprintf(stderr, "[mp3-scan] k=%ld done hits=%d\n", k, hits);
    }

    /* match the real codec's status words (traced): A={used,FFFF,FFFF,FFFF}, B={out,2,2,2} */
    mp3h_wr32(ls, a, consumed);
    for (int i = 1; i < 4; i++) mp3h_wr32(ls, a + 4u * i, 0xFFFFu);
    mp3h_wr32(ls, b, out_bytes);
    for (int i = 1; i < 4; i++) mp3h_wr32(ls, b + 4u * i, out_bytes ? 2u : 0u);
    for (int i = 0; i < 4; i++) ctx->gpr[3]._u32[i] = ret;
    ctx->pc = lr & ~3u;
    return 1;
}
#else
static int mp3_hle(spu_context* ctx) { (void)ctx; return 0; }
#endif

#endif /* MP3_HLE_H */
