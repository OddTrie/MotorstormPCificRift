/* spu_world.c -- the world drawing job (SPURS job module db10221f), written natively.
 *
 * Input: a header with the frame's matrices and parameters, the visible instance ids, the
 * vertex stream descriptors. Output: RSX commands in 16 KB pieces of a ring in guest memory,
 * taken with an atomic counter and chained with jumps, and a counter of finished jobs.
 *
 * The device state, the command buffer and the draw list keep the game's layout in local
 * store (big-endian), so a run can be compared with the lifted code byte for byte. */
#include <stdlib.h>
#include <stdio.h>
#include "spu_context.h"
#include "spu_dma.h"
#include "spu_world.h"
#ifdef SPU_NJOB_OK
spu_nat g_nat_world = { "WORLD", -1 };

/* ---- local store map ---- */
enum {
    CMD_BUF = 0x13800, CMD_SIZE = 0x4000, DEV = 0x17800,
    LIST = 0x1D980, LIST_HEAD = 0x1E980, ITEM_EXTRA = 0x1EA00, ITEMS = 0x1EA80,
    /* job globals, one word at the start of a quad */
    G_COUNTER = 0x13710, G_BUFSIZE = 0x13720, G_RING = 0x13730, G_RING_EA = 0x13740, G_CHUNK = 0x13750,
    G_IOMAP = 0x13760, G_LEFT = 0x13770, G_TAG = 0x137A0, G_STENCIL = 0x28A80, G_FADE = 0x28A90, G_FADEAMOUNT = 0x28AA0, G_NITEMS = 0x28AB0,
    /* device state */
    D_STREAMS = 0x00, D_START = 0x14, D_END = 0x18, D_CUR = 0x1C, D_VPROG = 0x30, D_FPROG = 0x830, D_STATES = 0x3030,
    D_VIEWPORT = 0x3230, D_FBSIZE = 0x3240, D_SAMPLES = 0x3248, D_TIME0 = 0x324C, D_TIME1 = 0x3250, D_FPDIRTY = 0x3254, D_FLIP = 0x3258,
    D_STREAMIDX = 0x3260, D_INDEXIDX = 0x3268, D_INDEXDESC = 0x3270, D_STREAMDESC = 0x3274, D_DIRTY = 0x327C, D_ATTRMASK = 0x3280,
    D_ATTRS = 0x3284, D_TEXS = 0x3288, D_MATERIAL = 0x328C, D_STREAMHEAD = 0x3290, D_INDEXHEAD = 0x3298, D_FMT = 0x329C,
    D_MATRIX = 0x32A0, D_DEPENDS = 0x36A0, D_VPPTR = 0x36E0, D_VPEA = 0x36E4, D_FPPTR = 0x36E8, D_FPEA = 0x36EC,
    W_STREAM0 = 0x36F0, W_STREAM1 = 0x3730, W_INDEX = 0x3770, W_MATERIAL = 0x37A0, W_TEXTURE = 0x3AC0,
    D_SAMPLERS = 0x3AF0, D_ATTR = 0x3AF4, D_ATTROFS = 0x3C40, D_CONST = 0x3D40, D_TEX = 0x5D40, D_TEXPTR = 0x6040, D_TEXKEY = 0x6080,
    D_STENCILOP = 0x6100, D_ALPHA = 0x6130, D_BLEND = 0x6138, D_LISTSIZE = 0x6148, D_LISTEND = 0x614C, D_LIST = 0x6150,
    D_CULLFACE = 0x6154, D_CULL = 0x6158, D_CULLON = 0x615C, D_BLENDON = 0x6160, D_BLENDEQ = 0x6164, D_COVFUNC = 0x6168, D_COV1 = 0x616C, D_COV0 = 0x616D, D_COVHW = 0x616E,
    D_FPCTRL = 0x6174, D_RATE = 0x6178
};
enum { M_WORLD, M_VIEW, M_PROJ, M_WORLDVIEW, M_VIEWPROJ, M_WVP, M_INVVIEW, M_WORLD2, M_VIEW2, M_VIEWPROJ2, M_WORLDVIEW2, M_WVP2 };

typedef struct {
    uint8_t* ls; uint8_t* d; spu_context* ctx;
    uint32_t cur, end;                              /* command buffer cursor */
    uint32_t table, h;
    int dry; uint32_t nrec, bad_put, puts; const uint32_t* rec;
} world;

static void odd(int line, uint32_t v) {
    static volatile long shown;
    if (__atomic_fetch_add(&shown, 1, __ATOMIC_RELAXED) < 20) fprintf(stderr, "[world] unexpected input, line %d: %08X\n", line, v);
}

NJ_I uint32_t be(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
NJ_I uint32_t be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }
NJ_I void put(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
NJ_I uint32_t gw(world* w, uint32_t a) { return be(w->d + a); }
NJ_I void sw(world* w, uint32_t a, uint32_t v) { put(w->d + a, v); }
NJ_I uint32_t lw(world* w, uint32_t a) { return nj_w(w->ls, a); }
NJ_I void slw(world* w, uint32_t a, uint32_t v) { nj_sw(w->ls, a, v); }
NJ_I uint8_t* lsp(world* w, uint32_t a) { return w->ls + (a & 0x3FFFFu); }
NJ_I u128 q_load(const uint8_t* p) { u128 r; const __m128i v = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p), _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)); memcpy(&r, &v, 16); return r; }
NJ_I void q_store(uint8_t* p, u128 v) { __m128i x; memcpy(&x, &v, 16); _mm_storeu_si128((__m128i*)p, _mm_shuffle_epi8(x, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12))); }
NJ_I u128 q4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { u128 r; r._u32[0] = a; r._u32[1] = b; r._u32[2] = c; r._u32[3] = d; return r; }

static int g_checking; static SPU_THREAD_LOCAL uint64_t t_sum;      /* comparing: a checksum of all that was read */
static const uint8_t* mem(uint32_t ea, uint32_t size) {
    static const uint8_t none[0x4000];
    const uint8_t* p = mfc_ea_range_committed(ea, size) ? vm_base + ea : none;
    if (__builtin_expect(g_checking, 0)) for (uint32_t i = 0; i < size; i++) t_sum = (t_sum ^ p[i]) * 0x100000001B3ull;
    return p;
}
static void get(world* w, uint32_t lsa, uint32_t ea, uint32_t size) {
    lsa &= 0x3FFF0u;
    if (!size) return;
    if (size > 0x4000u || lsa + size > 0x40000u) { odd(__LINE__, size); return; }
    memcpy(w->ls + lsa, mem(ea, size), size);
}

