/* spu_nj_snd.h's body; included by spu_njob.c only.
 * Arithmetic is the SPU's: truncating, denormals are zero, and no negative zero is stored. */
spu_nat g_nat_fx = { "FX", -1 };
#define SN_MAX 1024
#define SN_SW8 _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12))
NJ_I uint32_t sn_w(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
NJ_I void sn_sw(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
NJ_I float sn_f(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
NJ_I uint32_t sn_u(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
NJ_I float sn_rf(const uint8_t* p) { return sn_f(sn_w(p)); }
NJ_I void sn_sf(uint8_t* p, float f) { sn_sw(p, sn_u(f + 0.0f)); }
NJ_I __m256 sn_ld(const uint8_t* p) { return _mm256_castsi256_ps(_mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i*)p), SN_SW8)); }
NJ_I void sn_st(uint8_t* p, __m256 v) { _mm256_storeu_si256((__m256i*)p, _mm256_shuffle_epi8(_mm256_castps_si256(_mm256_add_ps(v, _mm256_setzero_ps())), SN_SW8)); }
NJ_I float sn_ma(float a, float b, float c) { return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c))); }
#define sn_ma8 _mm256_fmadd_ps

/* Main memory. While both forms run, what the native one writes is put back before the other. */
static SPU_THREAD_LOCAL struct { int on, n; uint32_t used; struct { uint8_t* p; uint32_t size, at; } r[2048]; uint8_t* was; uint8_t* is; } t_sn;
#define SN_LOG 0x200000u
static uint8_t* sn_mem(uint32_t ea, uint32_t size) { return !(ea & ~15u) || (ea & 3) || !mfc_ea_range_committed(ea, size) ? 0 : vm_base + ea; }
static void sn_writes(uint8_t* p, uint32_t size) {
    if (!t_sn.on) return;
    if (t_sn.n == 2048 || t_sn.used + size > SN_LOG) { t_sn.on = 2; return; }
    memcpy(t_sn.was + t_sn.used, p, size);
    t_sn.r[t_sn.n].p = p; t_sn.r[t_sn.n].size = size; t_sn.r[t_sn.n++].at = t_sn.used; t_sn.used += size;
}
typedef struct { uint8_t* ls; uint32_t in, out, ptr, info, inst, n; } sn_call;
static void sn_count(const sn_call* c, uint32_t got, uint32_t put) { nj_sw(c->ls, c->info + 32, nj_w(c->ls, c->info + 32) + got); nj_sw(c->ls, c->info + 36, nj_w(c->ls, c->info + 36) + put); }
/* only sane samples: the SPU has numbers beyond a float's range, x86 has none */
static int sn_sane(const uint8_t* p, uint32_t n) {
    __m256i big = _mm256_setzero_si256();
    for (uint32_t i = 0; i < n; i += 8) big = _mm256_max_epu32(big, _mm256_and_si256(_mm256_castps_si256(sn_ld(p + 4 * i)), _mm256_set1_epi32(0x7FFFFFFF)));
    return !_mm256_movemask_epi8(_mm256_cmpgt_epi32(big, _mm256_set1_epi32(0x60000000)));
}

/* Second order filter: b0 b1 b2 a1 a2, the last two samples in (as bits) and out */
typedef struct { float b0, b1, b2, a1, a2, x1, x2, y1, y2; } sn_biquad;
#define SN_1(x) _mm_load_ss(&(x))
#define sn_ma1 _mm_fmadd_ss
/* the part that looks back at the input only; x[-2] and x[-1] are the last two samples */
static void sn_fir(const sn_biquad* f, const float* x, float* v, uint32_t n) {
    const __m256 b0 = _mm256_set1_ps(f->b0), b1 = _mm256_set1_ps(f->b1), b2 = _mm256_set1_ps(f->b2);
    for (uint32_t i = 0; i < n; i += 8) _mm256_storeu_ps(v + i, sn_ma8(_mm256_loadu_ps(x + i - 2), b2, sn_ma8(_mm256_loadu_ps(x + i - 1), b1, _mm256_mul_ps(_mm256_loadu_ps(x + i), b0))));
}
/* and the part that looks back at the output, in place */
static void sn_iir(sn_biquad* f, float* v, uint32_t n) {
    const __m128 a1 = SN_1(f->a1), a2 = SN_1(f->a2); __m128 y1 = SN_1(f->y1), y2 = SN_1(f->y2);
    for (uint32_t i = 0; i < n; i += 2) {
        y2 = sn_ma1(a2, y2, sn_ma1(a1, y1, SN_1(v[i]))); _mm_store_ss(v + i, y2);
        y1 = sn_ma1(a2, y1, sn_ma1(a1, y2, SN_1(v[i + 1]))); _mm_store_ss(v + i + 1, y1);
    }
    _mm_store_ss(&f->y1, y1); _mm_store_ss(&f->y2, y2);
}
static void sn_get(float* x, const uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; i += 8) _mm256_storeu_ps(x + i, sn_ld(p + 4 * i)); }
static void sn_put(uint8_t* p, const float* x, uint32_t n) { for (uint32_t i = 0; i < n; i += 8) sn_st(p + 4 * i, _mm256_loadu_ps(x + i)); }
/* a: state in main memory; three coefficient words at +0, two at +100, both 12 bytes an instance; history at +192 / +256 */
static int sn_eq(const sn_call* c, uint32_t all) {
    const uint32_t ea = nj_w(c->ls, c->ptr); uint8_t* m = sn_mem(ea, 384);
    if (!m || c->inst > 7) return 0;
    const uint8_t* k = m + 12 * c->inst; uint8_t* h = m + 8 * c->inst;
    sn_biquad f = { sn_rf(k), sn_rf(k + 4), sn_rf(k + 8), sn_rf(k + 100), sn_rf(k + 104), sn_rf(h + 192), sn_rf(h + 196), sn_rf(h + 256), sn_rf(h + 260) };
    float buf[SN_MAX + 2], v[SN_MAX], *x = buf + 2;
    x[-1] = f.x1; x[-2] = f.x2; sn_get(x, c->ls + c->in, all);
    sn_writes(m, 384); sn_fir(&f, x, v, all);
    sn_iir(&f, v, c->n);                              /* of two blocks the state after the first is kept */
    sn_sw(h + 192, sn_u(x[c->n - 1])); sn_sw(h + 196, sn_u(x[c->n - 2])); sn_sf(h + 256, f.y1); sn_sf(h + 260, f.y2);
    if (all > c->n) sn_iir(&f, v + c->n, all - c->n);
    sn_put(c->ls + c->out, v, all);
    sn_count(c, 384, 384); return 1;
}

