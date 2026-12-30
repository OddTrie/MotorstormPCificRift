/* spu_nwrap.h's body; included by spu_njob.c only
 *
 * An interrupt taken inside a service can come back with this C frame gone: the runtime
 * then resumes the lifted wrapper at the service's return address. So before every call
 * the registers and stack hold what the lifted code keeps there (its r80-r87 and saves). */
enum { SVC_BUFFER = 52, SVC_BEGIN = 60, SVC_END = 64, SVC_NEXT = 68, SVC_RELEASE = 72 };

static void nw_call(spu_context* ctx, uint32_t fn, uint32_t link) {
    ctx->pc = fn; ctx->gpr[0] = spu_link(link);
    const int32_t image = (int32_t)ctx->image_id;
    ctx->host_depth++; spu_indirect_branch(ctx); spu_drain_call(ctx, link); ctx->host_depth--;
    spu_img_restore(ctx, image);
}

/* Call a job-manager service with interrupts off, as the wrapper does */
static u128 nw_service(spu_context* ctx, const spu_nwrap_mod* m, uint32_t service, uint32_t link, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    const uint32_t table = nj_w(ctx->ls, m->ctx);
    ctx->int_enable = 0;
    ctx->gpr[3] = nj_splat(a); ctx->gpr[4] = nj_splat(b); ctx->gpr[5] = nj_splat(c); ctx->gpr[6] = nj_splat(d);
    nw_call(ctx, nj_w(ctx->ls, table + service), m->base + link);
    ctx->int_enable = 1;
    return ctx->gpr[3];
}

static void nw_dma(spu_context* ctx, uint32_t cmd, uint32_t at, uint32_t ea, uint32_t size, uint32_t tag) {
    ctx->int_enable = 0;
    spu_wrch(ctx, MFC_LSA, nj_splat(at)); spu_wrch(ctx, MFC_EAL, nj_splat(ea)); spu_wrch(ctx, MFC_Size, nj_splat(size));
    spu_wrch(ctx, MFC_TagID, nj_splat(tag)); spu_wrch(ctx, MFC_Cmd, nj_splat(cmd));
    ctx->int_enable = 1;
}
static void nw_wait(spu_context* ctx, uint32_t tag) {
    ctx->int_enable = 0;
    spu_wrch(ctx, MFC_WrTagMask, nj_splat(1u << (tag & 31))); spu_wrch(ctx, MFC_WrTagUpdate, nj_splat(1)); spu_rdch(ctx, MFC_RdTagStat);
    ctx->int_enable = 1;
}
/* any length: 16 KB at a time */
static void nw_dma_all(spu_context* ctx, uint32_t cmd, uint32_t at, uint32_t ea, uint32_t size, uint32_t tag) {
    for (; size >= 0x4000; size -= 0x4000, at += 0x4000, ea += 0x4000) nw_dma(ctx, cmd, at, ea, 0x4000, tag);
    if (size) nw_dma(ctx, cmd, at, ea, (size + 15) & 0xFFF0u, tag);
}

