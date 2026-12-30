/* The four physics tasks from their first instruction: the stack, the constants their constructors make, the work, and the next
 * task of the same kind. Included by spu_nj_hk_impl.h after spu_nj_hk_pose.h and spu_nj_spurs.h. */
/* 17A10, 12BA8: a new task in taskset ts: a program in main memory, two quadwords it starts with; its number to `id` */
static uint32_t sk_new_task(spu_context* ctx, uint32_t ts, uint32_t id, uint32_t elf, u128 arg) {
    uint8_t* const ls = ctx->ls; const uint32_t L = 0x80; if (!ts || !id || !elf) return 0x80410911u; if (elf & 15 || ts & 127) return 0x80410910u;
    hk_dma(ctx, L, elf, 128, 0x40); hk_fence(ctx, 0);
    if (HW(L) != 0x7F454C46u || nj_h(ls, L + 18) != 23 || HW(L + 24) < 0x3000) return 0x80410907u;
    for (uint32_t i = 0, at = HW(L + 28), n = nj_h(ls, L + 44), size = nj_h(ls, L + 42); i < n && at + 8 <= 127; i++, at += size) if (HW(L + at) == 1 && HW(L + at + 8) < 0x3000) return 0x80410907u;
    uint32_t n;
    do {                                                        /* +0 running, +10 ready, +20 to be ready, +30 there, +40 signalled, +50 waiting */
        hk_atomic(ctx, HL_GET, L, ts); n = 0; while (n < 128 && HW(L + 48 + 4 * (n >> 5)) >> (31 - (n & 31)) & 1) n++;
        if (n < 128) { const uint32_t w = 4 * (n >> 5), bit = 0x80000000u >> (n & 31); for (uint32_t k = 0; k < 6; k++) HSW(L + 16 * k + w, k == 3 ? HW(L + 48 + w) | bit : HW(L + 16 * k + w) & ~bit); }
    } while (hk_atomic(ctx, HL_PUT, L, ts));
    if (n == 128) return 0x80410901u;
    HSQ(L, arg); HSW(L + 16, 0); HSW(L + 20, elf); HSW(L + 24, 0); HSW(L + 28, 0); HSQ(L + 32, F(0)); const uint32_t tag = HW(0x1CC); hk_dma(ctx, L, ts + 128 + 48 * n, 48, 0x20); hk_fence(ctx, tag);
    do { hk_atomic(ctx, HL_GET, L, ts); const uint32_t w = L + 32 + 4 * (n >> 5); HSW(w, HW(w) | 0x80000000u >> (n & 31)); } while (hk_atomic(ctx, HL_PUT, L, ts));
    HSW(id, n); const uint32_t workload = HW(L + 116), spurs = HW(0x1C4);
    do { hk_atomic(ctx, HL_GET, 0x100, spurs); HSH(0x170, nj_h(ls, 0x170) | (workload < 16 ? 0x8000u >> workload : 0)); } while (hk_atomic(ctx, HL_PUT, 0x100, spurs));
    return 0;
}
int sk_new(spu_context* ctx) {
    const u128 none = ctx->gpr[6], keep = ctx->gpr[8]; if (none._u32[0] | none._u32[1] || keep._u32[0] | keep._u32[1] | keep._u32[2] | keep._u32[3]) return 0;
    const uint32_t ts = EA(3), id = HR(4), elf = EA(5); return hk_give(ctx, sk_new_task(ctx, ts, id, elf, ctx->gpr[9]));
}
/* what the constructors leave: the notes' state, a unit quaternion, copies of constants */
static void hm_made(spu_context* ctx) {
    static const struct { uint32_t six, notes, one, many, from[5], to[5]; } made[4] = {
        { 0x193D0, 0x1B580, 0x19470, 5, { 0x18C90, 0x18CA0, 0x18CB0, 0x18CC0, 0x18510 }, { 0x19430, 0x19440, 0x19450, 0x19460, 0x19480 } },
        { 0x27420, 0x29900, 0x277C0, 5, { 0x264E0, 0x264F0, 0x26500, 0x26510, 0x25CE0 }, { 0x27780, 0x27790, 0x277A0, 0x277B0, 0x277D0 } },
        { 0x25020, 0x27200, 0x250C0, 5, { 0x23E60, 0x23E70, 0x23E80, 0x23E90, 0x23BA0 }, { 0x25080, 0x25090, 0x250A0, 0x250B0, 0x250D0 } },
        { 0, 0x17800, 0x156D0, 4, { 0x154E0, 0x154F0, 0x15500, 0x14FA0 }, { 0x156A0, 0x156B0, 0x156C0, 0x156E0 } } };
    uint8_t* const ls = ctx->ls; const int k = (int)ctx->image_id - 5; const uint32_t six = made[k].six, notes = made[k].notes;
    if (six) for (uint32_t i = 0; i < 6; i++) HSQ(six + 16 * i, F(i % 3));
    HSQ(notes, F(0)); HSQ(notes + 16, F(0)); HSQ(notes + 32, F(29)); HSQ(notes + 48, F(30));
    for (uint32_t i = 0; i < 4; i++) HSW(made[k].one + 4 * i, i == 3 ? 0x3F800000 : 0);
    for (uint32_t i = 0; i < made[k].many; i++) HSQ(made[k].to[i], HQ(made[k].from[i]));
    if (k == 2) { static const uint32_t slot[6][2] = { { 0x27300, 8 }, { 0x27304, 10 }, { 0x27308, 0 }, { 0x2730C, 4 }, { 0x27310, 2 }, { 0x27314, 6 } }; for (int i = 0; i < 6; i++) HSW(slot[i][0], slot[i][1]); HSQ(0x27330, F(0)); }
    if (k == 3) { for (uint32_t i = 0; i < 4; i++) HSQ(0x17900 + 16 * i, HQ(0x15520 + 16 * i)); HSQ(0x17940, F(0)); }
}
int hk_main(spu_context* ctx) {
    static const uint32_t end[4] = { 0x2CF00, 0x3B280, 0x35780, 0x3D400 };
    uint8_t* const ls = ctx->ls; const u128 arg = ctx->gpr[3], more = ctx->gpr[4]; const int k = (int)ctx->image_id - 5; if ((unsigned)k > 3) return 0;
    HS1(0x3FFD0, 0x3FFF0); HSQ(0x3FFF0, F(0)); ctx->gpr[1] = F(0x3FFD0); ctx->gpr[1]._u32[1] = 0x3FFD0 - end[k]; ctx->gpr[0] = spu_link(0x30FC);
    hm_made(ctx);
    uint32_t elf = 0, id, at;
    if (k == 0) { hk_frame(ctx, 80); id = HR(1) + 32; at = HR(1) + 48; HSQ(at, arg); mx_call(ctx, 0x34B0, 0x3138, at, 0x1B800, 0x116A8, 0, 0); if (HR(3) == 1) elf = more._u32[1]; }
    else if (k == 1) {
        hk_frame(ctx, 1584); id = HR(1) + 32; at = HR(1) + 0x600; HSQ(at, arg); const uint32_t fpu = HR(1) + 48; mx_call(ctx, 0x10890, 0x3148, fpu, arg._u32[3], 16, 0, 0); hk_task_asks(ctx); HSQ(0x27410, F(0));
        mx_call(ctx, 0x7100, 0x3174, at, 0x29B80, 0x116A8, 0, 0); if (HR(3)) mx_call(ctx, 0x102C0, 0x3180, fpu, 0, 0, 0, 0); else elf = more._u32[0];
    } else if (k == 2) { hk_frame(ctx, 48); at = HR(1) + 32; HSQ(at, arg); HSQ(0x24020, F(0x3148)); mx_call(ctx, 0x3278, 0x3130, at, 0x27480, 0xE290, 0, 0); }
    else { hk_frame(ctx, 48); at = HR(1) + 32; HSQ(at, arg); mx_call(ctx, 0x7298, 0x3138, at, 0x17C00, 0x25800, 0, 0); }
    if (elf) sk_new_task(ctx, HW(HW(0x2FB8) + 188), id, elf, arg);      /* there is more to do: another one of these */
    sk_ask(ctx, 0); return 1;
}
