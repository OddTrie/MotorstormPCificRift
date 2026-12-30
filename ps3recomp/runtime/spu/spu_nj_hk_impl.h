/* The physics tasks' functions (spu_nj_hk.h), included by spu_njob.c */
#include "spu_nj_hk.h"
spu_nat g_nat_hkc = { "HKC", -1 }, g_nat_hks = { "HKS", -1 }, g_nat_hkq = { "HKQ", -1 }, g_nat_hka = { "HKA", -1 }, g_nat_bink = { "BINK", -1 }, g_nat_zlib = { "ZLIB", -1 }, g_nat_mp3j = { "MP3J", -1 };
#define HW(a) nj_w(ls, a)
#define HSW(a, v) nj_sw(ls, a, v)
#define HQ(a) nj_q(ls, a)
#define HSQ(a, v) nj_sq(ls, a, v)
#define HR(n) (ctx->gpr[n]._u32[0])
NJ_I int hk_ret(spu_context* ctx, uint32_t v) { ctx->gpr[3] = nj_splat(v); return 1; }

/* what lies where in each program */
enum { HF_BOX = 1, HF_CAPSULE, HF_MOVED, HF_SHIFTED, HF_POINTS, HF_CYLINDER, HF_SPHERE, HF_TRIANGLE };
typedef struct { uint32_t types, points, cache, over, edges, tri, triway, half, epa, rim, turn, low, step; struct { uint32_t away_, ids; } fn[9]; } hk_image;
static const hk_image hk_collide = { 0x27000, 0x27400, 0x29A00, 0x26430, 0x26440, 0x27420, 0x25CC0, 0x25BB0, 0x1A9A8, 0x264B0, 0x25C30, 0x27820, 0,
    { { 0, 0 }, { 0xB950, 0xBA20 }, { 0xBAE8, 0xBC50 }, { 0xC0C8, 0xBDD8 }, { 0xC628, 0xC538 }, { 0xD030, 0xCDF0 }, { 0xD660, 0xD578 }, { 0xDC90, 0xDCA0 }, { 0xE0E8, 0xDFE0 } } };
static const hk_image hk_cast = { 0x24C00, 0x25000, 0x27320, 0x23DE0, 0x23DF0, 0x25020, 0x23A90, 0x23950, 0x17BD0, 0x23E30, 0x237E0, 0x25110, 0x23E50,
    { { 0, 0 }, { 0xAC80, 0xAFD0 }, { 0xB130, 0xB270 }, { 0xBE80, 0xBC68 }, { 0xC3F0, 0xC300 }, { 0xCEA0, 0xC8B8 }, { 0xD490, 0xD3A8 }, { 0xDED0, 0xDEE0 }, { 0xE4B8, 0xE3C0 } } };
static const hk_image* hk_im(const spu_context* ctx) { return ctx->image_id == 7 ? &hk_cast : &hk_collide; }
/* the same code lies elsewhere in the task for casts (7) and in the one for animation (8): where they have what the collision task has at x */
static inline __attribute__((always_inline)) uint32_t hk_at_in(const spu_context* ctx, uint32_t x) {
    if (ctx->image_id == 7) switch (x) { case 0x9B28: return 0x10C38; case 0x9C70: return 0x10D80; case 0x9CB0: return 0x10DC0; case 0x9DC8: return 0x8F58; case 0x9DD0: return 0x8F60; case 0x9DD8: return 0x8F68; case 0x9DE0: return 0x8F70; case 0x9DE8: return 0x8F78; case 0x9DF0: return 0x8F80; case 0x9DF8: return 0x8F88; case 0x9E00: return 0x8F90; case 0x9E08: return 0x8F98; case 0x9E10: return 0x8FA0; case 0x9FE8: return 0x9178; case 0xA128: return 0x92B8; case 0xAE20: return 0x9FB0; case 0xAE50: return 0x9FE0; case 0xB040: return 0xA1A0; case 0xB0F0: return 0xA668; case 0xB8A8: return 0xABE8; case 0xBBA0: return 0xB188; case 0xBD98: return 0xBC28; case 0xC510: return 0xC2D8; case 0xC970: return 0xC7A8; case 0xCA10: return 0xC800; case 0xDA30: return 0xDD00; case 0xDED8: return 0xE2B8; case 0x1C8D0: return 0x19828; case 0x1C8F8: return 0x19850; case 0x25700: return 0x232B0; case 0x25A10: return 0x235A0; case 0x25E50: return 0x23D10; case 0x25E60: return 0x236A0; case 0x27000: return 0x24C00; case 0x27400: return 0x25000; case 0x22D50: return 0x1B2F0; case 0x27790: return 0x25090; case 0x277D0: return 0x250D0; case 0x27410: return 0x25010; case 0x27800: return 0x250F0; case 0x27830: return 0x25120; case 0x27880: return 0x25180; case 0x29900: return 0x27200; case 0x29910: return 0x27210; case 0x29920: return 0x27220; case 0x29930: return 0x27230; case 0x29980: return 0x27280; }
    if (ctx->image_id == 8) switch (x) { case 0x25E50: return 0x15180; case 0x25E60: return 0x14C50; case 0x277F0: return 0x15700; case 0x27800: return 0x15710; case 0x27830: return 0x15740; case 0x27880: return 0x15780; case 0x29900: return 0x17800; case 0x29910: return 0x17810; case 0x29920: return 0x17820; case 0x29930: return 0x17830; case 0x29980: return 0x17880; }
    return x;
}
#define HA(x) hk_at_in(ctx, x)
/* and back: which of the collision task's box functions this is */
static uint32_t hk_box_back(const spu_context* ctx, uint32_t fn) {
    if (ctx->image_id == 7) switch (fn) { case 0x9178: case 0xA1A0: return 0xB040; case 0xABE8: return 0xB8A8; case 0xC800: return 0xCA10; case 0xB188: return 0xBBA0; case 0xDD00: return 0xDA30; case 0xE2B8: return 0xDED8; default: return 0; }
    return fn;
}

/* quads of which only the first word means something, noted while comparing */
static SPU_THREAD_LOCAL struct { int on, n; uint32_t at[8192]; } t_junk;
/* While comparing, what the native code (and what it calls) writes to main memory is noted and put back before the
 * lifted code runs: a program may read there what an earlier pass wrote. Afterwards both must have left the same. */
static SPU_THREAD_LOCAL struct { int n, full; uint32_t used; struct { uint32_t ea, size, at; } p[4096]; uint8_t* mem; } t_put;
extern SPU_THREAD_LOCAL const uint8_t* g_spu_put_from;
/* Functions that work on lines and queues all tasks share: nothing is put back there. What the lifted code wrote is noted, and
 * the native code's puts are held against that instead of being made. */
