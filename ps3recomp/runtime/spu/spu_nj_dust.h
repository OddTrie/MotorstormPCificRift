/* Native main of jobmod_fbfc..: dust, smoke and spray. Up to 128 particles (0x80 bytes) per system (0x30 bytes):
 * new ones get their start from the emitter and a Mersenne Twister, all move one step, the dead go. */
#ifndef SPU_NJ_DUST_H
#define SPU_NJ_DUST_H
#include "spu_njob.h"
#include "spu_nj_fx.h"
#ifdef SPU_NJOB_OK
extern spu_nat g_nat_dust;
extern SPU_THREAD_LOCAL uint32_t t_dust_seed[2];                /* 1 = the lifted code is to use this seed (comparisons) */
#define F(a) nj_splat(nj_w(ls, a))
#define C(x) nj_splat(x)
#define ONE nj_splat(0x3F800000u)
#define ONEP nj_splat(0x3F800001u)
#define HALF nj_splat(0x3F000000u)
enum { DU_MT = 0xC3F0 };
typedef struct { uint32_t i, y[624]; } du_rand;
static void du_seed(du_rand* r, uint32_t v) { r->y[0] = v; for (uint32_t k = 1; k < 624; k++) r->y[k] = v = 0x6C078965u * (v ^ (v >> 30)) + k; r->i = 624; }
static __attribute__((noinline)) void du_more(du_rand* r) {
    uint32_t* y = r->y;
#define DU_STEP(k, n, f) { const uint32_t v = (y[k] & 0x80000000u) | (y[n] & 0x7FFFFFFFu); y[k] = y[f] ^ (v >> 1) ^ (-(v & 1) & 0x9908B0DFu); }
    for (int k = 0; k < 227; k++) DU_STEP(k, k + 1, k + 397)
    for (int k = 227; k < 623; k++) DU_STEP(k, k + 1, k - 227)
    DU_STEP(623, 0, 396)
#undef DU_STEP
    r->i = 0;
}
NJ_I uint32_t du_draw(du_rand* r) {                             /* 26 bits */
    if (r->i > 623) du_more(r);
    uint32_t y = r->y[r->i++]; y ^= y >> 11; y ^= (y << 7) & 0x9D2C5680u; y ^= (y << 15) & 0xEFC60000u; y ^= y >> 18;
    return (y >> 2) & 0x3FFFFFFu;
}
NJ_I u128 du_u(du_rand* r) { return spu_csflt(C(du_draw(r)), 155); }                 /* 0 .. 2^26 */
NJ_I u128 du_s(du_rand* r) { return spu_csflt(C(du_draw(r) - 0x1FFFFFFu), 155); }    /* -2^25 .. 2^25 */
NJ_I uint32_t du_unit(du_rand* r) { return spu_fm(du_u(r), C(0x32800000u))._u32[0]; }
NJ_I uint32_t du_sgn(du_rand* r) { return spu_fm(du_s(r), C(0x33000000u))._u32[0]; }
NJ_I u128 du_v(uint32_t x, uint32_t y, uint32_t z) { u128 v; v._u32[0] = x; v._u32[1] = y; v._u32[2] = z; v._u32[3] = 0; return v; }
NJ_I u128 du_norm(u128 v) { return fx_xyz(spu_fm(v, fx_isq(fx_dot(v, v))), 0); }
static uint32_t du_sin(u128 a, int turn) {                      /* sine, turn 1: cosine */
    const u128 q = spu_fm(a, C(0x3F22F983u)), n = spu_cflts(spu_fa(q, spu_selb(HALF, q, C(0x80000000u))), 173), f = spu_csflt(n, 155);
    const u128 x = spu_fnms(f, C(0x33A22168u), spu_fnms(f, C(0x3FC90FD9u), a)), x2 = spu_fm(x, x); const uint32_t k = (n._u32[0] & 3) + turn;
    const u128 r = k & 1 ? spu_fma(spu_fma(spu_fma(x2, C(0xBAB24992u), C(0x3D2AA035u)), x2, C(0xBEFFFFDFu)), x2, ONE)
                         : spu_fma(spu_fma(spu_fma(x2, C(0xB94C8C6Du), C(0x3C088342u)), x2, C(0xBE2AAAA1u)), spu_fm(x2, x), x);
    return r._u32[0] ^ (k & 2) << 30;
}
/* direction of a new particle */
static u128 du_dir(const uint8_t* ls, uint32_t E, du_rand* r) {
    const uint32_t kind = nj_w(ls, E + 0xF0);
    if (kind == 4) {
        const u128 a = spu_fm(du_s(r), C(0x34490FDAu)), lo = F(E + 0xF8), b = spu_fma(du_u(r), spu_fm(spu_fs(F(E + 0xF4), lo), C(0x32800000u)), lo), s = C(du_sin(b, 0));
        return du_v(spu_fm(s, C(du_sin(a, 1)))._u32[0], du_sin(b, 1), spu_fm(s, C(du_sin(a, 0)))._u32[0]);
    }
    if (kind - 1 > 2) return du_v(0, 0x3F800000u, 0);
    const uint32_t x = du_sgn(r), y = kind == 1 ? spu_fma(du_u(r), C(0x32800000u), ONE)._u32[0] : kind == 2 ? du_unit(r) : du_sgn(r), z = du_sgn(r);
    return du_norm(du_v(x, y, z));
}
/* between the inner and the outer size */
static u128 du_shell(const uint8_t* ls, uint32_t E, du_rand* r, u128 v, u128 size) {
    const u128 in = spu_fm(v, fx_xyz(nj_q(ls, E + 0x80), 0)), out = spu_fm(v, fx_xyz(nj_q(ls, E + 0x90), 0));
    return spu_fm(spu_fma(spu_fs(out, in), C(du_unit(r)), in), size);
}
/* a place on the emitter in this direction */
static u128 du_place_dir(const uint8_t* ls, uint32_t E, du_rand* r, u128 d, u128 size) {
    const uint32_t kind = nj_w(ls, E + 0x70) & 7;
    if (kind == 2) {
        const uint32_t x = d._u32[0] & 0x7FFFFFFFu, y = d._u32[1] & 0x7FFFFFFFu, z = d._u32[2] & 0x7FFFFFFFu;
        const int k = nj_gt(x, y) && nj_gt(x, z) ? 0 : !nj_gt(x, y) && nj_gt(y, z) ? 1 : 2;
        d._u32[k] = (d._u32[k] & 0x80000000u) | 0x3F800000u;
    } else if (kind == 4 && nj_gt(0x3F800000u, d._u32[1] & 0x7FFFFFFFu)) {
        const uint32_t y = d._u32[1]; d._u32[1] = 0; d = spu_fm(d, fx_isq(fx_dot(d, d))); d._u32[1] = y;
    }
    return du_shell(ls, E, r, d, size);
}
/* a place anywhere in it */
static u128 du_place(const uint8_t* ls, uint32_t E, du_rand* r, u128 size) {
    const uint32_t f = nj_w(ls, E + 0x70), kind = f & 7, a = du_sgn(r), b = du_sgn(r); u128 v;
    if (f & 16) {
        if (kind == 2) {
            const uint32_t s = (du_draw(r) & 0x7FFFu) * 3 >> 14, m = s & 1 ? 0xBF800000u : 0x3F800000u;
            v = s < 2 ? du_v(m, a, b) : s < 4 ? du_v(a, m, b) : du_v(a, b, m);
        } else if (kind == 4) { v = du_norm(du_v(a, 0, du_sgn(r))); v._u32[1] = b; }
        else v = du_norm(du_v(a, b, du_sgn(r)));
        return du_shell(ls, E, r, v, size);
    }
    const uint32_t c = du_sgn(r);
    if (kind == 2) v = du_v(a, b, c);
    else if (kind == 4) {
        const uint32_t x = du_sgn(r), y = du_sgn(r); v = du_norm(du_v(x, 0, du_sgn(r))); v = spu_fm(v, C(du_unit(r))); v._u32[1] = y;
    } else { v = du_norm(du_v(a, b, c)); v = spu_fm(v, C(du_unit(r))); }
    return spu_fm(spu_fm(v, fx_xyz(nj_q(ls, E + 0x90), 0)), size);
}
#define DU_RAND(r, a, b) spu_fma(du_s(r), spu_fm(F(a), C(0x33000000u)), F(b))        /* b +- a */
static __attribute__((noinline)) int nj_dust_main(spu_context* ctx) {
    uint8_t* ls = ctx->ls; const uint32_t t = ctx->gpr[3]._u32[0];
    const uint32_t E = nj_w(ls, t + 0x10), X = nj_w(ls, t + 8), M = nj_w(ls, t + 0x18), systems = nj_w(ls, t + 0x6C), flags = nj_w(ls, E + 0x58), keys = E + 0x1E0;
    uint32_t sys = nj_w(ls, t + 0x20), P = nj_w(ls, t + 0x28);
    static SPU_THREAD_LOCAL du_rand rnd; int seeded = 0; const uint32_t seed = (spu_rdch)(ctx, SPU_RdDec)._u32[0];
    if (g_nat_dust.mode == 2) { t_dust_seed[0] = 1; t_dust_seed[1] = seed; du_seed(&rnd, seed); seeded = 1; }
    /* colour and size at nine ages */
    u128 col[9], siz[9]; const u128 grow = F(X + 0x8C), tint = fx_xyz(ONE, flags & 0x2000 ? nj_w(ls, M + 0x54) : 0x3F800000u);
    col[0] = spu_fm(nj_q(ls, keys + 0x10), tint); siz[0] = spu_fm(spu_rotqbyi(nj_q(ls, keys), 4), grow);
    u128 at = C(0x3E000000u);
    for (uint32_t k = 1, o = keys + 32; k < 9; k++, at = spu_fa(at, C(0x3E000000u))) {
        while (nj_gt(at._u32[0], nj_w(ls, o))) { o += 32; if (o > keys + 0x4000) return 0; }
        const u128 now = nj_q(ls, o), old = nj_q(ls, o - 32), f = fx_div(spu_fs(C(now._u32[0]), at), spu_fs(C(now._u32[0]), C(old._u32[0]))), c1 = nj_q(ls, o + 16);
        col[k] = spu_fm(spu_fma(spu_fs(nj_q(ls, o - 16), c1), f, c1), tint);
        siz[k] = spu_fm(grow, spu_rotqbyi(spu_fma(f, spu_fs(old, now), now), 4));
    }
    const int loop = !!(flags & 0x800); const u128 neg = C(0x80000000u);
    const u128 dt = F(nj_w(ls, t)), whole = flags & 0x8000 ? C(0) : ONE, frames = spu_csflt(C(nj_w(ls, E + 0x128) - nj_w(ls, E + 0x12C)), 155), nf = spu_fa(frames, ONE), nfr = fx_rc(nf);
    const u128 step = spu_fm(dt, F(E + 0x134)), wide = F(E + 0x124), v0 = spu_fm(wide, spu_fa(spu_csflt(F(E + 0x12C), 155), HALF)), vk = spu_fm(nf, wide);
    const u128 spin = F(E + 0x11C), last = loop ? C(0x7FFFFFFFu) : spu_fa(spu_fs(whole, ONE), spu_fa(frames, C(0x3F7D70A3u))), wrap = loop ? ONE : C(0), q0 = spu_fm(ONE, nfr), per = spu_fma(spu_fnms(q0, nf, ONE), nfr, q0);
    const u128 g = fx_xyz(nj_q(ls, E + 0xC0), 0), drag = fx_xyz(nj_q(ls, E + 0xD0), 0), back = spu_xor(dt, neg), half2 = spu_fm(spu_fm(dt, dt), HALF), hs = spu_fm(spin, HALF);
    const u128 turn = spu_fm(F(E + 0x120), back), turn2 = spu_fm(spu_fm(dt, dt), hs), spindt = spu_fm(spin, dt), gdt = spu_fm(g, dt), gdt2 = spu_fm(g, half2);
    const u128 size = fx_xyz(nj_q(ls, X + 0x60), 0x3F800000u), carry = nj_q(ls, M + 0xD0);
    for (uint32_t s = 0; s < systems; s++, sys += 0x30, P += 0x4000) {
        uint32_t live = nj_h(ls, sys + 8); const uint32_t was = nj_h(ls, sys + 10); const int32_t end = (int16_t)live;
        if (end > 128) return 0;
        u128 lo = C(0x7FFFFFFFu), hi = C(0xFFFFFFFFu);
        if (was != live) {
            const u128 m1 = nj_q(ls, M + 16), m2 = nj_q(ls, M + 32), m3 = nj_q(ls, M + 48), m4 = nj_q(ls, M + 64);
            if (!seeded) { du_seed(&rnd, seed); seeded = 1; }
            for (int32_t i = (int16_t)was; i < end; i++) {
                const uint32_t p = P + 0x80 * (uint32_t)i;
                nj_sq(ls, p, m1); nj_sq(ls, p + 16, m2); nj_sq(ls, p + 32, m3);
                const u128 t0 = F(p + 0x6C), life = spu_fm(DU_RAND(&rnd, E + 0x6C, E + 0x68), F(X + 0x88)), lr = fx_rc(life), l0 = spu_fm(ONE, lr);
                nj_sw(ls, p + 0x74, spu_fma(spu_fnms(l0, life, ONE), lr, l0)._u32[0]);
                u128 dir = du_dir(ls, E, &rnd), pos;
                if (!(flags & 0x40)) pos = du_place(ls, E, &rnd, size);
                else {
                    pos = du_place_dir(ls, E, &rnd, dir, size);
                    if (nj_key(nj_w(ls, E + 0x104))) {
                        const u128 k = spu_fm(F(E + 0x104), C(0x33000000u)); u128 v = C(0);
                        v._u32[0] = spu_fm(du_s(&rnd), k)._u32[0]; v._u32[1] = spu_fm(k, du_s(&rnd))._u32[0]; v._u32[2] = spu_fm(k, du_s(&rnd))._u32[0];
                        v = spu_fa(v, spu_fa(dir, dir)); dir = spu_fm(v, fx_isq(fx_dot(v, v)));
                    }
                }
                nj_sw(ls, p + 0x78, spu_fm(du_u(&rnd), spu_fm(F(E + 0x108), C(0x32800000u)))._u32[0]);
                const u128 at0 = spu_fa(spu_fma(m3, fx_l(pos, 2), spu_fm(m1, fx_l(pos, 0))), spu_fma(m4, ONE, spu_fm(m2, fx_l(pos, 1))));
                const u128 v = spu_fm(dir, spu_fm(spu_fm(nj_q(ls, E + 0xB0), DU_RAND(&rnd, E + 0x100, E + 0xFC)), F(X + 0x84)));
                const u128 vel = fx_xyz(spu_fma(m3, fx_l(v, 2), spu_fma(m2, fx_l(v, 1), spu_fm(m1, fx_l(v, 0)))), 0);
                const u128 ang = DU_RAND(&rnd, E + 0x110, E + 0x10C), rate = DU_RAND(&rnd, E + 0x118, E + 0x114), t2 = spu_fm(t0, t0);
                nj_sq(ls, p + 0x30, fx_xyz(spu_fma(g, spu_fm(t2, HALF), spu_fma(vel, t0, at0)), m4._u32[3]));
                nj_sq(ls, p + 0x40, fx_xyz(spu_fma(g, t0, spu_fa(vel, carry)), spu_fma(spin, t0, rate)._u32[0]));
                nj_sw(ls, p + 0x68, spu_fma(hs, t2, spu_fma(t0, rate, ang))._u32[0]);
                nj_sw(ls, p + 0x70, spu_fma(du_u(&rnd), spu_fm(spu_csflt(F(E + 0x130), 155), C(0x32800000u)), spu_fm(t0, F(E + 0x134)))._u32[0]);
            }
            nj_sh(ls, sys + 10, live);
        }
        for (int32_t i = 0; i < (int16_t)live;) {
            const uint32_t p = P + 0x80 * (uint32_t)i; u128 q6 = nj_q(ls, p + 0x60), q7 = nj_q(ls, p + 0x70);
            const u128 age = spu_fa(dt, fx_l(q6, 3)), a = spu_fm(age, fx_l(q7, 1));
            if (nj_gt(0, a._u32[0]) || !nj_gt(0x3F800000u, a._u32[0])) {
                live--; const uint32_t e = P + 0x80 * live;
                nj_sw(ls, p + 0x6C, age._u32[0]);
                if (e != p) memcpy(ls + (p & 0x3FFFFu), ls + (e & 0x3FFFFu), 0x7C);
                continue;
            }
            const u128 v = nj_q(ls, p + 0x40), v3 = fx_xyz(v, 0), a8 = spu_fm(a, C(0x41000000u)), ki = spu_cflts(a8, 173), f = spu_fs(a8, spu_csflt(ki, 155));
            const u128 x = spu_fa(fx_xyz(nj_q(ls, p + 0x30), 0), spu_fma(v3, dt, gdt2)), nv = spu_fa(spu_fma(spu_fm(drag, v3), back, v3), gdt), w = fx_l(v, 3); const uint32_t k = ki._u32[0] & 7;
            lo = spu_selb(lo, x, spu_fcgt(lo, x)); hi = spu_selb(hi, x, spu_fcgt(x, hi));
            const u128 fr = spu_fa(step, fx_l(q7, 0)), fm = spu_selb(last, fr, spu_fcgt(last, fr));
            const u128 n = spu_fm(per, spu_fnms(whole, spu_fs(fm, spu_csflt(spu_cflts(fm, 173), 155)), fm));
            const u128 sz = spu_fma(f, spu_fs(siz[k + 1], siz[k]), siz[k]), sz2 = spu_fma(sz, fx_l(q7, 2), sz);
            nj_sq(ls, p + 0x30, fx_xyz(x, spu_fma(vk, spu_fs(n, spu_csflt(spu_cflts(spu_fm(wrap, n), 173), 155)), v0)._u32[0]));
            nj_sq(ls, p + 0x40, fx_xyz(nv, spu_fma(w, turn, spu_fa(w, spindt))._u32[0]));
            nj_sq(ls, p + 0x50, spu_fma(spu_fs(col[k + 1], col[k]), f, col[k]));
            q6._u32[0] = sz2._u32[0]; q6._u32[1] = sz2._u32[1]; q6._u32[2] = spu_fma(dt, w, spu_fa(fx_l(q6, 2), turn2))._u32[0]; q6._u32[3] = age._u32[0];
            nj_sq(ls, p + 0x60, q6); nj_sw(ls, p + 0x70, fr._u32[0]); i++;
        }
        if (end > 0) nj_sh(ls, sys + 8, live);
        const u128 d = spu_fm(spu_fs(hi, lo), HALF), dd = fx_dot(d, d), e = spu_fi(dd, spu_frsqest(dd)), l = spu_fm(e, dd);
        nj_s3(ls, sys + 16, spu_fma(spu_fs(hi, lo), HALF, lo));
        nj_sq(ls, sys + 32, fx_xyz(hi, spu_fma(spu_fnms(e, l, ONEP), spu_fm(l, HALF), l)._u32[0]));
    }
    if (g_nat_dust.mode == 2) { for (uint32_t k = 0; k < 624; k++) nj_sw(ls, DU_MT + 4 * k, rnd.y[k]); nj_sw(ls, DU_MT + 4 * 624, rnd.i); }
    return 1;
}
#define SPU_DUST(ctx, self) SPU_NCTX(ctx, g_nat_dust, nj_dust_main, self)
#undef F
#undef C
#undef ONE
#undef ONEP
#undef HALF
#undef DU_RAND
#else
#define SPU_DUST(ctx, self) ((void)0)
#endif
#endif
