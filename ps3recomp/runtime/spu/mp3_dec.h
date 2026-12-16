/* Native MPEG-1 Layer III decoder for the MP3 HLE (mp3_hle.h), in place of
 * Windows' ACM codec (Wine's l3codeca on the Steam Deck). Written for this
 * project from ISO/IEC 11172-3; the constant tables (mp3_tables.h) were
 * extracted from libmpg123.
 *
 * Scope: MPEG-1 Layer III, mono or stereo, with M/S stereo. Anything else
 * (MPEG-2/2.5, intensity stereo, free format) returns -1 so the caller can
 * fall back to ACM for that stream.
 *
 * Speed: subbands above the last nonzero line are skipped in alias
 * reduction, IMDCT and matrixing; the hot loops run over contiguous outputs
 * so the compiler vectorizes them without reassociating sums. */
#ifndef MP3_DEC_H
#define MP3_DEC_H

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <immintrin.h>
#include "mp3_tables.h"

typedef struct {
    uint8_t  res[4096]; int res_n;     /* main data of recent frames (bit reservoir) */
    float    overlap[2][32][18];
    int      ov_sb[2];                 /* subbands with nonzero overlap */
    float    v[2][1024]; int voff;     /* synthesis V ring, per channel */
} mp3d_state;

/* ---- tables built once ---- */
static float g_mp3d_pow43[8207];
static float g_mp3d_pow2q[512];         /* 2^(-k/4), k = 0..511 */
static float g_mp3d_gain[256];          /* 2^((global_gain - 210) / 4) */
static float g_mp3d_win[4][36];         /* long block windows by block type (2 unused) */
static float g_mp3d_imdct36[18][36];    /* [k][i] */
static float g_mp3d_win12[12];
static float g_mp3d_imdct12[6][12];
static float g_mp3d_cs[8], g_mp3d_ca[8];
static float g_mp3d_mat[32][32];        /* [k][m] = cos(m (2k+1) pi / 64) */
static float g_mp3d_D[512];
static volatile long g_mp3d_ready;

static void mp3d_init_tables(void) {
    if (g_mp3d_ready) return;
    const double PI = 3.14159265358979323846;
    for (int i = 0; i < 8207; i++) g_mp3d_pow43[i] = (float)pow((double)i, 4.0 / 3.0);
    for (int i = 0; i < 512; i++) g_mp3d_pow2q[i] = (float)pow(2.0, -0.25 * i);
    for (int i = 0; i < 256; i++) g_mp3d_gain[i] = (float)pow(2.0, 0.25 * (i - 210));
    for (int i = 0; i < 36; i++) {
        const double s36 = sin(PI / 36 * (i + 0.5));
        g_mp3d_win[0][i] = (float)s36;
        g_mp3d_win[1][i] = (float)(i < 18 ? s36 : i < 24 ? 1.0 : i < 30 ? sin(PI / 12 * (i - 18 + 0.5)) : 0.0);
        g_mp3d_win[3][i] = (float)(i < 6 ? 0.0 : i < 12 ? sin(PI / 12 * (i - 6 + 0.5)) : i < 18 ? 1.0 : s36);
        g_mp3d_win[2][i] = 0;
        for (int k = 0; k < 18; k++)
            g_mp3d_imdct36[k][i] = (float)cos(PI / 72 * (2 * i + 1 + 18) * (2 * k + 1));
    }
    for (int i = 0; i < 12; i++) {
        g_mp3d_win12[i] = (float)sin(PI / 12 * (i + 0.5));
        for (int k = 0; k < 6; k++)
            g_mp3d_imdct12[k][i] = (float)cos(PI / 24 * (2 * i + 1 + 6) * (2 * k + 1));
    }
    static const double C[8] = {-0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037};
    for (int i = 0; i < 8; i++) {
        const double d = sqrt(1.0 + C[i] * C[i]);
        g_mp3d_cs[i] = (float)(1.0 / d); g_mp3d_ca[i] = (float)(C[i] / d);
    }
    for (int k = 0; k < 32; k++)
        for (int m = 0; m < 32; m++)
            g_mp3d_mat[k][m] = (float)cos(m * (2 * k + 1) * PI / 64);
    /* mp3t_intwin is the smooth prototype; D flips sign every 64 taps */
    for (int i = 0; i < 512; i++) {
        const int j = i <= 256 ? i : 512 - i;
        const double s = ((i >> 6) & 1) ? -1.0 : 1.0;
        g_mp3d_D[i] = (float)(s * mp3t_intwin[j] / 65536.0);
    }
    g_mp3d_ready = 1;
}

