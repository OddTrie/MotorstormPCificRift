/* Native mains of three effect job modules: how far light gets through a haze with ripples in it
 * (jobmod_bca5..), particles against moving colliders (4b43..) and cloth (8c74..). */
#ifndef SPU_NJ_FX_H
#define SPU_NJ_FX_H
#include "spu_njob.h"
#ifdef SPU_NJOB_OK
#include "spu_ripple.h"
extern spu_nat g_nat_haze, g_nat_hit, g_nat_cloth, g_nat_trail;
int spu_trail_run(spu_context* ctx, int mode, void (SPU_FN *lifted)(spu_context*));      /* spu_nj_trail.h */
#define SPU_TRAIL(ctx, self) do { const int m_ = SPU_NAT_MODE(g_nat_trail); if (m_ && spu_trail_run(ctx, m_, self)) SPU_RET(ctx); } while (0)
#define ONE nj_splat(0x3F800000u)
#define ONEP nj_splat(0x3F800001u)          /* one and a bit: the Newton steps use it */
#define HALF nj_splat(0x3F000000u)
NJ_I u128 fx_l(u128 v, int k) { return nj_splat(v._u32[k]); }
/* n / d: estimate and one Newton step */
NJ_I u128 fx_rc(u128 d) { return spu_fi(d, spu_frest(d)); }
NJ_I u128 fx_div(u128 n, u128 d) { const u128 r = fx_rc(d), q = spu_fm(n, r); return spu_fma(spu_fnms(q, d, n), r, q); }
NJ_I u128 fx_dot(u128 a, u128 b) { return spu_fma(fx_l(a, 2), fx_l(b, 2), spu_fma(fx_l(a, 1), fx_l(b, 1), spu_fm(fx_l(a, 0), fx_l(b, 0)))); }
/* 1 / sqrt(d) */
NJ_I u128 fx_isq(u128 d) { const u128 e = spu_fi(d, spu_frsqest(d)); return spu_fma(spu_fnms(e, spu_fm(e, d), ONEP), spu_fm(e, HALF), e); }
NJ_I u128 fx_xyz(u128 v, uint32_t w) { v._u32[3] = w; return v; }

