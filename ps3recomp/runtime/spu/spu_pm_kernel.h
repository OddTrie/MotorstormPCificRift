/* The job manager's control code (included by spu_pm.c): its main loop, interrupt handler, the
 * queue of jobs, starting and ending a job, and the calls a job makes. More local store:
 *
 *   0x0080 / 0x0100 lock lines: job queue / SPURS workload state     0x0C00 the loading job's commands
 *   0x0D00 the queue's commands (128 bytes of them)
 *   0x01C0 {SPURS address (64 bits), lane in the queue}   0x01D0 +12 workload number   0x01E0 {SPURS exit, SPURS poll}
 *   0x12A0 what the loading job waits for: +2 1 = its commands, 2 = its buffers, 3 = ready
 *   0x13F0 job queue address   0x1330 what a job gets: {lane}, {queue place}, {commands}, {functions}
 *   queue line: +8 current list, +12 version, +48 + 4 n the lists' addresses, +64 + 16 n {taken up to, next, per lane from}
 *
 * The console's handler saves and restores all registers around itself; here it is a C function, so an
 * interrupt costs a call (spu_take_interrupt). Tracing (0x0D80-0x0DE0), never on in this game, is left out. */
enum { LINE = 0x80, WLINE = 0x100, COMMANDS = 0xC00, QCMDS = 0xD00, SPURS_AT = 0x1C0, SPURS_ID = 0x1D0, SPURS_CALLS = 0x1E0, LANE = 0x1330, CODE = 0x1320, THREAD = 0x1400,
       JOB_CMD = 0x1420, JOB_AT = 0x1410, JOB_LIST = 0x1430, CMDS_AT = 0x14A0, CMDS_VER = 0x14B0, SYNC_WORD = 0x14C0, SYNC_AT = 0x14D0, SLOT_NEXT = 0x12C0, QUEUE = 0x13F0, POLL_AT = 0x1530, STAGE = 0x12B0 };