static void mp3d_reset(mp3d_state* s) {
    mp3d_init_tables();
    memset(s, 0, sizeof *s);
}

/* ---- bit reader (MSB first); callers keep 4+ zero bytes after the end ---- */
typedef struct { const uint8_t* p; int pos; int end; } mp3d_br;
static inline uint32_t mp3d_peek(const mp3d_br* b, int n) {
    const uint8_t* q = b->p + (b->pos >> 3);
    uint32_t w = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
    return (w << (b->pos & 7)) >> (32 - n);
}
static inline uint32_t mp3d_get(mp3d_br* b, int n) {
    if (!n) return 0;
    uint32_t v = mp3d_peek(b, n); b->pos += n; return v;
}

typedef struct {
    int part23, big_values, global_gain, sf_compress, wsf, block_type, mixed;
    int table[3], subgain[3], region0, region1, preflag, sf_scale, c1table;
} mp3d_gr;

static const uint8_t mp3d_slen1[16] = {0,0,0,0,3,1,1,1,2,2,2,3,3,3,4,4};
static const uint8_t mp3d_slen2[16] = {0,1,2,3,0,1,2,3,1,2,3,1,2,3,2,3};
static const uint8_t mp3d_pretab[22] = {0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,3,3,3,2,0};

/* Huffman-decode one granule/channel into is[576]; returns lines decoded (rest zero). */
static int mp3d_huffman(mp3d_br* b, const mp3d_gr* g, int part23_end, const uint16_t* sfbl, int* is) {
    int r1, r2;
    if (g->wsf) { r1 = 36; r2 = 576; }
    else {
        r1 = sfbl[g->region0 + 1];
        const int k = g->region0 + g->region1 + 2;
        r2 = k < 23 ? sfbl[k] : 576;
    }
    const int bv = g->big_values * 2;
    if (r1 > bv) r1 = bv;
    if (r2 > bv) r2 = bv;
    int i = 0;
    for (int reg = 0; reg < 3; reg++) {
        const int end = reg == 0 ? r1 : reg == 1 ? r2 : bv;
        const int t = g->table[reg];
        if (t == 0 || t == 4 || t == 14) { for (; i < end; i++) is[i] = 0; continue; }
        const int16_t* tab = mp3t_huff[t]; const int lb = mp3t_linbits[t];
        for (; i < end; i += 2) {
            int off = 0, e;
            for (;;) {
                e = tab[off + mp3d_peek(b, 4)];
                if (e >= 0) break;
                b->pos += 4; off -= e;
            }
            b->pos += e >> 8;
            int x = (e >> 4) & 15, y = e & 15;
            if (x) { if (x == 15 && lb) x += (int)mp3d_get(b, lb); if (mp3d_get(b, 1)) x = -x; }
            if (y) { if (y == 15 && lb) y += (int)mp3d_get(b, lb); if (mp3d_get(b, 1)) y = -y; }
            is[i] = x; is[i + 1] = y;
        }
    }
    /* count1 region: quadruples until the granule's bits run out */
    const int16_t* c1 = g->c1table ? mp3t_c1b : mp3t_c1a;
    while (i + 4 <= 576 && b->pos < part23_end) {
        const int start = b->pos;
        const int16_t* v = c1; int y = *v++;
        while (y < 0) { if (mp3d_get(b, 1)) v -= y; y = *v++; }
        int q[4] = { (y >> 3) & 1, (y >> 2) & 1, (y >> 1) & 1, y & 1 };
        for (int k = 0; k < 4; k++) if (q[k] && mp3d_get(b, 1)) q[k] = -q[k];
        if (b->pos > part23_end) { b->pos = start; break; }   /* overran: drop this quad */
        is[i] = q[0]; is[i + 1] = q[1]; is[i + 2] = q[2]; is[i + 3] = q[3]; i += 4;
    }
    const int n = i;
    for (; i < 576; i++) is[i] = 0;
    b->pos = part23_end;
    return n;
}