/* ---- the command buffer ---- */
/* old value of a counter in guest memory, with `add` added to it */
static uint32_t atom(world* w, uint32_t ea, uint32_t add) {
    spu_context* c = w->ctx; const uint32_t a = 0x80u + (ea & 124u);
    for (;;) {
        spu_wrch(c, MFC_LSA, nj_splat(0x80)); spu_wrch(c, MFC_EAL, nj_splat(ea & ~127u)); spu_wrch(c, MFC_Cmd, nj_splat(0xD0));
        (void)spu_rdch(c, MFC_RdAtomicStat);
        const uint32_t old = lw(w, a); slw(w, a, old + add);
        spu_wrch(c, MFC_LSA, nj_splat(0x80)); spu_wrch(c, MFC_EAL, nj_splat(ea & ~127u)); spu_wrch(c, MFC_Cmd, nj_splat(0xB4));
        if (!(spu_rdch(c, MFC_RdAtomicStat)._u32[0] & 1u)) return old;
    }
}
static uint32_t send(world* w) {
    const uint32_t size = (((w->cur - CMD_BUF) & ~3u) + 15u) & ~15u, ea = lw(w, G_RING_EA) + lw(w, G_CHUNK) - lw(w, G_RING);
    w->puts++;
    if (w->dry) { if (size && mfc_ea_range_committed(ea, size) && memcmp(w->ls + CMD_BUF, vm_base + ea, size)) w->bad_put++; return size; }
    if (size) {
        spu_context* c = w->ctx;
        spu_wrch(c, MFC_LSA, nj_splat(CMD_BUF)); spu_wrch(c, MFC_EAL, nj_splat(ea)); spu_wrch(c, MFC_Size, nj_splat(size));
        spu_wrch(c, MFC_TagID, nj_splat(lw(w, G_TAG))); spu_wrch(c, MFC_Cmd, nj_splat(0x20));
    }
    return size;
}
static __attribute__((noinline)) void flush(world* w) {
    uint32_t n;
    if (w->dry) { n = w->nrec ? *w->rec : 0; if (w->nrec) { w->nrec--; w->rec++; } else w->bad_put++; }
    else n = atom(w, lw(w, G_COUNTER), 1);
    const uint32_t next = (n << 14) + lw(w, G_RING), io = nj_h(w->ls, lw(w, G_IOMAP) + (next >> 20) * 2u);
    put(w->ls + w->cur, (io > 0xFF ? ~0u : (io << 20 | (next & 0xFFFFFu))) | 0x20000000u); w->cur += 4;
    const uint32_t size = send(w);
    if (!w->dry) atom(w, lw(w, G_LEFT), CMD_SIZE - size);
    slw(w, G_CHUNK, next); w->cur = CMD_BUF;
}
/* room for n words, returned as the place to write them */
NJ_I uint8_t* room(world* w, uint32_t n) {
    if (__builtin_expect(w->cur + 4u * n > w->end, 0)) flush(w);
    uint8_t* p = w->ls + w->cur; w->cur += 4u * n; return p;
}
NJ_I void cmd2(world* w, uint32_t a, uint32_t b) { uint8_t* p = room(w, 2); put(p, a); put(p + 4, b); }
NJ_I void cmd3(world* w, uint32_t a, uint32_t b, uint32_t c) { uint8_t* p = room(w, 3); put(p, a); put(p + 4, b); put(p + 8, c); }
NJ_I void cmd4(world* w, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { uint8_t* p = room(w, 4); put(p, a); put(p + 4, b); put(p + 8, c); put(p + 12, d); }

/* ---- vertex constants ---- */
static void constants(world* w, uint32_t idx, const uint8_t* src, uint32_t n) {
    for (uint32_t i = 0; i < n; i++, src += 16) {
        uint8_t* o = lsp(w, DEV + D_CONST + 16u * (idx + i));
        const __m128i v = _mm_loadu_si128((const __m128i*)src), c = _mm_loadu_si128((const __m128i*)o);
        if (_mm_movemask_epi8(_mm_cmpeq_epi32(v, c)) == 0xFFFF) continue;
        int same = 1; for (int k = 0; k < 16 && same; k += 4) same = nj_key(be(src + k)) == nj_key(be(o + k));   /* all zeros and denormals are equal */
        if (same) continue;
        _mm_storeu_si128((__m128i*)o, v);
        uint8_t* p = room(w, 6); put(p, 0x141EFC); put(p + 4, idx + i); _mm_storeu_si128((__m128i*)(p + 8), v);
    }
}
/* constants patched into the fragment program: idx = n table indices */
static void fragment_constants(world* w, const uint8_t* idx, const uint8_t* src, uint32_t n) {
    const uint32_t ctrl = lw(w, gw(w, D_FMT) + 0x2D0);
    if (gw(w, D_FPCTRL) != ctrl) {
        sw(w, D_FPCTRL, ctrl);
        const uint32_t v = ((ctrl ^ 1u) & 1u) | 0xFEED0000u;
        uint8_t* p = room(w, 8);
        put(p, 0x86184); put(p + 4, v); put(p + 8, v); put(p + 12, 0x4630C); put(p + 16, ctrl & ~3u); put(p + 20, 0x86300); put(p + 24, 0xB); put(p + 28, 0x10001000);
    }
    for (uint32_t k = 0; k < n; k++, src += 16) {
        const uint32_t i = be16(idx + 2 * k);
        if (i == 0xFFFF) continue;
        const uint32_t base = gw(w, D_FPPTR);
        if (lw(w, base + 0x14) > i) {
            const uint32_t at = base + lw(w, base + 4 * i + 0x18), cnt = nj_h(w->ls, at);
            if (cnt) {
                uint32_t v[4]; for (int j = 0; j < 4; j++) { const uint32_t x = be(src + 4 * j); v[j] = x << 16 | x >> 16; }
                uint8_t* p = room(w, 9 * cnt);
                for (uint32_t j = 0; j < cnt; j++, p += 36) {
                    const uint32_t o = nj_h(w->ls, at + 2 + 2 * j);
                    put(p, 0xCA304); put(p + 4, ((o << 2) & 0x3FF) | ((o << 8) & 0xFFFF0000u)); put(p + 8, 0x10004); put(p + 12, 0x10004); put(p + 16, 0x10A400);
                    for (int m = 0; m < 4; m++) put(p + 20 + 4 * m, v[m]);
                }
            }
        }
        sw(w, D_FPDIRTY, 1);
    }
}

/* ---- matrices ---- */
#define FMA spu_fma
#define FNMS spu_fnms
#define FMS spu_fms
#define FM spu_fm
NJ_I u128 lane(u128 a, int i) { return nj_splat(a._u32[i]); }
NJ_I u128 yzx(u128 a) { return q4(a._u32[1], a._u32[2], a._u32[0], a._u32[3]); }
NJ_I u128 zxy(u128 a) { return q4(a._u32[2], a._u32[0], a._u32[1], a._u32[3]); }
NJ_I u128 rot2(u128 a) { return q4(a._u32[2], a._u32[3], a._u32[0], a._u32[1]); }
NJ_I u128 swap1(u128 a) { return q4(a._u32[1], a._u32[0], a._u32[3], a._u32[2]); }
NJ_I u128 xform(const u128 m[4], u128 v) {
    return spu_fa(FMA(m[2], lane(v, 2), FM(m[0], lane(v, 0))), FMA(m[3], lane(v, 3), FM(m[1], lane(v, 1))));
}
NJ_I u128 dot3(u128 a, u128 b) { return FMA(lane(a, 2), lane(b, 2), FMA(lane(a, 1), lane(b, 1), FM(a, b))); }   /* in word 0 */
NJ_I u128 cross(u128 a, u128 b) { return FNMS(zxy(a), yzx(b), FM(yzx(a), zxy(b))); }
NJ_I u128 normal(u128 a) {
    const u128 n = lane(dot3(a, a), 0), e = spu_fi(n, spu_frsqest(n));
    return FM(a, FMA(FNMS(e, FM(e, n), nj_splat(0x3F800001)), FM(e, nj_splat(0x3F000000)), e));
}
static void load4(u128 m[4], const uint8_t* p) { for (int i = 0; i < 4; i++) m[i] = q_load(p + 16 * i); }
static void store4(uint8_t* p, const u128 m[4]) { for (int i = 0; i < 4; i++) q_store(p + 16 * i, m[i]); }
#define MATRIX(w, i) ((w)->d + D_MATRIX + 0x40u * (i))

/* m: the new matrix, as in guest memory. Notes what depends on it and which way it turns. */
static void set_matrix(world* w, int slot, const uint8_t* m) {
    uint8_t* o = MATRIX(w, slot);
    if (!memcmp(o, m, 64)) return;
    memmove(o, m, 64);
    const u128 z = q_load(o + 32), c = cross(q_load(o), q_load(o + 16));
    sw(w, D_DIRTY, gw(w, D_DIRTY) | gw(w, D_DEPENDS + 4 * slot));
    const uint32_t f = gw(w, D_FLIP);
    sw(w, D_FLIP, nj_gt(dot3(c, z)._u32[0], 0) ? f | 1u << slot : f & ~(1u << slot));
}
static void multiply(world* w, int to, int a, int b) {
    u128 m[4], v[4], r[4]; uint8_t t[64];
    load4(m, MATRIX(w, a)); load4(v, MATRIX(w, b));
    for (int i = 0; i < 4; i++) r[i] = xform(m, v[i]);
    store4(t, r); set_matrix(w, to, t);
}
static void update_matrices(world* w) {
    if (gw(w, D_DIRTY) & 0x010) multiply(w, M_VIEWPROJ, M_PROJ, M_VIEW);
    if (gw(w, D_DIRTY) & 0x008) multiply(w, M_WORLDVIEW, M_VIEW, M_WORLD);
    if (gw(w, D_DIRTY) & 0x020) multiply(w, M_WVP, M_VIEWPROJ, M_WORLD);
    if (gw(w, D_DIRTY) & 0x400) multiply(w, M_WORLDVIEW2, M_VIEW2, M_WORLD2);
    if (gw(w, D_DIRTY) & 0x200) multiply(w, M_VIEWPROJ2, M_PROJ, M_VIEW2);
    if (gw(w, D_DIRTY) & 0x800) multiply(w, M_WVP2, M_PROJ, M_WORLDVIEW2);
    sw(w, D_DIRTY, 0);
}
static void invert(u128 r[4], const u128 m[4]) {
    /* columns, pairwise swapped */
    const u128 a = q4(m[0]._u32[0], m[1]._u32[0], m[2]._u32[0], m[3]._u32[0]);                       /* r57 */
    const u128 b = q4(m[2]._u32[1], m[3]._u32[1], m[0]._u32[1], m[1]._u32[1]);                       /* r53 */
    const u128 c = q4(m[0]._u32[2], m[1]._u32[2], m[2]._u32[2], m[3]._u32[2]);                       /* r27 */
    const u128 d = q4(m[2]._u32[3], m[3]._u32[3], m[0]._u32[3], m[1]._u32[3]);                       /* r50 */
    const u128 c2 = rot2(c);
    const u128 t22 = swap1(FM(c, d)), t2 = swap1(FM(b, c)), t73 = swap1(FM(a, b)), t60 = swap1(FM(a, d));
    const u128 t70 = swap1(FM(d, rot2(b))), t58 = swap1(FM(a, c2));
    const u128 r0 = FNMS(c2, rot2(t70), FMA(c2, t70, FNMS(d, rot2(t2), FMA(d, t2, FMS(b, rot2(t22), FM(b, t22))))));
    const u128 r1 = FNMS(d, rot2(t58), FMA(d, t58, FMA(c2, rot2(t60), FNMS(c2, t60, rot2(FMS(a, rot2(t22), FM(a, t22)))))));
    const u128 r2 = FNMS(b, rot2(t60), FMA(b, t60, FMS(d, rot2(t73), FMA(d, t73, rot2(FMS(a, rot2(t70), FM(a, t70)))))));
    const u128 r3 = FMA(b, rot2(t58), FNMS(b, t58, FNMS(c2, rot2(t73), FMS(c2, t73, rot2(FMS(a, rot2(t2), FM(a, t2)))))));
    const u128 p = FM(a, r0), det = spu_fa(spu_fa(p, spu_rotqbyi(p, 4)), spu_fa(spu_rotqbyi(p, 12), spu_rotqbyi(p, 8)));
    const u128 e = spu_fi(det, spu_frest(det)), s = FMA(FNMS(det, e, nj_splat(0x3F800001)), e, e);
    r[0] = FM(r0, s); r[1] = FM(r1, s); r[2] = FM(r2, s); r[3] = FM(r3, s);
}
static void transpose(u128 r[4], const u128 m[4]) {
    u128 t[4]; for (int i = 0; i < 4; i++) for (int k = 0; k < 4; k++) t[i]._u32[k] = m[k]._u32[i];
    memcpy(r, t, sizeof t);
}

/* ---- shader parameters ---- */
/* a parameter's description in guest memory: +4 where it goes, +12 texture number, +16 kind */
static void parameter(world* w, const uint8_t* P, const uint8_t* idx, const uint8_t* v, uint32_t n) {
    if (P[4] & 0xF0) fragment_constants(w, idx, v, n); else constants(w, be16(idx), v, n);
}
static void matrix_parameter(world* w, const uint8_t* P, const uint8_t* idx, const uint8_t* m) {
    const int view = (P[16] & 0xF8) == 0x10; const uint32_t how = (P[16] >> 1) & 3u;
    u128 t[4]; uint8_t b[64];
    if (how == 1 && view) { parameter(w, P, idx, MATRIX(w, M_INVVIEW), 4); return; }
    if (how == 0 || (how == 3 && view)) { parameter(w, P, idx, m, 4); return; }
    load4(t, m);
    if (how != 2) invert(t, t);
    if (how != 1) transpose(t, t);
    store4(b, t); parameter(w, P, idx, b, 4);
}
static void vector_parameter(world* w, const uint8_t* P, const uint8_t* idx, u128 v) {
    const uint32_t space = (be16(P + 16) >> 7) & 3u; uint8_t b[16];
    if (space >= 2) {
        u128 m[4], t[4]; load4(m, MATRIX(w, space == 2 ? M_WORLD : M_VIEW)); transpose(t, m);
        const u128 d = spu_fs(v, m[3]);
        v = FMA(t[2], lane(d, 2), FMA(t[1], lane(d, 1), FM(t[0], lane(d, 0)))); v._u32[3] = 0;
    }
    q_store(b, v); parameter(w, P, idx, b, 1);
}
/* num / a */
static u128 divide(uint32_t num, u128 a) {
    const u128 one = nj_splat(num), y = spu_fi(a, spu_frest(a)), t = FM(one, y);
    return FMA(FNMS(t, a, one), y, t);
}
static void screen_parameter(world* w, const uint8_t* P, const uint8_t* idx) {
    const u128 sx = divide(0x3F800000, spu_csflt(nj_splat(gw(w, D_VIEWPORT + 8)), 0x9B)), sy = divide(0x3F800000, spu_csflt(nj_splat(gw(w, D_VIEWPORT + 12)), 0x9B));
    u128 v = q4(sx._u32[0], sy._u32[0] ^ 0x80000000u, FM(sx, spu_csflt(nj_splat(0u - gw(w, D_VIEWPORT)), 0x9B))._u32[0],
                FMA(sy, spu_cuflt(nj_splat(gw(w, D_FBSIZE + 4) - gw(w, D_VIEWPORT + 4) - gw(w, D_VIEWPORT + 12)), 0x9B), nj_splat(0x3F800000))._u32[0]);
    if ((P[16] & 0xF8) == 0x90) {
        const uint32_t s = gw(w, D_SAMPLES); u128 o = nj_splat(0);
        if (s >= 1 && s <= 3) o._u32[2] = divide(0x3E800000, spu_cuflt(nj_splat(gw(w, D_FBSIZE)), 0x9B))._u32[0];
        if (s == 2 || s == 3) o._u32[3] = divide(0x3E800000, spu_cuflt(nj_splat(gw(w, D_FBSIZE + 4)), 0x9B))._u32[0];
        v = spu_fa(v, o);
    }
    vector_parameter(w, P, idx, v);
}
/* the object's matrix turned to face the eye, or the way back out of it */
static void facing(world* w, u128 r[4], int back) {
    u128 m[4]; load4(m, MATRIX(w, M_WORLD));
    const u128 x = normal(cross(m[1], normal(spu_fs(q_load(MATRIX(w, M_INVVIEW) + 48), m[3]))));
    u128 e[4] = { x, m[1], cross(x, m[1]), m[3] }; e[0]._u32[3] = 0; e[2]._u32[3] = 0;
    if (!back) { memcpy(r, e, sizeof e); return; }
    u128 t[4]; transpose(t, e); t[3] = q4(0, 0, 0, 0x3F800000);
    for (int i = 0; i < 3; i++) r[i] = xform(t, m[i]);
    r[3] = t[3];
}
static void biased(world* w, const uint8_t* P, const uint8_t* idx, int slot) {
    const u128 b[4] = { q4(0x3F000000, 0, 0, 0), q4(0, 0xBF000000, 0, 0), q4(0, 0, 0x3F000000, 0), q4(0x3F000000, 0x3F000000, 0x3F000000, 0x3F800000) };
    u128 m[4]; uint8_t t[64]; load4(m, MATRIX(w, slot));
    for (int i = 0; i < 4; i++) m[i] = xform(b, m[i]);
    store4(t, m); matrix_parameter(w, P, idx, t);
}

/* ---- textures ---- */
/* merges a texture's sampler settings into its register block and writes the block */
static void set_texture(world* w, uint32_t unit, uint32_t block, const uint8_t* key) {
    uint8_t* t = lsp(w, block);
    const uint32_t b0 = key[4], b1 = key[5], b2 = key[6], b3 = key[7], h0 = be16(key + 4), h1 = be16(key + 6);
    uint32_t v = ((b0 >> 6) + 1) << 24 | ((b0 >> 3) & 7) << 16 | (be(t + 0x14) & 0xF0F0FFFFu);
    const uint32_t cmp = ((b0 >> 1) & 3) << 13;
    if (cmp) v = (v & ~0xE000u) | cmp;
    const uint32_t an = b2 >> 6;
    put(t + 0x0C, an << 4 | (be(t + 0x0C) & ~0x70u));
    uint32_t c = (an ? 0x20u : 0u) | (be(t + 8) & ~0x20u);
    c = (c & ~0xF0000u) | (((h0 >> 6) & 7) + 1) << 16;
    c = (c & ~0xFu) | (((b1 >> 3) & 7) + 1);
    c = (c & ~0xF00u) | (((b1 & 7) + 1) << 8);
    c = (c & ~0xF00000u) | ((b3 & 1) ? 0x700000u : 0u);
    put(t + 0x14, (v & ~0x1FFFu) | ((h1 >> 1) & 0x1FFF)); put(t + 8, c);
    uint8_t* p = room(w, 15);
    put(p, (unit * 0x20 + 0x1A00) | 0x200000); memcpy(p + 4, t, 32);
    put(p + 36, (unit * 4 + 0x1840) | 0x40000); memcpy(p + 40, t + 32, 4);
    put(p + 44, (unit * 4 + 0xB00) | 0x40000); memcpy(p + 48, t + 36, 4);
    put(p + 52, (unit * 4 + 0x1D00) | 0x40000); memcpy(p + 56, t + 40, 4);
}
static void clear_textures(world* w, uint32_t mask) {
    for (mask &= 0xFFFF; mask; mask &= mask - 1) {
        const uint32_t i = (uint32_t)__builtin_ctz(mask);
        cmd2(w, (0x1A0C + 0x20 * i) | 0x40000, 0);
        sw(w, D_TEXPTR + 4 * i, 0); sw(w, D_TEXKEY + 8 * i, 0); sw(w, D_TEXKEY + 8 * i + 4, 0);
    }
}
/* A cached window into an array in guest memory: n quads of data, then {n, pointer, address, 0, array} */
static uint32_t window(world* w, uint32_t at, uint32_t quads, uint32_t ea) {
    const uint32_t h = at + 16 * quads, base = DEV + at;
    if (gw(w, h + 4) != ea) {
        sw(w, h + 4, base + (ea & 15u));
        if (ea && gw(w, h + 8) != (ea & ~15u)) { sw(w, h + 8, ea & ~15u); get(w, base, ea & ~15u, 16 * gw(w, h)); }
    }
    return gw(w, h + 4);
}
static void texture_parameter(world* w, const uint8_t* P, const uint8_t* idx) {
    const uint32_t from = window(w, W_TEXTURE, 1, be(P + 12) * 8 + gw(w, W_TEXTURE + 0x20)), unit = be16(idx), fmt = gw(w, D_FMT);
    const uint32_t block = gw(w, D_SAMPLERS) + (P[16] >> 3) * 0x2C - 0x344;
    slw(w, fmt + 0x1F0 + 4 * unit, block); slw(w, fmt + 0x2B4, lw(w, fmt + 0x2B4) | (unit < 32 ? 1u << unit : 0));
    uint8_t* key = lsp(w, fmt + 0x230 + 8 * unit); memcpy(key, lsp(w, from), 8);
    if (unit > 15) { odd(__LINE__, unit); return; }
    uint8_t* have = w->d + D_TEXKEY + 8 * unit;
    if (!memcmp(have, key, 8)) return;
    sw(w, D_TEXPTR + 4 * unit, block); memcpy(have, key, 8);
    set_texture(w, unit, block, key);
    sw(w, D_TEXS, gw(w, D_TEXS) | 1u << unit);
}
static void replace_texture(world* w, uint32_t unit, uint32_t ea) {
    const uint32_t fmt = gw(w, D_FMT);
    if (unit > 15 || !(lw(w, fmt + 0x2B4) >> unit & 1u)) return;
    const uint32_t block = DEV + D_TEX + unit * 0x30;
    slw(w, fmt + 0x1F0 + 4 * unit, ea); get(w, block, ea, 0x30);
    sw(w, D_TEXPTR + 4 * unit, block); set_texture(w, unit, block, w->d + D_TEXKEY + 8 * unit);
}

/* everything the material's shaders take per object */
static void parameters(world* w) {
    const uint32_t fmt = gw(w, D_FMT), n = nj_b(w->ls, fmt + 0x2C1);
    u128 face[4]; uint8_t t[64];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* P = mem(lw(w, fmt + 0x100 + 4 * i), 20); uint8_t idx[8]; memcpy(idx, lsp(w, fmt + 0x150 + 8 * i), 8);
        const uint32_t kind = (P[16] >> 3) - 1u;
        static const uint8_t from[8] = { M_WORLD, M_VIEW, M_PROJ, M_WORLDVIEW, M_WORLDVIEW2, M_WVP, M_WVP2, M_VIEWPROJ };
        if (kind < 8) matrix_parameter(w, P, idx, MATRIX(w, from[kind]));
        else switch (kind) {
        case 8: case 9: facing(w, face, kind == 9); store4(t, face); matrix_parameter(w, P, idx, t); break;
        case 10: vector_parameter(w, P, idx, q_load(MATRIX(w, M_INVVIEW) + 48)); break;
        case 12: case 13: q_store(t, nj_splat(gw(w, kind == 12 ? D_TIME0 : D_TIME1))); parameter(w, P, idx, t, 1); break;
        case 14: biased(w, P, idx, M_VIEWPROJ); break;
        case 15: biased(w, P, idx, M_PROJ); break;
        case 16: case 17: screen_parameter(w, P, idx); break;
        case 18: case 19: case 20: case 21: texture_parameter(w, P, idx); break;
        default: odd(__LINE__, kind);
        }
    }
    if (gw(w, D_FPDIRTY)) { cmd2(w, 0x408E4, lw(w, fmt + 0x2D0)); sw(w, D_FPDIRTY, 0); }
}