#define Q(a) nj_q(p->ls, (a))
#define SQ(a, v) nj_sq(p->ls, (a), (v))
#define H(a) nj_h(p->ls, (a))
#define SS(a, v) SQ(a, nj_splat(v))
NJ_I u128 quad(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { u128 r; r._u32[0] = a; r._u32[1] = b; r._u32[2] = c; r._u32[3] = d; return r; }
extern uint8_t* vm_base;

/* What the original's lock line operations saw and did, for the native code to run on the same */
SPU_THREAD_LOCAL int g_pm_rec;
static SPU_THREAD_LOCAL struct { int n, at, bad; struct { uint32_t ea, lsa, stat; uint8_t d[128]; } r[64]; } t_saw;
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel);
void spu_pm_saw(spu_context* ctx, uint32_t stat); void spu_pm_irq(spu_context* ctx); int spu_pm_takes(spu_context* ctx, uint32_t handler);
void spu_pm_saw(spu_context* ctx, uint32_t stat) {
    if (t_saw.n >= 64) { t_saw.bad = 1; return; }
    const int i = t_saw.n++; t_saw.r[i].ea = ctx->mfc_eal; t_saw.r[i].lsa = ctx->mfc_lsa; t_saw.r[i].stat = stat; memcpy(t_saw.r[i].d, ctx->ls + (ctx->mfc_lsa & 0x3FF80u), 128);
}
static void line_get(pm* p, uint32_t lsa, uint32_t ea, uint32_t hi) {
    spu_context* ctx = p->ctx;
    if (p->dry) {
        const int i = t_saw.at++; if (i >= t_saw.n || t_saw.r[i].ea != ea || t_saw.r[i].lsa != lsa || t_saw.r[i].stat != 4) { t_saw.bad = 1; return; }
        memcpy(p->ls + lsa, t_saw.r[i].d, 128); return;
    }
    spu_wrch(ctx, MFC_LSA, nj_splat(lsa)); spu_wrch(ctx, MFC_EAH, nj_splat(hi)); spu_wrch(ctx, MFC_EAL, nj_splat(ea)); spu_wrch(ctx, MFC_Cmd, nj_splat(0xD0)); (void)spu_rdch(ctx, MFC_RdAtomicStat);
}
static uint32_t line_put(pm* p, uint32_t lsa, uint32_t ea, uint32_t hi) {      /* not 0: somebody else changed the line */
    spu_context* ctx = p->ctx;
    if (p->dry) {
        const int i = t_saw.at++; if (t_saw.bad || i >= t_saw.n || t_saw.r[i].ea != ea || t_saw.r[i].lsa != lsa || t_saw.r[i].stat == 4 || memcmp(p->ls + lsa, t_saw.r[i].d, 128)) { t_saw.bad = 1; return 0; }
        return t_saw.r[i].stat;
    }
    spu_wrch(ctx, MFC_LSA, nj_splat(lsa)); spu_wrch(ctx, MFC_EAH, nj_splat(hi)); spu_wrch(ctx, MFC_EAL, nj_splat(ea)); spu_wrch(ctx, MFC_Cmd, nj_splat(0xB4)); return spu_rdch(ctx, MFC_RdAtomicStat)._u32[0];
}
static SPU_THREAD_LOCAL struct { int n, at; struct { uint32_t ea, size; uint8_t d[512]; } r[32]; } t_got;       /* and its fetches: the game adds to the queue meanwhile */
void spu_pm_got(uint32_t ea, uint32_t size); void spu_pm_got(uint32_t ea, uint32_t size) { if (t_got.n >= 32 || size > 512) { t_saw.bad = 1; return; } const int i = t_got.n++; t_got.r[i].ea = ea; t_got.r[i].size = size; memcpy(t_got.r[i].d, vm_base + ea, size); }
static void fetch(pm* p, uint32_t lsa, uint32_t ea, uint32_t size, uint32_t tag) {
    if (p->dry) { const int i = t_got.at++; if (i >= t_got.n || t_got.r[i].ea != ea || t_got.r[i].size != size) { t_saw.bad = 1; return; } memcpy(p->ls + lsa, t_got.r[i].d, size); return; } dma(p, lsa, ea, size, tag, 0x40); }