/* Decode one frame. pcm gets 1152 * channels interleaved samples.
 * Returns 1152 (samples per channel), 0 (not enough reservoir yet: pcm is silence),
 * or -1 (unsupported or broken frame). */
static int mp3d_decode(mp3d_state* st, const uint8_t* f, int fsize, int16_t* pcm, int* out_ch) {
    if (fsize < 4 || f[0] != 0xFF || (f[1] & 0xFE) != 0xFA) return -1;    /* MPEG-1 Layer III */
    const int prot = !(f[1] & 1);
    const int sri = (f[2] >> 2) & 3; if (sri == 3 || (f[2] >> 4) == 0 || (f[2] >> 4) == 15) return -1;
    const int mode = f[3] >> 6, mode_ext = (f[3] >> 4) & 3;
    const int nch = mode == 3 ? 1 : 2;
    const int ms = mode == 1 && (mode_ext & 2);
    if (mode == 1 && (mode_ext & 1)) return -1;                           /* intensity stereo: not here */
    const int si_len = nch == 1 ? 17 : 32;
    const int hdr = 4 + (prot ? 2 : 0);
    if (fsize < hdr + si_len) return -1;
    *out_ch = nch;

    mp3d_br b = { f + hdr, 0, si_len * 8 };
    uint8_t sibuf[40]; memcpy(sibuf, f + hdr, si_len); memset(sibuf + si_len, 0, 8); b.p = sibuf;
    const int mdb = (int)mp3d_get(&b, 9);
    mp3d_get(&b, nch == 1 ? 5 : 3);
    int scfsi[2][4];
    for (int c = 0; c < nch; c++) for (int k = 0; k < 4; k++) scfsi[c][k] = (int)mp3d_get(&b, 1);
    mp3d_gr gr[2][2];
    for (int g = 0; g < 2; g++) for (int c = 0; c < nch; c++) {
        mp3d_gr* x = &gr[g][c];
        x->part23 = (int)mp3d_get(&b, 12); x->big_values = (int)mp3d_get(&b, 9);
        x->global_gain = (int)mp3d_get(&b, 8); x->sf_compress = (int)mp3d_get(&b, 4);
        x->wsf = (int)mp3d_get(&b, 1);
        if (x->wsf) {
            x->block_type = (int)mp3d_get(&b, 2); x->mixed = (int)mp3d_get(&b, 1);
            x->table[0] = (int)mp3d_get(&b, 5); x->table[1] = (int)mp3d_get(&b, 5); x->table[2] = 0;
            for (int w = 0; w < 3; w++) x->subgain[w] = (int)mp3d_get(&b, 3);
            if (x->block_type == 0) return -1;
            x->region0 = (x->block_type == 2 && !x->mixed) ? 8 : 7; x->region1 = 36;
        } else {
            x->block_type = 0; x->mixed = 0;
            for (int r = 0; r < 3; r++) x->table[r] = (int)mp3d_get(&b, 5);
            x->subgain[0] = x->subgain[1] = x->subgain[2] = 0;
            x->region0 = (int)mp3d_get(&b, 4); x->region1 = (int)mp3d_get(&b, 3);
        }
        x->preflag = (int)mp3d_get(&b, 1); x->sf_scale = (int)mp3d_get(&b, 1); x->c1table = (int)mp3d_get(&b, 1);
        if (x->big_values > 288) return -1;
    }

    /* bit reservoir: this frame's main data goes after what earlier frames left */
    const int md_len = fsize - hdr - si_len;
    const int have = st->res_n;
    if (have + md_len + 8 > (int)sizeof st->res) {          /* keep the last 511 bytes */
        const int keep = have < 511 ? have : 511;
        memmove(st->res, st->res + have - keep, keep); st->res_n = keep;
    }
    const int prev = st->res_n;
    memcpy(st->res + st->res_n, f + hdr + si_len, md_len); st->res_n += md_len;
    memset(st->res + st->res_n, 0, 8);
    int ok = mdb <= prev;
    mp3d_br m = { st->res, (prev - mdb) * 8, st->res_n * 8 };

    const int srate_idx = sri;                                /* MPEG-1: 44.1, 48, 32 */
    const uint16_t* sfbl = mp3t_sfb_long[srate_idx];
    const uint16_t* sfbs3 = mp3t_sfb_short[srate_idx];       /* x3 */

    static const float SQ = 0.70710678118654752f;
    int16_t* out = pcm;
    int sf_l[2][22]; int sf_s[2][13][3];
    memset(sf_l, 0, sizeof sf_l); memset(sf_s, 0, sizeof sf_s);
    for (int g = 0; g < 2; g++) {
        float xr[2][576]; int nz[2] = {0, 0}; int sbu[2] = {0, 0};
        for (int c = 0; c < nch; c++) {
            const mp3d_gr* x = &gr[g][c];
            if (!ok) { memset(xr[c], 0, sizeof xr[c]); continue; }
            const int p23_end = m.pos + x->part23;
            if (p23_end > m.end) { ok = 0; memset(xr[c], 0, sizeof xr[c]); continue; }
            /* scalefactors */
            const int s1 = mp3d_slen1[x->sf_compress], s2 = mp3d_slen2[x->sf_compress];
            if (x->block_type == 2) {
                int sfb = 0;
                if (x->mixed) { for (; sfb < 8; sfb++) sf_l[c][sfb] = (int)mp3d_get(&m, s1); sfb = 3; }
                for (; sfb < 12; sfb++) {
                    const int sl = sfb < 6 ? s1 : s2;
                    for (int w = 0; w < 3; w++) sf_s[c][sfb][w] = (int)mp3d_get(&m, sl);
                }
                for (int w = 0; w < 3; w++) sf_s[c][12][w] = 0;
            } else {
                static const int lo[5] = {0, 6, 11, 16, 21};
                for (int k = 0; k < 4; k++) {
                    if (g == 1 && scfsi[c][k]) continue;          /* keep granule 0's */
                    const int sl = k < 2 ? s1 : s2;
                    for (int sfb = lo[k]; sfb < lo[k + 1]; sfb++) sf_l[c][sfb] = (int)mp3d_get(&m, sl);
                }
                sf_l[c][21] = 0;
            }
            int is[576];
            const int n = mp3d_huffman(&m, x, p23_end, sfbl, is);
            /* requantize */
            const int mult = x->sf_scale ? 2 : 1;                /* in quarter-power-of-two steps x2 */
            float* o = xr[c];
            int last = 0;
            for (int i = 0; i < n; i++) if (is[i]) last = i + 1;
            const float gain = g_mp3d_gain[x->global_gain];
            if (x->block_type != 2 || x->mixed) {
                const int lend = x->block_type == 2 ? 36 : 576;
                for (int sfb = 0, i = 0; sfb < 22 && i < lend; sfb++) {
                    const int e = sfbl[sfb + 1] < lend ? sfbl[sfb + 1] : lend;
                    const int sh = 2 * mult * (sf_l[c][sfb] + (x->preflag ? mp3d_pretab[sfb] : 0));
                    const float f2 = gain * (sh < 512 ? g_mp3d_pow2q[sh] : 0.0f);
                    const int e2 = e < n ? e : n;
                    for (; i < e2; i++) {
                        const int v = is[i], a = v < 0 ? -v : v;
                        const float q = g_mp3d_pow43[a] * f2;
                        o[i] = v < 0 ? -q : q;
                    }
                    if (e2 < e) { memset(o + i, 0, (e - i) * sizeof(float)); i = e; }
                }
            }
            if (x->block_type == 2) {
                float tmp[576];
                const int sfb0 = x->mixed ? 3 : 0;
                for (int sfb = sfb0; sfb < 13; sfb++) {
                    const int start = sfbs3[sfb], width = (sfbs3[sfb + 1] - sfbs3[sfb]) / 3;
                    for (int w = 0; w < 3; w++) {
                        const int sh = 2 * mult * sf_s[c][sfb][w] + 8 * x->subgain[w];
                        const float f2 = gain * (sh < 512 ? g_mp3d_pow2q[sh] : 0.0f);
                        for (int j = 0; j < width; j++) {
                            const int v = is[start + w * width + j];
                            const int a = v < 0 ? -v : v; const float q = g_mp3d_pow43[a] * f2;
                            tmp[start + 3 * j + w] = v < 0 ? -q : q;
                        }
                    }
                }
                const int from = x->mixed ? 36 : 0;
                memcpy(o + from, tmp + from, (576 - from) * sizeof(float));
                if (last) last = 576;                             /* reorder spreads lines */
            }
            nz[c] = last;
        }
        if (ms && nch == 2) {
            const int e = nz[0] > nz[1] ? nz[0] : nz[1];
            for (int i = 0; i < e; i++) {
                const float a = xr[0][i], d = xr[1][i];
                xr[0][i] = (a + d) * SQ; xr[1][i] = (a - d) * SQ;
            }
            nz[0] = nz[1] = e;
        }
        for (int c = 0; c < nch; c++) {
            const mp3d_gr* x = &gr[g][c];
            float* o = xr[c];
            int sbn = (nz[c] + 17) / 18;                          /* subbands with data */
            /* alias reduction */
            if (!(x->block_type == 2 && !x->mixed)) {
                const int sbl = x->block_type == 2 ? 2 : (sbn < 32 ? sbn + 1 : 32);
                for (int sb = 1; sb < sbl; sb++)
                    for (int i = 0; i < 8; i++) {
                        const float a = o[18 * sb - 1 - i], d = o[18 * sb + i];
                        o[18 * sb - 1 - i] = a * g_mp3d_cs[i] - d * g_mp3d_ca[i];
                        o[18 * sb + i] = d * g_mp3d_cs[i] + a * g_mp3d_ca[i];
                    }
                if (sbn < sbl) sbn = sbl;
            }
            /* IMDCT + overlap; output in place: o[18*sb + t] = time sample t of subband sb */
            const int sbr = sbn > st->ov_sb[c] ? sbn : st->ov_sb[c];
            int new_ov = 0;
            for (int sb = 0; sb < sbr; sb++) {
                float* X = o + 18 * sb; float* ov = st->overlap[c][sb];
                float z[36];
                const int bt = (x->block_type == 2 && x->mixed && sb < 2) ? 0 : x->block_type;
                if (sb >= sbn) { memset(z, 0, sizeof z); }
                else if (bt != 2) {
                    for (int i = 0; i < 36; i++) z[i] = 0;
                    for (int k = 0; k < 18; k++) {
                        const float xk = X[k]; if (xk == 0.0f) continue;
                        const float* cr = g_mp3d_imdct36[k];
                        for (int i = 0; i < 36; i++) z[i] += xk * cr[i];
                    }
                    const float* w = g_mp3d_win[bt];
                    for (int i = 0; i < 36; i++) z[i] *= w[i];
                } else {
                    for (int i = 0; i < 36; i++) z[i] = 0;
                    for (int w = 0; w < 3; w++) {
                        float y[12] = {0};
                        for (int k = 0; k < 6; k++) {
                            const float xk = X[3 * k + w]; if (xk == 0.0f) continue;
                            for (int i = 0; i < 12; i++) y[i] += xk * g_mp3d_imdct12[k][i];
                        }
                        for (int i = 0; i < 12; i++) z[6 + 6 * w + i] += y[i] * g_mp3d_win12[i];
                    }
                }
                int nzo = 0;
                for (int i = 0; i < 18; i++) { X[i] = z[i] + ov[i]; ov[i] = z[18 + i]; nzo |= ov[i] != 0.0f; }
                if (nzo) new_ov = sb + 1;
                if (sb & 1) for (int i = 1; i < 18; i += 2) X[i] = -X[i];
            }
            for (int sb = sbr; sb < 32; sb++) memset(o + 18 * sb, 0, 18 * sizeof(float));
            st->ov_sb[c] = new_ov;
            sbu[c] = sbr;                                         /* subbands with output samples */
        }
        /* polyphase synthesis: 18 slots of 32 samples */
        for (int t = 0; t < 18; t++) {
            st->voff = (st->voff - 64) & 1023;
            const int vo = st->voff;
            for (int c = 0; c < nch; c++) {
                const float* o = xr[c];
                float X[32];
                for (int mm = 0; mm < 32; mm++) X[mm] = 0;
                const int kn = sbu[c];
                for (int k = 0; k < kn; k++) {
                    const float sk = o[18 * k + t]; if (sk == 0.0f) continue;
                    const float* cr = g_mp3d_mat[k];
                    for (int mm = 0; mm < 32; mm++) X[mm] += sk * cr[mm];
                }
                float* V = st->v[c] + vo;
                for (int i = 0; i < 16; i++) V[i] = X[16 + i];
                V[16] = 0;
                for (int i = 17; i < 48; i++) V[i] = -X[48 - i];
                for (int i = 48; i < 64; i++) V[i] = -X[i - 48];
                float acc[32];
                for (int j = 0; j < 32; j++) acc[j] = 0;
                const float* vb = st->v[c];
                for (int i = 0; i < 8; i++) {
                    const float* v1 = vb + ((vo + 128 * i) & 1023);
                    const float* v2 = vb + ((vo + 128 * i + 64) & 1023) + 32;
                    const float* d1 = g_mp3d_D + 64 * i;
                    const float* d2 = d1 + 32;
                    for (int j = 0; j < 32; j++) acc[j] += v1[j] * d1[j] + v2[j] * d2[j];
                }
                int16_t* po = out + (g * 576 + t * 32) * nch + c;
                int16_t q16[32];
                const __m256 sc = _mm256_set1_ps(32768.0f), hi = _mm256_set1_ps(40000.0f), lo = _mm256_set1_ps(-40000.0f);
                for (int j = 0; j < 32; j += 16) {   /* round to nearest even, saturate */
                    __m256i a = _mm256_cvtps_epi32(_mm256_max_ps(_mm256_min_ps(_mm256_mul_ps(_mm256_loadu_ps(acc + j), sc), hi), lo));
                    __m256i b = _mm256_cvtps_epi32(_mm256_max_ps(_mm256_min_ps(_mm256_mul_ps(_mm256_loadu_ps(acc + j + 8), sc), hi), lo));
                    __m256i pk = _mm256_permute4x64_epi64(_mm256_packs_epi32(a, b), 0xD8);
                    _mm256_storeu_si256((__m256i*)(q16 + j), pk);
                }
                if (nch == 1) memcpy(po, q16, sizeof q16);
                else for (int j = 0; j < 32; j++) po[j * 2] = q16[j];
            }
        }
    }
    /* keep the reservoir bounded */
    if (st->res_n > 2048) {
        const int keep = 511 < st->res_n ? 511 : st->res_n;
        memmove(st->res, st->res + st->res_n - keep, keep); st->res_n = keep;
    }
    return ok ? 1152 : 0;
}

#endif /* MP3_DEC_H */