/* bca5. A ray in n steps: the haze density of each step, thinned or thickened by ripples */
static void hz_ripples(uint8_t* ls, u128 from, u128 to, uint32_t n, uint32_t* d, uint32_t at, uint32_t count) {
    const u128 f = spu_cuflt(nj_splat(n), 155), dir = spu_fm(spu_fs(to, from), fx_div(ONE, f)), stp = spu_fm(dir, nj_splat(0x3E4CCCCCu));
    u128 di[3], o[3], st[3], c[3];
    for (int k = 0; k < 3; k++) { di[k] = fx_l(dir, k); o[k] = fx_l(from, k); st[k] = fx_l(stp, k); }
    for (uint32_t r = 0; r < count; r++, at += 0x40) {
        const u128 cq = nj_q(ls, at + 0x10), par = nj_q(ls, at + 0x20), rad = fx_l(cq, 3), inner = spu_fs(rad, fx_l(par, 0));
        for (int k = 0; k < 3; k++) c[k] = fx_l(cq, k);
        for (uint32_t i = 0; i < n; i += 4) {
            u128 i4, old; for (uint32_t k = 0; k < 4; k++) { i4._u32[k] = i + k; old._u32[k] = d[i + k]; }
            const u128 s = spu_fma(fx_l(par, 2), rp_sum4(di, o, st, c, spu_fm(rad, rad), rad, inner, fx_l(par, 1), fx_rc(inner), i4), old);
            for (uint32_t k = 0; k < 4; k++) d[i + k] = s._u32[k];
        }
    }
}
/* light lost after each step: a = a + (1 - a) * (1 - e^-density) */
static u128 hz_loss(uint8_t* ls, const uint32_t* d, uint32_t n, u128 len, uint32_t out) {
    u128 a = nj_splat(0); const u128 k = spu_xor(fx_div(len, spu_cuflt(nj_splat(n), 155)), nj_splat(0x80000000u));
    for (uint32_t i = 0; i < n; i++) {
        const u128 x = spu_fm(k, nj_splat(d[i])), up = nj_splat((int32_t)x._u32[0] < 0 ? 0 : 0x3F7FFFFFu), e = spu_cflts(spu_fa(x, up), 173);
        const u128 f = spu_fm(spu_fs(spu_csflt(e, 155), x), nj_splat(0x3F317217u)), f2 = spu_fm(f, f), two = nj_splat((e._u32[0] + 126) << 23);
        const u128 hi = spu_fma(f, spu_fma(f, spu_fma(f, nj_splat(0xB9142E40u), nj_splat(0x3AAE4F6Fu)), nj_splat(0xBC08026Du)), nj_splat(0x3D2AA0E5u));
        const u128 lo = spu_fma(f, spu_fma(f, spu_fma(f, nj_splat(0xBE2AAA4Fu), nj_splat(0x3EFFFFFDu)), nj_splat(0xBF800000u)), ONE);
        u128 v = spu_fm(spu_fma(spu_fm(f2, f2), hi, lo), spu_fa(two, two));
        if (nj_gt(x._u32[0], 0x4300FFFFu)) v = nj_splat(0x7FFFFFFFu);
        if (nj_gt(0xC2FC0000u, x._u32[0])) v = nj_splat(0);
        a = spu_fma(spu_fs(ONE, a), spu_fs(ONE, v), a);
        if (out) nj_sh(ls, out + 2 * i, spu_cfltu(spu_fm(a, nj_splat(0x477FFF00u)), 173)._u32[0]);
    }
    return a;
}
static __attribute__((noinline)) int nj_haze_main(uint8_t* ls, uint32_t t) {
    const uint32_t h = nj_w(ls, t), kind = nj_w(ls, h), n = nj_w(ls, h + 0xE0), rn = nj_w(ls, h + 0x104), rip = nj_w(ls, t + 24), out = nj_w(ls, t + 16);
    const uint32_t nx = kind > 1 ? nj_w(ls, h + 0xE8) : 1, ny = kind ? nj_w(ls, h + 0xE4) : 1;
    uint32_t d[1028];
    if (n > 1024 || nj_w(ls, 0x55E0)) return 0;
    const u128 org = nj_q(ls, h + 0x40), len = nj_splat(nj_w(ls, h + 0xEC)), dens = spu_fa(nj_splat(nj_w(ls, h + 0x100)), nj_splat(0));
    u128 mul = nj_splat(0), add = nj_q(ls, 0x5520);
    for (int k = 0; k < 2; k++) {
        const uint32_t c = k ? ny : nx; if (c <= 1) continue;
        const u128 f = spu_cuflt(nj_splat(c), 155), s = fx_div(nj_splat(0x40000000u), f);
        mul._u32[k] = s._u32[0]; add._u32[k] = spu_fms(s, spu_fm(f, nj_splat(0xBF000000u)), HALF)._u32[0];
    }
    const u128 m0 = nj_q(ls, h + 0x90), m1 = nj_q(ls, h + 0xA0), m2 = nj_q(ls, h + 0xB0), m3 = nj_q(ls, h + 0xC0);
    for (uint32_t i = 0; i < nx; i++) for (uint32_t j = 0; j < ny; j++) {
        u128 v = nj_splat(0); v._u32[0] = spu_cuflt(nj_splat(i), 155)._u32[0]; v._u32[1] = spu_cuflt(nj_splat(j), 155)._u32[0];
        v = fx_xyz(spu_fma(mul, v, add), 0x3F800000u);
        const u128 p = spu_fa(spu_fma(m2, fx_l(v, 2), spu_fm(m0, fx_l(v, 0))), spu_fma(m3, fx_l(v, 3), spu_fm(m1, fx_l(v, 1))));
        const u128 w = fx_l(p, 3), r = fx_rc(w), q = spu_fm(p, r), s = spu_fs(spu_fma(spu_fnms(w, r, ONEP), q, q), org);
        const u128 to = spu_fma(spu_fm(s, fx_isq(fx_dot(s, s))), len, org);
        for (uint32_t k = 0; k < n + 3; k++) d[k] = k ? dens._u32[0] : 0;
        if (n) hz_ripples(ls, org, to, n, d, rip, rn);
        if (n) hz_loss(ls, d, n, len, out);
    }
    nj_sw(ls, h + 0x100, 0);
    for (uint32_t k = 0; k < n + 3; k++) d[k] = 0;
    if (n) hz_ripples(ls, org, spu_fma(nj_q(ls, h + 0xD0), len, org), n, d, rip, rn);
    nj_sw(ls, nj_w(ls, t + 8), hz_loss(ls, d, n, len, 0)._u32[0]);
    return 1;
}