/* this workload's priority on SPU... byte `id` of the SPURS line becomes `v`; the old one */
static uint32_t workload_set(pm* p, uint32_t id, uint32_t v) {
    const uint32_t hi = W(SPURS_AT), lo = W(SPURS_AT + 4), at = WLINE + (id & 15); uint32_t was;
    do { line_get(p, WLINE, lo, hi); was = p->ls[at]; p->ls[at] = (uint8_t)v; } while (line_put(p, WLINE, lo, hi));
    return was;
}
static void workload_restore(pm* p, uint32_t id, uint32_t v) {                /* unless it was set meanwhile */
    const uint32_t hi = W(SPURS_AT), lo = W(SPURS_AT + 4), at = WLINE + (id & 15);
    do { line_get(p, WLINE, lo, hi); if (p->ls[at]) return; p->ls[at] = (uint8_t)v; } while (line_put(p, WLINE, lo, hi));
}
/* The next command of the job queue: 1 a job, 0 none now; list changes and what is through already are passed over */
static uint32_t queue_pop(pm* p) {
    const uint32_t queue = W(QUEUE), lane = W(LANE);
    for (;;) {
        line_get(p, LINE, queue, 0);
        const uint32_t list = W(LINE + 8), ver = W(LINE + 12), q = LINE + 0x40 + 16 * list, mine = q + ((4 + 2 * lane) & 15);
        const uint32_t upto = H(q), next = H(q + 2), from = H(mine), at = W(LINE + 0x30 + 4 * (list & 3)) + 8 * next, more = (next + 1) & 0xFFFF;
        const u128 place = quad(next, 0, 0, 0), lists = quad(list, ver, W(LINE), W(LINE + 4));
        if (ver != W(CMDS_VER + 12) || (at & ~127u) != W(CMDS_AT)) {
            p->ctx->pc = 0x25A4; const u128 line = Q(LINE);                  /* where the repeated-transfer watch expects this poll */
            fetch(p, QCMDS, at & ~127u, 128, 8); if (!p->dry) while (!tag_done(p, 256)) ;
            SS(CMDS_AT, at & ~127u); SQ(CMDS_VER, line);
        }
        const uint32_t c = QCMDS + (at & 127); u128 cmd = spu_rotqby(Q(c & ~15u), nj_splat(at & 15)); const uint32_t type = cmd._u32[0] & 0xFFFF, arg = cmd._u32[1];
        int none = !type;
        if (type > 4 || type == 2) if (W(SYNC_AT) != arg) {                   /* wait until the halfword there is 0 */
            SS(SYNC_AT, arg); fetch(p, SYNC_WORD, arg & ~15u, 16, 8); if (!p->dry) while (!tag_done(p, 256)) ;
            if (H(SYNC_WORD + (arg & 15))) { none = 1; cmd = nj_splat(0); }
        }
        if (none) { SS(CMDS_AT, 0); SS(SYNC_AT, 0); SQ(JOB_CMD, cmd); SQ(JOB_AT, place); SQ(JOB_LIST, lists); return 0; }
        if (type == 4) { SW(LINE + 12, ver - 1); SW(LINE + 8, arg); }         /* on to another list */
        nj_sh(p->ls, q, upto > more ? upto : more); nj_sh(p->ls, q + 2, more);
        if (type == 1) nj_sh(p->ls, mine, from < next ? from : next);
        if (line_put(p, LINE, queue, 0) & 1 || type != 1) continue;
        SS(SYNC_AT, 0); SQ(JOB_CMD, cmd); SQ(JOB_AT, place); SQ(JOB_LIST, lists);
        return 1;
    }
}
/* Take the next job and start loading it */
static void job_grab(pm* p) {
    uint32_t got = queue_pop(p);
    if (!got) {                                                               /* say there is nothing to do, look again in case some came just then */
        const uint32_t id = W(THREAD); SS(POLL_AT, 0); const uint32_t was = workload_set(p, id, 0); SS(0x14F0, was);
        if (!(got = queue_pop(p))) return;
        workload_restore(p, id, was);
    }
    const u128 cmd = Q(JOB_CMD); const uint32_t slot = W(SLOT_NEXT);
    SQ(LOAD_STATE, cmd); SS(LEFT, 32); SS(SLOT_LOAD, slot); SS(NEXT_ENTRY, 32 * slot); SS(SLOT_NEXT, slot + 1 > 2 ? 0 : slot + 1); SS(COUNTER, W(COUNTER) + 1);
    SQ(HEADER + 32 * slot, quad(W(JOB_LIST) | W(QUEUE), 0, W(JOB_AT), 0));
    fetch(p, COMMANDS, cmd._u32[1], cmd._u32[0] >> 16 & 511, 0); signal_tag(p, 0);
    memset(p->ls + SETS + 64 * slot, 0, 64); memset(p->ls + ENTRIES + 256 * slot, 0, 256); memset(p->ls + INDEX + 32 * slot, 255, 32);
}
/* One of a job's dependents: the halfword at `at` counts down; at 0 the workload after it is woken */
static void dependent(pm* p, uint32_t at) {
    const uint32_t ea = at & ~127u, l = LINE + (at & 127u); uint32_t n, id, v;
    do { line_get(p, LINE, ea, 0); n = H(l); id = p->ls[(l & ~15u) | ((l + 2) & 15)]; v = p->ls[(l & ~15u) | ((l + 3) & 15)]; nj_sh(p->ls, l, n - 1); } while (line_put(p, LINE, ea, 0) & 1);
    if (n == 1) { SS(POLL_AT, 0); workload_set(p, id, v); }
}
/* The job in SLOT_FINISH: 0 = some of its transfers are still going. Else the queue hears how far this lane is
 * and what waited for the job is told. */