static SPU_THREAD_LOCAL struct { int on, at, bad; } t_share;
extern SPU_THREAD_LOCAL int g_hk_rec;
static void hk_put_seen(uint32_t ea, uint32_t size) {                      /* about to be written */
    if (!t_junk.on) return;
    if (t_share.on && g_hk_rec != 1) return;
    if (!t_put.mem) t_put.mem = (uint8_t*)malloc(0x600000);
    if (!t_put.mem || t_put.n >= 4096 || t_put.used + size > 0x300000) { t_put.full = 1; return; }
    t_put.p[t_put.n].ea = ea; t_put.p[t_put.n].size = size; t_put.p[t_put.n].at = t_put.used; memcpy(t_put.mem + t_put.used, t_share.on && g_spu_put_from ? g_spu_put_from : vm_base + ea, size); t_put.n++; t_put.used += size;
}
/* What the lifted code fetched, for the native code to get the same: other threads write meanwhile (see hk_compare_once) */
extern SPU_THREAD_LOCAL int g_hk_rec;
static SPU_THREAD_LOCAL struct { int n, full; uint32_t used; struct { uint32_t ea, size, at; int taken; } p[4096]; uint8_t* mem; } t_get;
static void hk_get_seen(uint32_t ea, uint32_t size) {
    if (g_hk_rec != 1 || !size) return;
    if (!t_get.mem) t_get.mem = (uint8_t*)malloc(0x800000);
    if (!t_get.mem || t_get.n >= 4096 || t_get.used + size > 0x800000) { t_get.full = 1; return; }
    t_get.p[t_get.n].ea = ea; t_get.p[t_get.n].size = size; t_get.p[t_get.n].at = t_get.used; t_get.p[t_get.n].taken = 0; memcpy(t_get.mem + t_get.used, vm_base + ea, size); t_get.n++; t_get.used += size;
}
static SPU_THREAD_LOCAL const char* t_what;
static int hk_share_put(spu_context* ctx, uint32_t lsa, uint32_t ea, uint32_t size); static int hk_shared(const spu_context* ctx, spu_nctx_fn fn, uint32_t ea);
static int hk_dma(spu_context* ctx, uint32_t lsa, uint32_t ea, uint32_t size, uint32_t cmd) {
    if (g_hk_rec == 2 && cmd == 0x20 && t_share.on) return hk_share_put(ctx, lsa, ea, size);
    if (g_hk_rec == 2 && cmd == 0x40) for (int i = 0; i < t_get.n; i++) if (!t_get.p[i].taken && t_get.p[i].ea == ea && t_get.p[i].size == size) {
        t_get.p[i].taken = 1; memcpy(ctx->ls + (lsa & 0x3FFFFu), t_get.mem + t_get.p[i].at, size); return 0; }
    return mfc_do_transfer(ctx, lsa, ea, size, cmd);
}
static void hk_puts_undo(void) {
    for (int i = 0; i < t_put.n; i++) memcpy(t_put.mem + 0x300000 + t_put.p[i].at, vm_base + t_put.p[i].ea, t_put.p[i].size);
    for (int i = t_put.n - 1; i >= 0; i--) memcpy(vm_base + t_put.p[i].ea, t_put.mem + t_put.p[i].at, t_put.p[i].size);
}
static uint32_t hk_puts_differ(void) {               /* the first address that is not what the native code left there */
    for (int i = 0; i < t_put.n; i++) for (uint32_t b = 0; b < t_put.p[i].size; b += 4) if (memcmp(vm_base + t_put.p[i].ea + b, t_put.mem + 0x300000 + t_put.p[i].at + b, t_put.p[i].size - b < 4 ? t_put.p[i].size - b : 4)) return t_put.p[i].ea + b;
    return 0;
}
extern SPU_THREAD_LOCAL int g_hk_rec; static SPU_THREAD_LOCAL int t_in;
/* samples a native computes with another transform than the lifted code: the last bit may differ */
static SPU_THREAD_LOCAL struct { int n; uint32_t at[16], size[16]; } t_near;
static void hk_near(uint32_t at, uint32_t size) { for (int i = 0; i < t_near.n; i++) if (t_near.at[i] == at) { if (t_near.size[i] < size) t_near.size[i] = size; return; } if (t_in && t_near.n < 16) { t_near.at[t_near.n] = at; t_near.size[t_near.n++] = size; } }
static void hk_scratch(uint32_t at, uint32_t size) { hk_near(at, size | 1); }   /* only the lifted code uses it */
#define HK_LOW(ctx) ((ctx)->image_id == 6 || (ctx)->image_id == 7 ? hk_im(ctx)->low : (ctx)->image_id == 8 ? 0x15730 : 1)
static int hk_junk(uint32_t i, uint32_t mark) {
    if ((i & 0x3FFF0u) == mark) return 1;                       /* the stack's low-water mark */
    for (int k = 0; k < t_near.n; k++) if ((t_near.size[k] & 1) && i - t_near.at[k] < t_near.size[k] - 1) return 1;
    if (i & 15) for (int k = 0; k < t_junk.n; k++) if (t_junk.at[k] == (i & 0x3FFF0u)) return 1;
    return 0;
}
/* A function that ends by telling other tasks something (16930 of the solver) can be run twice only without that:
 * while comparing it is held back, and done once afterwards. */