/* ---- render state ---- */
static void set_cull(world* w, uint32_t face) {
    if (gw(w, D_CULLFACE) == face) return;
    sw(w, D_CULLFACE, face);
    if (face) cmd2(w, 0x41830, face);
    if (w->d[D_CULLON] == (face != 0)) return;
    cmd2(w, 0x4183C, face != 0); w->d[D_CULLON] = face != 0;
}
/* the cull mode the material asked for, turned round when the matrices mirror */
static void cull(world* w) {
    const uint32_t m = gw(w, D_CULL), f = gw(w, D_FLIP);
    const int turned = ((f >> 6 & 1u) ^ 1u) == (f & 1u), other = m == 2 || m == 3;
    set_cull(w, !m ? 0 : turned != other ? 0x404 : 0x405);
}
static void set_blend(world* w, uint32_t mode, uint32_t s, uint32_t d) {
    static const uint16_t T[9][4] = { { 0 }, { 0x302, 0x303, 0x305, 1 }, { 0x302, 1, 0, 1 }, { 0x302, 1, 0x302, 1 }, { 1, 0x303, 1, 0x303 }, { 0x306, 0x300, 0x306, 0x300 }, { 0 }, { 0x302, 0x303, 1, 1 }, { 1, 1, 1, 0 } };
    uint32_t as = 1, ad = 1;
    if (mode == 6) cmd3(w, 0x80314, s | s << 16, d | d << 16);
    if (mode && mode != 6 && mode < 9) { s = T[mode][0]; d = T[mode][1]; as = T[mode][2]; ad = T[mode][3]; }
    const uint32_t eq = mode == 3 ? 0x800B : 0x8006, on = mode ? 0xF : 0;
    if (gw(w, D_BLENDEQ) != eq) { sw(w, D_BLENDEQ, eq); cmd2(w, 0x40320, eq | eq << 16); }
    if (gw(w, D_BLENDON) != on) { sw(w, D_BLENDON, on); cmd4(w, 0x40310, on != 0, 0x4036C, on & 0xE); }
    if (gw(w, D_BLEND) == s && gw(w, D_BLEND + 4) == d && gw(w, D_BLEND + 8) == as && gw(w, D_BLEND + 12) == ad) return;
    sw(w, D_BLEND, s); sw(w, D_BLEND + 4, d); sw(w, D_BLEND + 8, as); sw(w, D_BLEND + 12, ad);
    cmd3(w, 0x80314, s | as << 16, d | ad << 16);
}
static void set_depth(world* w, uint32_t mode) {
    if (mode > 3) { odd(__LINE__, mode); return; }
    const uint32_t func = mode == 1 ? 0x207 : 0x203; const uint8_t write = mode & 1;
    w->d[D_COV0] = mode != 0;
    cmd2(w, 0x40A74, mode && w->d[D_COVHW]);
    if (gw(w, D_COVFUNC) != func) { sw(w, D_COVFUNC, func); cmd2(w, 0x40A6C, func); }
    if (w->d[D_COV1] == write || !w->d[D_COVHW]) return;
    w->d[D_COV1] = write; cmd2(w, 0x40A70, write);
}
static void set_stencil(world* w, uint32_t op, uint32_t ref, uint32_t mask) {
    const uint32_t R = 0x10000, M = 0x20000, S = D_STENCILOP;
    static const uint32_t T[12][6] = {
        { 0xFF, 0x1E00, 0x1E01, 0x207, 0x40, 0xFF }, { 0xFF, 0x1E00, 0x1E01, 0x207, 0, 0xFF }, { 0xFF, 0x1E00, 0x1E00, 0x202, 0x40, 0xFF }, { 0 },
        { 0, 0x1E01, 0x1E00, 0x205, 0x10000, 0x10000 }, { 0xFF, 0x1E00, 0x1E00, 0x202, 0xFF, 0x20000 }, { 0xFF, 0x1E00, 0x1E00, 0x202, 0x10000, 0x20000 }, { 0xFF, 0x1E00, 0x1E00, 0x205, 0x10000, 0xFF },
        { 0xFF, 0x1E00, 0x1E01, 0x207, 0x10000, 0xFF }, { 0x80, 0x1E00, 0x1E01, 0x205, 0x80, 0x80 }, { 0xFF, 0x1E01, 0x1E00, 0x207, 0xFF, 0xFF }, { 0xFF, 0x1E00, 0x1E00, 0x205, 0xFF, 0xFF } };
    if (op == 3) {
        cmd2(w, 0x40328, 0); cmd4(w, 0x4032C, 0xFF, 0x4034C, 0xFF); sw(w, S, 3); return;
    }
    if (gw(w, S) == op && gw(w, S + 4) == ref && gw(w, S + 8) == mask) return;
    if (op > 11) { odd(__LINE__, op); return; }
    sw(w, S, op); sw(w, S + 4, ref); sw(w, S + 8, mask);
    const uint32_t* t = T[op], wm = op == 4 ? ref == 0 : t[0];
#define ARG(x) ((x) == R ? ref : (x) == M ? mask : (x))
    const uint32_t a = ARG(t[4]), b = ARG(t[5]);
#undef ARG
    cmd2(w, 0x40328, 1);
    if (gw(w, S + 0x0C) != wm) { sw(w, S + 0x0C, wm); cmd4(w, 0x4032C, wm, 0x4034C, wm); }
    if (gw(w, S + 0x10) != 0x1E00 || gw(w, S + 0x14) != t[1] || gw(w, S + 0x18) != t[2]) {
        sw(w, S + 0x10, 0x1E00); sw(w, S + 0x14, t[1]); sw(w, S + 0x18, t[2]);
        uint8_t* p = room(w, 8);
        put(p, 0xC033C); put(p + 4, 0x1E00); put(p + 8, t[1]); put(p + 12, t[2]); put(p + 16, 0xC035C); put(p + 20, 0x1E00); put(p + 24, t[1]); put(p + 28, t[2]);
    }
    if (gw(w, S + 0x1C) != t[3] || gw(w, S + 0x20) != a || gw(w, S + 0x24) != b) {
        sw(w, S + 0x1C, t[3]); sw(w, S + 0x20, a); sw(w, S + 0x24, b);
        uint8_t* p = room(w, 8);
        put(p, 0xC0330); put(p + 4, t[3]); put(p + 8, a); put(p + 12, b); put(p + 16, 0xC0350); put(p + 20, t[3]); put(p + 24, a); put(p + 28, b);
    }
}
static void set_alpha(world* w, uint32_t func, uint32_t ref) {
    const uint32_t r = spu_cfltu(FM(nj_splat(ref), nj_splat(0x437F0000)), 0xAD)._u32[0] & 0xFF;
    if (gw(w, D_ALPHA) == func && gw(w, D_ALPHA + 4) == r) return;
    sw(w, D_ALPHA, func); sw(w, D_ALPHA + 4, r);
    cmd2(w, 0x40304, func != 0x207);
    if (func != 0x207) cmd3(w, 0x80308, func, r);
}
/* the material's own render states: a list {.., size, kind, values}; and their defaults back */
static int has_states(world* w) { return gw(w, D_FMT) && ((lw(w, gw(w, D_FMT) + 0x2D4) + 15u) & ~15u) && gw(w, D_LISTSIZE); }
static void material_states(world* w, int undo) {
    if (!has_states(w)) return;
    for (uint32_t p = gw(w, D_LIST), end = p + gw(w, D_LISTSIZE), n = 0; p != end; ) {
        const uint32_t kind = lw(w, p + 8), a = lw(w, p + 12), b = lw(w, p + 16), c = lw(w, p + 20);
        if (++n > 200) { odd(__LINE__, kind); return; }
        switch (kind) {
        case 0: if (undo) set_blend(w, 0, 0x302, 1); else set_blend(w, a, b, c); break;
        case 1: if (undo) { sw(w, D_CULL, 1); set_cull(w, 0x405); } else { sw(w, D_CULL, a); cull(w); } break;
        case 2: set_depth(w, undo ? (w->d[D_COVHW] ? 3 : 0) : a); break;
        case 4: if (undo) set_stencil(w, 3, 0, 0); else set_stencil(w, a, b, c); break;
        case 6: if (w->d[D_RATE] & 0x80) odd(__LINE__, w->d[D_RATE]); cmd2(w, 0x41D7C, undo ? 0xFFFF0001u : 0xFFFF0011u); break;
        default: odd(__LINE__, kind);
        }
        p += lw(w, p + 4);
    }
}

