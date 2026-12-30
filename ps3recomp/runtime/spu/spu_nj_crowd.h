/* Native main of jobmod_fa96..: the plants and the crowd. Batches of up to 128 instances (16 bytes each in main
 * memory, and a colour each) are sorted by distance and turned into sprites, the far ones first. */
#ifndef SPU_NJ_CROWD_H
#define SPU_NJ_CROWD_H
#include "spu_njob.h"
#include "spu_nj_fx.h"
#ifdef SPU_NJOB_OK
#include "spu_dma.h"
extern spu_nat g_nat_crowd;
typedef struct { int32_t key; uint32_t i, x, z; } cr_item;
/* The library sort the game was built with, larger keys first. Not stable, so every step is as it was. */
#define CR_LESS(a, b) ((a).key > (b).key)
NJ_I void cr_swap(cr_item* a, cr_item* b) { const cr_item t = *a; *a = *b; *b = t; }
NJ_I void cr_med3(cr_item* a, cr_item* b, cr_item* c) {
    if (CR_LESS(*b, *a)) cr_swap(b, a);
    if (CR_LESS(*c, *b)) cr_swap(c, b);
    if (CR_LESS(*b, *a)) cr_swap(b, a);
}
static void cr_sift(cr_item* a, int hole, int n, cr_item v) {
    const int top = hole; int i = 2 * hole + 2;
    for (; i < n; i = 2 * i + 2) { if (CR_LESS(a[i], a[i - 1])) i--; a[hole] = a[i]; hole = i; }
    if (i == n) { a[hole] = a[n - 1]; hole = n - 1; }
    for (i = (hole - 1) / 2; top < hole && CR_LESS(a[i], v); i = (hole - 1) / 2) { a[hole] = a[i]; hole = i; }
    a[hole] = v;
}
static void cr_sort(cr_item* a, cr_item* e, int ideal) {
    ptrdiff_t n;
    while ((n = e - a) > 32) {
        if (ideal <= 0) {
            for (int i = (int)n / 2; i-- > 0;) cr_sift(a, i, (int)n, a[i]);
            for (; n > 1; n--) { const cr_item v = a[n - 1]; a[n - 1] = a[0]; cr_sift(a, 0, (int)n - 1, v); }
            return;
        }
        cr_item *m = a + n / 2, *z = e - 1;
        if (z - a > 40) { const ptrdiff_t s = (z - a + 1) / 8; cr_med3(a, a + s, a + 2 * s); cr_med3(m - s, m, m + s); cr_med3(z - 2 * s, z - s, z); cr_med3(a + s, m, z - s); }
        else cr_med3(a, m, z);
        /* p .. q are the ones equal to the pivot, g goes up, l goes down */
        cr_item *p = m, *q = m + 1;
        while (p > a && p[-1].key == p->key) p--;
        while (q < e && q->key == p->key) q++;
        cr_item *g = q, *l = p;
        for (;;) {
            for (; g < e; g++) { if (p->key > g->key) continue; if (g->key > p->key) break; cr_swap(q++, g); }
            for (; l > a; l--) { if (l[-1].key > p->key) continue; if (p->key > l[-1].key) break; cr_swap(--p, l - 1); }
            if (l == a && g == e) break;
            if (l == a) { if (q != g) cr_swap(p, q); q++; cr_swap(p++, g++); }
            else if (g == e) { if (--l != --p) cr_swap(l, p); cr_swap(p, --q); }
            else cr_swap(g++, --l);
        }
        ideal = ideal / 2 + ideal / 2 / 2;
        if (e - q > p - a) { cr_sort(a, p, ideal); a = q; } else { cr_sort(q, e, ideal); e = p; }
    }
    if (n > 1) for (cr_item* i = a + 1; i != e; i++) { const cr_item v = *i; cr_item* d = i; while (d > a && v.key > d[-1].key) { *d = d[-1]; d--; } *d = v; }
}
NJ_I u128 cr_b(const uint32_t* b) { u128 v; memcpy(&v, b, 16); return spu_fm(spu_cuflt(v, 155), nj_splat(0x3B808080u)); }      /* bytes / 255 */
NJ_I void cr_put4(uint8_t* ls, uint32_t o, uint32_t stride, uint32_t n, const u128* v) {        /* a quad of each of n sprites, going down */
    for (uint32_t k = 0; k < n; k++) { u128 q; for (int j = 0; j < 4; j++) q._u32[j] = v[j]._u32[k]; nj_sq(ls, o - stride * k, q); }
}
enum { CR_MAX = 128, CR_KEYS = 0x7B50 };
static __attribute__((noinline)) int nj_crowd_main(uint8_t* ls, uint32_t t) {
    const uint32_t V = nj_w(ls, t), looks = nj_w(ls, t + 8), L = nj_w(ls, t + 16), n = nj_w(ls, t + 20) >> 14, kind = nj_w(ls, V + 0x2C), size = kind ? 64 : 48;
    uint32_t out = nj_w(ls, t + 24);
    if (out & 15) return 0;
    for (uint32_t b = 0; b < n; b++) {
        const uint32_t c = nj_w(ls, L + 64 * b); if (c > CR_MAX) return 0;
        for (int k = 0; k < 2; k++) if (c && !mfc_ea_range_committed(nj_w(ls, L + 64 * b + 8 + 4 * k), 16 * c)) return 0;
    }
#define F(a) nj_splat(nj_w(ls, a))
#define C(x) nj_splat(x)
#define ONE nj_splat(0x3F800000u)
#define ONEP nj_splat(0x3F800001u)
#define HALF nj_splat(0x3F000000u)
    const u128 vx = F(V), vz = F(V + 8), px = F(V + 16), py = F(V + 20), pz = F(V + 24), droop = F(V + 0x20), bright = F(V + 0x30), neg = C(0x80000000u);
    for (uint32_t b = 0; b < n; b++) {
        const uint32_t rec = L + 64 * b, count = nj_w(ls, rec); if (!count) continue;
        uint8_t in[16 * CR_MAX], tint[16 * CR_MAX]; cr_item s[CR_MAX + 3]; uint32_t key[CR_MAX + 3];
        memcpy(in, vm_base + nj_w(ls, rec + 8), 16 * count); memcpy(tint, vm_base + nj_w(ls, rec + 12), 16 * count);
        const u128 ox = F(rec + 0x10), oz = F(rec + 0x18);
        for (uint32_t i = 0; i < count; i += 4) {
            uint32_t bx[4] = { 0 }, bz[4] = { 0 }; u128 y = C(0); const uint32_t m = count - i < 4 ? count - i : 4;
            for (uint32_t k = 0; k < m; k++) { const uint8_t* q = in + 16 * (i + k); bx[k] = q[8]; bz[k] = q[9]; y._u32[k] = nj_uw(q, 0); }
            const u128 x = spu_fma(vx, cr_b(bx), ox), z = spu_fma(vz, cr_b(bz), oz), d = spu_fma(z, pz, spu_fma(y, py, spu_fm(px, x)));
            for (uint32_t k = 0; k < 4; k++) { key[i + k] = d._u32[k]; s[i + k] = (cr_item){ nj_key(d._u32[k]), i + k, x._u32[k], z._u32[k] }; }
        }
        cr_sort(s, s + count, (int)count);
        for (uint32_t i = 0; i < count; i++) { u128 q; q._u32[0] = key[s[i].i]; q._u32[1] = s[i].i; q._u32[2] = s[i].x; q._u32[3] = s[i].z; nj_sq(ls, CR_KEYS + 16 * i, q); }
        if (kind > 1) continue;
        uint32_t o = out + size * (count - 1);
        for (uint32_t i = 0; i < count; i += 4, o -= 4 * size) {
            const uint32_t m = count - i < 4 ? count - i : 4; uint32_t high[4] = { 0 }, turn[4] = { 0 }, lean[4] = { 0 };
            u128 v[4], uv[4], T6 = C(0), T7 = C(0), y = C(0), nx = C(0), nz = C(0), col[4];
            for (int k = 0; k < 4; k++) uv[k] = col[k] = v[k] = C(0);
            for (uint32_t k = 0; k < m; k++) {
                const cr_item* p = &s[i + k]; const uint8_t* q = in + 16 * p->i; const uint32_t T = looks + 32 * q[11];
                v[0]._u32[k] = p->x; v[2]._u32[k] = p->z; y._u32[k] = nj_uw(q, 0); high[k] = q[10]; lean[k] = q[15]; turn[k] = q[14];
                nx._u32[k] = (uint32_t)(int8_t)q[12]; nz._u32[k] = (uint32_t)(int8_t)q[13]; T6._u32[k] = nj_w(ls, T + 24); T7._u32[k] = nj_w(ls, T + 28);
                const uint32_t u = nj_w(ls, T), w = nj_w(ls, T + 8); const int flip = !((q[8] + q[9]) & (kind ? 8 : 4));
                uv[0]._u32[k] = flip ? spu_fa(C(u), C(w))._u32[0] : u; uv[1]._u32[k] = nj_w(ls, T + 4); uv[2]._u32[k] = flip ? w ^ 0x80000000u : w; uv[3]._u32[k] = nj_w(ls, T + 12);
                for (int j = 0; j < 4; j++) col[j]._u32[k] = nj_uw(tint + 16 * p->i, 4 * j);
            }
            const u128 h = cr_b(high), g = spu_fma(spu_fs(h, C(0x3E800000u)), C(0xBFAAAAAAu), ONE), g2 = spu_fm(g, g);
            const u128 f = spu_selb(spu_fm(g2, g2), ONE, spu_fcgt(C(0x3E800000u), h)), w0 = spu_fm(f, T6);
            v[1] = spu_fnms(droop, h, y); v[3] = spu_fma(spu_fms(f, T7, w0), cr_b(lean), w0);
            cr_put4(ls, o, size, m, v);
            v[0] = spu_fm(spu_csflt(nx, 155), C(0x3C010204u)); v[2] = spu_fm(spu_csflt(nz, 155), C(0x3C010204u)); v[3] = cr_b(turn);
            const u128 r = spu_fa(spu_fnms(v[2], v[2], spu_xor(spu_fm(v[0], v[0]), neg)), ONE), e = spu_fi(r, spu_frsqest(r)), q = spu_fm(e, r);
            v[1] = spu_fma(spu_fnms(e, q, ONEP), spu_fm(q, HALF), q);
            cr_put4(ls, o + 16, size, m, v); cr_put4(ls, o + 32, size, m, uv);
            if (!kind) continue;
            const u128 a = spu_fm(col[3], C(0x41A00000u)), up = spu_fs(ONE, col[3]), lit = spu_fm(bright, spu_fma(spu_fs(ONE, col[1]), C(0x3EA8F5C2u), col[1]));
            u128 x = spu_fm(col[0], a), z = spu_fm(col[2], a); y = up;
            const u128 k = spu_fm(spu_fma(up, C(0x3F666666u), C(0x3DCCCCCCu)), spu_fma(col[1], C(0x3F400000u), C(0x3E800000u)));
            u128 l = fx_isq(spu_fma(z, z, spu_fma(y, y, spu_fm(x, x))));
            x = spu_fma(k, C(0), spu_fm(x, l)); y = spu_fma(k, C(0), spu_fm(y, l)); z = spu_fma(k, neg, spu_fm(z, l));
            l = fx_isq(spu_fma(z, z, spu_fma(y, y, spu_fm(x, x))));
            const u128 sh = spu_fs(ONE, up);
            v[0] = spu_fm(x, l); v[1] = spu_fm(sh, C(0xBF4CCCCCu)); v[2] = spu_fm(z, l); v[3] = spu_fma(lit, sh, spu_fs(ONE, sh));
            cr_put4(ls, o + 48, size, m, v);
        }
        out += size * count;
    }
#undef F
#undef C
#undef ONE
#undef ONEP
#undef HALF
    return 1;
}
#endif
#endif