static SPU_THREAD_LOCAL struct { int hold, held; uint32_t fn, link; u128 r[9]; } t_tail;
int spu_nleaf_held(spu_context* ctx) {
    if (!t_tail.hold) return 0;
    t_tail.held = 1; t_tail.fn = 0x16930; t_tail.link = HR(0); memcpy(t_tail.r, ctx->gpr, sizeof t_tail.r); return 1;
}
static void hk_tail(spu_context* ctx) {
    static SPU_THREAD_LOCAL u128 keep[128]; const uint32_t pc = ctx->pc; t_tail.hold = 0; if (!t_tail.held) return;
    t_tail.held = 0; memcpy(keep, ctx->gpr, sizeof keep); memcpy(ctx->gpr + 1, t_tail.r + 1, 8 * sizeof(u128));
    const int32_t image = (int32_t)ctx->image_id; ctx->pc = t_tail.fn; const uint32_t link = t_tail.link; ctx->gpr[0] = spu_link(link);
    ctx->host_depth++; spu_indirect_branch(ctx); spu_drain_call(ctx, link); ctx->host_depth--; spu_img_restore(ctx, image);
    const u128 r3 = ctx->gpr[3]; memcpy(ctx->gpr, keep, sizeof keep); ctx->gpr[3] = r3; ctx->pc = pc;
}
/* the recorded calls; see SPU_NPRE */
typedef struct { uint8_t pre[0x40000], post[0x40000]; uint32_t link, a[5], r3; int from, put; } hk_rec;
static SPU_THREAD_LOCAL struct { int n; struct { uint32_t ea, size, at; } p[4096]; uint8_t* mem; } t_theirs;      /* what the lifted code wrote: at the end, and +300000 as the calls wrote it */
SPU_THREAD_LOCAL int g_hk_rec; static SPU_THREAD_LOCAL struct { int n, at, void_, used; uint32_t lo, hi; hk_rec* r[160]; } t_rec;
void spu_nrec_pre(spu_context* ctx, uint32_t link) {
    if (g_hk_rec >= 3) g_hk_rec++;                             /* a call made by a recorded one */
    if (g_hk_rec != 1) return;
    if (t_rec.n >= 160 || !t_rec.r[t_rec.n] && !(t_rec.r[t_rec.n] = (hk_rec*)malloc(sizeof(hk_rec)))) { t_rec.void_ = 1; return; }
    hk_rec* const r = t_rec.r[t_rec.n]; memcpy(r->pre, ctx->ls, 0x40000); r->link = link; r->from = t_put.n; for (int i = 0; i < 5; i++) r->a[i] = ctx->gpr[3 + i]._u32[0]; g_hk_rec = 3;
}
void spu_nrec_post(spu_context* ctx) {
    if (g_hk_rec > 3) g_hk_rec--;
    else if (g_hk_rec == 3) {
    hk_rec* const r = t_rec.r[t_rec.n++]; memcpy(r->post, ctx->ls, 0x40000); r->r3 = ctx->gpr[3]._u32[0]; r->put = t_put.n; g_hk_rec = 1;
    for (int i = r->from; i < r->put; i++) memcpy(t_theirs.mem + 0x300000 + t_put.p[i].at, vm_base + t_put.p[i].ea, t_put.p[i].size);
    }
}
static SPU_THREAD_LOCAL struct { int n; struct { uint32_t at, size; } p[128]; } t_args;
static void hk_arg(uint8_t* ls, uint32_t at, u128 v, uint32_t size) {
    nj_sq(ls, at, v); if (g_hk_rec != 2) return;
    for (int i = 0; i < t_args.n; i++) if (t_args.p[i].at == at) { t_args.p[i].size = size; return; }
    if (t_args.n < 128) { t_args.p[t_args.n].at = at; t_args.p[t_args.n++].size = size; }
}
static int hk_share_put(spu_context* ctx, uint32_t lsa, uint32_t ea, uint32_t size) {
    if (!size) return 0;
    const int k = t_share.at++;
    /* a note for the world: 11 bytes of it are what was on the stack */
    if (size == 112 && k < t_theirs.n && t_theirs.p[k].ea == ea && t_theirs.p[k].size == 112 && hk_shared(ctx, hk_pairs, ea)) memcpy(ctx->ls + ((lsa + 0x15) & 0x3FFFFu), t_theirs.mem + t_theirs.p[k].at + 0x15, 11);
    /* a job for the solver's queue: at most 48 bytes of the 128 are set, the rest is what was on the stack */
    if (size == 128 && ctx->image_id == 5 && k < t_theirs.n && t_theirs.p[k].ea == ea && t_theirs.p[k].size == 128 && !ctx->ls[lsa & 0x3FFFFu] && ctx->ls[(lsa + 1) & 0x3FFFFu] && ctx->ls[(lsa + 1) & 0x3FFFFu] <= 12) { const uint32_t set = ctx->ls[(lsa + 1) & 0x3FFFFu] == 12 ? 16 : 48; memcpy(ctx->ls + ((lsa + set) & 0x3FFFFu), t_theirs.mem + t_theirs.p[k].at + set, 128 - set); }
    if (k >= t_theirs.n || t_theirs.p[k].ea != ea || t_theirs.p[k].size != size || memcmp(t_theirs.mem + t_theirs.p[k].at, ctx->ls + (lsa & 0x3FFFFu), size)) {
        static volatile long told; if (!t_share.bad++ && __atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 20) {
            uint32_t b = 0; if (k < t_theirs.n && t_theirs.p[k].size == size) while (b < size && t_theirs.mem[t_theirs.p[k].at + b] == ctx->ls[(lsa + b) & 0x3FFFF]) b++;
            fprintf(stderr, "[njob] %s: put %d of %d: %08X %X, lifted %08X %X, first difference at +%X: %08X, lifted %08X\n", t_what, k, t_theirs.n, ea, size, k < t_theirs.n ? t_theirs.p[k].ea : 0, k < t_theirs.n ? t_theirs.p[k].size : 0, b, nj_w(ctx->ls, (lsa + b) & 0x3FFFC), k < t_theirs.n ? __builtin_bswap32(*(uint32_t*)(t_theirs.mem + t_theirs.p[k].at + (b & ~3u))) : 0);
        }
    }
    return 0;
}
/* the native code is about to make a call: 1 = its results are in place (the arguments are in registers) */
static int hk_replay(spu_context* ctx, uint32_t link, int args);
static int hk_compare(spu_context*, spu_nat*, int, spu_nctx_fn, void (SPU_FN *)(spu_context*), unsigned);
static int hk_compare_once(spu_context*, spu_nat*, spu_nctx_fn, void (SPU_FN *)(spu_context*), uint32_t);
static SPU_THREAD_LOCAL const char* t_what;
static void hk_near_same(uint8_t* mine, const uint8_t* theirs) {
    static volatile long total, off, most; long o = 0, m = 0, c = 0;
    for (int i = 0; i < t_near.n; i++) if (t_near.size[i] & 1) memcpy(mine + t_near.at[i], theirs + t_near.at[i], t_near.size[i] - 1);
        else for (uint32_t a = t_near.at[i]; a < t_near.at[i] + t_near.size[i]; a += 2, c++) {
        const int d = abs((int16_t)nj_h(mine, a) - (int16_t)nj_h(theirs, a)); if (d) { o++; if (d > m) m = d; if (d <= 1) memcpy(mine + a, theirs + a, 2); }
    }
    if (!c) return;
    const long t = __atomic_add_fetch(&total, c, __ATOMIC_RELAXED), f = __atomic_add_fetch(&off, o, __ATOMIC_RELAXED); if (m > most) most = m;
    static volatile long calls; const long k = __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED); if (k == 1 || k % 50 == 0) fprintf(stderr, "[njob] samples: %ld compared, %ld not the same, by at most %ld\n", t, f, most);
}
static int hk_tells(spu_nctx_fn fn); static int hk_shares(spu_nctx_fn fn); static int hk_outer(spu_nctx_fn fn); static int hk_answers(spu_nctx_fn fn);
int spu_nleaf_run(spu_context* ctx, spu_nat* nat, int mode, spu_nctx_fn fn, void (SPU_FN *lifted)(spu_context*), unsigned every, const char* what) {
    if (mode == 2 && g_hk_rec) return 0;                      /* inside another comparison */
    if (mode != 1 && hk_outer(fn)) return 0;
    if (!t_in) t_what = what;
    if (mode == 2 && (hk_tells(fn) || hk_shares(fn) || fn == hk_fetch_wait || fn == hs_bodies || fn == hk_contacts_out || fn == hk_track_child || fn == hk_track_children || fn == hk_list_agent || fn == hk_convex_agent || fn == hk_impact || fn == hk_mesh_agent || fn == hk_meshes_agent || fn == hk_track_new || fn == hk_track_end) && !t_in) { static SPU_THREAD_LOCAL unsigned turn; return !(++turn % every) && hk_compare_once(ctx, nat, fn, lifted, 0x20); }
    if (mode != 2 || fn != hs_build && fn != hs_hand_in || t_in) return hk_compare(ctx, nat, mode, fn, lifted, every);
    t_tail.hold = 1; t_tail.held = 0; const int did = hk_compare(ctx, nat, mode, fn, lifted, every);
    if (did) hk_tail(ctx); t_tail.hold = 0; return did;
}
SPU_THREAD_LOCAL uint32_t g_hk_stop, g_hk_back; static SPU_THREAD_LOCAL uint32_t t_part;
static void hk_run(spu_context* ctx, void (SPU_FN *lifted)(spu_context*)) {
    if (t_part) { g_hk_stop = t_part; g_hk_back = ctx->gpr[0]._u32[0]; }
    run_lifted(ctx, lifted); g_hk_stop = 0;
}
/* Compare with recorded calls: the lifted code first, for real; then main memory as it was, the native code, and main memory
 * as the lifted code left it. */