/* out = in * gain + what others sent here; the buffer is empty again after that */
static int sn_return(const sn_call* c) {
    const uint8_t* m = sn_mem(nj_w(c->ls, c->ptr), 128); if (!m || c->inst > 7) return 0;
    uint8_t* b = sn_mem(sn_w(m + 20 + 4 * c->inst), 4096); if (!b) return 0;
    const __m256 g = _mm256_set1_ps(sn_rf(m + 52 + 4 * c->inst));
    const uint8_t* s = c->ls + c->in; uint8_t* d = c->ls + c->out;
    sn_writes(b, 4 * c->n);
    for (uint32_t i = 0; i < 4 * ((c->n + 63) & ~63u); i += 32) sn_st(d + i, sn_ma8(sn_ld(s + i), g, sn_ld(b + i)));
    memset(b, 0, 4 * c->n);
    sn_count(c, 128 + 4096, 4 * c->n); return 1;
}

/* the dry signal goes through; adds in * gain to the buffer of every return it is sent to */
static int sn_send(const sn_call* c) {
    uint8_t* const ls = c->ls; const uint8_t* m = sn_mem(nj_w(ls, c->ptr), 128); if (!m) return 0;
    const uint32_t insts = sn_w(m), slots = sn_w(m + 4), n = (c->n + 63) & ~63u;
    uint32_t got = 128, put = 0, first = nj_w(ls, c->info + 32);
    const u128 print = spu_rotqby(nj_q(ls, c->info + 28), nj_splat(c->info + 28));      /* FMOD's own debug print, not called here */
    if ((int32_t)insts > (int32_t)c->inst && (int32_t)slots > 0) {
        const uint8_t* t = sn_mem(sn_w(m + 8), 12 * insts * slots); if (!t) return 0;
        t += 12 * slots * c->inst;
        for (uint32_t i = 0; i < slots; i++) { const uint32_t e = sn_w(t + 12 * i); if (e && (!sn_mem(e, 128) || sn_w(t + 12 * i + 4) > 22)) return 0; }
        memmove(ls + c->out, ls + c->in, 4 * n); got += (12 * insts * slots + 127) & ~127u;
        for (uint32_t i = 0; i < slots; i++, t += 12) {
            const uint32_t to = sn_w(t);
            if (!to || !nj_key(sn_w(t + 8))) continue;
            const uint8_t* u = vm_base + to; const uint32_t bus = sn_w(u + 8), stream = sn_w(u + 12), slot = sn_w(u + 16);
            got += 128;
            if (bus) { const uint8_t* q = sn_mem(bus, 3136); if (!q || sn_w(q + 2620) || q[(slot + 2612) % 3136]) continue; }        /* paused */
            else if (stream) { const uint8_t* q = sn_mem(stream, 1168); if (!q || sn_w(q + 708) || q[32] != 1 || q[(slot + 698) % 1168]) continue; }
            else continue;
            uint8_t* b = sn_mem(sn_w(u + 20 + 4 * sn_w(t + 4)), 4096); if (!b) continue;
            const __m256 g = _mm256_set1_ps(sn_rf(t + 8)); const uint8_t* s = ls + c->in;
            sn_writes(b, 4 * n);
            for (uint32_t j = 0; j < 4 * n; j += 32) sn_st(b + j, sn_ma8(sn_ld(s + j), g, sn_ld(b + j)));
            got = 4096; first = 0; put += 4096;           /* this one sets the count: a slip in FMOD */
        }
    } else memmove(ls + c->out, ls + c->in, 4 * n);
    nj_sq(ls, 0x37A00, print);
    sn_count(c, got, put); nj_sw(ls, c->info + 32, first + got); return 1;
}