static void nw_raw(spu_context* ctx, const spu_nwrap_mod* m, void (SPU_FN *job)(spu_context*)) {
    uint8_t* const ls = ctx->ls; u128* const g = ctx->gpr;
    const u128 sp = g[1], r88 = g[88]; const uint32_t s = sp._u32[0], fr = s - 608, tab = (fr + 159) & ~127u;
    const uint32_t params = nj_w(ls, nj_w(ls, m->ctx) + 32), ea = nj_w(ls, params), stat = nj_w(ls, params + 4);
    nj_sq(ls, s + 16, g[0]); for (int i = 0; i < 9; i++) nj_sq(ls, s - 16 * (i + 1), g[80 + i]);
    nj_sq(ls, fr, sp); g[1] = spu_ai(sp, -608);
    nj_sq(ls, fr + 0x1B0, nj_q(ls, params)); nj_sq(ls, fr + 0x1C0, nj_q(ls, params + 16));
#define SVC(service, link, a) nw_service(ctx, m, service, link, a, g[4]._u32[0], g[5]._u32[0], g[6]._u32[0])
    g[81] = nj_splat(tab); g[80] = nj_splat(SVC_BEGIN);
    g[83] = SVC(SVC_BEGIN, 0x78, g[3]._u32[0]);
    g[88] = SVC(SVC_BEGIN, 0xA0, g[3]._u32[0]);
    g[87] = nj_splat(1); nj_sq(ls, m->ctx + 16, g[87]);
    SVC(SVC_NEXT, 0xD8, g[3]._u32[0]);
    const uint32_t tag = g[83]._u32[0], tag2 = g[88]._u32[0];
    nj_sw(ls, tab, tag); nj_sw(ls, tab + 4, tag2); nj_sw(ls, tab + 8, m->pack);
    nj_sq(ls, tab + 0x90, nj_splat(0)); nj_sw(ls, tab + 0xA0, 16);
    if (stat) nj_sw(ls, fr + 0x1A0, ~spu_rdch(ctx, SPU_RdDec)._u32[0]);
    nw_dma(ctx, 0x40, tab + 128, ea, 16, tag); nw_wait(ctx, tag);
    g[82] = nj_splat(stat); g[84] = nj_splat(1); g[85] = spu_cwd(g[1], 4); g[86] = nj_splat(16); g[80] = nj_splat(0xFFFF);
    spu_wrch(ctx, 69, nj_splat((m->pack & 255) | 0x1000));
    g[3] = nj_splat(tab); g[0] = spu_link(m->base + 0x1D8);
    const int32_t image = (int32_t)ctx->image_id;
    ctx->host_depth++; job(ctx); spu_drain_call(ctx, m->base + 0x1D8); ctx->host_depth--;
    spu_img_restore(ctx, image);
    spu_wrch(ctx, 69, nj_splat((nj_w(ls, tab + 8) & 255) | 0x1F00));
    if (stat) {
        nj_sw(ls, fr + 0x1A4, ~spu_rdch(ctx, SPU_RdDec)._u32[0]);
        nw_dma(ctx, 0x20, fr + 0x1A0, stat, 16, nj_w(ls, tab + 4)); nw_wait(ctx, nj_w(ls, tab + 4));
    }
    SVC(SVC_END, 0x284, tag2); SVC(SVC_END, 0x2A8, tag);
#undef SVC
    g[1] = sp; g[88] = r88;
}

int spu_nwrap_run(spu_context* ctx, const spu_nwrap_mod* m, void (SPU_FN *job)(spu_context*)) {
    uint8_t* const ls = ctx->ls;
    const uint32_t entry = m->entry ? m->entry - m->base : 0x6D0;
    if (ctx->gpr[4]._u32[0]) return 0;                  /* asks the start code for something else: never seen */

    const uint32_t t_start = spu_rdch(ctx, SPU_RdDec)._u32[0];
    const u128 sp = ctx->gpr[1]; u128 keep[8]; memcpy(keep, &ctx->gpr[80], sizeof keep);
    const u128 keep126 = ctx->gpr[126];
#define SAVE(at, reg) nj_sq(ls, (at), ctx->gpr[reg])
#define KEEP(reg, v) (ctx->gpr[reg] = (v))
    const uint32_t s0 = sp._u32[0], s1 = s0 - 96;
    SAVE(s0 + 16, 0); SAVE(s0 - 16, 80); SAVE(s0 - 32, 81); SAVE(s0 - 48, 82); SAVE(s0 - 64, 126);
    nj_sq(ls, m->ctx, ctx->gpr[3]); nj_sq(ls, m->ctx + 16, nj_splat(0));
    memset(ls + m->bss, 0, m->bss_end - m->bss);

    /* constructors, last to first; the compiler's own one (init) only clears a word again */
    ctx->gpr[1] = spu_ai(sp, -96); nj_sq(ls, s1, sp);
    KEEP(81, nj_splat(0)); KEEP(82, nj_splat(t_start)); KEEP(126, nj_splat(0));
    if (m->len) memcpy(ls + m->to, ls + m->from, m->len);
    if (!(m->kind & NW_NOCTORS)) for (uint32_t p = m->ctors, fn; (fn = nj_w(ls, p)) != 0xFFFFFFFFu; p -= 4) if (fn != m->init) { KEEP(80, nj_splat(p - 4)); nw_call(ctx, fn, m->base + entry + 0x114); }

    /* stack frame: the manager's functions run below it */
    const uint32_t t_main = spu_rdch(ctx, SPU_RdDec)._u32[0];
    KEEP(82, nj_splat(t_start - t_main)); KEEP(0, spu_link(m->base + entry + 0xAC));
    if (m->kind & NW_RAW) { nw_raw(ctx, m, job); goto finish; }
    {
    const int rt = m->kind & NW_SWAP ? 81 : 82, rh = 163 - rt;
    SAVE(s1 + 16, 0); for (int i = 0; i < 8; i++) SAVE(s1 - 16 * (i + 1), 80 + i);
    ctx->gpr[1] = spu_ai(ctx->gpr[1], -448);
    const uint32_t frame = ctx->gpr[1]._u32[0], tab = (frame + 159) & ~127u;
    nj_sq(ls, frame, nj_splat(s1));
    KEEP(rt, nj_splat(tab)); KEEP(83, nj_splat(1)); KEEP(80, spu_cwd(ctx->gpr[1], 0)); KEEP(84, spu_chd(ctx->gpr[1], 6)); KEEP(85, spu_cwd(ctx->gpr[1], 12)); KEEP(87, spu_chd(ctx->gpr[1], 4));
    memset(ls + ((tab + 96) & 0x3FFF0u), 0, 20); nj_sw(ls, tab + 108, 1);
    const uint32_t params = nj_w(ls, nj_w(ls, m->ctx) + 32);
    nj_sq(ls, frame + 288, nj_q(ls, params)); nj_sq(ls, frame + 304, nj_q(ls, params + 16));

    const u128 tag = nw_service(ctx, m, SVC_BEGIN, 0xD8, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0]);
    KEEP(86, tag);
    nj_sw(ls, m->tag, tag._u32[0]); nj_sw(ls, m->tag + 4, tag._u32[0] & 32 ? 0 : 1u << (tag._u32[0] & 31));

    const uint32_t head = (nw_service(ctx, m, SVC_BUFFER, 0x130, 0, 1, 0, 0)._u32[1] >> 16) << 2;
    KEEP(rh, nj_splat(head)); KEEP(80, nj_splat(0xFFFF));
    const uint32_t early = nj_b(ls, head + 113) & 4;
    if (!early) { nj_sq(ls, m->ctx + 16, nj_splat(1)); nw_service(ctx, m, SVC_NEXT, 0x6B8 + m->next, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0]); }
    nj_sh(ls, tab + 102, nj_h(ls, head + 102)); nj_sh(ls, tab + 100, nj_h(ls, head + 100)); nj_sw(ls, tab + 108, nj_w(ls, head + 108));

    KEEP(85, nj_splat(0xFFFF)); KEEP(84, nj_q(ls, m->pack));