static int hk_replay(spu_context* ctx, uint32_t link, int args) {
    if (g_hk_rec != 2 || link == 0x1C36C || link == 0x1C4B0) return 0;             /* a shape without native code: nobody else hears of that */
    if (link == 0x5DE0 || link == 0x16D18 || link == 0x187C4) t_rec.void_ = 1;      /* the list grew, by the lifted code itself: nothing to compare with */
    if (t_rec.void_) return 1;
    if (t_rec.at >= t_rec.n) { if (!t_rec.void_) { t_rec.void_ = 2; fprintf(stderr, "[njob] %s: a call returning to %05X that the lifted code did not make\n", t_what, link); } return 1; }
    hk_rec* const r = t_rec.r[t_rec.at]; uint32_t bad = 0, first = 0; int arg = -1; t_rec.at++;
    for (int i = 0; i < args; i++) if (ctx->gpr[3 + i]._u32[0] != r->a[i] && arg < 0) arg = i;
    for (uint32_t i = 0; i < 0x40000; i += 4) if ((i < t_rec.lo || i >= t_rec.hi) && memcmp(r->pre + i, ctx->ls + i, 4) && !hk_junk(i, HK_LOW(ctx)) && !bad++) first = i;
    for (int i = 0; i < t_args.n; i++) for (uint32_t b = 0; b < t_args.p[i].size; b += 4) if (memcmp(r->pre + t_args.p[i].at + b, ctx->ls + t_args.p[i].at + b, 4) && !bad++) first = t_args.p[i].at + b;
    if (r->link != link || arg >= 0 || bad) {
        static volatile long told; if (!t_rec.void_ && __atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 40)
            fprintf(stderr, "[njob] %s call %d: returns to %05X, lifted %05X; argument %d: %08X, lifted %08X; %u words differ before it, first at %05X: %08X, lifted %08X\n", t_what, t_rec.at, link, r->link, arg,
                    arg < 0 ? 0 : ctx->gpr[3 + arg]._u32[0], arg < 0 ? 0 : r->a[arg], bad, first, nj_w(ctx->ls, first), nj_w(r->pre, first));
        if (r->link != link) { t_rec.void_ = 2; return 1; }
        t_rec.used++;
    }
    for (uint32_t i = 0; i < 0x40000; i += 16) if (memcmp(r->pre + i, r->post + i, 16)) memcpy(ctx->ls + i, r->post + i, 16);
    if (!t_share.on) for (int i = r->from; i < r->put; i++) { hk_put_seen(t_theirs.p[i].ea, t_theirs.p[i].size); memcpy(vm_base + t_theirs.p[i].ea, t_theirs.mem + 0x300000 + t_theirs.p[i].at, t_theirs.p[i].size); }
    ctx->gpr[3] = nj_splat(r->r3); return 1;
}
/* atomic lines. While comparing, the native code gets the lines the lifted code got, and must leave the same in them. */
#define HSH(a, v) nj_sh(ls, a, v)
enum { HL_GET = 0xD0, HL_PUT = 0xB4 };
static SPU_THREAD_LOCAL struct { int n, at, bad; struct { uint32_t cmd, ea, status; uint8_t line[128]; } p[512]; } t_line;
static void hk_line_seen(uint32_t cmd, uint32_t ea, const uint8_t* line, uint32_t status) {
    if (g_hk_rec != 1) return;                                 /* what a recorded call does is part of that call */
    if (t_line.n >= 512) { t_rec.void_ = 1; return; }
    t_line.p[t_line.n].cmd = cmd; t_line.p[t_line.n].ea = ea; t_line.p[t_line.n].status = status; memcpy(t_line.p[t_line.n++].line, line, 128);
}
static uint32_t hk_atomic(spu_context* ctx, uint32_t cmd, uint32_t lsa, uint32_t ea) {
    ea &= ~127u;
    if (g_hk_rec == 2) {
        if (t_line.at >= t_line.n || t_line.p[t_line.at].cmd != cmd || t_line.p[t_line.at].ea != ea) { t_line.bad++; return 0; }
        const int k = t_line.at++; if (cmd == HL_GET) memcpy(ctx->ls + lsa, t_line.p[k].line, 128); else if (memcmp(ctx->ls + lsa, t_line.p[k].line, 128)) t_line.bad++;
        return t_line.p[k].status;
    }
    spu_wrch(ctx, MFC_LSA, nj_splat(lsa)); spu_wrch(ctx, MFC_EAH, nj_splat(0)); spu_wrch(ctx, MFC_EAL, nj_splat(ea)); spu_wrch(ctx, MFC_Size, nj_splat(128)); spu_wrch(ctx, MFC_TagID, nj_splat(0));
    spu_wrch(ctx, MFC_Cmd, nj_splat(cmd)); return spu_rdch(ctx, MFC_RdAtomicStat)._u32[0];
}
/* the notes for the world (hk_pair): all tasks add to one list, so where one lands is chance. What is in it was checked at the unlock. */
static int hk_shared(const spu_context* ctx, spu_nctx_fn fn, uint32_t ea) {
    if (fn != hk_pairs) return 0;
    const uint32_t w = HR(113) + 48; uint32_t v[3]; memcpy(v, vm_base + w, 12); const uint32_t list = __builtin_bswap32(v[0]);
    return ea == w || ea >= list && ea < list + 112 * (__builtin_bswap32(v[2]) & 0x3FFFFFFFu);
}
static int hk_compare_once(spu_context* ctx, spu_nat* nat, spu_nctx_fn fn, void (SPU_FN *lifted)(spu_context*), uint32_t frame) {
    static SPU_THREAD_LOCAL uint8_t* buf; static SPU_THREAD_LOCAL u128 regs[128], after[128];
    if (!buf && !(buf = (uint8_t*)malloc(0x40000))) return 0;
    if (!t_theirs.mem && !(t_theirs.mem = (uint8_t*)malloc(0x600000))) return 0;
    { extern int g_dma_src_on; extern void (*g_spu_put_watch)(uint32_t, uint32_t); if (!g_spu_put_watch) g_spu_put_watch = hk_put_seen; g_dma_src_on = 1; }
    memcpy(buf, ctx->ls, 0x40000); memcpy(regs, ctx->gpr, sizeof regs); const uint32_t from = ctx->pc, sp = HR(1) & 0x3FFF0u;
    t_rec.n = t_rec.at = t_rec.void_ = t_rec.used = 0; t_rec.lo = sp > 0x3000 ? sp - 0x3000 : 0; t_rec.hi = sp + frame;
    t_share.on = hk_shares(fn); t_share.at = t_share.bad = 0;
    t_junk.on = 1; t_junk.n = 0; t_put.n = t_put.full = 0; t_put.used = 0; t_near.n = 0; t_get.n = t_get.full = 0; t_get.used = 0; t_args.n = 0; t_line.n = t_line.at = t_line.bad = 0; { extern void (*g_spu_line_watch)(uint32_t, uint32_t, const uint8_t*, uint32_t); g_spu_line_watch = hk_line_seen; } { extern void (*g_spu_get_watch)(uint32_t, uint32_t); g_spu_get_watch = hk_get_seen; } g_hk_rec = 1; hk_run(ctx, lifted); g_hk_rec = 0; t_junk.on = 0;
    if (t_rec.void_ || t_put.full) { t_share.on = 0; spu_nat_note(nat, 0, __LINE__, 1); return 1; }
    if (!t_share.on) hk_puts_undo(); t_theirs.n = t_put.n; memcpy(t_theirs.p, t_put.p, t_put.n * sizeof t_put.p[0]); if (t_put.used) memcpy(t_theirs.mem, t_put.mem + (t_share.on ? 0 : 0x300000), t_put.used);
    memcpy(after, ctx->gpr, sizeof after); const uint32_t pc = ctx->pc; memcpy(ctx->gpr, regs, sizeof regs); ctx->pc = from; uint8_t* const was = ctx->ls; ctx->ls = buf;
    t_junk.on = 1; t_put.n = t_put.full = 0; t_put.used = 0; t_in = 1; g_hk_rec = 2; const int did = fn(ctx), lost = did && fn != hk_pairs && (HR(0) != regs[0]._u32[0] || HR(1) != regs[1]._u32[0]); g_hk_rec = 0;
    if (lost) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 40) fprintf(stderr, "[njob] %s: comes back with r0 %05X r1 %05X, not %05X %05X\n", t_what, HR(0), HR(1), regs[0]._u32[0], regs[1]._u32[0]); } t_in = 0; t_junk.on = 0;
    const int share = t_share.on, puts = share && (t_share.bad || t_share.at != t_theirs.n); const uint32_t mine = HR(3), its = after[3]._u32[0]; t_share.on = 0;
    uint32_t put = 0; if (!share && did && !t_rec.void_ && !t_put.full) for (int i = 0; i < t_theirs.n && !put; i++) if (!hk_shared(ctx, fn, t_theirs.p[i].ea)) for (uint32_t b = 0; b < t_theirs.p[i].size; b++) if (vm_base[t_theirs.p[i].ea + b] != t_theirs.mem[t_theirs.p[i].at + b]) { put = t_theirs.p[i].ea + b; break; }
    if (put) { int last = -1; for (int i = 0; i < t_theirs.n; i++) if (put >= t_theirs.p[i].ea && put < t_theirs.p[i].ea + t_theirs.p[i].size) last = i; if (vm_base[put] == t_theirs.mem[t_theirs.p[last].at + put - t_theirs.p[last].ea]) put = 0; }
    if (!share) hk_puts_undo(); if (!share) for (int i = 0; i < t_theirs.n; i++) memcpy(vm_base + t_theirs.p[i].ea, t_theirs.mem + t_theirs.p[i].at, t_theirs.p[i].size);
    ctx->ls = was; memcpy(ctx->gpr, after, sizeof after); ctx->pc = pc;
    if (!did || t_rec.void_ || t_put.full) { spu_nat_note(nat, t_rec.void_ == 2, __LINE__, 1); if (!did) { static volatile long t; if (__atomic_add_fetch(&t, 1, __ATOMIC_RELAXED) == 1) fprintf(stderr, "[njob-fn] %s LEFT\n", t_what); } return 1; }
    uint32_t n = 0, first = 0; for (uint32_t i = 0; i < 0x40000; i += 4) if ((i < t_rec.lo || i >= t_rec.hi) && memcmp(buf + i, ctx->ls + i, 4) && !hk_junk(i, HK_LOW(ctx)) && !n++) first = i;
    const int lines = t_line.bad || t_line.at != t_line.n, answer = hk_answers(fn) && mine != its, bad = n || put || puts || answer || lost || t_rec.used || t_rec.at != t_rec.n || lines;
    if (answer || puts) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 20) fprintf(stderr, "[njob] %s: result %08X, lifted %08X; puts %d, lifted %d\n", t_what, mine, its, t_share.at, t_theirs.n); }
    if (lines) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 20) fprintf(stderr, "[njob] %s: atomic lines %d, lifted %d, %d not the same\n", t_what, t_line.at, t_line.n, t_line.bad); }
    static volatile long shown, how[64];
    { uint32_t h = 0; for (const char* w = t_what; *w; w++) h = h * 31 + (uint8_t)*w; const long c = __atomic_add_fetch(&how[h & 63], 1, __ATOMIC_RELAXED); if (c == 1 || c == 100 || c == 1000 || c == 10000) fprintf(stderr, "[njob-fn] %s %s compared x%ld (%d calls)\n", nat->name, t_what, c, t_rec.n); }
    if (bad && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 40) fprintf(stderr, "[njob] %s %s at 0x%05X: %u words differ, first at %05X: %08X, lifted %08X; main memory %08X; calls %d, lifted %d\n", nat->name, t_what, from, n, first, nj_w(buf, first), nj_w(ctx->ls, first), put, t_rec.at, t_rec.n);
    spu_nat_note(nat, bad, 0, 1); return 1;
}
int spu_npart_run(spu_context* ctx, spu_nat* nat, int mode, spu_nctx_fn fn, void (SPU_FN *lifted)(spu_context*), unsigned every, const char* what, uint32_t pc) {
    if (t_in || (mode == 2 && g_hk_rec)) return 0;
    static SPU_THREAD_LOCAL unsigned turn; t_part = pc; t_what = what;
    if (mode == 2) { const int one = !(++turn % every) && hk_compare_once(ctx, nat, fn, lifted, 1680); t_part = 0; return one; }
    const int did = hk_compare(ctx, nat, mode, fn, lifted, every); t_part = 0; return did;
}
static int hk_compare(spu_context* ctx, spu_nat* nat, int mode, spu_nctx_fn fn, void (SPU_FN *lifted)(spu_context*), unsigned every) {
    static SPU_THREAD_LOCAL unsigned turn; static SPU_THREAD_LOCAL uint8_t* buf;
    if (t_in) return 0;
    if (mode == 3) {
        /* each function by itself, with all it calls in the same code: 1 = lifted, 2 = native is being timed */
        static SPU_THREAD_LOCAL int timing; static struct { spu_nctx_fn fn; const char* what; long long cyc[2], n[2]; } by[192]; static SPU_THREAD_LOCAL unsigned turns[192];
        if (timing) return timing == 2 && fn(ctx);
        int k = 0; while (k < 191 && by[k].fn && by[k].fn != fn) k++;
        if (!by[k].fn) { by[k].what = t_what; by[k].fn = fn; }
        const int native = ++turns[k] & 1; const uint64_t t0 = __rdtsc(); timing = 1 + native; int did = 1; if (native) did = fn(ctx); else hk_run(ctx, lifted); timing = 0;
        const uint64_t dt = __rdtsc() - t0; if (!did) return 0;
        if (dt < 40000000u) {
            __atomic_fetch_add(&by[k].cyc[native], (long long)dt, __ATOMIC_RELAXED); const long long c = __atomic_add_fetch(&by[k].n[native], 1, __ATOMIC_RELAXED);
            if (native && (c == 100 || c == 1000 || c == 10000 || c % 50000 == 0) && by[k].n[0])
                fprintf(stderr, "[njob-time] %s %s: lifted %.0f, native %.0f cycles a call (%lld calls)\n", nat->name, by[k].what, (double)by[k].cyc[0] / by[k].n[0], (double)by[k].cyc[1] / c, c);
        }
        return 1;
    }
    if (every > 1 && ++turn % every) return 0;
    if (!buf && !(buf = (uint8_t*)malloc(0x80000))) return 0;
    { extern int g_dma_src_on; extern void (*g_spu_put_watch)(uint32_t, uint32_t); if (!g_spu_put_watch) g_spu_put_watch = hk_put_seen; g_dma_src_on = 1; }
    memcpy(buf, ctx->ls, 0x40000); memcpy(buf + 0x40000, ctx->ls, 0x40000);
    uint8_t* const was = ctx->ls; const u128 r3 = ctx->gpr[3]; const uint32_t from = ctx->pc; static SPU_THREAD_LOCAL u128 regs[128]; memcpy(regs, ctx->gpr, sizeof regs);
    ctx->ls = buf; t_junk.on = 1; t_junk.n = 0; t_put.n = t_put.full = 0; t_put.used = 0; t_near.n = 0; t_in = 1; const int did = fn(ctx); t_in = 0; t_junk.on = 0; ctx->ls = was;
    if (did && (HR(0) != regs[0]._u32[0] || HR(1) != regs[1]._u32[0])) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 40) fprintf(stderr, "[njob] %s: comes back with r0 %05X r1 %05X, not %05X %05X\n", t_what, HR(0), HR(1), regs[0]._u32[0], regs[1]._u32[0]); }
    { static volatile long once; if ((ctx->int_enable || ctx->event_mask) && !__atomic_exchange_n(&once, 1, __ATOMIC_RELAXED)) fprintf(stderr, "[njob] %s at 0x%05X: interrupts %d events %X\n", nat->name, ctx->pc, (int)ctx->int_enable, (unsigned)ctx->event_mask); }
    const uint32_t mine = HR(3); memcpy(ctx->gpr, regs, sizeof regs); ctx->pc = from; hk_puts_undo();
    /* each function: when it was compared for the 1st, 100th, 10000th time, or first left to the lifted code */
    { static volatile long how[2][0x400]; uint32_t h = 0; for (const char* w = t_what; *w; w++) h = h * 31 + (uint8_t)*w; h &= 0x3FF; const long c = __atomic_add_fetch(&how[did ? 0 : 1][h], 1, __ATOMIC_RELAXED);
      if (did ? c == 1 || c == 100 || c == 10000 : c == 1 || c == 100) fprintf(stderr, "[njob-fn] %s %s %s x%ld\n", nat->name, t_what, did ? "compared" : "LEFT", c); }
    if (!did) { spu_nat_note(nat, 0, __LINE__, 1); return 0; }
    const int whole = fn == bk_frame;                 /* its lifted code has its buffers all over the stack */
    const uint32_t sp = HR(1) & 0x3FFF0u, deep = fn == bk_sound ? 0x7000 : fn == hq_in_list || fn == hq_in_list2 ? 0x3C00 : 0x3000, lo = whole ? 0x1C0D0 : sp > deep ? sp - deep : 0, hi = whole ? 0x40000 : sp + 0x20;
    hk_run(ctx, lifted); if (t_near.n) hk_near_same(buf, ctx->ls);
    const uint32_t put = t_put.full ? 0 : hk_puts_differ();
    if (put) { static volatile long told; if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 20) fprintf(stderr, "[njob] %s at 0x%05X: main memory %08X differs, now %08X\n", nat->name, from, put, __builtin_bswap32(*(uint32_t*)(vm_base + put))); }
    int bad = put || mine != r3._u32[0] && mine != HR(3);          /* not touched: it has no result */
    if (bad || memcmp(buf, ctx->ls, lo) || memcmp(buf + hi, ctx->ls + hi, 0x40000 - hi)) {
        uint32_t n = 0, first = 0;
        for (uint32_t i = 0; i < 0x40000; i += 4) if ((i < lo || i >= hi) && memcmp(buf + i, ctx->ls + i, 4) && !hk_junk(i, ctx->image_id == 6 || ctx->image_id == 7 ? hk_im(ctx)->low : 1) && !n++) first = i;
        /* Another thread may have changed main memory between the two runs. Then the native code, run again
         * now, gives what the lifted code just gave. */
        if (n && !put) {
            static SPU_THREAD_LOCAL u128 after[128]; const uint32_t pc = ctx->pc; memcpy(after, ctx->gpr, sizeof after); memcpy(ctx->gpr, regs, sizeof regs); ctx->pc = from;
            memcpy(buf, buf + 0x40000, 0x40000); ctx->ls = buf; t_junk.on = 1; t_junk.n = 0; t_put.n = t_put.full = 0; t_put.used = 0; t_in = 1; fn(ctx); t_in = 0; t_junk.on = 0; ctx->ls = was; hk_puts_undo();
            memcpy(ctx->gpr, after, sizeof after); ctx->pc = pc; uint32_t again = 0;
            for (uint32_t i = 0; i < 0x40000; i += 4) if ((i < lo || i >= hi) && memcmp(buf + i, ctx->ls + i, 4) && !hk_junk(i, ctx->image_id == 6 || ctx->image_id == 7 ? hk_im(ctx)->low : 1)) again++;
            if (!again) { static volatile long raced; const long c = __atomic_add_fetch(&raced, 1, __ATOMIC_RELAXED); if (c == 1 || c % 100 == 0) fprintf(stderr, "[njob] %s at 0x%05X: differed once, not when run again (x%ld)\n", nat->name, from, c); spu_nat_note(nat, 0, 0, 1); return 1; }
        }
        static volatile long shown;
        if ((bad = bad || n) && __atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 40)
            fprintf(stderr, "[njob] %s %s at 0x%05X r3 %05X sp %05X: %u words differ, first at 0x%05X lifted %08X native %08X; result lifted %08X native %08X\n", nat->name, t_what, from,
                    r3._u32[0], sp, n, first, nj_w(ctx->ls, first), nj_w(buf, first), HR(3), mine);
    }
    spu_nat_note(nat, bad, 0, 1);
    return 1;
}