/* ---- level: meter and compressor ---- */
#define K(x) nj_splat(x)
static uint32_t sn_div(u128 n, u128 d) { const u128 r = spu_fi(d, spu_frest(d)), q = spu_fm(n, r); return spu_fma(spu_fnms(q, d, n), r, q)._u32[0]; }
/* both: the compiler's log2 and exp2, for one number */
static u128 sn_todb(u128 v) {
    const u128 em = K(0x7F800000u), m0 = spu_selb(v, K(0x3F000000u), em), lo = spu_fcgt(K(0x3F3504F3u), m0), m = spu_selb(m0, spu_fa(m0, m0), lo), one = K(0x3F800000u);
    const uint32_t e = (v._u32[0] >> 23 & 255) - (lo._u32[0] ? 127 : 126);
    const u128 p = spu_fa(m, one), q = spu_fs(m, one), rp = spu_fi(p, spu_frest(p)), t = spu_fm(q, rp), ex = spu_csflt(K(e), 155);
    const u128 s = spu_fma(spu_fnms(p, rp, K(0x3F800001u)), t, t), ss = spu_fm(s, s), l2 = K(0x3EDE5BD8u);
    const u128 poly = spu_fma(spu_fma(ss, K(0x3E990214u), K(0x3ECCAE10u)), ss, K(0x3F2AAABFu)), r = spu_fm(s, spu_fms(poly, ss, q));
    const u128 hi = spu_fma(q, l2, spu_fm(ex, K(0x3E9A2097u))), low = spu_fma(q, K(0x32A93728u), spu_fma(ex, K(0x33A13EF3u), spu_fm(r, l2)));
    const u128 sum = spu_fa(hi, low), zero = spu_fceq(v, K(0));
    return spu_fm(spu_selb(sum, zero, zero), K(0x41A00000u));
}
static u128 sn_fromdb(u128 db) {
    /* log2 of 10 the same way: a constant */
    const u128 em = K(0x7F800000u), ten = K(0x41200000u), one = K(0x3F800000u);
    const u128 m0 = spu_selb(ten, K(0x3F000000u), em), lo = spu_fcgt(K(0x3F3504F3u), m0), m = spu_selb(m0, spu_fa(m0, m0), lo);
    const u128 p = spu_fa(m, one), q = spu_fs(m, one), rp = spu_fi(p, spu_frest(p)), t = spu_fm(q, rp), ex = spu_csflt(K((0x41200000u >> 23) - (lo._u32[0] ? 127 : 126)), 155);
    const u128 s = spu_fma(spu_fnms(p, rp, K(0x3F800001u)), t, t), ss = spu_fm(s, s);
    const u128 poly = spu_fma(spu_fma(ss, K(0x3E990214u), K(0x3ECCAE10u)), ss, K(0x3F2AAABFu)), r = spu_fm(s, spu_fms(poly, ss, q));
    const u128 lg = spu_fa(spu_fma(q, K(0x3FB8AA3Au), ex), spu_fma(q, K(0x32A5705Fu), spu_fm(r, K(0x3FB8AA3Bu))));
    const u128 x = spu_fm(K(sn_div(db, K(0x41A00000u))), lg), neg = K((uint32_t)((int32_t)x._u32[0] >> 31));
    const int over = nj_gt(x._u32[0], 0x4300FFFFu), under = nj_gt(0xC2FC0000u, x._u32[0]);
    const u128 whole = spu_cflts(spu_fa(x, spu_andc(K(0x3F7FFFFFu), neg)), 173), f = spu_fm(spu_fs(spu_csflt(whole, 155), x), K(0x3F317217u));
    const u128 f2 = spu_fm(f, f), f4 = spu_fm(f2, f2), a = spu_fma(f, spu_fma(f, K(0xB9142E40u), K(0x3AAE4F6Fu)), K(0xBC08026Du)), b = spu_fma(f, spu_fma(f, K(0xBE2AAA4Fu), K(0x3EFFFFFDu)), K(0xBF800000u));
    const u128 e = spu_fma(f4, spu_fma(f, a, K(0x3D2AA0E5u)), spu_fma(f, b, one)), pw = K((whole._u32[0] + 126) << 23);
    return under ? K(0) : over ? K(0x7FFFFFFFu) : spu_fm(e, spu_fa(pw, pw));
}
static int sn_meter(const sn_call* c) {
    uint8_t* const ls = c->ls; const uint32_t which = nj_w(ls, c->info);
    uint8_t* m = sn_mem(nj_w(ls, c->ptr) + (which == 0xFFFFFFFFu ? 0 : 48 * which), 128); if (!m) return 0;
    const uint8_t* s = ls + c->in; __m256 a = _mm256_setzero_ps(), b = a;
    /* 16 sums, a lane each */
    for (uint32_t i = 0; i < 4 * c->n; i += 64) { const __m256 u = sn_ld(s + i), v = sn_ld(s + i + 32); a = sn_ma8(u, u, a); b = sn_ma8(v, v, b); }
    if (c->out != c->in) memmove(ls + c->out, s, 4 * c->n);
    const __m128 w = _mm_add_ps(_mm_add_ps(_mm256_castps256_ps128(a), _mm256_extractf128_ps(a, 1)), _mm_add_ps(_mm256_castps256_ps128(b), _mm256_extractf128_ps(b, 1)));
    const __m128 h = _mm_add_ps(w, _mm_movehl_ps(w, w)); const float sum = _mm_cvtss_f32(_mm_add_ss(h, _mm_shuffle_ps(h, h, 1)));
    const u128 x = K(sn_div(K(sn_u(sum + 0.0f)), spu_csflt(K(c->n), 155))), r = spu_fi(x, spu_frsqest(x)), y = spu_fm(r, x);
    sn_writes(m, 48);
    sn_sw(m, spu_fma(spu_fnms(r, y, K(0x3F800001u)), spu_fm(y, K(0x3F000000u)), y)._u32[0]);
    sn_count(c, 128, 48); return 1;
}
static int sn_level(const sn_call* c) {
    uint8_t* const ls = c->ls; if (nj_w(ls, c->ptr + 4)) return sn_meter(c);
    const uint32_t n = c->n, want = nj_w(ls, c->ptr + 8), count = (int32_t)want > 8 ? 8 : want;
    if ((int32_t)count < 1 || c->inst >= count) return 0;
    uint8_t* m = sn_mem(nj_w(ls, c->ptr), 48 * count); if (!m) return 0;
    uint8_t* st = m + 48 * c->inst;
#define P(o) K(sn_w(st + (o)))
    const u128 rate = (int32_t)n > 511 ? K(0x3C2EC33Eu) : spu_fm(spu_csflt(K(n), 155), K(0x37AEC33Eu));     /* the block's time in ms / 1000 */
    static uint32_t s_floor; uint32_t low = __atomic_load_n(&s_floor, __ATOMIC_RELAXED);
    if (!low) { low = sn_fromdb(K(0xC2C80000u))._u32[0]; __atomic_store_n(&s_floor, low, __ATOMIC_RELAXED); }     /* -100 dB */
    const uint32_t was = sn_w(st + 36), mask = nj_w(ls, c->ptr + 4 * c->inst + 12);
    /* the level of the instances it listens to */
    u128 lvl = K(0); uint32_t k = 0;
    for (uint32_t i = 0; i < count; i++) if ((uint32_t)((int32_t)mask >> i) & 1) { k++; lvl = spu_fa(lvl, K(sn_w(m + 48 * i))); }
    if (k) lvl = K(sn_div(lvl, spu_csflt(K(k), 155)));
    const u128 db = sn_todb(lvl), top = P(16); u128 goal = K(0x3F800000u);
    if (nj_gt(db._u32[0], top._u32[0])) { const u128 to = sn_fromdb(spu_fma(spu_fs(db, top), P(12), top)); if (nj_gt(lvl._u32[0], 0)) goal = K(sn_div(to, lvl)); }
    u128 now = P(32); const u128 way = spu_fs(goal, now);
    if (nj_gt(low, now._u32[0])) now = K(low);
    const uint32_t aim = nj_gt(low, goal._u32[0]) ? low : goal._u32[0]; const int down = nj_gt(now._u32[0], aim);
    const u128 slow = P(down ? 20 : 24); u128 step = way;
    if (nj_gt(slow._u32[0], 0)) { const u128 v = spu_fm(way, K(sn_div(rate, slow))), v2 = spu_fa(v, v); if (nj_gt(down ? v2._u32[0] : way._u32[0], down ? way._u32[0] : v2._u32[0])) step = v2; }
    now = spu_fa(step, now);
    const u128 gain = spu_fm(P(28), now);
    sn_writes(st, 48); sn_sw(st + 32, now._u32[0]); sn_sw(st + 36, gain._u32[0]);
#undef P
    const uint8_t* s = ls + c->in; uint8_t* d = ls + c->out;
    if (nj_w(ls, c->info + 40)) {                     /* slide from the old gain to the new */
        const u128 by = spu_fs(gain, K(was));
        const __m256 one = _mm256_set1_ps(sn_f(sn_div(by, spu_csflt(K(n), 155)))), four = _mm256_set1_ps(sn_f(sn_div(by, spu_csflt(K(n >> 2), 155)))), full = _mm256_set1_ps(sn_f(sn_div(by, spu_csflt(K(n >> 5), 155))));
        const __m256 in4 = _mm256_mul_ps(one, _mm256_setr_ps(1, 2, 3, 4, 1, 2, 3, 4)); __m256 o[4], g = _mm256_set1_ps(sn_f(was));
        o[0] = _mm256_blend_ps(in4, _mm256_add_ps(four, in4), 0xF0);
        for (int i = 1; i < 4; i++) o[i] = sn_ma8(four, _mm256_setr_ps(2.f * i, 2.f * i, 2.f * i, 2.f * i, 2.f * i + 1, 2.f * i + 1, 2.f * i + 1, 2.f * i + 1), in4);
        for (uint32_t i = 0; i < 4 * n; i += 128, g = _mm256_add_ps(g, full)) for (int j = 0; j < 4; j++) sn_st(d + i + 32 * j, _mm256_mul_ps(sn_ld(s + i + 32 * j), _mm256_add_ps(g, o[j])));
    } else { const __m256 g = _mm256_set1_ps(sn_f(gain._u32[0])); for (uint32_t i = 0; i < 4 * n; i += 32) sn_st(d + i, _mm256_mul_ps(sn_ld(s + i), g)); }
    sn_count(c, 48 * count, 48); return 1;
}
#undef K

