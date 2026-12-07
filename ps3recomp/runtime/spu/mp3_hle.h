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

#define MP3H_SLOTS   256  /* once boosts unlock a race runs ~120 streams at once; fewer slots thrash
                             (LRU evicts every stream each frame -> reset -> silent frame -> no SFX) */
#define MP3H_FRAME   1152
#define MP3H_FIFO    (MP3H_FRAME * 8)
#define MP3H_OUT_LSA 0x1A000u          /* inside the codec overlay region (0x19800-0x2C000) */

typedef struct {
    int used, fresh, last_pcm; uint32_t ea_next, base; uint64_t stamp;
    int rate, ch;
    HACMSTREAM has; ACMSTREAMHEADER hdr; int prepared;
    uint8_t  src[2048];
    int16_t  dst[MP3H_FRAME * 2 * 4];
    int16_t  fifo[2][MP3H_FIFO]; int fifo_n;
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
        mp3h_close(s); s->fifo_n = 0; s->rate = s->ch = 0; g_mp3h_resets++;
        s->fresh = 1;
    }
    if (!s) {   /* new stream: take a free slot, else the least recently used */
        s = &g_mp3h[0];
        for (int i = 0; i < MP3H_SLOTS; i++) {
            if (!g_mp3h[i].used) { s = &g_mp3h[i]; break; }
            if (g_mp3h[i].stamp < s->stamp) s = &g_mp3h[i];
        }
        mp3h_close(s); s->used = 1; s->fifo_n = 0; s->rate = s->ch = 0; s->base = ea; g_mp3h_resets++;
        s->fresh = 1;
    }
    s->stamp = ++g_mp3h_clock;
    return s;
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
    if (!s->has || s->rate != rate || s->ch != ch)
        if (!mp3h_open(s, rate, ch, fsize)) { g_mp3h_fail++; return fsize; }
    memcpy(s->src, in, fsize);
    s->hdr.cbSrcLength = fsize; s->hdr.cbDstLength = sizeof s->dst; s->hdr.cbDstLengthUsed = 0;
    if (acmStreamConvert(s->has, &s->hdr, ACM_STREAMCONVERTF_BLOCKALIGN)) { g_mp3h_fail++; return fsize; }
    int n = (int)(s->hdr.cbDstLengthUsed / (2 * ch));
    s->last_pcm = n;
    for (int i = 0; i < n && s->fifo_n < MP3H_FIFO; i++, s->fifo_n++)
        for (int c = 0; c < 2; c++)
            s->fifo[c][s->fifo_n] = s->dst[i * ch + (c < ch ? c : 0)];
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
        fprintf(stderr, "[mp3-hle] call#%ld %s ea=%08X in=%05X hdr=%02X%02X%02X%02X used=%u out=%u pcm=%d fifo=%d slot=%d resets=%ld fail=%ld pk=%d chans=%u r80=%u tab=%08X dea=%08X prevmem_pk=%d\n",
                k, init ? "init" : "dec ", ea, in, ls[in], ls[in+1], ls[in+2], ls[in+3],
                consumed, out_bytes, s->last_pcm, s->fifo_n, (int)(s - g_mp3h), g_mp3h_resets, g_mp3h_fail,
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