/* --- the software cache: header { +10 line size, +20 set mask, +50 sets }, a set is four lines, their
 * addresses (+10) and ages (+20). Both tasks have the same one. --- */
static uint32_t hk_miss(spu_context* ctx, uint32_t cache, uint32_t ea, uint32_t tag, uint32_t set, int wait) {
    uint8_t* const ls = ctx->ls;
    u128 age = HQ(set + 0x20), tags = HQ(set + 0x10); const u128 line = HQ(set); uint32_t at = 0;
    int32_t top = (int32_t)age._u32[0]; for (int i = 1; i < 4; i++) if ((int32_t)age._u32[i] > top) top = (int32_t)age._u32[i];
    for (int i = 0; i < 4; i++) if ((int32_t)age._u32[i] == top) { tags._u32[i] = ea; age._u32[i] = 0; at |= line._u32[i]; }
    HSQ(set + 0x10, tags); HSQ(set + 0x20, age);
    hk_dma(ctx, at, ea & ~0xFu, HW(cache + 0x10), 0x40);
    if (wait) spu_wrch(ctx, MFC_WrTagMask, nj_splat(tag > 31 ? 0 : 1u << tag));
    return at;
}
int hk_cache_miss(spu_context* ctx) { return hk_ret(ctx, hk_miss(ctx, HR(3), HR(4), HR(6), HR(7), HR(8) & 0xFF)); }
static uint32_t hk_line_(spu_context* ctx, uint32_t cache, uint32_t ea, uint32_t tag, int wait) {
    uint8_t* const ls = ctx->ls; const uint32_t set = HW(cache + 0x50) + (ea >> 3 & HW(cache + 0x20));
    const u128 line = HQ(set), tags = HQ(set + 0x10); u128 age = HQ(set + 0x20); uint32_t at = 0;
    for (int i = 0; i < 4; i++) { age._u32[i]++; if (tags._u32[i] == ea) { at |= line._u32[i]; age._u32[i] = 0; } }
    HSQ(set + 0x20, age);
    return at ? at : hk_miss(ctx, cache, ea, tag, set, wait);
}
static uint32_t hk_line(spu_context* ctx, uint32_t cache, uint32_t ea, uint32_t tag) { return hk_line_(ctx, cache, ea, tag, 1); }

