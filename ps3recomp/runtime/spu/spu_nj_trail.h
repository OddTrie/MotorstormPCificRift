/* Native main of jobmod_e8d0..: tyre trail vertices. Copies 12 blocks of 1536 vertices (32 bytes) from one
 * main memory buffer to another, putting in the vertices the game changed. A vertex may ask for its length
 * along the trail: that of the one before it plus the distance times a scale. Runs of 32
 * vertices can also be faded out a step; the job reports those that are gone. Part of spu_njob.c. */
#include "spu_dma.h"
enum { TR_BLOCK = 0xC000, TR_BUF = 0x1D580 };
static SPU_THREAD_LOCAL uint8_t tr_gone[96];
static int trail_job(spu_context* ctx, uint8_t* check) {        /* check: only write the result there */
    uint8_t* ls = ctx->ls; const uint32_t h = nj_w(ls, ctx->gpr[3]._u32[0]), src = nj_w(ls, h + 0x1700), dst = nj_w(ls, h + 0x1704), n = nj_w(ls, h + 0x170C), fades = nj_w(ls, h + 0x1708);
    if (n > 128 || fades > 96 || (src & 127) || (dst & 127) || !mfc_ea_range_committed(src, 12 * TR_BLOCK) || !mfc_ea_range_committed(dst, 12 * TR_BLOCK)) return 0;
    const u128 scale = nj_splat(nj_w(ls, h + 0x1710));
    static SPU_THREAD_LOCAL uint8_t last[32];
    for (uint32_t b = 0; b < 12; b++) {
        uint8_t* v = check ? check + b * TR_BLOCK : ls + TR_BUF;
        memcpy(v, vm_base + src + b * TR_BLOCK, TR_BLOCK);
        for (uint32_t i = 0; i < fades; i++) {
            const uint32_t f = h + 8 * i, at = nj_h(ls, f + 4), by = nj_b(ls, f + 3);
            if (nj_b(ls, f + 2) != b || at + 32 > TR_BLOCK / 32) continue;
            int gone = 1;
            for (uint32_t k = 0; k < 32; k++) { uint8_t* a = v + 32 * (at + k) + 28; if (by > *a) *a = 0; else { *a = (uint8_t)(*a - by); gone = 0; } }
            if (check) tr_gone[i] = (uint8_t)gone; else { ls[f + 6] = 0; ls[f + 7] = (uint8_t)gone; }
        }
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t e = h + 0x300 + 40 * i, at = nj_h(ls, e + 32);
            if (nj_h(ls, e + 34) != b || at >= TR_BLOCK / 32) continue;
            uint8_t* p = v + 32 * at; const uint8_t* q = at ? p - 32 : last;
            for (int k = 0; k < 32; k++) p[k] = nj_b(ls, e + k);
            if (!nj_h(ls, e + 36)) continue;
            const u128 d = spu_fs(nj_q(q, 0), nj_q(p, 0)), z = nj_splat(d._u32[2]), y = nj_splat(d._u32[1]), d2 = spu_fma(z, z, spu_fma(y, y, spu_fm(d, d)));
            const u128 r = spu_fi(d2, spu_frsqest(d2)), l = spu_fm(r, d2), len = spu_fma(spu_fnms(r, l, nj_splat(0x3F800001u)), spu_fm(l, nj_splat(0x3F000000u)), l);
            nj_sw(p, 12, spu_fma(len, scale, nj_splat(nj_w(q, 12)))._u32[0]);
        }
        memcpy(last, v + TR_BLOCK - 32, 32);
        if (!check) for (uint32_t o = 0; o < TR_BLOCK; o += 0x4000) {
            spu_wrch(ctx, MFC_LSA, nj_splat(TR_BUF + o)); spu_wrch(ctx, MFC_EAL, nj_splat(dst + b * TR_BLOCK + o)); spu_wrch(ctx, MFC_Size, nj_splat(0x4000));
            spu_wrch(ctx, MFC_TagID, nj_splat(0)); spu_wrch(ctx, MFC_Cmd, nj_splat(0x20));
        }
    }
    return 1;
}
int spu_trail_run(spu_context* ctx, int mode, void (SPU_FN *lifted)(spu_context*)) {
    static SPU_THREAD_LOCAL unsigned turn; static SPU_THREAD_LOCAL uint8_t* want;
    const uint64_t t0 = __rdtsc();
    if (t_in) return 0;
    if (mode == 1 || (mode == 3 && (++turn & 1))) { if (!trail_job(ctx, 0)) return 0; if (mode == 3) spu_nat_time(&g_nat_trail, 1, 1, __rdtsc() - t0); return 1; }
    const uint32_t em = ctx->event_mask, h = nj_w(ctx->ls, ctx->gpr[3]._u32[0]), dst = nj_w(ctx->ls, h + 0x1704);
    if (mode == 2 && ((!want && !(want = (uint8_t*)malloc(12 * TR_BLOCK))) || !trail_job(ctx, want))) { spu_nat_note(&g_nat_trail, 0, __LINE__, 1); return 0; }
    ctx->event_mask = 0; run_lifted(ctx, lifted); ctx->event_mask = em;
    if (mode == 3) { spu_nat_time(&g_nat_trail, 0, 1, __rdtsc() - t0); return 1; }
    /* Lifted job code is built with SPU_FP_NATIVE: where two points are the same its length is an x86 NaN; the SPU's is 0. */
    uint32_t bad = 0, first = 0; for (uint32_t i = 0; i < 12 * TR_BLOCK; i += 4) if (memcmp(want + i, vm_base + dst + i, 4) && ((i & 31) != 12 || (~nj_w(vm_base + dst + i, 0) & 0x7F800000u)) && !bad++) first = i;
    for (uint32_t i = 0; i < nj_w(ctx->ls, h + 0x1708); i++) if (nj_h(ctx->ls, h + 8 * i + 6) != tr_gone[i] && !bad++) first = i;
    static volatile long shown;
    if (bad && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 20) fprintf(stderr, "[njob] TRAIL: %u words differ, first at %X lifted %08X native %08X\n", bad, first, nj_w(vm_base + dst + (first & ~3u), 0), nj_w(want + first, 0));
    spu_nat_note(&g_nat_trail, bad != 0, 0, 1);
    return 1;
}