#define COUNT() ((int32_t)nj_w(ls, head + 96))
    if (COUNT()) for (int32_t i = 0; ; ) {
        const uint32_t in = head + 8 * i, to = tab + 8 * i;
        KEEP(83, nj_splat((uint32_t)i)); KEEP(80, nj_splat(8u * i));
        const u128 buf = nw_service(ctx, m, SVC_BUFFER, 0x208, 0, i + 2, 0, 1);
        const uint32_t at = (buf._u32[1] >> 16) << 2, desc = nj_w(ls, in + 4);
        const uint32_t size = desc >> 8;
        if (desc & 2) nj_sq(ls, at + ((size + 15) & ~15u) + 128, buf);
        const uint32_t desc2 = nj_w(ls, in + 4);
        nj_sw(ls, to, at);
        /* the size goes in with the module's own byte pattern, then the flags on top */
        nj_sw(ls, to + 4, spu_shufb(nj_splat(size), nj_splat(nj_w(ls, to + 4)), nj_q(ls, m->pack))._u32[0]);
        ls[(to + 7) & 0x3FFFFu] = (uint8_t)desc2;
        i++;
        if ((int32_t)nj_w(ls, tab + 96) <= i) nj_sw(ls, tab + 96, (uint32_t)i);
        if (COUNT() <= i) break;
    }

    {
        ctx->gpr[3] = nj_splat(tab); ctx->gpr[0] = spu_link(m->base + 0x2F0);
        const int32_t image = (int32_t)ctx->image_id;
        ctx->host_depth++; job(ctx); spu_drain_call(ctx, m->base + 0x2F0); ctx->host_depth--;
        spu_img_restore(ctx, image);
    }

    if (COUNT()) {
        /* list transfers of the outputs: at most 16 KB an element, built behind the data */
        for (int32_t i = 0; ; ) {
            const uint32_t in = head + 8 * i, to = tab + 8 * i;
            if (nj_b(ls, to + 7) & 2) {
                uint32_t ea = nj_w(ls, in), left = nj_w(ls, in + 4) >> 8, n = 0;
                const uint32_t list = nj_w(ls, to) + ((left + 15) & ~15u);
                while (left) {
                    const uint32_t part = left > 0x4000 ? 0x4000 : left;
                    nj_sw(ls, list + 8 * n + 4, ea); nj_sw(ls, list + 8 * n, part);
                    ea += 0x4000; left -= part; n++;
                }
                nj_sw(ls, list + 144, n);
                if (n & 1) { nj_sw(ls, list + 8 * n + 4, 0); nj_sw(ls, list + 8 * n, 0); }
            }
            if (COUNT() <= ++i) break;
        }
        if (COUNT()) for (int32_t i = 0; ; ) {
            if (nj_b(ls, tab + 8 * i + 7) & 2) {
                const uint32_t size = nj_w(ls, head + 8 * i + 4) >> 8;
                const uint32_t at = nj_w(ls, tab + 8 * i), list = at + ((size + 15) & ~15u);
                ctx->int_enable = 0;
                spu_wrch(ctx, MFC_LSA, nj_splat(at)); spu_wrch(ctx, MFC_EAL, nj_splat(list));
                spu_wrch(ctx, MFC_Size, nj_splat(nj_w(ls, list + 144) << 3));
                spu_wrch(ctx, MFC_TagID, nj_splat(nj_w(ls, list + 128) & 0xFFFF)); spu_wrch(ctx, MFC_Cmd, nj_splat(0x24));
                ctx->int_enable = 1;
            }
            if (COUNT() <= ++i) break;
        }
    }
    if (nj_b(ls, head + 113) & 4) { nj_sq(ls, m->ctx + 16, nj_splat(1)); nw_service(ctx, m, SVC_NEXT, 0x658 + m->next, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0]); }
    if (COUNT()) for (int32_t i = 0; ; ) {
        if (!(nj_b(ls, tab + 8 * i + 7) & 2)) {
            KEEP(rt, nj_splat((uint32_t)i)); KEEP(80, nj_splat(tab + 8 * i + 7));
            nw_service(ctx, m, SVC_RELEASE, 0x570 + m->end, 0, i + 2, 0, 0);
        }
        if (COUNT() <= ++i) break;
    }