/* ---- vertex attributes ---- */
static void clear_attributes(world* w, uint32_t mask) {
    for (mask &= 0xFFFF; mask; mask &= mask - 1) {
        const uint32_t i = (uint32_t)__builtin_ctz(mask);
        uint8_t* a = w->d + D_ATTR + 0x14 * i; uint8_t* o = w->d + D_ATTROFS + 16 * i;
        cmd2(w, (0x1740 + 4 * i) | 0x40000, 2);
        if (be(a) == 2 && !be(a + 4) && !be(a + 8) && !be(a + 12)) a[16] = 0;
        else { put(a, 2); put(a + 4, 0); put(a + 8, 0); put(a + 12, 0); a[16] = 1; }
        if (!be(o) && !be(o + 4)) o[8] = 0; else { put(o, 0); put(o + 4, 0); o[8] = 1; }
    }
}
static void attributes(world* w, uint32_t first) {
    const uint32_t s0 = gw(w, D_STREAMDESC), s1 = gw(w, D_STREAMDESC + 4), m1 = s1 ? lw(w, s1 + 0x50) : 0, m0 = s0 ? lw(w, s0 + 0x50) & ~m1 : 0;
    const uint32_t used = lw(w, gw(w, D_FMT) + 0x2B0) & (m0 | m1) & 0xFFFFu;
    uint32_t stride[2], base[2], where[2]; const uint8_t* desc[2];
    for (int k = 0; k < 2; k++) if ((k ? m1 : m0) & used) {
        const uint32_t s = k ? s1 : s0, h = gw(w, D_STREAMHEAD + 4 * k);
        desc[k] = lsp(w, s); stride[k] = lw(w, s + 0x58);
        base[k] = lw(w, h + (lw(w, h) & 0xFFu) * 4 + 4) + stride[k] * first; where[k] = lw(w, 0x13480 + 4 * lw(w, h + 12));
    }
    for (uint32_t m = used; m; m &= m - 1) {
        const uint32_t i = (uint32_t)__builtin_ctz(m), k = m1 >> i & 1u; const uint8_t* s = desc[k] + i;
        uint8_t* a = w->d + D_ATTR + 0x14 * i; uint8_t* o = w->d + D_ATTROFS + 16 * i;
        const uint32_t type = s[0x10], size = s[0x20], freq = s[0x40], at = s[0] + base[k];
        if (be(a) == type && be(a + 4) == size && be(a + 8) == stride[k] && be(a + 12) == freq) a[16] = 0;
        else {
            put(a, type); put(a + 4, size); put(a + 8, stride[k]); put(a + 12, freq); a[16] = 1;
            cmd2(w, (0x1740 + 4 * i) | 0x40000, size << 4 | freq << 16 | stride[k] << 8 | type);
        }
        if (be(o) == at && be(o + 4) == where[k]) o[8] = 0;
        else { put(o, at); put(o + 4, where[k]); o[8] = 1; cmd2(w, (0x1680 + 4 * i) | 0x40000, at | where[k]); }
    }
    const uint32_t was = gw(w, D_ATTRS);
    if (was != used) { sw(w, D_ATTRS, was & ~used); clear_attributes(w, was & ~used); sw(w, D_ATTRS, used); }
}
static void before_draw(world* w, uint32_t first) {
    const uint32_t s0 = gw(w, D_STREAMDESC), s1 = gw(w, D_STREAMDESC + 4);
    uint32_t m = s0 ? lw(w, s0 + 0x54) : 0; if (s1) m = (m & ~lw(w, s1 + 0x50)) | lw(w, s1 + 0x54);
    if (gw(w, D_ATTRMASK) != m) { sw(w, D_ATTRMASK, m); cmd2(w, 0x41FC0, m); }
    attributes(w, first); parameters(w); cull(w);
}