/* 0F788: *r3 = the transform r5 seen from r4 (transpose times it) */
int hk_relative(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t to = HR(3), a = HR(4), b = HR(5), t = hk_im(ctx)->turn; const int cast = ctx->image_id == 7;
    const u128 A = HQ(t), B = HQ(t + 16), C = HQ(cast ? t + 48 : t + 32), D = HQ(cast ? t + 32 : t + 48); u128 x, y, z;
#define TURNED() do { const u128 p = HQ(a), q = HQ(a + 16), r = HQ(a + 32), u = spu_shufb(p, r, A), v = spu_shufb(p, r, B); \
        x = spu_shufb(u, q, A); y = spu_shufb(u, q, C); z = spu_shufb(v, q, D); } while (0)
#define BY(v) spu_fma(fx_l(v, 2), z, spu_fma(fx_l(v, 1), y, spu_fm(fx_l(v, 0), x)))
    TURNED();
    for (int i = 2; i >= 0; i--) { const u128 v = HQ(b + 16 * i); HSQ(to + 16 * i, BY(v)); }
    const u128 d = spu_fs(HQ(b + 48), HQ(a + 48)); TURNED(); HSQ(to + 48, BY(d));
    return 1;
#undef TURNED
#undef BY
}

/* 10890: the heap's tables: which list a size (in 16ths, then in KB) belongs to, and each list's largest size */
int hk_heap_init(spu_context* ctx) {
    static const uint16_t top[17] = { 0, 8, 16, 32, 48, 64, 96, 128, 160, 192, 256, 320, 512, 1024, 2048, 4096, 8192 };
    uint8_t* const ls = ctx->ls; const uint32_t h = HR(3); const int32_t keep = (int32_t)HR(5);
    HSW(h + 0x10, 0); HSW(h + 4, 1); HSW(h + 0x14, 0); HSW(h + 0x18, 0xFFFFFFFFu); HSW(h + 0x1C, 0);
    for (uint32_t i = 0; i < 17; i++) HSQ(h + 0x50 + 48 * i, nj_splat(0));
    HSQ(0x277E0, ctx->gpr[3]);
    HSW(h + 0x24, keep > 8 ? 8 : (uint32_t)keep); HSW(h, HR(4)); ls[(h + 0x3A4) & 0x3FFFF] = 1; HSW(h + 0x364, 0);
    uint32_t c = 1;
    for (uint32_t i = 1; i <= 512; i++) { while (c < 12 && i > top[c]) c++; ls[(h + 0x3A4 + i) & 0x3FFFF] = (uint8_t)c; HSW(h + 0x360 + 4 * c, i); }
    for (uint32_t k = 0; k < 8; k++) { const uint32_t kb = (k + 1) << 10; c = 13; while (kb > top[c]) c++; HSW(h + 0x5A8 + 4 * k, c); HSW(h + 0x360 + 4 * c, kb); }
    return 1;
}