/* ---- reverb ----
 * State, 0x27400 bytes an instance: +0 wet gain, +4 allpass gain, +8 / +12 place and delay in the
 * input line, +16 place in the early line, +24 fade to the other instance (+28), +32 eight tap
 * delays, +64 eight tap gains, +96 low pass, +128 and +176 two filters, +224 early line (5312),
 * +21472 input line (14912), +0x13CE0 eight late lines (0x120 of settings, 2048 samples each),
 * +0x23E00 four allpasses (2432 bytes each), +0x26400 the late sound of this block. */
enum { RV_SIZE = 0x27400, RV_EARLY = 5312, RV_IN = 14912, RV_LATE = 0x13CE0, RV_PASS = 0x23E00, RV_SUM = 0x26400 };
/* 8 samples of a ring of `len`, from i on */
NJ_I __m256 sn_ring(const uint8_t* line, uint32_t len, uint32_t i) {
    if (__builtin_expect(i + 8 <= len, 1)) return sn_ld(line + 4 * i);
    uint8_t t[32]; for (int k = 0; k < 8; k++, i = i + 1 == len ? 0 : i + 1) memcpy(t + 4 * k, line + 4 * i, 4);
    return sn_ld(t);
}
NJ_I void sn_ring_st(uint8_t* line, uint32_t len, uint32_t i, __m256 v) {
    if (__builtin_expect(i + 8 <= len, 1)) { sn_st(line + 4 * i, v); return; }
    uint8_t t[32]; sn_st(t, v); for (int k = 0; k < 8; k++, i = i + 1 == len ? 0 : i + 1) memcpy(line + 4 * i, t + 4 * k, 4);
}
NJ_I void sn_turn(__m256* r) {
    __m256 a[8], b[8];
    for (int i = 0; i < 4; i++) { a[2 * i] = _mm256_unpacklo_ps(r[2 * i], r[2 * i + 1]); a[2 * i + 1] = _mm256_unpackhi_ps(r[2 * i], r[2 * i + 1]); }
    for (int i = 0; i < 8; i += 4) {
        b[i] = _mm256_shuffle_ps(a[i], a[i + 2], 0x44); b[i + 1] = _mm256_shuffle_ps(a[i], a[i + 2], 0xEE);
        b[i + 2] = _mm256_shuffle_ps(a[i + 1], a[i + 3], 0x44); b[i + 3] = _mm256_shuffle_ps(a[i + 1], a[i + 3], 0xEE);
    }
    for (int i = 0; i < 4; i++) { r[i] = _mm256_permute2f128_ps(b[i], b[i + 4], 0x20); r[i + 4] = _mm256_permute2f128_ps(b[i], b[i + 4], 0x31); }
}
#define SN_SUM8(e) _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(e[0], e[1]), _mm256_add_ps(e[2], e[3])), _mm256_add_ps(_mm256_add_ps(e[4], e[5]), _mm256_add_ps(e[6], e[7])))
/* sine and cosine of a quarter turn times x */
static void sn_fade(uint32_t x, float* sine, float* cosine) {
    const u128 a = spu_fm(nj_splat(x), nj_splat(0x3F490FDAu)), t = spu_fm(a, nj_splat(0x3F22F983u)), sg = nj_splat(0x80000000u);
    const u128 q = spu_cflts(spu_fa(t, spu_selb(nj_splat(0x3F000000u), t, sg)), 173), qf = spu_csflt(q, 155);
    const u128 r = spu_fnms(qf, nj_splat(0x33A22168u), spu_fnms(qf, nj_splat(0x3FC90FD9u), a)), z = spu_fm(r, r), one = nj_splat(0x3F800000u);
    const u128 co = spu_fma(spu_fma(spu_fma(z, nj_splat(0xBAB24992u), nj_splat(0x3D2AA035u)), z, nj_splat(0xBEFFFFDFu)), z, one);
    const u128 si = spu_fma(spu_fma(spu_fma(z, nj_splat(0xB94C8C6Du), nj_splat(0x3C088342u)), z, nj_splat(0xBE2AAAA1u)), spu_fm(z, r), r);
    float* const out[2] = { sine, cosine };
    for (uint32_t k = 0; k < 2; k++) { const uint32_t n = (q._u32[0] & 3) + k; *out[k] = sn_f((n & 1 ? co : si)._u32[0] ^ (n & 2 ? 0x80000000u : 0)) + 0.0f; }
}
static void sn_biquad_get(sn_biquad* f, const uint8_t* p) { *f = (sn_biquad){ sn_rf(p), sn_rf(p + 4), sn_rf(p + 8), sn_rf(p + 16), sn_rf(p + 20), sn_rf(p + 24), sn_rf(p + 28), sn_rf(p + 32), sn_rf(p + 36) }; }
static void sn_biquad_put(const sn_biquad* f, uint8_t* p) { sn_sw(p + 24, sn_u(f->x1)); sn_sw(p + 28, sn_u(f->x2)); sn_sf(p + 32, f->y1); sn_sf(p + 36, f->y2); }
static int sn_late_ok(const uint8_t* late, uint32_t n) {
    for (int i = 0; i < 8; i++) { const uint32_t at = sn_w(late + 32 + 4 * i), len = sn_w(late + 64 + 4 * i); if (len > 2048 || at >= len || len < n) return 0; }
    return 1;
}
static int sn_reverb(const sn_call* c) {
    uint8_t* const ls = c->ls; uint8_t* const a = ls + c->in; uint8_t* const b = ls + c->out;
    const uint32_t n = c->n, base = nj_w(ls, c->ptr); uint8_t* const m = sn_mem(base + c->inst * RV_SIZE, RV_SIZE);
    if (!m || c->in == c->out) return 0;
    uint8_t* const late = m + RV_LATE; uint8_t* const line = late + 288;
    uint32_t at = sn_w(m + 8), pos = sn_w(m + 16), tap[8], got = 224 + 4 * n + 4 * RV_EARLY + 288 + 32 * n + 9728;
    const uint32_t delay = sn_w(m + 12);
    /* look before changing anything */
    if (at >= RV_IN || delay > RV_IN || pos >= RV_EARLY || (pos & 3) || !sn_late_ok(late, n)) return 0;
    for (int i = 0; i < 8; i++) { const uint32_t d = sn_w(m + 32 + 4 * i); if (d > RV_EARLY) return 0; tap[i] = (pos - d + RV_EARLY) % RV_EARLY; }
    for (int s = 0; s < 4; s++) { const uint8_t* h = m + RV_PASS + 2432 * s; const uint32_t len = sn_w(h + 4); if (len < 17 || len > 605 || sn_w(h) >= len) return 0; }
    float sine, cosine; sn_fade(sn_w(m + 24), &sine, &cosine);
    const uint32_t other = sn_w(m + 28); const uint8_t* o = 0;
    if (sine > 0 && other != c->inst && other != 0xFFFFFFFFu) {
        if (other > 64 || !(o = sn_mem(base + other * RV_SIZE, RV_SIZE)) || (other > c->inst && !sn_late_ok(o + RV_LATE, n))) return 0;
        got += other < c->inst ? 4 * n : 288 + 32 * n;
    }
    sn_writes(m, RV_SIZE);

    /* the input line, and through two filters into the early one */
    uint8_t* const inl = m + 21472; uint8_t* const early = m + 224;
    for (uint32_t to = (at + delay) % RV_IN, k = 0; k < n; ) { const uint32_t part = n - k < RV_IN - to ? n - k : RV_IN - to; memcpy(inl + 4 * to, a + 4 * k, 4 * part); k += part; to = 0; }
    float buf[SN_MAX + 2], x[SN_MAX], *q = buf + 2;
    { sn_biquad f, g; sn_biquad_get(&f, m + 128); sn_biquad_get(&g, m + 176); q[-1] = f.x1; q[-2] = f.x2;
      for (uint32_t i = at, k = 0; k < n; ) { const uint32_t part = n - k < RV_IN - i ? n - k : RV_IN - i; memcpy(q + k, inl + 4 * i, 4 * part); k += part; i = 0; }
      sn_get(q, (const uint8_t*)q, n); sn_fir(&f, q, x, n); const float l1 = q[n - 1], l2 = q[n - 2];
      /* the second filter runs right behind the first */
      const __m128 a1 = SN_1(f.a1), a2 = SN_1(f.a2), c1 = SN_1(g.a1), c2 = SN_1(g.a2), b0 = SN_1(g.b0), b1 = SN_1(g.b1), b2 = SN_1(g.b2);
      __m128 y1 = SN_1(f.y1), y2 = SN_1(f.y2), z1 = SN_1(g.y1), z2 = SN_1(g.y2), x1 = SN_1(g.x1), x2 = SN_1(g.x2);
      for (uint32_t k = 0; k < n; k += 2) {
          y2 = sn_ma1(a2, y2, sn_ma1(a1, y1, SN_1(x[k])));
          z2 = sn_ma1(c2, z2, sn_ma1(c1, z1, sn_ma1(x2, b2, sn_ma1(x1, b1, _mm_mul_ss(y2, b0))))); _mm_store_ss(x + k, z2);
          y1 = sn_ma1(a2, y1, sn_ma1(a1, y2, SN_1(x[k + 1])));
          z1 = sn_ma1(c2, z1, sn_ma1(c1, z2, sn_ma1(x1, b2, sn_ma1(y2, b1, _mm_mul_ss(y1, b0))))); _mm_store_ss(x + k + 1, z1);
          x2 = y2; x1 = y1;
      }
      _mm_store_ss(&f.y1, y1); _mm_store_ss(&f.y2, y2); _mm_store_ss(&g.y1, z1); _mm_store_ss(&g.y2, z2); _mm_store_ss(&g.x1, x1); _mm_store_ss(&g.x2, x2);
      f.x1 = l1; f.x2 = l2; g.x1 += 0.0f; g.x2 += 0.0f;
      sn_biquad_put(&f, m + 128); sn_biquad_put(&g, m + 176);
      sn_put((uint8_t*)x, x, n);
      for (uint32_t j = pos, k = 0; k < n; ) { const uint32_t part = n - k < RV_EARLY - j ? n - k : RV_EARLY - j; memcpy(early + 4 * j, x + k, 4 * part); k += part; j = 0; } }
    at = (at + n) % RV_IN; pos = (pos + n) % RV_EARLY; sn_sw(m + 8, at); sn_sw(m + 16, pos);

    /* eight taps of it, smoothed */
    __m256 v[8]; float t0[9];
    { const __m256 a0 = _mm256_set1_ps(sn_rf(m + 96)), a1 = _mm256_set1_ps(sn_rf(m + 100)), wet = _mm256_set1_ps(sn_rf(m)); const float a3f = sn_rf(m + 108); float yf = sn_rf(m + 116); const __m128 a3 = SN_1(a3f); __m128 y = SN_1(yf);
      __m256 cf[8]; for (int i = 0; i < 8; i++) cf[i] = _mm256_set1_ps(sn_rf(m + 64 + 4 * i));
      t0[0] = sn_rf(m + 112);
      for (uint32_t k = 0; k < n; k += 8) {
          for (int i = 0; i < 8; i++) { v[i] = sn_ring(early, RV_EARLY, tap[i]); tap[i] += 8; if (tap[i] >= RV_EARLY) tap[i] -= RV_EARLY; }
          for (int i = 0; i < 8; i += 2) v[i] = sn_ma8(v[i], cf[i], _mm256_mul_ps(v[i + 1], cf[i + 1]));
          const __m256 s = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(v[0], v[2]), _mm256_add_ps(v[4], v[6])), _mm256_setzero_ps());
          _mm256_storeu_ps(t0 + 1, s);
          float r[8]; _mm256_storeu_ps(r, sn_ma8(_mm256_loadu_ps(t0), a1, _mm256_mul_ps(s, a0))); t0[0] = t0[8];
          for (int i = 0; i < 8; i++) { y = sn_ma1(y, a3, SN_1(r[i])); _mm_store_ss(x + k + i, y); }
          sn_st(b + 4 * k, _mm256_mul_ps(_mm256_loadu_ps(x + k), wet));
      }
      sn_sf(m + 112, t0[0]); _mm_store_ss(&yf, y); sn_sf(m + 116, yf); }

    /* eight late lines, each with its own low pass, fed back into itself */
    uint32_t p[8], len[8]; for (int i = 0; i < 8; i++) { p[i] = sn_w(late + 32 + 4 * i); len[i] = sn_w(late + 64 + 4 * i); }
    { const __m256 in = sn_ld(late), k1 = sn_ld(late + 128), k0 = sn_ld(late + 160), back = sn_ld(late + 192), kx = sn_ld(late + 256), gain = _mm256_set1_ps(sn_f(0x3D4CCCCCu));
      __m256 y = sn_ld(late + 96), last = sn_ld(late + 224);
      for (uint32_t k = 0; k < n; k += 8) {
          for (int i = 0; i < 8; i++) v[i] = sn_ring(line + 8192 * i, len[i], p[i]);
          const __m256 sum = _mm256_add_ps(SN_SUM8(v), _mm256_setzero_ps());
          sn_turn(v);
          for (int i = 0; i < 8; i++) {
              const __m256 now = v[i];
              y = sn_ma8(last, kx, sn_ma8(now, k0, _mm256_mul_ps(y, k1))); last = now;
              v[i] = sn_ma8(y, back, _mm256_mul_ps(_mm256_mul_ps(_mm256_set1_ps(x[k + i]), gain), in));
          }
          sn_turn(v);
          for (int i = 0; i < 8; i++) { sn_ring_st(line + 8192 * i, len[i], p[i], v[i]); p[i] += 8; if (p[i] >= len[i]) p[i] -= len[i]; }
          _mm256_storeu_ps(x + k, sum);
      }
      sn_st(late + 96, y); _mm256_storeu_si256((__m256i*)(late + 224), _mm256_shuffle_epi8(_mm256_castps_si256(last), SN_SW8)); }
    for (int i = 0; i < 8; i++) sn_sw(late + 32 + 4 * i, p[i]);
    for (uint32_t k = 0; k < n; k += 8) { const __m256 s = _mm256_loadu_ps(x + k); sn_st(m + RV_SUM + 4 * k, s); _mm256_storeu_ps(x + k, _mm256_mul_ps(s, _mm256_set1_ps(cosine))); }

    /* fading over from another instance: its sum if it had its turn already, else from its lines */
    if (o && other < c->inst) for (uint32_t k = 0; k < n; k += 8) _mm256_storeu_ps(x + k, sn_ma8(sn_ld(o + RV_SUM + 4 * k), _mm256_set1_ps(sine), _mm256_loadu_ps(x + k)));
    else if (o) {
        const uint8_t* l2 = o + RV_LATE; uint32_t p2[8], n2[8]; for (int i = 0; i < 8; i++) { p2[i] = sn_w(l2 + 32 + 4 * i); n2[i] = sn_w(l2 + 64 + 4 * i); }
        for (uint32_t k = 0; k < n; k += 8) {
            for (int i = 0; i < 8; i++) { v[i] = sn_ring(l2 + 288 + 8192 * i, n2[i], p2[i]); p2[i] += 8; if (p2[i] >= n2[i]) p2[i] -= n2[i]; }
            _mm256_storeu_ps(x + k, sn_ma8(SN_SUM8(v), _mm256_set1_ps(sine), _mm256_loadu_ps(x + k)));
        }
    }
    for (uint32_t k = 0; k < n; k += 8) sn_st(a + 4 * k, _mm256_loadu_ps(x + k));

    /* four allpasses in a row, added to the early part. A ring here ends one late: its first word is only used once */
    for (int s = 0; s < 4; s++) {
        uint8_t* const h = m + RV_PASS + 2432 * s; uint8_t* const w = h + 12; const uint32_t end = sn_w(h + 4) - 1; uint32_t i = sn_w(h);
        const float g = sn_rf(h + 8); const __m256 g8 = _mm256_set1_ps(g), m8 = _mm256_set1_ps(-g);
        for (uint32_t k = 0; k < n; ) {
            if (i + 8 <= end + 1 && k + 8 <= n) {
                const __m256 d = sn_ld(w + 4 * i), q = _mm256_loadu_ps(x + k);
                sn_st(w + 4 * i, sn_ma8(d, g8, q)); _mm256_storeu_ps(x + k, sn_ma8(q, m8, d)); i += 8; k += 8;
            } else { const float d = sn_rf(w + 4 * i), q = x[k]; sn_sf(w + 4 * i, sn_ma(d, g, q)); x[k++] = sn_ma(q, -g, d); i++; }
            if (i > end) i -= end;
        }
        sn_sw(h, i);
    }
    { const __m256 g = _mm256_set1_ps(sn_rf(m + 4)); for (uint32_t k = 0; k < n; k += 8) sn_st(b + 4 * k, sn_ma8(_mm256_loadu_ps(x + k), g, sn_ld(b + 4 * k))); }
    sn_count(c, got, 12 * n + 96 + 32 + 32 * n + 288 + 9728 + 32); return 1;
}