/* ---- commands ---- */
static void batches(uint8_t* p, uint32_t first, uint32_t count) {
    uint32_t v = first | 0xFF000000u;
    for (uint32_t i = count >> 8; i; i--, p += 4, v += 0x100) put(p, v);
    if (count & 0xFF) put(p, ((count & 0xFF) - 1) << 24 | (v & 0xFFFFFFu));
}
static void draw_indexed(world* w, int32_t prim, uint32_t first, uint32_t count, uint32_t base) {
    before_draw(w, base);
    const uint32_t how = lw(w, 0x13490 + 4 * (uint32_t)prim), h = gw(w, D_INDEXHEAD), at = lw(w, h + 4 * nj_b(w->ls, h + 3) + 4);
    const uint32_t kind = lw(w, 0x134C0 + 4 * lw(w, h + 12)) | lw(w, 0x134B0 + 4 * nj_b(w->ls, gw(w, D_INDEXDESC) + 0x10));
    if (!count) return;
    const uint32_t n = (count + 0xFF) >> 8; uint8_t* p = room(w, n + 8);
    put(p, 0x8181C); put(p + 4, at); put(p + 8, kind); put(p + 12, 0x41808); put(p + 16, how); put(p + 20, n << 18 | 0x40001824);
    batches(p + 24, first, count); put(p + 4 * n + 24, 0x41808); put(p + 4 * n + 28, 0);
}
static void draw_arrays(world* w, uint32_t prim, uint32_t first, uint32_t count) {
    before_draw(w, 0);
    if (!count) return;
    const uint32_t n = (count + 0xFF) >> 8; uint8_t* p = room(w, n + 9);
    put(p, 0x400C1714); put(p + 4, 0); put(p + 8, 0); put(p + 12, 0); put(p + 16, 0x41808); put(p + 20, lw(w, 0x13490 + 4 * prim)); put(p + 24, n << 18 | 0x40001814);
    batches(p + 28, first, count); put(p + 4 * n + 28, 0x41808); put(p + 4 * n + 32, 0);
}
static void vertex_program(world* w) {
    const uint32_t fmt = gw(w, D_FMT), ea = lw(w, fmt + 0x2C4);
    if (gw(w, D_VPEA) == ea) return;
    sw(w, D_VPEA, ea); get(w, DEV + D_VPROG, ea, (lw(w, fmt + 0x2B8) + 15u) & ~15u); sw(w, D_VPPTR, DEV + D_VPROG);
    const uint8_t* v = w->d + D_VPROG; const uint32_t ins = be16(v), n = be16(v + 0x16); const uint8_t* s = v + be16(v + 0x12);
    const uint32_t most = ins * 16 + ((ins >> 1) & ~3u) + 12;
    if (w->cur + most > w->end) flush(w);
    uint8_t* p = w->ls + w->cur;
    put(p, 0x41E9C); put(p + 4, be16(v + 2)); p += 8;
    for (uint32_t g = ins >> 3; g; g--, s += 128, p += 132) { put(p, 0x800B80); memcpy(p + 4, s, 128); }
    if (ins & 7) { put(p, (ins & 7) << 20 | 0xB80); memcpy(p + 4, s, (ins & 7) * 16); p += 4 + (ins & 7) * 16; }
    w->cur = (uint32_t)(p - w->ls);
    p = room(w, 7 + 6 * n);
    put(p, 0x41EA0); put(p + 4, be16(v + 2)); put(p + 8, 0x81FF0); memcpy(p + 12, v + 4, 8); put(p + 20, 0x41EF8); memcpy(p + 24, v + 12, 4); p += 28;
    s = v + ((n * 4 + 0x27) & ~15u);
    for (uint32_t i = 0; i < n; i++, p += 24, s += 16) { put(p, 0x141EFC); memcpy(p + 4, v + 0x18 + 4 * i, 4); memcpy(p + 8, s, 16); }
    /* the program's own constants are not what the cache says any more */
    for (uint32_t i = 0, k = nj_b(w->ls, fmt + 0x2C3) >> 1; i < k; i++) nj_sq(w->ls, DEV + D_CONST + 16 * nj_h(w->ls, fmt + 0x1B0 + 2 * i), nj_splat(0xC7C34FF3u));
}
static void set_material(world* w, uint32_t id) {
    if (gw(w, D_MATERIAL) == id) return;
    material_states(w, 1);
    sw(w, D_MATERIAL, id);
    const uint32_t fmt = window(w, W_MATERIAL, 0x30, gw(w, W_MATERIAL + 0x310) + id * 0x300);
    sw(w, D_FMT, fmt); vertex_program(w);
    const uint32_t ea = lw(w, fmt + 0x2C8);
    if (gw(w, D_FPEA) != ea) {
        sw(w, D_FPEA, ea); get(w, DEV + D_FPROG, ea, (lw(w, fmt + 0x2BC) + 15u) & ~15u);
        sw(w, D_FPPTR, DEV + D_FPROG); sw(w, D_FPCTRL, ~0u);
    }
    const uint32_t f = gw(w, D_FPPTR); uint32_t in0 = nj_h(w->ls, f + 6), in1 = nj_h(w->ls, f + 4) << 4;
    uint8_t* p = room(w, 15);
    put(p, 0x408E4); put(p + 4, lw(w, fmt + 0x2D0)); put(p + 8, 0x41D60); put(p + 12, lw(w, f + 8)); put(p + 16, 0x280B40);
    for (int i = 0; i < 10; i++, in0 >>= 1, in1 >>= 1) put(p + 20 + 4 * i, (in0 & 1) | (in1 & 0x10));
    for (uint32_t i = 0, n = nj_b(w->ls, fmt + 0x2C0); i < n; i++) constants(w, nj_h(w->ls, fmt + 0x130 + 2 * i), lsp(w, fmt + 16 * i), 1);
    const uint32_t states = lw(w, fmt + 0x2D4);
    if ((states + 15u) & ~15u) {
        get(w, DEV + D_STATES, lw(w, fmt + 0x2CC), (states + 15u) & ~15u);
        sw(w, D_LISTSIZE, states); sw(w, D_LISTEND, states); sw(w, D_LIST, DEV + D_STATES);
    }
    material_states(w, 0);
    const uint32_t used = lw(w, fmt + 0x2B4) & 0xFFFF;
    for (uint32_t m = used; m; m &= m - 1) {
        const uint32_t u = (uint32_t)__builtin_ctz(m), block = DEV + D_TEX + 0x30 * u; const uint8_t* key = lsp(w, fmt + 0x230 + 8 * u);
        uint8_t* have = w->d + D_TEXKEY + 8 * u;
        if (!memcmp(have, key, 8)) continue;
        get(w, block, lw(w, fmt + 0x1F0 + 4 * u), 0x30);
        sw(w, D_TEXPTR + 4 * u, block); memcpy(have, key, 8); set_texture(w, u, block, key);
    }
    const uint32_t was = gw(w, D_TEXS);
    if (was != used) { sw(w, D_TEXS, was & ~used); clear_textures(w, was & ~used); sw(w, D_TEXS, used); }
}
static void set_stream(world* w, uint32_t k, uint32_t idx) {
    if (k > 1) { odd(__LINE__, k); return; }
    sw(w, D_STREAMIDX + 4 * k, idx);
    if (idx == ~0u) { sw(w, D_STREAMHEAD + 4 * k, 0); sw(w, D_STREAMDESC + 4 * k, 0); return; }
    const uint32_t at = W_STREAM0 + 0x40 * k, p = window(w, at, 2, gw(w, at + 0x30) + 32 * idx);
    sw(w, D_STREAMHEAD + 4 * k, p); sw(w, D_STREAMDESC + 4 * k, (lw(w, p) >> 8) * 0x60 + gw(w, D_STREAMS));
}
static void set_indices(world* w, uint32_t idx) {
    sw(w, D_INDEXIDX, idx);
    const uint32_t p = window(w, W_INDEX, 1, gw(w, W_INDEX + 0x20) + 16 * idx);
    sw(w, D_INDEXHEAD, p); sw(w, D_INDEXDESC, (lw(w, p) >> 8) * 0x60 + gw(w, D_STREAMS));
}
static void guest_matrix(world* w, uint32_t ea, int slot) { set_matrix(w, slot, mem(ea & ~15u, 64)); update_matrices(w); }
static void constant1(world* w, uint32_t idx, uint32_t x) { uint8_t b[16] = { 0 }; put(b, x); constants(w, idx, b, 1); }