static int job_finish(pm* p) {
    const uint32_t slot = W(SLOT_FINISH), at = HEADER + 32 * slot, lane = W(LANE); const u128 h = Q(at); uint32_t open, kept;
    finish_buffers(p, slot, &open, &kept);
    if (open) return 0;
    SQ(at, quad(0, kept ? h._u32[1] : h._u32[1] & 0xFFFF0000u, 0xFFFF, 0));
    const u128 deps = Q(at + 16); int32_t first = 0xFFFF;
    for (int k = 0; k < 3; k++) if (W(HEADER + 32 * k) == h._u32[0] && (int32_t)W(HEADER + 32 * k + 8) < first) first = (int32_t)W(HEADER + 32 * k + 8);
    SQ(SLOT_FINISH, quad(~0u, 0, ~0u, ~0u));
    const uint32_t queue = h._u32[0] & ~127u;
    do { line_get(p, LINE, queue, 0); nj_sh(p->ls, LINE + 0x40 + 16 * (h._u32[0] & 3) + ((4 + 2 * lane) & 15), (uint32_t)first); } while (line_put(p, LINE, queue, 0) & 1);
    for (uint32_t k = 0; k < 4 && h._u32[3]; k++) { if (deps._u32[k]) dependent(p, deps._u32[k]); if (h._u32[3] == k + 1) break; }
    return 1;
}

static uint32_t stage(pm* p) { return W(LOAD_STATE) & 0xFFFF; }
#define SLOT_ENDING() ((int32_t)W(SLOT_FINISH) >= 0)
/* the loading job's buffers, once its commands are here */
static void job_load(pm* p) {
    if (!tag_done(p, 8)) return;
    const uint32_t slot = W(SLOT_LOAD);
    if (load_commands(p, slot ? slot - 1 : 2, slot, COMMANDS)) SS(LOAD_STATE, 3);
}
static void load_more(pm* p) { if (stage(p) == 2) job_load(p); }
static void flush(pm* p) { u128 r[10]; flush_done(p, r); }

/* The manager's interrupt: transfers it marked are through */
void spu_pm_irq(spu_context* ctx) {
    pm q = { ctx, ctx->ls, 0, 0, 0, 0, 0, 0 }, *p = &q; const int ie = ctx->int_enable; ctx->int_enable = 0;
    spu_wrch(ctx, SPU_WrEventAck, spu_rdch(ctx, SPU_RdEventStat));
    const uint32_t s = W(LOAD_STATE);
    if (spu_rchcnt(ctx, MFC_RdListStallStat)) {
        const uint32_t tags = spu_rdch(ctx, MFC_RdListStallStat)._u32[0];
        for (uint32_t t = tags; t; ) { const uint32_t n = 31 - __builtin_clz(t); t &= ~(1u << n); spu_wrch(ctx, MFC_WrListStallAck, nj_splat(n)); }
        if ((tags & 1) && ((s & 0xFFFF) == 1 || s >> 16 == 1)) SS(LOAD_STATE, 2);
        if (tags & 8) while (!tag_done(p, 8)) ;
        if (tags & 32) { while (!tag_done(p, 32)) ; flush(p); }
        if ((tags & 64) && SLOT_ENDING()) while (!job_finish(p)) ;
        load_more(p);
    }
    ctx->int_enable = ie;
}
int spu_pm_takes(spu_context* ctx, uint32_t handler) {
    if (!SPU_NAT_MODE(g_nat_pm) || SPU_NAT_MODE(g_nat_pm) == 2 || memcmp(ctx->ls + handler, "\x00\x20\x00\x00\x40\x20\x00\x00\x20\x82\xA4\x4E", 12)) return 0;
    spu_pm_irq(ctx); return 1;
}
static void window(pm* p) { while (p->ctx->event_status & p->ctx->event_mask) spu_pm_irq(p->ctx); }       /* interrupts let in for a moment */

