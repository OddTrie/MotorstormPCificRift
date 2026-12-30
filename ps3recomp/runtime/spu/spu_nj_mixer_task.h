/* FMOD's mixer (spu_nj_mixer_impl.h) as a task, 8C78, and what it sets up. Included by spu_nj_hk_impl.h after spu_nj_spurs.h. r3 { .., where the next command's address is, .., event flag to set
 * after each }. A command: 144 bytes at 35900, a page of numbers at 3BC00 and the busses' voices at 38F00; FAFA ends, DEAD unloads the effects, FDFE forgets the programs. */
#define MW(a, v) nj_sw(ls, a, v)
/* sine as the game's compiler had it: quarter turns, then a series for sine or cosine; more = 1: a quarter further, cosine */
static uint32_t mt_wave(u128 X, uint32_t more) {
    const u128 sign = nj_splat(0x80000000u), t = spu_fm(X, nj_splat(0x3F22F983)), n = spu_cflts(spu_fa(t, spu_or(nj_splat(0x3F000000), spu_and(t, sign))), 173), N = spu_csflt(n, 155);
    const u128 r = spu_fnms(N, nj_splat(0x33A22168), spu_fnms(N, nj_splat(0x3FC90FD9), X)), q = spu_fm(r, r); const uint32_t k = n._u32[0] + more; u128 v;
    if (k & 1) v = spu_fma(spu_fma(spu_fma(nj_splat(0xBAB24992), q, nj_splat(0x3D2AA035)), q, nj_splat(0xBEFFFFDF)), q, nj_splat(0x3F800000));
    else v = spu_fma(spu_fma(spu_fma(nj_splat(0xB94C8C6D), q, nj_splat(0x3C088342)), q, nj_splat(0xBE2AAAA1)), spu_fm(q, r), r);
    return v._u32[0] ^ (k & 2 ? 0x80000000u : 0);
}
static u128 mt_one_by(u128 n) { const u128 r = spu_fi(n, spu_frest(n)), q = spu_fm(nj_splat(0x3F800000), r); return spu_fma(spu_fnms(q, n, nj_splat(0x3F800000)), r, q); }
/* 63B0: the turns of a Fourier transform of r3 places in steps of four: cos and -sin of once, twice, three times the angle */
int mt_turns(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; static const uint32_t base[4] = { 0x177C0, 0x18FD0, 0x195F0, 0x17760 }, many[4] = { 256, 64, 16, 4 }; u128 n = spu_csflt(ctx->gpr[3], 155);
    for (int l = 0; l < 4; l++) {
        if (l) n = spu_csflt(spu_cflts(spu_fm(n, nj_splat(0x3E800000)), 173), 155);
        const u128 per = mt_one_by(n); const uint32_t row = 4 * many[l];
        for (uint32_t i = 0; i < many[l]; i++) {
            const u128 x = spu_csflt(nj_splat(i), 155), times[3] = { x, spu_fa(x, x), spu_fm(x, nj_splat(0x40400000)) };
            for (uint32_t k = 0; k < 3; k++) { const u128 a = spu_fm(spu_fm(per, times[k]), nj_splat(0x40C90FDA)); MW(base[l] + 2 * k * row + 4 * i, mt_wave(a, 1)); MW(base[l] + (2 * k + 1) * row + 4 * i, mt_wave(a, 0) ^ 0x80000000u); }
        }
    }
    MW(0x195E0, 0x3F800000); MW(0x195E4, 0x80000000u); for (uint32_t a = 0x17390; a < 0x17390 + 288; a += 4) MW(a, (uint32_t)((int32_t)nj_w(ls, a) >> 2));
    return 1;
}
/* 6270: a window of r4 places at r3 */
int mt_window(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t to = ctx->gpr[3]._u32[0]; const u128 per = mt_one_by(ctx->gpr[4]), less = nj_q(ls, 0x16560);
    for (uint32_t i = 0; i < 1024; i++) {
        const u128 c = nj_splat(mt_wave(spu_fm(spu_fm(spu_csflt(nj_splat(i), 155), nj_splat(0x40C90FDA)), per), 1));
        MW(to + 4 * i, spu_frds(spu_dfs(spu_fesd(spu_fma(c, nj_splat(0xBEEB851E), nj_splat(0x3F0A3D70))), less))._u32[0]);
    }
    return 1;
}
static void mt_programs(uint8_t* ls) { nj_sq(ls, 0x17510, nj_splat(0)); memset(ls + 0x175D0, 0, 64); }     /* 3960 */
static void mt_wait(spu_context* ctx) { spu_wrch(ctx, MFC_WrTagMask, nj_splat(0xFFFF)); }
static int mt_command(spu_context* ctx, uint32_t flag) {        /* 8928: 1 a block to mix */
    uint8_t* const ls = ctx->ls; sk_wait(ctx, 0); mx_get(ctx, 0x39780, nj_w(ls, 0x35E90), 16); mx_count(ls, MX_GOT, 16); mt_wait(ctx);
    u128 at = nj_q(ls, 0x39780); const u128 old = nj_q(ls, 0x17540); for (int i = 0; i < 4; i++) if (!at._u32[i]) at._u32[i] = old._u32[i]; nj_sq(ls, 0x17540, at);
    if (at._u32[0] == 0xFAFA) { nj_sq(ls, 0x174D0, nj_splat(0)); return 0; }
    if (at._u32[0] == 0xDEAD) { mx_call(ctx, 0xBDE0, 0x8C60, 0x19800, 0, 0, 0, 0); return 0; }
    if (at._u32[0] == 0xFDFE) { mt_programs(ls); sk_flag_set(ctx, flag, 1); return 0; }
    mx_get(ctx, 0x35900, at._u32[0], 144); mt_wait(ctx); mx_get(ctx, 0x3BC00, nj_w(ls, 0x35940), 128); mx_get(ctx, 0x38F00, nj_w(ls, 0x35900), 2176); mx_count(ls, MX_GOT, 144 + 128 + 2176); mt_wait(ctx);
    const uint32_t way = nj_w(ls, 0x3592C) & 3; nj_sq(ls, 0x19790, spu_rotqbyi(nj_q(ls, 0x35900), 8));
    u128 way4 = spu_rotqbyi(nj_q(ls, 0x35920), 12); for (int i = 0; i < 4; i++) way4._u32[i] &= 3;
    nj_sq(ls, 0x397C0, way == 1 ? way4 : nj_splat(way == 2 || way == 3)); u128 n = nj_splat(way == 3 ? 128 : way == 2 ? 256 : 1024); if (way == 1) for (int i = 0; i < 4; i++) n._u32[i] = way4._u32[i] + 511; nj_sq(ls, 0x35800, n);
    u128 one = nj_splat(0); one._u32[0] = nj_w(ls, 0x3BC04) != 0; nj_sq(ls, 0x35810, one);
    if (!nj_w(ls, 0x17520)) {                                   /* the first: the window for the game's own code */
        const uint32_t t = nj_w(ls, 0x174C0), to = nj_w(ls, 0x3BC00);
        ctx->gpr[3] = nj_splat(t); ctx->gpr[4] = nj_splat(0x44800000); mt_window(ctx);
        mx_put(ctx, t, to, 4096); mx_count(ls, MX_PUT, 4096); mt_wait(ctx); one = nj_splat(0); one._u32[0] = 1; nj_sq(ls, 0x17520, one);
    }
    nj_sq(ls, 0x397B0, spu_rotqbyi(nj_q(ls, 0x3BC00), 8)); nj_sq(ls, 0x39790, spu_rotqbyi(nj_q(ls, 0x3BC00), 12)); return 1;
}
int mx_task(spu_context* ctx) {
    if (!sk_start(ctx, 0x3BE50, 0x17380)) return 0;
    uint8_t* const ls = ctx->ls; const u128 a = ctx->gpr[3]; const uint32_t flag = a._u32[3]; ctx->gpr[0] = spu_link(0x8940);
    hk_frame(ctx, 1200); nj_sq(ls, 0x35E90, spu_rotqbyi(a, 4)); { u128 f; f._u32[0] = (uint32_t)((int32_t)flag >> 31); f._u32[1] = flag; f._u32[2] = (uint32_t)((int32_t)a._u32[1] >> 31); f._u32[3] = a._u32[1]; nj_sq(ls, 0x397A0, f); }
    ctx->gpr[3] = nj_splat(1024); mt_turns(ctx); mt_programs(ls); const u128 frame = ctx->gpr[1];
    while (nj_w(ls, 0x174D0)) {
        ctx->gpr[1] = frame; nj_sq(ls, 0x3BBD0, nj_splat(0)); nj_sq(ls, MX_PUT, nj_splat(0)); nj_sq(ls, MX_GOT, nj_splat(0)); nj_sq(ls, 0x397D0, nj_splat(0));
        if (!mt_command(ctx, flag)) continue;
        memset(ls + 0x39E00, 0, 0x1180); memset(ls + 0x3B980, 0, 0x200); const uint32_t t0 = spu_rdch(ctx, SPU_RdDec)._u32[0]; if (!t0) spu_wrch(ctx, SPU_WrDec, nj_splat(0x3D09000));
        if (!mx_native(ctx, MX_BLOCK, ls)) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) < 4) fprintf(stderr, "[mixer] a block of a kind that is not known: left out\n"); }
        else if (nj_w(ls, 0x35810)) {                           /* what it cost */
            const uint32_t size = (8 * nj_w(ls, 0x19790) + 543) & ~127u, t = t0 - spu_rdch(ctx, SPU_RdDec)._u32[0], fx = t - nj_w(ls, 0x35EB0), got = nj_w(ls, MX_GOT), put = nj_w(ls, MX_PUT), c = nj_w(ls, 0x3BBD0), d = nj_w(ls, 0x397D0);
            MW(0x39E00, 40 * t); MW(0x39E04, 40 * fx); MW(0x39E0C, got + put + c + d); MW(0x39E10, got); MW(0x39E14, put); MW(0x39E18, c); MW(0x39E1C, d);
            mx_put(ctx, 0x39E00, nj_w(ls, 0x3BC04), size); mx_count(ls, MX_PUT, size); mt_wait(ctx);
        }
        sk_flag_set(ctx, flag, 1);
    }
    sk_flag_set(ctx, flag, 1); sk_ask(ctx, 0); return 1;
}
#undef MW