/* one command of a recorded list */
static void command(world* w, const uint8_t* p) {
    const uint32_t kind = be(p);
    switch (kind) {
    case 1: draw_arrays(w, be(p + 4), be(p + 8), be(p + 12)); break;
    case 2: draw_indexed(w, (int8_t)p[4], be(p + 8), (uint32_t)((int32_t)(be(p + 4) << 8) >> 8), be(p + 12)); break;
    case 3: set_material(w, be(p + 8)); break;
    case 4: set_stream(w, be(p + 4), be(p + 12)); break;
    case 5: set_indices(w, be(p + 8)); break;
    case 6: guest_matrix(w, be(p + 4), M_WORLD); break;
    case 7: set_matrix(w, M_WORLD, p + 16); update_matrices(w); break;
    case 8: guest_matrix(w, be(p + 4), M_WORLD2); break;
    case 9: set_matrix(w, M_WORLD2, p + 16); update_matrices(w); break;
    case 10: switch (be(p + 4)) {
        case 5: case 6: case 7: case 8: constants(w, be(p + 12), p + 24, 1); break;
        case 10: constants(w, be(p + 12), p + 24, 4); break;
        case 11: replace_texture(w, be(p + 12), be(p + 24)); break;
        case 12: { const uint32_t n = be(p + 16), at = DEV + 0x2430; get(w, at, be(p + 24), 16 * n);
            for (uint32_t i = 0; i < n; i++) { uint8_t* o = room(w, 6); put(o, 0x141EFC); put(o + 4, be(p + 12) + i); memcpy(o + 8, w->ls + at + 16 * i, 16); } } break;
        default: odd(__LINE__, be(p + 4));
        } break;
    case 11: { const uint32_t a = be(p + 8), b = be(p + 12); switch (be(p + 4)) {
        case 0: cmd3(w, 0x81828, a ? 0x1B01 : 0x1B02, a ? 0x1B01 : 0x1B02); break;
        case 1: set_stencil(w, a, b, be(p + 16)); break;
        case 2: set_alpha(w, a, b); break;
        case 3: set_blend(w, 6, a, b); break;
        case 4: cmd3(w, 0x808C0, a >> 16 | (b & 0xFFFF0000u), b << 16 | (a & 0xFFFFu)); break;
        } } break;
    default: odd(__LINE__, kind);
    }
}
static const uint8_t cmd_size[16] = { 16, 16, 16, 16, 16, 16, 16, 80, 16, 80, 48, 32, 16, 16, 16, 16 };
NJ_I const uint8_t* next_command(const uint8_t* p) { return p + cmd_size[be(p) & 15]; }
/* the list just read */
static void draw_list(world* w) {
    const uint8_t* p = w->ls + LIST; const uint8_t* end = p + (lw(w, LIST_HEAD + 4) & ~15u);
    while (p != end && be(p)) { command(w, p); p = next_command(p); }
}
/* the same, with vertex streams replaced: `with` = 3 x {stream, .., .., other stream}, count at +48 */
static void draw_list_with(world* w, const uint8_t* with) {
    const uint8_t* p = w->ls + LIST; const uint32_t n = be(with + 48); int did = 0;
    if (!be(p)) return;
    for (; be(p); p = next_command(p)) {
        command(w, p);
        if (be(p) != 4 || !n) continue;
        for (uint32_t i = 0; i < n; i++) if (be(with + 16 * i) == be(p + 8)) { did = 1; set_stream(w, 1, be(with + 16 * i + 12)); break; }
    }
    if (did) set_stream(w, 1, ~0u);
}