#undef COUNT
    nw_service(ctx, m, SVC_END, 0x5B4 + m->end, tag._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0], ctx->gpr[6]._u32[0]);
    nw_service(ctx, m, SVC_RELEASE, 0x5E8 + m->end, 0, 1, 0, 0);

    }
finish:
    memcpy(&ctx->gpr[80], keep, sizeof keep);
    ctx->gpr[1] = spu_ai(sp, -96);
    const uint32_t t_done = spu_rdch(ctx, SPU_RdDec)._u32[0];
    for (uint32_t p = m->dtors, fn; (fn = nj_w(ls, p)) != 0; p += 4) if (fn != m->fini) {
        KEEP(80, nj_splat(p)); KEEP(81, nj_splat(t_done)); KEEP(82, nj_splat(t_start - t_main)); nw_call(ctx, fn, m->base + entry + 0x130);
    }
    ctx->gpr[3] = nj_splat(t_start - t_main + (t_done - spu_rdch(ctx, SPU_RdDec)._u32[0]));
    ctx->gpr[1] = sp; ctx->gpr[0] = nj_q(ls, s0 + 16); ctx->gpr[126] = keep126;
    ctx->gpr[80] = keep[0]; ctx->gpr[81] = keep[1]; ctx->gpr[82] = keep[2];
#undef KEEP
#undef SAVE
    __atomic_fetch_add(&g_nat_wrap.calls, 1, __ATOMIC_RELAXED);
    return 1;
}