/* --- 23CC8: Havok's MOPP: the bounding tree of a mesh as a program. Runs it for one box and lists the keys of
 * the triangles whose boxes it touches. The program comes in 512-byte pieces through the cache. --- */
typedef struct { int32_t hi[3], lo[3], off[3]; uint32_t key, shift; } hk_box;       /* in the current cell's units */
static void hk_mopp_at(spu_context* ctx, uint32_t vm, const hk_box* q, uint32_t pc, uint32_t chunk) {
    static const uint8_t pair[6][2] = { { 1, 2 }, { 1, 2 }, { 0, 2 }, { 0, 2 }, { 0, 1 }, { 0, 1 } };
    uint8_t* const ls = ctx->ls; hk_box own;
#define B(i) ((int32_t)ls[(pc + (i)) & 0x3FFFF])
#define FINE(a) ((int32_t)HW(vm + (a)))
#define RELOAD(p) (((p) & 511) | hk_line(ctx, HW(hk_im(ctx)->cache), HW(vm + 0xC0) + (chunk << 9), HW(vm + 0xB0)))
#define MINE() do { if (q != &own) { own = *q; q = &own; } } while (0)
    for (;;) {
        const int op = B(0); uint32_t hit;
        switch (op) {
        case 0x00: return;
        case 0x01: case 0x02: case 0x03: case 0x04: {
            hk_box n; const uint32_t sh = (uint32_t)op + q->shift, s = (16 - sh) & 63;
            for (int i = 0; i < 3; i++) {
                n.off[i] = (int32_t)((uint32_t)(B(1 + i) + q->off[i]) << op);
                n.hi[i] = (FINE(0x30 + 16 * i) >> (s > 31 ? 31 : s)) - n.off[i] + 1;
                n.lo[i] = (FINE(0x60 + 16 * i) >> (s > 31 ? 31 : s)) - n.off[i];
            }
            n.key = q->key; n.shift = sh; own = n; q = &own; pc += 4; continue; }
        case 0x05: pc += 2 + B(1); continue;
        case 0x06: pc += 3 + (B(1) << 8 | B(2)); continue;
        case 0x07: pc += 4 + (B(1) << 16 | B(2) << 8 | B(3)); continue;
        case 0x09: MINE(); own.key += B(1); pc += 2; continue;
        case 0x0A: MINE(); own.key += B(1) << 8 | B(2); pc += 3; continue;
        case 0x0B: MINE(); own.key = (uint32_t)B(1) << 24 | B(2) << 16 | B(3) << 8 | B(4); pc += 5; continue;
        case 0x0C: chunk = (uint32_t)(B(1) << 8 | B(2)); pc = RELOAD(0); continue;
        case 0x0D: pc += 5; continue;
        case 0x10: case 0x11: case 0x12: {                               /* split along an axis */
            const int a = op - 0x10, left = B(1) > q->lo[a], right = q->hi[a] > B(2); const uint32_t skip = B(3);
            if (!right) { if (!left) return; pc += 4; continue; }
            pc += 4 + skip; if (!left) continue;
            hk_mopp_at(ctx, vm, q, pc - skip, chunk); pc = RELOAD(pc); continue; }
        case 0x13: case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: {      /* along a diagonal */
            int32_t b1, b2, up, down; const int32_t *h = q->hi, *l = q->lo;
            if (op <= 0x18) {
                const int x = pair[op - 0x13][0], y = pair[op - 0x13][1], add = op == 0x13 || op == 0x15 || op == 0x17;
                b1 = 2 * B(1) - (add ? 0 : 255); b2 = 2 * B(2) - (add ? 0 : 255);
                down = add ? l[x] + l[y] : l[x] - h[y]; up = add ? h[x] + h[y] : h[x] - l[y];
            } else {
                const int less = op == 0x19 ? 0 : op == 0x1C ? 510 : 255; b1 = 3 * B(1) - less; b2 = 3 * B(2) - less;
                down = l[0] + (op <= 0x1A ? l[1] : -h[1]) + (op == 0x19 || op == 0x1B ? l[2] : -h[2]);
                up = h[0] + (op <= 0x1A ? h[1] : -l[1]) + (op == 0x19 || op == 0x1B ? h[2] : -l[2]);
            }
            const uint32_t skip = B(3); pc += 4;
            if (up <= b2) { if (b1 <= down) return; continue; }
            if (b1 > down) { hk_mopp_at(ctx, vm, q, pc, chunk); pc = RELOAD(pc); }
            pc += skip; continue; }
        case 0x20: case 0x21: case 0x22: {
            const int a = op - 0x20; const int32_t b = B(1); const uint32_t skip = B(2);
            pc += 3; if (q->hi[a] <= b) continue;
            pc += skip; if (q->lo[a] > b) continue;
            hk_mopp_at(ctx, vm, q, pc - skip, chunk); pc = RELOAD(pc); continue; }
        case 0x23: case 0x24: case 0x25: {
            const int a = op - 0x23, left = B(1) > q->lo[a]; const uint32_t first = B(3) << 8 | B(4), second = B(5) << 8 | B(6);
            const int right = q->hi[a] > B(2); pc += 7;
            if (!right) { if (!left) return; pc += first; continue; }
            if (left) { hk_mopp_at(ctx, vm, q, pc + first, chunk); pc = RELOAD(pc + second); } else pc += second;
            continue; }
        case 0x26: case 0x27: case 0x28: { const int a = op - 0x26; if (B(1) > q->hi[a] || B(2) <= q->lo[a]) return; pc += 3; continue; }
        case 0x29: case 0x2A: case 0x2B: { const uint32_t a = 16 * (op - 0x29);
            if ((B(1) << 16 | B(2) << 8 | B(3)) > FINE(0x30 + a) || FINE(0x60 + a) > (B(4) << 16 | B(5) << 8 | B(6))) return;
            pc += 7; continue; }
        case 0x50: hit = B(1); break;
        case 0x51: hit = B(1) << 8 | B(2); break;
        case 0x52: hit = B(1) << 16 | B(2) << 8 | B(3); break;
        case 0x53: hit = (uint32_t)B(1) << 24 | B(2) << 16 | B(3) << 8 | B(4); break;
        case 0x60: case 0x61: case 0x62: case 0x63: MINE(); pc += 2; continue;           /* properties: nothing reads them here */
        case 0x64: case 0x65: case 0x66: case 0x67: MINE(); pc += 3; continue;
        case 0x68: case 0x69: case 0x6A: case 0x6B: MINE(); pc += 5; continue;
        default:
            if (op >= 0x30 && op <= 0x4F) { hit = op - 0x30; break; }
            { static volatile long shown; if (__atomic_add_fetch(&shown, 1, __ATOMIC_RELAXED) <= 4) fprintf(stderr, "[njob] MOPP: no such op %02X at %05X\n", op, pc); }
            return;
        }
        const u128 n = HQ(vm + 0x10);
        if ((int32_t)HW(vm + 0x20) > (int32_t)n._u32[0]) {
            HSW(HW(vm) + 4 * n._u32[0], (q->key + hit) | (chunk << 8 & HW(vm + 0xA0)));
            u128 m; for (int i = 0; i < 4; i++) m._u32[i] = n._u32[i] + 1;
            HSQ(vm + 0x10, m);
        }
        return;
    }
#undef B
#undef FINE
#undef RELOAD
#undef MINE
}
int hk_mopp(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t at = HR(4); hk_box q;
    for (int i = 0; i < 3; i++) { q.hi[i] = (int32_t)HW(at + 16 * i); q.lo[i] = (int32_t)HW(at + 0x30 + 16 * i); q.off[i] = (int32_t)HW(at + 0x60 + 16 * i); }
    q.key = HW(at + 0x90); q.shift = HW(at + 0xA0);
    hk_mopp_at(ctx, HR(3), &q, HR(5), HR(6)); return 1;
}
/* 24D50: the box r5 against the program r4 { +10 origin and scale, +20 address }; keys to r6, at most r7. Returns how many. */
int hk_mopp_query(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t vm = HR(3), code = HR(4), box = HR(5); hk_box q = { 0 };
    HSQ(vm + 0x90, ctx->gpr[4]); HSQ(vm, ctx->gpr[6]); HSQ(vm + 0x10, nj_splat(0)); HSQ(vm + 0x20, ctx->gpr[7]);
    const u128 org = HQ(code + 0x10), scale = fx_l(org, 3);
    const u128 lo = spu_cflts(spu_fm(spu_fs(HQ(box), org), scale), 173), hi = spu_cflts(spu_fm(spu_fs(HQ(box + 16), org), scale), 173);
    for (int i = 0; i < 3; i++) {
        u128 a, b; for (int k = 0; k < 4; k++) { a._u32[k] = hi._u32[(i + k) & 3] + 1; b._u32[k] = lo._u32[(i + k) & 3] - 1; }
        HSQ(vm + 0x30 + 16 * i, a); HSQ(vm + 0x60 + 16 * i, b);
        q.hi[i] = ((int32_t)a._u32[0] >> 16) + 1; q.lo[i] = (int32_t)b._u32[0] >> 16;
    }
    const u128 ea = HQ(code + 0x20); HSQ(vm + 0xC0, ea);
    const uint32_t pc = hk_line(ctx, HW(hk_im(ctx)->cache), ea._u32[0], HW(vm + 0xB0));
    { u128 b = nj_splat(0); const uint32_t w = nj_uw(ls, pc);            /* starts with a piece number: keys carry it */
      b._u32[0] = w >> 24 == 13 ? 0xFFFFFFFFu : 0; b._u32[1] = nj_b(ls, (pc & ~15u) + ((pc + 4) & 15)) == 13 ? 0xFFFFFFFFu : 0;
      b._u32[2] = nj_b(ls, (pc & ~15u) + ((pc + 8) & 15)) == 13 ? 0xFFFFFFFFu : 0; b._u32[3] = nj_b(ls, (pc & ~15u) + ((pc + 12) & 15)) == 13 ? 0xFFFFFFFFu : 0; HSQ(vm + 0xA0, b); }
    hk_mopp_at(ctx, vm, &q, pc, 0);
    ctx->gpr[3] = HQ(vm + 0x10); return 1;
}
/* D220's constant: what is left of 1 after a hundredth, a hundred times (or until past 1.1) */
int hk_cylinder_step(spu_context* ctx) {
    static const uint32_t fn[5][2] = { { 0x60, 0xDD00 }, { 0x70, 0xD668 }, { 0x10, 0xD3A8 }, { 0, 0xD490 }, { 0x40, 0xD218 } };
    uint8_t* const ls = ctx->ls; const uint32_t to = HR(3), at = hk_im(ctx)->step; static volatile uint32_t rest = 0xFFFFFFFFu;
    for (int i = 0; i < 5; i++) HSQ(to + fn[i][0], nj_splat(fn[i][1]));
    if (!nj_gt(0, HW(at))) return 1;
    if (rest == 0xFFFFFFFFu) {
        u128 v = nj_splat(0x3C23D70Au); int i; uint32_t r;
        for (i = 1; i != 101; i++) { v = spu_fa(v, nj_splat(0x3C23D70Au)); if (nj_gt(v._u32[0], 0x3F8CCCCCu)) break; }
        r = i == 101 ? spu_fs(nj_splat(0x3F800000u), v)._u32[0] : 0; rest = r;
    }
    HSQ(at, nj_splat(rest)); return 1;
}
/* 09090: a shape type's functions: ten words */
int hk_type(spu_context* ctx) {
    uint8_t* const ls = ctx->ls; const uint32_t to = hk_im(ctx)->types + (HR(3) << 6), from = HR(4);
    for (uint32_t i = 0; i < 10; i++) HSW(to + 4 * i, HW(from + 16 * i));
    return 1;
}
#include "spu_nj_hk_gjk.h"
#include "spu_nj_hk_anim.h"
#include "spu_nj_hk_solve.h"
#include "spu_nj_bink.h"
#include "spu_nj_hk_pairs.h"
#include "spu_nj_hk_track.h"
#include "spu_nj_hk_convex.h"
#include "spu_nj_hk_impact.h"
#include "spu_nj_hk_shapes.h"
#include "spu_nj_hk_events.h"
#include "spu_nj_hk_jobs.h"
#include "spu_nj_hk_task.h"
#include "spu_nj_hk_joints.h"
#include "spu_nj_hk_island.h"
#include "spu_nj_hk_casts.h"
#include "spu_nj_hk_depth.h"
#include "spu_nj_hk_rest.h"
#include "spu_nj_hk_pose.h"
#include "spu_nj_spurs.h"
#include "spu_nj_hk_main.h"
#include "spu_nj_zlib.h"
#include "spu_nj_mixer_task.h"
#include "spu_nj_bink_task.h"
#include "spu_nj_mp3job.h"