/* ---- the draw list ---- */
/* a wheel: the object's matrix rolled about its axis and placed where the second one says */
static void draw_rolled(world* w, uint32_t mat, uint32_t mat2) {
    u128 m[4]; uint8_t t[64], o[64]; memcpy(o, mem(mat & ~15u, 64), 64); load4(m, o);
    const u128 a = FM(nj_splat(lw(w, ITEM_EXTRA + 4)), nj_splat(0x3BA3D708)), f = FM(a, nj_splat(0x3F22F983));
    const u128 q = spu_cflts(spu_fa(f, spu_selb(nj_splat(0x3F000000), f, nj_splat(0x80000000u))), 0xAD), qf = spu_csflt(q, 0x9B);
    const u128 x = FNMS(qf, nj_splat(0x33A22168), FNMS(qf, nj_splat(0x3FC90FD9), a)), x2 = FM(x, x);
    const u128 c = FMA(FMA(FMA(x2, nj_splat(0u - 0x454DB66Eu), nj_splat(0x3D2AA035)), x2, nj_splat(0u - 0x41000021u)), x2, nj_splat(0x3F800000));
    const u128 s = FMA(FMA(FMA(x2, nj_splat(0u - 0x46B37393u), nj_splat(0x3C088342)), x2, nj_splat(0u - 0x41D5555Fu)), FM(x2, x), x);
    const uint32_t k = q._u32[0] & 3u, k1 = k + 1;
    const uint32_t sn = (k & 1 ? c : s)._u32[0] ^ (k & 2 ? 0x80000000u : 0), cs = (k1 & 1 ? c : s)._u32[0] ^ (k1 & 2 ? 0x80000000u : 0);
    memcpy(t, o, 16); q_store(t + 16, xform(m, q4(0, cs, sn, 0))); q_store(t + 32, xform(m, q4(0, sn ^ 0x80000000u, cs, 0)));
    memcpy(t + 48, mem((mat2 & ~15u) + 48, 16), 16);
    set_matrix(w, M_WORLD2, t); update_matrices(w);
    set_matrix(w, M_WORLD, o); update_matrices(w);
    draw_list_with(w, mem(lw(w, ITEM_EXTRA + 8), 64));
}
/* Comb sort by the last-but-one key, exactly the game's: the order of equal keys is seen on screen */
static void sort_items(uint8_t* items, uint32_t n) {
    static SPU_THREAD_LOCAL struct { uint32_t key[1024]; uint16_t from[1024]; uint8_t copy[1024 * 32]; } t;
    if (n > 1024) { odd(__LINE__, n); return; }
    for (uint32_t i = 0; i < n; i++) { t.key[i] = be(items + 32 * i + 12); t.from[i] = (uint16_t)i; }
    int any = 0;
    for (uint32_t gap = n; ; ) {
        gap = (uint32_t)((double)gap * 0x1.89D89Ep-1); if (gap == 9 || gap == 10) gap = 11; if (!gap) gap = 1;
        int moved = 0;
        for (uint32_t i = 0; i + gap < n; i++) if (t.key[i] > t.key[i + gap]) {
            const uint32_t k = t.key[i]; t.key[i] = t.key[i + gap]; t.key[i + gap] = k;
            const uint16_t f = t.from[i]; t.from[i] = t.from[i + gap]; t.from[i + gap] = f; moved = 1;
        }
        any |= moved;
        if (gap == 1 && !moved) break;
    }
    if (!any) return;
    memcpy(t.copy, items, 32 * n);
    for (uint32_t i = 0; i < n; i++) if (t.from[i] != i) memcpy(items + 32 * i, t.copy + 32 * t.from[i], 32);
}
static void draw_items(world* w, uint32_t at, uint32_t n, uint32_t mode, uint32_t mats, uint32_t mats2) {
    if (!n) return;
    if (mode != 1 && mode != 3 && n > 1) sort_items(lsp(w, at), n);
    uint32_t material = 0, extra = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* it = lsp(w, at + 32 * i);
        const uint32_t m = be(it + 12), fade = be(it + 28), kind = be(it + 16), ex = be(it + 20), mat = mats + be(it) * 0x40, mat2 = mats2 + be(it) * 0x40;
        if (m != material) set_material(w, m);
        material = m;
        if (mode != 2 && mode != 5 && nj_key(fade) != nj_key(lw(w, G_FADE))) {
            const u128 f = nj_splat(fade), one = nj_splat(0x3F800000), amount = nj_splat(lw(w, G_FADEAMOUNT)); u128 v = spu_fa(f, f);
            if (nj_gt(v._u32[0], 0x3F800000)) v = one;
            if (nj_gt(0, v._u32[0])) v = nj_splat(0);
            slw(w, G_FADE, fade); constant1(w, 0x26, FMA(v, amount, spu_fs(one, amount))._u32[0]);
        }
        if (mode == 4 && be(it + 24) != lw(w, G_STENCIL)) { slw(w, G_STENCIL, be(it + 24)); set_stencil(w, 8, be(it + 24), 0xFF); }
        const uint8_t* g = mem(be(it + 8), 8); const uint32_t list = be(g), size = be(g + 4);
        if (size > 0x1000) { odd(__LINE__, size); continue; }
        get(w, LIST, list, size);
        slw(w, LIST_HEAD, LIST); slw(w, LIST_HEAD + 4, size); slw(w, LIST_HEAD + 8, size); w->ls[LIST_HEAD + 12] = 0;
        static const uint8_t extra_size[8] = { 0, 0, 0, 64, 16, 64, 64, 16 };
        if (kind > 7) { odd(__LINE__, kind); continue; }
        if (extra_size[kind] && ex != extra) { get(w, ITEM_EXTRA, ex, extra_size[kind]); extra = ex; }
        if (mode <= 1) guest_matrix(w, mat2, M_WORLD2);
        const uint8_t* e = w->ls + ITEM_EXTRA;
        switch (kind) {
        case 3: case 5: guest_matrix(w, mat, M_WORLD); draw_list_with(w, e); break;
        case 4: draw_rolled(w, mat, mat2); break;
        case 6: case 7:
            if (kind == 6) constant1(w, 0x27, lw(w, ITEM_EXTRA + 4 * (lw(w, w->h + 0x1E0) >> 13 & 0xFF)));
            else { constant1(w, be(e + 4), be(e)); replace_texture(w, be(e + 8), be(e + 12)); }
            /* fall through */
        default: guest_matrix(w, mat, M_WORLD); draw_list(w);
        }
    }
}
/* Visible instances to draw items, until 1023 are together; returns the instances used.
 * ids: {model table entry << 8 | level of detail} */
static uint32_t expand(world* w, uint32_t ids, uint32_t first) {
    const uint32_t h = w->h, info = lw(w, h + 0x1CC), models = lw(w, h + 0x1C0), mats = lw(w, h + 0xDC), lods = lw(w, h + 0xE4), end = lw(w, h + 0x1D4), step = lw(w, h + 0x1D8);
    const uint32_t bits = lw(w, h + 0x1E0), want = (bits >> 24 & 15) == 1 || (bits >> 24 & 15) == 3; const int32_t swap = (int32_t)(bits << 19) >> 24;
    uint32_t n = 0, done = 0;
    for (uint32_t i = first; i != end; i += step, done++) {
        if (done > 0x10000) { odd(__LINE__, end); break; }
        const uint32_t id = lw(w, ids + 4 * i); const uint8_t* e = mem(info + (id >> 8) * 8, 8);
        const uint8_t* model = mem(be(mem(models + 4 * be16(e + 4), 4)), 0x50); const uint32_t part = be16(e + 6);
        const uint8_t* s = mem(be(model + 4) + 0x40 * part, 0x40); const uint8_t* lod = mem(lods + 16 * be(s + 8 * (id & 0xFF) + 4), 16);
        const uint32_t count = be(lod);
        if (count + n > 0x3FF) break;
        const uint8_t* t = mem(be(model + 0x38) + 8 * part, 8); if (!count) continue;
        const uint8_t* mat = mem(be(lod + 4), 4 * count); const uint8_t* geo = mem(be(lod + 8), 4 * count);
        for (uint32_t k = 0; k < count; k++) {
            uint32_t m = be(mat + 4 * k); const uint8_t* f = mem(mats + m * 0x300 + 0x2C0, 0x40);
            if ((f[3] & 1u) != want) continue;
            if (swap >= 0) m = be(f + 0x18 + 4 * swap);
            uint8_t* o = w->ls + ITEMS + 32 * n++;
            memcpy(o, e, 8); memcpy(o + 8, geo + 4 * k, 4); put(o + 12, m); put(o + 16, t[4]); memcpy(o + 20, t, 4); put(o + 24, t[5]); memcpy(o + 28, model + 0x3C, 4);
        }
    }
    slw(w, G_NITEMS, n);
    return done;
}

