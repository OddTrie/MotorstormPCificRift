/* The collision task from the outside in: 07100 sets up its memory, 06F70 gets jobs until all is done, 054A8 does one
 * (a list of pairs, spu_nj_hk_pairs.h) and says what came of it. Included by spu_nj_hk_impl.h after spu_nj_hk_jobs.h. */
#define CLOCK_ON() (HW(HW(0x27830) + 48) > HW(HW(0x27830) + 16))

/* 054A8: job r6 { +0 kind, +C the step in main memory, +10 which, +14 how many, +16/+18 where the list is, .. } for world r3 */
int hk_pair_job(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t C = HR(3), q = HR(4), w = HR(5), J = HR(6), clock = HW(0x27830);
    if (nj_h(ls, J) != 13 || CLOCK_ON() || (int32_t)(HW(clock + 16) - HW(clock)) > 512) return 0;
    u128 keep[48]; memcpy(keep, &ctx->gpr[80], sizeof keep); const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 1680); const uint32_t sp = HR(1);
    const uint32_t base = HW(0x27800), count = nj_h(ls, J + 20), from = HW(J + 24) + 4 * nj_h(ls, J + 16) * nj_h(ls, J + 22), list = sp + 80 + (from & 15);
    hk_dma(ctx, sp + 80, from & ~15u, ((4 * count + 15) & ~15u) + 16, 0x40); hk_fence(ctx, 1);
    HS1(0x27800, base + 22912); HSW(base + 192, 0x25B48); HSH(base + 198, 1); ctx->gpr[3] = F(base + 336); hk_queue_new(ctx);
    for (uint32_t i = 208; i <= 256; i += 16) HSQ(base + i, F(0)); HSQ(base + 272, F(0)); HSQ(base + 320, F(0));
    HSQ(base + 3744, F(0x7F7FFFED)); HSW(base + 3792, 0); HSW(base + 3796, 0); HS1(base + 624, base + 192);
    HSQ(base, F(1)); HSQ(base + 16, F(256)); HSQ(base + 48, F(2)); HSQ(base + 32, F(64)); uint32_t at = HW(0x27800); HS1(0x27800, at + 2176); ctx->gpr[3] = F(base); ctx->gpr[4] = F(at); hk_cache_init(ctx);
    HSQ(base + 112, F(256)); HSQ(base + 96, F(1)); HSQ(base + 144, F(4)); HSQ(base + 128, F(192)); at = HW(0x27800); HS1(0x27800, at + 4608); HSW(base + 22784, at); ctx->gpr[3] = F(base + 96); ctx->gpr[4] = F((at + 255) & ~255u); hk_cache_init(ctx);
    static const uint16_t slot[5][2] = { { 3968, 0 }, { 5504, 0 }, { 7040, 11648 }, { 8576, 15360 }, { 10112, 19072 } };       /* five pairs on their way, three with a list */
    for (uint32_t i = 0; i < 5; i++) { const uint32_t s = base + slot[i][0]; HSQ(s + 0x500, F(2 + i)); if (slot[i][1]) HS1(s + 0x510, base + slot[i][1]); else HSQ(s + 0x510, F(0)); }
    HS1(0x27400, base + 96); for (uint32_t i = 0; i < 4; i++) HSQ(C + 0x90 + 16 * i, HQ(J + 0x20 + 16 * i));
    uint32_t n = 0; for (uint32_t i = 0; i < count; i++) for (uint32_t p = HW(list + 4 * i), end = p + (i + 1 == count ? nj_h(ls, J + 0x64) : 512); end > p; p += 128) HSW(base + 0xF10 + 4 * n++, p);
    const uint32_t regs[][2] = { { 85, base }, { 95, C }, { 113, HW(w + 32) }, { 94, n }, { 103, n + 4 }, { 112, 0 }, { 90, base + 3968 }, { 89, base + 5504 }, { 86, base + 7040 }, { 83, base + 8576 }, { 2, base + 10112 } };
    for (unsigned i = 0; i < sizeof regs / sizeof regs[0]; i++) ctx->gpr[regs[i][0]] = F(regs[i][1]);
    if (!hk_pairs(ctx)) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) == 1) fprintf(stderr, "[njob] a list of pairs was not done: base %X, %u pairs\n", base, n); }
    /* what the job found, for the main processor */
    const uint32_t O = base + 11648, bytes = HW(base + 340); spu_wrch(ctx, MFC_WrTagMask, F(0x7C));
    HSQ(0x27400, F(0)); HSQ(0x27800, HQ(base + 64)); for (uint32_t i = 0; i < 4; i++) HSW(O + 4 * i, HW(base + 208 + 16 * i));
    HSW(O + 16, 16); HSW(O + 20, 0); HSW(O + 24, bytes);
    if (bytes) { const uint32_t s = base + 336 + HW(base + 336); for (uint32_t i = 0; i < bytes >> 4; i++) HSQ(O + 32 + 16 * i, HQ(s + 16 * i)); HSW(O + 20, bytes); }
    const uint32_t to = hk_word_at(ctx, HW(J + 12) + 12 + 4 * nj_h(ls, J + 16)); hk_dma(ctx, O, to & ~15u, bytes + 32, 0x20); hk_wait14(ctx); HS1(0x27800, base);
    const int did = hk_job_next_(ctx, q, 4, J, J, 0); memcpy(&ctx->gpr[80], keep, sizeof keep); ctx->gpr[1] = was; ctx->gpr[0] = lr; return did;
}
/* 06F70: jobs of queue r3, one after the other */
int hk_jobs_all(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t q = HR(3), a = HR(4), dont_wait = HR(5); const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 992); const uint32_t sp = HR(1), J = (sp + 159) & ~127u, C = sp + 288;
    HSW(q + 92, 0x8510); HSW(q + 96, 0x8970); HSW(q + 100, 0); mx_call(ctx, 0x12480, 0x7000, q, 4, J, dont_wait, 0); uint32_t end = HR(3);
    if (!end) {
        hk_dma(ctx, C + 256, HW(a + 16) & ~15u, 368, 0x40); hk_dma(ctx, C, HW(a) & ~15u, 256, 0x40); hk_wait14(ctx);
        ctx->gpr[3] = HQ(a + 64); ctx->gpr[4] = HQ(C); ctx->gpr[5] = F(0x26770); hk_set_up(ctx); HSQ(C, F(0x26770)); end = 1;
        for (;;) { const uint32_t kind = nj_h(ls, J); if (kind == 13 || kind == 15) { mx_call(ctx, 0x54A8, 0x70F4, C, q, a, J, 0); end = HR(3); } if (end) break; }
    }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, end);
}
/* 11158 .. 11290: the task's notes for a profiler: nobody asks for them in this game */
int hk_notes_begin(spu_context* ctx) { return HR(3) == 0; }
int hk_notes_flush(spu_context* ctx) { const uint8_t* ls = ctx->ls; return HW(HA(0x29900)) == 0; }                /* 11148, 11280 */
int hk_notes_buffer(spu_context* ctx) { const uint8_t* ls = ctx->ls; return HW(HA(0x29900)) == 0 && hk_give(ctx, HA(0x27880)); }   /* 110F8 */
int hk_notes_end(spu_context* ctx) { return HR(3) == 0; }
int hk_notes_reset(spu_context* ctx) { uint8_t* const ls = ctx->ls; HSQ(HA(0x29900), F(0)); HSQ(HA(0x29910), F(0)); HSQ(HA(0x29920), F(29)); HSQ(HA(0x29930), F(30)); return 1; }           /* 11270 */
/* 07100: r3 { head of the queue, .. }, r4 the memory it may use, r5 how much */
int hk_task_run(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t a = HR(3), mem = HR(4), size = HR(5), head = HW(a), more = HW(a + 4); if (HW(a + 8)) return 0;
    const u128 lr = ctx->gpr[0], was = hk_frame(ctx, 256); const uint32_t sp = HR(1), cache = sp + 48; HS1(0x27820, sp + 32); HSW(sp + 32, 0);
    HSQ(0x27800, F(mem)); HSQ(0x27810, F(mem + size)); hk_dma(ctx, 0x26F00, head & ~15u, 80, 0x40); hk_dma(ctx, 0x26F80, more & ~15u, 128, 0x40); hk_wait14(ctx);
    HSQ(cache, F(1)); HSQ(cache + 16, F(512)); HSQ(cache + 32, F(192)); HSQ(cache + 48, F(4)); HSQ(0x27800, F(mem + 8960)); ctx->gpr[3] = F(cache); ctx->gpr[4] = F((mem + 511) & ~511u); hk_cache_init(ctx); HS1(0x29A00, cache);
    mx_call(ctx, 0x6F70, 0x7240, 0x26F80, 0x26F00, 0, 0, 0); uint32_t end = HR(3); HSQ(0x27800, F(mem));
    if (end == 2) end = 0; else { hk_sem_up(ctx, HW(0x26FF0), 1); end = 2; }
    ctx->gpr[1] = was; ctx->gpr[0] = lr; return hk_give(ctx, end);
}
/* 031B8: what is asked about contacts and pairs on the way */
int hk_task_asks(spu_context* ctx) {
    static const uint16_t fn[6] = { 0x4E98, 0x4418, 0x4160, 0x3718, 0x3CB8, 0x31F8 };
    uint8_t* const ls = ctx->ls; for (uint32_t i = 0; i < 6; i++) HSQ(0x26700 + 16 * i, F(fn[i])); return 1;
}
/* these last as long as the task: the lifted code runs them while comparing, and what they call is compared */
static int hk_outer(spu_nctx_fn fn) { return fn == hk_jobs_all || fn == hk_task_run || fn == hs_jobs_all || fn == hs_task_run || fn == hq_jobs_all || fn == hq_task_run || fn == hq_pairs_job || fn == hq_job_done || fn == an_jobs_all || fn == an_task_run || fn == mj_job; }
#undef CLOCK_ON