/* 4b43. Colliders of 240 bytes: +0 id, +10 axes and place, +A0 velocity, +B8 flags, +BC which groups,
 * +C0 bounce, +D0 half sizes and reach. Flags: 1 ball, 2 box, 4 cylinder; 400 bounce, 1000 report,
 * 800 end the particle, 300 push. Particles of 128 bytes: +30 place, +40 velocity, +6C age. */
NJ_I u128 fx_in(const u128* r, u128 d) { return fx_xyz(spu_fma(r[2], fx_l(d, 2), spu_fma(r[1], fx_l(d, 1), spu_fm(r[0], fx_l(d, 0)))), 0); }
NJ_I uint32_t fx_max(u128 v) {
    const uint32_t x = v._u32[0] & 0x7FFFFFFFu, y = v._u32[1] & 0x7FFFFFFFu, z = v._u32[2] & 0x7FFFFFFFu, m = nj_gt(x, y) ? x : y;
    return nj_gt(m, z) ? m : z;
}
static __attribute__((noinline)) int nj_hit_main(uint8_t* ls, uint32_t t) {
    const uint32_t nc = (nj_w(ls, t + 12) >> 8) / 240, col = nj_w(ls, t + 8), room = nj_w(ls, t + 20) >> 14, end = nj_w(ls, t + 16) + room * 64;
    const int32_t nb = (int32_t)((nj_w(ls, t + 0x60) - 3) >> 1);
    const u128 dt = nj_q(ls, nj_w(ls, t)); uint32_t out = nj_w(ls, t + 16), may = room > 1 ? 0xFFFFFFFFu : ~0x1000u;
    if (nb < 0 || nb > 8) return 0;
    for (uint32_t c = 0; c < nc; c++) {                 /* balls and cylinders never came up: left to the lifted code */
        const uint32_t f = nj_w(ls, col + 240 * c + 0xB8), k = f & 7;
        if (nj_w(ls, col + 240 * c + 0xBC) && (f & may & 0x1F00u) && (k == 1 || k == 4)) return 0;
    }
    for (uint32_t c = 0, at = col; c < nc; c++, at += 240) {
        const uint32_t bits = nj_w(ls, at + 0xB8), groups = nj_w(ls, at + 0xBC); uint32_t f = bits & may & 0x1F00u, cnt = 0;
        if (!f || !groups) continue;
        const u128 size = nj_q(ls, at + 0xD0), p = nj_q(ls, at + 0x40), vel = fx_xyz(nj_q(ls, at + 0xA0), 0x3F800000u), was = spu_fnms(vel, fx_l(dt, 0), p);
        const u128 z = nj_q(ls, at + 0x30), axis = spu_xor((bits & 7) == 4 ? nj_q(ls, at + 0x20) : z, nj_splat(0x80000000u));
        u128 ax[3], in[3];
        for (int k = 0; k < 3; k++) ax[k] = spu_fm(nj_q(ls, at + 0x10 + 16 * k), fx_div(ONE, fx_l(size, k)));
        for (int k = 0; k < 3; k++) { in[k] = nj_splat(0); for (int j = 0; j < 3; j++) in[k]._u32[j] = ax[j]._u32[k]; }
        const u128 bounce = nj_splat(nj_w(ls, at + 0xC0)), push = spu_fm(dt, spu_fm(bounce, nj_splat(0x3C23D70Au)));
        if ((bits & 7) != 2) continue;
        for (int32_t b = 0; b < nb; b++) {
            const uint32_t h = nj_w(ls, t + 0x18 + 16 * b); uint32_t q = nj_w(ls, t + 0x20 + 16 * b);
            const u128 mid = nj_q(ls, h + 0x10), s = spu_fs(mid, p), reach = spu_fa(fx_l(size, 3), nj_splat(nj_w(ls, h + 0x2C)));
            if (!(groups & mid._u32[3]) || !nj_gt(0, spu_fnms(reach, reach, fx_dot(s, s))._u32[0])) continue;
            const int32_t np = (int16_t)nj_h(ls, h + 8);
            for (int32_t i = 0; i < np; i++, q += 128) {
                const u128 pos = fx_xyz(nj_q(ls, q + 0x30), 0x3F800000u), d = spu_fs(pos, p), at1 = fx_in(in, d); const uint32_t deep = fx_max(at1);
                if (!nj_gt(0x3F800000u, deep)) continue;
                if (f & 0x1400u) {                      /* did it come in through a side since the last frame? */
                    const u128 v = fx_xyz(nj_q(ls, q + 0x40), 0x3F800000u), d0 = spu_fs(spu_fnms(v, fx_l(dt, 0), pos), was), at0 = fx_in(in, d0);
                    if (!nj_gt(0x3F800000u, fx_max(at0))) {
                        const u128 back = spu_fs(at0, at1), go = spu_fs(at1, at0); u128 now = at0, tm = nj_splat(0), side = ONE; int face = 0;
                        for (int k = 0; k < 3; k++) {
                            u128 e;
                            if (nj_gt(now._u32[k], 0x3F800000u)) { e = spu_fs(fx_l(at0, k), ONE); side = ONE; }
                            else if (nj_gt(0xBF800000u, now._u32[k])) { e = spu_fa(fx_l(at0, k), ONE); side = nj_splat(0xBF800000u); }
                            else continue;
                            tm = fx_div(e, fx_l(back, k)); face = k; now = spu_fma(go, tm, at0);
                        }
                        const u128 hit = spu_fma(spu_fs(d, d0), tm, spu_fa(p, d0)), nrm = spu_fm(nj_q(ls, at + 0x10 + 16 * face), side);
                        if (f & 0x400u) {
                            const u128 v2 = fx_dot(v, v), e = spu_fi(v2, spu_frsqest(v2)), g = spu_fm(e, v2), len = spu_fma(spu_fnms(e, g, ONEP), spu_fm(g, HALF), g);
                            const u128 u = spu_fm(v, fx_div(ONE, len)), r = spu_fma(spu_fnms(spu_fm(nrm, nj_splat(0x40000000u)), fx_dot(nrm, u), u), spu_fm(bounce, len), vel);
                            nj_s3(ls, q + 0x30, spu_fma(r, fx_l(spu_fm(dt, spu_fs(ONE, tm)), 0), hit)); nj_s3(ls, q + 0x40, r);
                        } else {
                            const uint32_t o = out + 64 * cnt;
                            nj_s3(ls, o, hit); nj_s3(ls, o + 0x10, nrm); nj_s3(ls, o + 0x20, v); nj_sw(ls, o + 0x30, nj_w(ls, at)); nj_sw(ls, o + 0x34, nj_w(ls, h + 0x1C));
                            if (++cnt > 7 || o + 64 == end) { f &= ~0x1000u; may = ~0x1000u; if (!f) break; }
                        }
                    }
                }
                if (f & 0x800u) { nj_sw(ls, q + 0x6C, spu_fm(nj_splat(nj_w(ls, 0x5DA8)), HALF)._u32[0]); continue; }
                if (!(f & 0x300u)) continue;
                const u128 way = bits & 0x20000u ? spu_fm(d, fx_isq(fx_dot(d, d))) : axis;
                nj_s3(ls, q + 0x40, spu_fma(way, fx_l(spu_fm(push, spu_fs(nj_splat(deep), ONE)), 0), nj_q(ls, q + 0x40)));
            }
        }
        out += 64 * cnt;
    }
    if (out != end) nj_sw(ls, out + 0x30, (uint32_t)((int32_t)(out - end) >> 6));
    return 1;
}
/* 8c74. Cloth: points of 80 bytes (+0 place, +10 last place, +20 rest place, +30 goal, +40 touched, +44 inverse
 * mass, +48 slack, +4C stiffness) joined in pairs, blown about and pushed out of capsules of 240 bytes. */