/* ---- the job ---- */
static void start_device(world* w) {
    const uint32_t t = w->table, h = w->h; const uint8_t* H = lsp(w, h);
    sw(w, D_STREAMS, lw(w, t + 0x18)); sw(w, 4, lw(w, h + 0xD4)); sw(w, 8, lw(w, h + 0xD8)); sw(w, 12, lw(w, h + 0xDC)); sw(w, 16, lw(w, h + 0xE0));
    for (int i = 0; i < 4; i++) sw(w, D_VIEWPORT + 4 * i, lw(w, h + 0x1B0 + 4 * i));
    sw(w, D_FBSIZE, be16(H + 0x1DC)); sw(w, D_FBSIZE + 4, be16(H + 0x1DE)); sw(w, D_SAMPLES, H[0x1E0] >> 4 & 7);
    sw(w, D_TIME0, lw(w, h + 0x1A8)); sw(w, D_TIME1, lw(w, h + 0x1A4)); sw(w, 0x325C, (lw(w, t + 0x1C) >> 8) / 0x60);
    static const uint16_t minus[] = { 0x3268, 0x326C, D_ATTRMASK, D_MATERIAL, D_VPEA, D_FPEA, D_FPCTRL };
    for (unsigned i = 0; i < sizeof minus / 2; i++) sw(w, minus[i], ~0u);
    static const uint16_t win[5][2] = { { W_STREAM0, 2 }, { W_STREAM1, 2 }, { W_INDEX, 1 }, { W_MATERIAL, 0x30 }, { W_TEXTURE, 1 } };
    for (int i = 0; i < 5; i++) { sw(w, win[i][0] + 16 * win[i][1], win[i][1]); sw(w, win[i][0] + 16 * win[i][1] + 4, DEV + win[i][0]); }
    sw(w, D_SAMPLERS, h + 0xE8);
    for (int i = 0; i < 16; i++) sw(w, D_ATTR + 0x14 * i, 2);
    sw(w, D_STENCILOP, 0xC); sw(w, D_CULLFACE, 1); sw(w, D_CULL, 1); w->d[D_CULLON] = 1; sw(w, D_BLENDEQ, 0x8006); sw(w, D_COVFUNC, 0x203); w->d[D_COVHW] = H[0x1E0] >> 7;
    slw(w, G_COUNTER, lw(w, h + 0x198)); slw(w, G_RING_EA, lw(w, h + 0x1A0)); slw(w, G_IOMAP, lw(w, t + 8)); slw(w, G_LEFT, lw(w, h + 0x1E8));
    slw(w, G_BUFSIZE, CMD_SIZE); slw(w, G_RING, lw(w, h + 0x19C)); slw(w, G_CHUNK, lw(w, h + 0x19C) + (lw(w, h + 0xC0) << 14));
    static const uint8_t arg[5] = { 4, 4, 8, 12, 16 };
    for (int i = 0; i < 5; i++) {
        const uint32_t ea = gw(w, arg[i]), at = win[i][0], k = at + 16 * win[i][1];
        if (gw(w, k + 4) != ea) { sw(w, k + 16, ea); window(w, at, win[i][1], ea); }
    }
    static const uint16_t depends[12] = { 0x28, 0x38, 0x30, 0x20, 0x20, 0, 0, 0xC00, 0xE00, 0x800, 0x800, 0 };
    for (int i = 0; i < 12; i++) sw(w, D_DEPENDS + 4 * i, depends[i]);
    w->cur = CMD_BUF; w->end = CMD_BUF + CMD_SIZE - 20;
    sw(w, D_START, CMD_BUF); sw(w, D_CUR, CMD_BUF); sw(w, D_END, w->end); sw(w, 0x20, 0x40D0);
    clear_attributes(w, 0xFFFF); clear_textures(w, 0xFFFF);
    cmd2(w, 0x4183C, 1); set_depth(w, 3);
}
static void finish_device(world* w) {
    material_states(w, 1);
    if (gw(w, D_ATTRS)) { clear_attributes(w, gw(w, D_ATTRS)); sw(w, D_ATTRS, 0); }
    if (gw(w, D_TEXS)) { clear_textures(w, gw(w, D_TEXS)); sw(w, D_TEXS, 0); }
    set_alpha(w, 0x207, 0); set_blend(w, 0, 0, 0);
    if (gw(w, D_CULLFACE) != 0x405) { sw(w, D_CULLFACE, 0x405); cmd2(w, 0x41830, 0x405); if (!w->d[D_CULLON]) { cmd2(w, 0x4183C, 1); w->d[D_CULLON] = 1; } }
    sw(w, D_CULL, 1);
    if (w->d[D_COVHW]) set_depth(w, 3);
    put(room(w, 1), 0x20000);
    const uint32_t size = send(w);
    if (!w->dry) atom(w, lw(w, G_LEFT), CMD_SIZE - size);
    sw(w, D_CUR, w->cur);
}
static void world_job(world* w) {
    const uint32_t h = w->h = lw(w, w->table), bits = lw(w, h + 0x1E0);
    slw(w, G_STENCIL, ~0u); slw(w, G_FADE, 0xBF800000u); slw(w, G_FADEAMOUNT, lw(w, h + 0x1AC));
    u128 v[4], iv[4]; uint8_t t[64]; load4(v, lsp(w, h)); invert(iv, v); store4(t, iv);
    start_device(w);
    set_matrix(w, M_VIEW, lsp(w, h)); set_matrix(w, M_PROJ, lsp(w, h + 0x40)); set_matrix(w, M_VIEW2, lsp(w, h + 0x80)); set_matrix(w, M_INVVIEW, t);
    const uint32_t mode = bits >> 24 & 15, mats = lw(w, h + 0x1C4), mats2 = lw(w, h + 0x1C8);
    switch (bits >> 16 & 0xE0) {
    case 0x40: {
        uint32_t left = lw(w, h + 0xD0), at = lw(w, h + 0x1D0);
        while (left) {
            const uint32_t n = expand(w, lw(w, w->table + 0x10), at);
            draw_items(w, ITEMS, lw(w, G_NITEMS), mode, mats, mats2);
            if (!n || n > left) { odd(__LINE__, left); break; }
            left -= n; at += n * lw(w, h + 0x1D8);
        }
        break; }
    case 0x20: {                                   /* ready items, in pieces */
        const uint32_t most = lw(w, w->table + 0x14) >> 13, buf = lw(w, w->table + 0x10); uint32_t left = lw(w, h + 0xC4) >> 5, ea = lw(w, h + 0xCC), n = most;
        while (left) {
            if (n > left) n = left;
            left -= n; draw_items(w, buf, n, mode, mats, mats2); ea += 32 * n;
            n = most < left ? most : left; if (n) get(w, buf, ea, 32 * n);
        }
        break; }
    case 0x00: {                                   /* a recorded list */
        const uint32_t size = lw(w, h + 0xC8), ea = lw(w, h + 0xCC);
        for (uint32_t at = 0; at < size; ) { const uint8_t* p = mem(ea + at, 80); if (!be(p)) break; command(w, p); at += cmd_size[be(p) & 15]; }
        break; }
    default: odd(__LINE__, bits);
    }
    finish_device(w);
    if (!w->dry) atom(w, lw(w, h + 0x1E4), 1);
}

/* ---- running and comparing ---- */
static SPU_THREAD_LOCAL int t_lifted; static SPU_THREAD_LOCAL uint32_t t_rec[256], t_nrec;
void spu_world_record(uint32_t v) { if (t_lifted && t_nrec < 256) t_rec[t_nrec++] = v; }
static void native(spu_context* ctx, uint8_t* ls, world* w) { memset(w, 0, sizeof *w); w->ls = ls; w->d = ls + DEV; w->ctx = ctx; w->table = ctx->gpr[3]._u32[0] & 0x3FFFFu; }
static void lifted_run(spu_context* ctx, void (SPU_FN *lifted)(spu_context*)) {
    const uint32_t ret = ctx->gpr[0]._u32[0]; const int ie = ctx->int_enable; const uint32_t em = ctx->event_mask;
    ctx->int_enable = 0; ctx->event_mask = 0;      /* its atomics turn interrupts back on */
    t_lifted = 1; ctx->host_depth++; lifted(ctx); spu_drain_call(ctx, ret); ctx->host_depth--; t_lifted = 0; ctx->int_enable = ie; ctx->event_mask = em;
}
int spu_world_run(spu_context* ctx, int mode, void (SPU_FN *lifted)(spu_context*)) {
    static SPU_THREAD_LOCAL unsigned turn; static SPU_THREAD_LOCAL uint8_t* copy;
    if (t_lifted) return 0;
    world w; const uint64_t t0 = __rdtsc();
    if (mode == 1 || (mode == 3 && (++turn & 1))) {
        native(ctx, ctx->ls, &w); world_job(&w);
        if (mode == 3) spu_nat_time(&g_nat_world, 1, 1, __rdtsc() - t0);
        return 1;
    }
    if (mode == 3) { lifted_run(ctx, lifted); spu_nat_time(&g_nat_world, 0, 1, __rdtsc() - t0); return 1; }
    if (!copy && !(copy = (uint8_t*)malloc(0x40000))) return 0;
    /* once before, only for the checksum of what it reads: the game may change that meanwhile */
    static SPU_THREAD_LOCAL uint8_t* start;
    if (!start && !(start = (uint8_t*)malloc(0x40000))) return 0;
    g_checking = 1; memcpy(start, ctx->ls, 0x40000); memcpy(copy, start, 0x40000);
    t_sum = 0; native(ctx, copy, &w); w.dry = 1; world_job(&w); const uint64_t sum = t_sum;
    memcpy(copy, start, 0x40000); native(ctx, copy, &w); t_nrec = 0;
    lifted_run(ctx, lifted);
    t_sum = 0; w.dry = 1; w.rec = t_rec; w.nrec = t_nrec; world_job(&w);
    if (t_sum != sum) {
        static volatile long changed; const long c = __atomic_add_fetch(&changed, 1, __ATOMIC_RELAXED);
        if (c % 1000 == 1) fprintf(stderr, "[njob] WORLD: %ld times not compared, the game changed the input meanwhile\n", c);
        return 1;
    }
    uint32_t n = 0, first = 0;
    for (uint32_t a = 0x136F0; a < 0x28AD0; a += 4) {
        const int global = a < 0x137B0 || a >= 0x28A80;
        if (global ? (a & 15) || (a >= 0x13780 && a < 0x13800) : a >= 0x26A80) continue;   /* the rest of a global's quad, and work space */
        if (a - (DEV + W_TEXTURE) < 16) continue;      /* read from a table the game changes meanwhile; what is used of it is compared elsewhere */
        if (memcmp(copy + a, ctx->ls + a, 4) && !n++) first = a;
    }
    const int bad = n || w.bad_put || w.nrec;
    static volatile long shown;
    if (bad && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 40)
        fprintf(stderr, "[njob] WORLD: %u words differ, first at 0x%05X (+%X) lifted %08X native %08X; %u of %u pieces differ, %u unused\n",
                n, first, first - DEV, nj_w(ctx->ls, first), nj_w(copy, first), w.bad_put, w.puts, w.nrec);
    spu_nat_note(&g_nat_world, bad, 0, 1);
    return 1;
}
#endif