static void guest(spu_context* ctx, uint32_t to, uint32_t link) {
    const int32_t image = (int32_t)ctx->image_id; ctx->gpr[0] = spu_link(link); ctx->pc = to;
    ctx->host_depth++; spu_indirect_branch(ctx); spu_drain_call(ctx, link); ctx->host_depth--; spu_img_restore(ctx, image);
}
static void push(pm* p) { u128* sp = &p->ctx->gpr[1]; SQ(sp->_u32[0] + 16, p->ctx->gpr[0]); SQ(sp->_u32[0] - 32, *sp); *sp = spu_ai(*sp, -32); }

/* Run the loaded job, with interrupts on */
static void job_run(pm* p) {
    spu_context* ctx = p->ctx; const u128 slot = Q(SLOT_LOAD), h = Q(HEADER + 32 * slot._u32[0]), thread = Q(THREAD); const uint32_t code = W(CODE); u128 where;
    for (int i = 0; i < 4; i++) where._u32[i] = h._u32[(i + 2) & 3] | thread._u32[i] << 16 | thread._u32[i] >> 16;
    SS(STAGE, 1); SS(SLOT_LOAD, ~0u); SQ(SLOT_RUN, slot); SQ(LOAD_STATE, quad(0, ~0u, 0, 0)); SQ(0x1390, Q(0xDC0)); SQ(0x13A0, h); SQ(0x1340, where);
    spu_arch_fence();
    ctx->gpr[3] = nj_splat(LANE); ctx->gpr[4] = Q(0x13D0); ctx->gpr[5] = nj_splat(code + W(code + 16));
    ctx->int_enable = 1; guest(ctx, ctx->gpr[5]._u32[0], 0x3214); window(p); ctx->int_enable = 0;
}
static void job_done(pm* p) {
    const uint32_t slot = W(SLOT_RUN);
    SS(SLOT_RUN, ~0u); SS(SLOT_DONE, slot); SS(STAGE, 0); SS(SLOT_FINISH, slot);
    disown(p, slot);
    if (job_finish(p)) load_more(p);
}
static void end_finished(pm* p) { if (SLOT_ENDING()) job_finish(p); }
/* SPURS started the job manager on this SPU: r4 = the job queue's address */
static void manager(pm* p) {
    spu_context* ctx = p->ctx; const u128 arg = ctx->gpr[4], sp = Q(0x1540); ctx->gpr[1] = sp; ctx->int_enable = 0;
    SQ(sp._u32[0], spu_ai(sp, 32)); SQ(sp._u32[0] + 16, nj_splat(0)); SQ(sp._u32[0] + 32, nj_splat(0));
    SQ(QUEUE, quad(arg._u32[1], arg._u32[2], arg._u32[3], 0)); SS(CMDS_AT, 0); SS(SLOT_NEXT, 0); SS(SLOT_DONE, 2);
    SS(0, 0x30014580u);                                                       /* bra 0xA2C: the interrupt handler */
    spu_wrch(ctx, SPU_WrEventMask, nj_splat(2)); SS(0x3C000, 0x71077345u);
    SQ(LANE, spu_rotqbyi(Q(SPURS_AT), 8)); SQ(THREAD, spu_rotqbyi(Q(SPURS_ID), 12));
    SS(0xD80, 0xB00); SS(0xDD0, 0); SS(0xDC0, 0); SS(0xD90, 0); SS(0xDB0, 0);
    for (;;) {
        if (!stage(p) && (int32_t)W(SLOT_NEXT) >= 0) job_grab(p);
        if (!stage(p)) {                                                      /* nothing left: finish up and give the SPU back */
            for (;;) { end_finished(p); if (!SLOT_ENDING()) break; window(p); }
            flush(p);
            do window(p); while (!tag_done(p, 32));
            window(p);
            spu_wrch(ctx, SPU_WrEventMask, nj_splat(0)); SS(0, 0);
            ctx->gpr[0] = spu_link(0x2D48); push(p); ctx->gpr[0] = spu_link(0x3554); ctx->pc = W(SPURS_CALLS);
            return;
        }
        for (;;) { end_finished(p); load_more(p); if (stage(p) == 3 && tag_done(p, 2)) break; window(p); }
        job_run(p);
        for (;;) { end_finished(p); const int ending = SLOT_ENDING(); if (tag_done(p, 32) && !ending) break; window(p); }
        job_done(p);
    }
}