#include "spu_nj_bones.h"
#include "spu_bsort.h"
extern spu_nat g_nat_bsort;
/* the draw list of jobmod_d275..: sorted unless it has one entry */
void SPU_FN nj_sort_part(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t t = ctx->gpr[3]._u32[0], n = nj_w(ls, t + 0x6C);
    nj_sq(ls, 0x4A60, nj_q(ls, t));
    if (n > 1) spu_bsort_calc(ls + (nj_w(ls, t) & 0x3FFF0u), n);
    SPU_RET(ctx);
}
/* a buffer the job manager set up: r3 of the service holds two halfwords, places in units of 4 bytes */
static u128 bn_buffer(spu_context* ctx, uint32_t table, uint32_t link, uint32_t which, uint32_t d) {
    const spu_nwrap_mod m = { .ctx = table };
    return nw_service(ctx, &m, SVC_BUFFER, link, 0, which, 0, d);
}
int nj_pose_main(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; u128* const g = ctx->gpr;
    const u128 r80 = g[80], r81 = g[81], sp = g[1], r0 = g[0]; const uint32_t t = g[3]._u32[0], s = sp._u32[0], count = nj_w(ls, t + 0x80), tag = nj_w(ls, t), a = t + 0x90;
    nj_sq(ls, s - 32, r81); nj_sq(ls, s - 16, r80); nj_sq(ls, s + 16, r0); nj_sq(ls, s - 64, sp); g[1] = spu_ai(sp, -64);
    g[80] = nj_splat(t); g[81] = nj_splat(count);
    const uint32_t room = bn_buffer(ctx, 0x4D20, 0x4A68, 1, 0)._u32[1], base = (room >> 16) * 4;
    nj_sw(ls, a, (room & 0xFFFF) * 4); nj_sw(ls, a + 4, 0); nj_sw(ls, a + 8, base); nj_sw(ls, a + 12, base); nj_sw(ls, a + 16, 127);
    const uint32_t list = (bn_buffer(ctx, 0x4D20, 0x43E8, 2, 0)._u32[1] >> 16) * 4;
#define UP(x) (((x) + 127) & ~127u)
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t e = list + 16 * i, ea = nj_w(ls, e), n = nj_w(ls, e + 12), bytes = 64 * n, low = ea & 15;
        const uint32_t par = UP(bytes), size = (low + 4 * n + 15) & ~15u, out = UP(par + size), root = UP(out + bytes), at = UP(root + 4 * n);
        nw_dma(ctx, 0x40, base + par, ea - low, size, tag);
        nw_dma_all(ctx, 0x40, base, nj_w(ls, e + 4), bytes, tag); nw_wait(ctx, tag);
        g[15] = nj_splat(base + par + low); g[23] = nj_splat(base + root); g[28] = nj_splat(n); g[33] = nj_splat(base + out); g[35] = nj_splat(base); g[36] = nj_splat(base + at);
        nj_pose(ls, g);
        nw_dma_all(ctx, 0x20, base + out, nj_w(ls, e + 8), bytes, nj_w(ls, t + 4)); nw_wait(ctx, nj_w(ls, t + 4));
    }
#undef UP
    g[1] = sp; g[0] = r0; g[80] = r80; g[81] = r81;
    __atomic_fetch_add(&g_nat_pose.calls, 1, __ATOMIC_RELAXED);
    return 1;
}
int nj_aim_main(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; u128* const g = ctx->gpr;
    const u128 sp = g[1], r0 = g[0]; u128 keep[6]; memcpy(keep, &g[80], sizeof keep); const uint32_t t = g[3]._u32[0], s = sp._u32[0];
    for (int i = 0; i < 6; i++) nj_sq(ls, s - 16 * (i + 1), keep[i]);
    nj_sq(ls, s + 16, r0); nj_sq(ls, s - 128, sp); g[1] = spu_ai(sp, -128);
    g[84] = nj_splat(t); g[81] = nj_splat(52);
    const u128 b = bn_buffer(ctx, 0x5420, 0x4DB0, 1, 1); const uint32_t mats = (b._u32[1] >> 16) * 4, tag = b._u32[0] & 0xFFFF;
    g[80] = nj_splat(0xFFFF); g[85] = nj_splat(tag); g[83] = nj_splat(mats);
    const uint32_t par = (bn_buffer(ctx, 0x5420, 0x4E00, 2, 0)._u32[1] >> 16) * 4 + nj_w(ls, t + 0x8C); g[82] = nj_splat(par);
    const uint32_t c = (bn_buffer(ctx, 0x5420, 0x4E60, 3, 0)._u32[1] >> 16) * 4, n = nj_w(ls, t + 0x84);
    g[80] = nj_splat(c); g[20] = nj_splat(n); nj_aim_ok(ls, g);
    for (uint32_t i = 0; i < n; i++) if (nj_b(ls, c + 0x100 * i + 0xFD)) { u128 r[3] = { nj_splat(c + 0x100 * i), nj_splat(mats), nj_splat(par) }; nj_aim(ls, r); }
    nw_dma_all(ctx, 0x20, mats, nj_w(ls, t + 0x88), nj_w(ls, t + 0x80) * 64, tag);
    memcpy(&g[80], keep, sizeof keep); g[1] = sp; g[0] = r0;
    __atomic_fetch_add(&g_nat_aim.calls, 1, __ATOMIC_RELAXED);
    return 1;
}