static int sn_native(spu_context* ctx, uint8_t* ls, int kind) {
    const u128* g = ctx->gpr; const uint32_t which = nj_w(ls, g[7]._u32[0]), all = nj_w(ls, g[7]._u32[0] + 44);
    sn_call c = { ls, g[3]._u32[0] & 0x3FFFFu, g[4]._u32[0] & 0x3FFFFu, g[5]._u32[0], g[7]._u32[0], which == 0xFFFFFFFFu ? 0 : which, all };
    const uint32_t gap = c.in > c.out ? c.in - c.out : c.out - c.in, room = 4 * ((all + 63) & ~63u);
    if (!g_spu_native_rz_active || !all || all > SN_MAX || (all & 31) || ((c.in | c.out) & 15) || (gap && gap < room) || c.in + room > 0x40000u || c.out + room > 0x40000u || !sn_sane(ls + c.in, all)) return 0;
    switch (kind) {
    case SN_EQ: if (all > 1023) c.n = 512; return sn_eq(&c, all > 1023 ? 1024 : all);
    case SN_REVERB: return all > 1023 ? 0 : sn_reverb(&c);
    case SN_RETURN: return sn_return(&c);
    case SN_LEVEL: return sn_level(&c);
    default: return sn_send(&c);
    }
}
static SPU_THREAD_LOCAL int t_fx_mode;              /* the mixer is being compared (2: effects lifted) or timed */
int spu_snd_fx(spu_context* ctx, int mode, int kind, void (SPU_FN *lifted)(spu_context*)) {
    static SPU_THREAD_LOCAL unsigned turn[5]; static volatile long long cyc[5][2], num[5][2]; static volatile long shown;
    static const uint16_t room[5] = { 384, 0x53E0, 4096, 384, 0x2840 }; static const char* const name[5] = { "eq", "reverb", "return", "level", "send" };
    if ((t_in && t_fx_mode != 1) || t_fx_mode == 2) return 0;
    const u128 ret = nj_splat(kind == SN_REVERB);
    if (mode == 1) { if (!sn_native(ctx, ctx->ls, kind)) return 0; ctx->gpr[3] = ret; return 1; }
    if (mode == 3) {
        const int nat = ++turn[kind] & 1; const uint64_t t0 = __rdtsc();
        if (nat) { if (!sn_native(ctx, ctx->ls, kind)) return 0; ctx->gpr[3] = ret; } else run_lifted(ctx, lifted);
        const uint64_t dt = __rdtsc() - t0; spu_nat_time(&g_nat_fx, nat, 1, dt);
        __atomic_add_fetch(&cyc[kind][nat], (long long)dt, __ATOMIC_RELAXED);
        if ((__atomic_add_fetch(&num[kind][nat], 1, __ATOMIC_RELAXED) & 4095) == 0 && nat) fprintf(stderr, "[fx] %s lifted %lld native %lld cycles\n", name[kind], cyc[kind][0] / (num[kind][0] + 1), cyc[kind][1] / num[kind][1]);
        return 1;
    }
    if (!t_buf && !(t_buf = (uint8_t*)malloc(0x40000))) return 0;
    if (!t_sn.was && !(t_sn.was = (uint8_t*)malloc(2 * SN_LOG + 0x40000))) return 0;
    /* the game's other threads change the state at any time: what differs is tried once more from the start */
    static volatile long again; uint8_t* const ls0 = t_sn.was + 2 * SN_LOG; u128 regs[80]; memcpy(regs, ctx->gpr, sizeof regs); memcpy(ls0, ctx->ls, 0x40000);
    int tries = 0; retry:
    t_sn.is = t_sn.was + SN_LOG; t_sn.on = 1; t_sn.n = 0; t_sn.used = 0;
    memcpy(t_buf, ctx->ls, 0x40000);
    const int did = sn_native(ctx, t_buf, kind), full = t_sn.on == 2; t_sn.on = 0;
    for (int i = 0; i < t_sn.n; i++) memcpy(t_sn.is + t_sn.r[i].at, t_sn.r[i].p, t_sn.r[i].size);
    for (int i = t_sn.n; i-- > 0;) memcpy(t_sn.r[i].p, t_sn.was + t_sn.r[i].at, t_sn.r[i].size);
    if (!did || full) { spu_nat_note(&g_nat_fx, 0, __LINE__ + kind, 1); return 0; }
    const uint32_t sp = ctx->gpr[1]._u32[0] & 0x3FFF0u, lo = sp - 0x800, work = ctx->gpr[6]._u32[0] & 0x3FFFFu;
    run_lifted(ctx, lifted);
    uint32_t diff = 0, first = 0, a = 0, b = 0; const char* where = "local store";
    for (uint32_t i = 0; i < 0x40000; i += 4) if (!(i >= lo && i < sp + 0x20) && !(i >= work && i < work + room[kind]) && memcmp(t_buf + i, ctx->ls + i, 4) && !diff++) { first = i; a = nj_w(ctx->ls, i); b = nj_w(t_buf, i); }
    for (int r = 0; r < t_sn.n; r++) for (uint32_t i = 0; i < t_sn.r[r].size; i += 4) if (memcmp(t_sn.is + t_sn.r[r].at + i, t_sn.r[r].p + i, 4) && !diff++) { where = "state"; first = i; a = sn_w(t_sn.r[r].p + i); b = sn_w(t_sn.is + t_sn.r[r].at + i); }
    if (ctx->gpr[3]._u32[0] != ret._u32[0] && !diff++) { where = "result"; a = ctx->gpr[3]._u32[0]; b = ret._u32[0]; }
    if (diff && !tries++) {
        for (int i = t_sn.n; i-- > 0;) memcpy(t_sn.r[i].p, t_sn.was + t_sn.r[i].at, t_sn.r[i].size);
        memcpy(ctx->ls, ls0, 0x40000); memcpy(ctx->gpr, regs, sizeof regs); __atomic_add_fetch(&again, 1, __ATOMIC_RELAXED); goto retry;
    }
    if (diff && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 40) fprintf(stderr, "[fx] %s: %u words differ, first in %s +0x%X lifted %08X native %08X\n", name[kind], diff, where, first, a, b);
    if (__atomic_add_fetch(&num[kind][0], 1, __ATOMIC_RELAXED) % 4096 == 0) fprintf(stderr, "[fx] %s: %lld compared, %ld of all tried again\n", name[kind], num[kind][0], again);
    spu_nat_note(&g_nat_fx, diff != 0, 0, 1); return 1;
}