/* ---- what a job calls ---- */
static uint32_t tag_new(pm* p) {
    uint32_t busy; while ((busy = W(TAGS)) == ~0u) { window(p); job_finish(p); }
    const uint32_t t = 31 - __builtin_clz(~busy); SW(TAGS, busy | 1u << t); return t;
}
/* may this workload go on? asks SPURS now and then */
static int may_stay(pm* p) {
    spu_context* ctx = p->ctx; const uint32_t at = W(POLL_AT), now = spu_rdch(ctx, SPU_RdDec)._u32[0];
    if (at && (int32_t)(now - at) > 0) return 1;
    SS(POLL_AT, now - 0x3000);
    push(p); ctx->gpr[3] = nj_splat(1); guest(ctx, W(SPURS_CALLS + 4), 0x3574); ctx->gpr[1] = spu_ai(ctx->gpr[1], 32);
    if (ctx->gpr[3]._u32[0] == W(SPURS_ID + 12)) return 1;
    SS(POLL_AT, 0); return 0;
}
/* The job has its inputs: what it does not need any more goes, and the next one starts loading */
static u128 job_commit(pm* p) {
    const uint32_t run = W(SLOT_RUN), done = W(SLOT_DONE);
    SS(STAGE, 2);
    if (W(HEADER + 32 * done + 4) & 0xFFFF) reuse_kept(p);
    nj_sh(p->ls, HEADER + 32 * run + 4, W(NEXT_ENTRY));
    flush(p);
    if (may_stay(p)) job_grab(p); else SS(SLOT_NEXT, W(SLOT_NEXT) | ~15u);
    return Q(LOAD_STATE);
}
static void release_wait(pm* p, uint32_t set, uint32_t n) { u128 r[10]; r[1] = nj_splat(set); r[2] = nj_splat(n); while (!release_buffer(p, r)) window(p); }
/* more buffers for the running job, by a command list of its own */
static void job_more(pm* p, uint32_t list) {
    const uint32_t slot = W(SLOT_RUN);
    for (;;) {
        do window(p); while (!tag_done(p, 8));
        if (load_commands(p, slot ? slot - 1 : 2, slot, list)) break;
        if (SLOT_ENDING()) job_finish(p);
    }
    do window(p); while (!tag_done(p, 4));
}
void spu_pm_go(spu_context* ctx, int what) {
    pm q = { ctx, ctx->ls, 0, 0, 0, 0, 0, 0 }, *p = &q; u128* const r = &ctx->gpr[3]; const u128 back = ctx->gpr[0];
    switch (what) {
    case PG_START: manager(p); return;
    case PG_MORE: job_more(p, r[0]._u32[0]); load_more(p); break;
    case PG_GETS: for (uint32_t at = r[0]._u32[0], n = r[1]._u32[0]; n--; at += 16) { const u128 a = Q(at); u128 g[10]; g[1] = nj_splat(a._u32[0]); g[1]._u32[1] = 0; g[2] = nj_splat(a._u32[1]); g[3] = nj_splat(a._u32[2]); get_buffer(p, g); SQ(at, g[0]); } break;
    case PG_TAG: r[0] = nj_splat(tag_new(p)); break;
    case PG_UNTAG: free_tag(p, r[0]._u32[0] & 31); load_more(p); break;
    case PG_COMMIT: r[0] = job_commit(p); break;
    case PG_RELEASE: release_wait(p, r[1]._u32[0], r[2]._u32[0]); load_more(p); break;
    case PG_RELEASES: for (uint32_t at = r[0]._u32[0], n = r[1]._u32[0]; n--; at += 2) release_wait(p, p->ls[at & 0x3FFFF], p->ls[(at + 1) & 0x3FFFF]); load_more(p); break;
    case PG_TRACE: break;
    }
    ctx->gpr[0] = back; ctx->pc = back._u32[0];
}
#undef Q
#undef H