#include "spu_verlet.h"
NJ_I u128 cl_len(u128 d2) { const u128 e = spu_fi(d2, spu_frsqest(d2)), q = spu_fm(e, d2); return spu_fma(spu_fnms(e, q, ONEP), spu_fm(q, HALF), q); }
NJ_I u128 cl_unit(u128 v) { const uint32_t w = v._u32[3]; return fx_xyz(spu_fm(v, fx_isq(fx_dot(v, v))), w); }
NJ_I u128 cl_point(const u128* m, u128 p) { return spu_fa(spu_fma(m[2], fx_l(p, 2), spu_fm(m[0], fx_l(p, 0))), spu_fma(m[3], ONE, spu_fm(m[1], fx_l(p, 1)))); }
/* Two joined points against a capsule. Points inside are moved out (only those free to move); the push is
 * added up for the capsule's owner. */
static int cl_touch(uint8_t* ls, uint32_t cap, uint32_t pa, uint32_t pb, uint8_t* fa, uint8_t* fb, uint32_t rub, uint32_t at, uint32_t force) {
    if (nj_w(ls, cap + 0xC8) != 1) return 0;
    const u128 in[4] = { nj_q(ls, cap + 0x80), nj_q(ls, cap + 0x90), nj_q(ls, cap + 0xA0), nj_q(ls, cap + 0xB0) };
    const u128 b = cl_point(in, nj_q(ls, pb)), a = cl_point(in, nj_q(ls, pa)), d = spu_fs(b, a), dd = fx_dot(d, d), t = fx_div(fx_dot(d, spu_fs(nj_splat(0), a)), dd);
    const u128 a2 = fx_dot(a, a), b2 = fx_dot(b, b); const int ia = nj_gt(0x3F800000u, a2._u32[0]), ib = nj_gt(0x3F800000u, b2._u32[0]);
    if (!ia && !ib && (nj_gt(0, t._u32[0]) || nj_gt(t._u32[0], 0x3F800000u))) return 0;
    const u128 c = spu_fma(d, t, a); if (!nj_gt(0x3F800000u, fx_dot(c, c)._u32[0])) return 0;
    const u128 n = cl_unit(c), off = spu_fs(n, c); u128 na = a, nb = b, spot, move; int who;
    if (ia && ib) { na = cl_unit(a); nb = cl_unit(b); const u128 s = spu_fa(na, nb); spot = spu_fm(s, HALF); move = spu_fm(spu_fs(s, spu_fa(b, a)), HALF); who = 3; }
    else if (ia) { spot = na = cl_unit(a); move = spu_fs(na, a); who = 1; }
    else if (ib) { spot = nb = cl_unit(b); move = spu_fs(nb, b); who = 2; }
    else { na = spu_fa(a, off); nb = spu_fa(b, off); spot = n; move = off; who = 3; }
    const u128 out[4] = { nj_q(ls, cap + 0x40), nj_q(ls, cap + 0x50), nj_q(ls, cap + 0x60), nj_q(ls, cap + 0x70) };
    *fa = *fa && (who & 1); if (*fa) nj_sq(ls, pa, cl_point(out, na));
    *fb = *fb && (who & 2); if (*fb) nj_sq(ls, pb, cl_point(out, nb));
    nj_sw(ls, pa + 12, 0x3F800000u); nj_sw(ls, pb + 12, 0x3F800000u);
    nj_sq(ls, at, spu_fa(nj_q(ls, at), fx_xyz(cl_point(out, spot), 0x3F800000u)));
    const u128 m = spu_xor(move, nj_splat(0x80000000u)), w = spu_fma(out[2], fx_l(m, 2), spu_fma(out[1], fx_l(m, 1), spu_fm(out[0], fx_l(m, 0))));
    nj_sq(ls, force, spu_fma(fx_xyz(w, 0), nj_splat(rub), nj_q(ls, force)));
    return 1;
}
static void cl_join(uint8_t* ls, uint32_t A, uint32_t B) {
    __m128 a, b; const int k = vl_step(ls, A, B, &a, &b);
    if (k) { if (k == 2) { vl_st(ls, A, a); vl_st(ls, B, b); } return; }
    const u128 p = nj_q(ls, A), d = fx_xyz(spu_fs(nj_q(ls, B), p), 0), o = spu_fs(nj_q(ls, A + 0x20), nj_q(ls, B + 0x20)), ma = nj_splat(nj_w(ls, A + 0x44)), mb = nj_splat(nj_w(ls, B + 0x44)), m = spu_fa(ma, mb);
    if (!nj_gt(m._u32[0], 0)) return;
    const u128 o2 = fx_dot(o, o), g = spu_fm(d, spu_fs(fx_div(o2, spu_fa(o2, fx_dot(d, d))), HALF)), r = fx_rc(m), f = spu_fm(g, r), e = spu_fma(spu_fnms(m, r, ONEP), f, f);
    nj_sq(ls, A, spu_fnms(e, ma, p)); nj_sq(ls, B, spu_fma(e, mb, nj_q(ls, B)));
}
static __attribute__((noinline)) int nj_cloth_main(uint8_t* ls, uint32_t t) {
    const uint32_t c = nj_w(ls, t), v0 = nj_w(ls, t + 8), pairs = nj_w(ls, t + 16), ties = nj_w(ls, t + 24), ncap = nj_h(ls, t + 100), caps = ncap ? nj_w(ls, t + 32) : 0;
    const uint32_t np = nj_w(ls, c + 0x78), nv = nj_w(ls, c + 0x74), dt = nj_w(ls, c + 0x64); uint32_t still = nj_w(ls, c + 0x50), end = v0 + 80 * nv;
    if (!np || !nv || nv > 0xC00 || (v0 & 15) || !g_spu_native_rz_active) return 0;          /* no pairs: the original stops there */
#define V(v) for (uint32_t v = v0; v < end; v += 80)
    const u128 dt2 = nj_splat(nj_gt(dt, 0) ? 0x3A91A2B2u : dt), keep = nj_splat(nj_w(ls, c + 0x68)), pull = nj_splat(nj_w(ls, c + 0x6C));
    if (still) nj_sw(ls, c + 0x50, --still);
    nj_sw(ls, c + 0x94, 0xFFFFFFFFu);
    const uint8_t loose = nj_b(ls, c + 0x88);
    if (loose) V(v) { nj_sw(ls, v + 0x44, 0x3F800000u); nj_sw(ls, v + 0x4C, 0x3F800000u); }
    else if (nj_w(ls, c + 0x70) == 1 && (int32_t)still <= 63) {
        const u128 k = fx_div(ONE, spu_csflt(nj_splat(still + 64), 155));
        V(v) { const u128 p = nj_q(ls, v); nj_sq(ls, v, spu_fma(spu_fs(nj_q(ls, v + 0x20), p), k, p)); }
    }
    const u128 fall = loose ? nj_q(ls, 0x5F10) : nj_splat(0);
    V(v) {
        const u128 p = nj_q(ls, v), was = nj_q(ls, v + 0x10), f = spu_fm(spu_fs(nj_q(ls, v + 0x30), p), spu_fm(pull, nj_splat(nj_w(ls, v + 0x4C))));
        nj_sq(ls, v + 0x10, p); ls[v + 0x40] = 0;
        nj_sq(ls, v, spu_fa(p, spu_fma(spu_fs(p, was), keep, spu_fm(loose ? fall : spu_fa(f, nj_splat(0)), dt2))));
    }
    const u128 ball = nj_q(ls, c);
    for (uint32_t i = 0; i < ncap; i++) {
        const uint32_t cap = caps + 240 * i; u128 mid = nj_q(ls, cap + 0x70), ax = nj_q(ls, cap + 0x20);
        const u128 gap = cl_len(fx_dot(spu_fs(ball, mid), spu_fs(ball, mid))), sum = spu_fma(cl_len(fx_dot(ax, ax)), nj_splat(0), spu_fa(nj_splat(nj_w(ls, cap + 0xC4)), fx_l(ball, 3)));
        ls[(cap + 0xD8) & 0x3FFFFu] = (uint8_t)nj_gt(sum._u32[0], gap._u32[0]);
    }
    if (!loose) for (uint32_t i = 0; i < ncap && i < 64; i++) {
        const uint32_t cap = caps + 240 * i; if (!nj_b(ls, cap + 0xD8)) continue;
        nj_sw(ls, c + 0x70, 1);
        const u128 ax = nj_q(ls, cap + 0x20); uint32_t l = cl_len(fx_dot(ax, ax))._u32[0]; if (nj_gt(l, 0x41A00000u)) l = 0x41A00000u;
        const u128 blow = fx_xyz(spu_fm(cl_unit(ax), spu_fm(spu_fm(nj_splat(l), nj_splat(0x3E999999u)), nj_splat(nj_w(ls, c + 0x80)))), 0);
        V(v) { nj_sq(ls, v + 0x30, nj_q(ls, v + 0x20)); ls[v + 0x40] = 0; if (nj_gt(nj_w(ls, v + 0x44), 0)) nj_sq(ls, v, spu_fa(nj_q(ls, v), blow)); }
        const uint32_t rub = nj_w(ls, c + (nj_b(ls, cap + 0xCC) ? 0x5C : 0x58));
        for (uint32_t k = 0; k < np; k++) {
            const uint32_t a = v0 + 80 * nj_h(ls, pairs + 4 * k), b = v0 + 80 * nj_h(ls, pairs + 4 * k + 2);
            uint8_t fa = (uint8_t)nj_gt(nj_w(ls, a + 0x44), 0), fb = (uint8_t)nj_gt(nj_w(ls, b + 0x44), 0);
            if (!cl_touch(ls, cap, a, b, &fa, &fb, rub, c + 0xA0 + 16 * i, c + 0x4A0 + 16 * i)) continue;
            ls[(a + 0x40) & 0x3FFFFu] = fa; ls[(b + 0x40) & 0x3FFFFu] = fb; nj_sw(ls, c + 0x50, 256); nj_sw(ls, c + 0x94, i);
        }
    }
    int32_t rounds = (int32_t)nj_w(ls, c + 0x54); if (!rounds) rounds = 1;
    uint32_t turn = nj_w(ls, c + 0x98);
    for (uint32_t r = 0; r == 0 || (uint32_t)rounds > r; r++) {       /* each round starts at another pair */
        const uint32_t from = ++turn % np;
        for (uint32_t k = 0, p = from; k < np; k++, p = p + 1 == np ? 0 : p + 1) cl_join(ls, v0 + 80 * nj_h(ls, pairs + 4 * p), v0 + 80 * nj_h(ls, pairs + 4 * p + 2));
    }
    nj_sw(ls, c + 0x98, turn);
    const uint32_t mode = nj_w(ls, c + 0x8C);
    if (mode && !nj_b(ls, c + 0x88)) {                              /* stretched too far: tear loose */
        const uint32_t most = nj_w(ls, c + 0x90); uint8_t tied = nj_b(ls, c + 0x60), torn = 0;
        for (uint32_t k = 0; k < np; k++) {
            const uint32_t a = v0 + 80 * nj_h(ls, pairs + 4 * k), b = v0 + 80 * nj_h(ls, pairs + 4 * k + 2);
            if (mode == 1 && nj_key(nj_w(ls, a + 0x44)) && nj_key(nj_w(ls, b + 0x44))) continue;
            const u128 d = spu_fs(nj_q(ls, a), nj_q(ls, b)), o = spu_fs(nj_q(ls, a + 0x20), nj_q(ls, b + 0x20));
            if (nj_gt(spu_fs(fx_dot(d, d), fx_dot(o, o))._u32[0], most)) { tied = 0; torn = 1; }
        }
        ls[(c + 0x60) & 0x3FFFFu] = tied; ls[(c + 0x88) & 0x3FFFFu] = torn;
    }
    u128 lo = nj_q(ls, v0), hi = lo; nj_sw(ls, v0 + 12, 0x3F800000u);
    V(v) { const u128 p = nj_q(ls, v); for (int k = 0; k < 3; k++) { if (nj_gt(lo._u32[k], p._u32[k])) lo._u32[k] = p._u32[k]; if (nj_gt(p._u32[k], hi._u32[k])) hi._u32[k] = p._u32[k]; } }
    const u128 mid = spu_fm(spu_fa(lo, hi), HALF), half = spu_fs(lo, mid);
    nj_sq(ls, c, fx_xyz(mid, cl_len(fx_dot(half, half))._u32[0]));
    if (!nj_b(ls, c + 0x60)) return 1;
    for (uint32_t k = 0, n = nj_w(ls, c + 0x7C); k < n; k++) {        /* goals of points tied to another one */
        const uint32_t a = v0 + 80 * (uint32_t)(int32_t)(int16_t)nj_h(ls, ties + 4 * k), b = v0 + 80 * (uint32_t)(int32_t)(int16_t)nj_h(ls, ties + 4 * k + 2);
        if (nj_b(ls, a + 0x40)) { nj_sq(ls, a + 0x30, nj_q(ls, a)); continue; }
        const u128 sa = nj_splat(nj_w(ls, a + 0x48)), sb = nj_splat(nj_w(ls, b + 0x48)), gb = nj_q(ls, b + 0x30);
        const u128 g = spu_fma(spu_fs(gb, nj_q(ls, b + 0x20)), nj_gt(sb._u32[0], 0) ? fx_div(sa, sb) : ONE, nj_q(ls, a + 0x20));
        nj_sq(ls, a + 0x30, g); const u128 gb2 = nj_q(ls, b + 0x30);
        nj_sq(ls, a + 0x30, spu_fma(cl_unit(spu_fs(g, gb2)), spu_fs(sa, sb), gb2));
    }
    return 1;
#undef V
}
#undef ONE
#undef ONEP
#undef HALF
#else
#define SPU_TRAIL(ctx, self) ((void)0)
#endif
#endif
