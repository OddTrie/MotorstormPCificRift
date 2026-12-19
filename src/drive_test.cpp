/* Drive test for unattended runs (release checks, footage): MS_AUTOPILOT=1
 * lets the game's own AI drive the local player. Off unless that is set, and
 * never in online play: it stops while the game is online (ms_online_active),
 * and the lobby refuses to connect while it is set (ms_drive_test_on).
 *
 * Every Competitor (constructor func_00136AF0) embeds all of its controls
 * objects: JoyStickControls at +0x1934 (its input map at +0x1938), AIControls
 * at +0x1FA8 whose +4 points at the competitor's AI driver at +0x1FC0. The AI
 * driver keeps its wanted inputs at +0x224 steer/yaw, +0x228 weight shift,
 * +0x22C brake, +0x230 accelerate, +0x234 handbrake (AIControls getters
 * func_007DE2B0..007DE2F8).
 *
 * Hand edits at the start of the JoyStickControls getters (func_007DE508..
 * func_007DE5F8, see installer/common/regen_ppu.py) call ms_autopilot_axis;
 * when it returns 1 the getter returns the AI's value instead of the pad's.
 * Off unless MS_AUTOPILOT=1, so normal play never reaches the AI values. */
#include "ppu_recomp.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <mutex>
#include <windows.h>

extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);

/* Captured from the game's own AI updates (ms_autopilot_ai_update). */
static uint32_t g_anchor, g_gen, g_done_gen, g_r7, g_r2, g_pre5, g_pre6; static int g_have_pre;
static double g_dt;
static uint32_t g_player_comp;
static volatile ULONGLONG g_drive_poll_ms;
/* When the game last read the local player's driving controls (0 = never):
 * a race is on, whatever the front-end mode word says (main.cpp, GitHub #19). */
extern "C" unsigned long long ms_drive_poll_ms(void) { return g_drive_poll_ms; }

/* Stuck rescue: the AI sometimes wedges the player in scenery and sits at the
 * "Reset To Track" prompt for the rest of the run. Under the autopilot, when
 * the player has moved under 3 m in 8 s, press SELECT (reset to track) for
 * 400 ms, then wait 12 s before trying again. MS_AUTOPILOT_UNSTICK=0 turns it off. */
extern "C" int (*g_pad_select_hook)(void);
static volatile ULONGLONG g_select_until;
static int ap_select_hook(void) { return GetTickCount64() < g_select_until; }
/* Local players: every Competitor whose JoyStickControls the game reads, seen in
 * the last 3 s. Split screen has up to four; the autopilot drives them all. */
static uint32_t g_locals[4]; static ULONGLONG g_locals_t[4];
static int local_slot(uint32_t comp)
{
    const ULONGLONG now = GetTickCount64();
    for (int i = 0; i < 4; i++) if (g_locals[i] == comp && now - g_locals_t[i] < 3000) return i;
    return -1;
}
static int local_note(uint32_t comp)
{
    const ULONGLONG now = GetTickCount64();
    int free_i = -1;
    for (int i = 0; i < 4; i++) {
        if (g_locals[i] == comp) { g_locals_t[i] = now; return i; }
        if (free_i < 0 && (!g_locals[i] || now - g_locals_t[i] >= 3000)) free_i = i;
    }
    if (free_i < 0) return 0;
    g_locals[free_i] = comp; g_locals_t[free_i] = now;
    return free_i;
}
static void ap_unstick(uint32_t comp, int li)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("MS_AUTOPILOT_UNSTICK"); on = !(e && e[0] == '0'); }
    if (!on || li < 0 || li > 3) return;
    static uint32_t last_comp_[4]; static ULONGLONG t_ref_[4], t_cool_[4]; static float ref_[4][3];
    uint32_t& last_comp = last_comp_[li]; ULONGLONG& t_ref = t_ref_[li]; ULONGLONG& t_cool = t_cool_[li]; float* ref = ref_[li];
    const ULONGLONG now = GetTickCount64();
    float p[3];
    for (int i = 0; i < 3; i++) { uint32_t r = vm_read32(comp + 0x3D0 + 4 * i); memcpy(&p[i], &r, 4); }
    if (!(p[0] == p[0] && p[1] == p[1] && p[2] == p[2])) return;
    if (comp != last_comp || !t_ref) { last_comp = comp; t_ref = now; memcpy(ref, p, sizeof ref_[0]); return; }
    const float dx = p[0] - ref[0], dy = p[1] - ref[1], dz = p[2] - ref[2];
    if (dx * dx + dy * dy + dz * dz > 9.0f) { t_ref = now; memcpy(ref, p, sizeof ref_[0]); return; }
    if (now - t_ref < 8000 || now < t_cool) return;
    g_select_until = now + 400; t_cool = now + 12000;
    t_ref = now; memcpy(ref, p, sizeof ref_[0]);
    static int n; if (n++ < 20) fprintf(stderr, "[autopilot] player stuck 8 s: SELECT (reset to track)\n");
}

/* Death cam skip: after a wreck the game plays the death cam, and once
 * CanSkipDeathCam (a script function the race HUD polls to show "Press X To
 * Skip") says yes, Cross skips it. Under the autopilot, hold Cross then
 * (1 s down, retried every 1.5 s): the game allows it 2.5 s into the death
 * cam. 150 ms taps were ignored; the skips that worked came from the test
 * script's PAD_AUTO_CROSS hold. MS_AUTOPILOT_SKIP_DEATHCAM=0 turns it off. */
extern "C" int (*g_pad_cross_hook)(void);
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
void func_00770470(ppu_context* ctx);                 /* CanSkipDeathCam (lifted) */
enum : uint32_t { OPD_SKIPCAM = 0x0107C5E8u, FN_SKIPCAM = 0x00770470u, EA_SKIPCAM = 0x0102F080u };
static volatile ULONGLONG g_cross_until, g_cross_next;
static int ap_cross_hook(void) { return GetTickCount64() < g_cross_until; }
static int ap_on();
static void ap_skip_deathcam(ppu_context* ctx)
{
    func_00770470(ctx);
    if ((uint32_t)ctx->gpr[3] == 0 || !ap_on()) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_cross_next) return;
    g_cross_until = now + 1000; g_cross_next = now + 1500;   /* 150 ms taps were ignored */
    static int n; if (n++ < 20) fprintf(stderr, "[autopilot] death cam: Cross (skip)\n");
}
extern "C" void ms_autopilot_init(void)
{
    const char* e = getenv("MS_AUTOPILOT");
    if (!(e && e[0] == '1') || !vm_base) return;
    e = getenv("MS_AUTOPILOT_SKIP_DEATHCAM");
    if (e && e[0] == '0') return;
    uint32_t v; memcpy(&v, vm_base + OPD_SKIPCAM, 4); v = _byteswap_ulong(v);
    if (v != FN_SKIPCAM) { fprintf(stderr, "[autopilot] death cam skip: unexpected executable\n"); return; }
    ppu_register_function(EA_SKIPCAM, ap_skip_deathcam);
    v = _byteswap_ulong(EA_SKIPCAM); memcpy(vm_base + OPD_SKIPCAM, &v, 4);
    g_pad_cross_hook = ap_cross_hook;
    fprintf(stderr, "[autopilot] death cam skip on\n");
}

extern "C" int ms_online_active(void);       /* online/ms_lobby.cpp */
static int ap_set();
/* The lobby asks this before connecting: online play never has the drive test. */
extern "C" int ms_drive_test_on(void) { return ap_set(); }
static int ap_on()
{
    if (!ap_set()) return 0;
    if (ms_online_active()) {
        static int said; if (!said++) fprintf(stderr, "[autopilot] off: the game is online\n");
        return 0;
    }
    return 1;
}
static int ap_set()
{
    static int on = -1, races = -1, over_prev;
    if (on < 0) { const char* e = getenv("MS_AUTOPILOT"); on = (e && e[0] == '1') ? 1 : 0;
                  if (on) { fprintf(stderr, "[autopilot] on: the AI drives the local players\n");
                            g_pad_select_hook = ap_select_hook; }
                  e = getenv("MS_AUTOPILOT_RACES"); races = (e && *e) ? atoi(e) : 0; }
    /* MS_AUTOPILOT_RACES=<n> (test): hand the car back to the pad after n races end. */
    if (on && races > 0 && vm_base) {
        const int over = *(const volatile uint8_t*)(vm_base + 0x0123FD92u);
        if (over && !over_prev && --races == 0) { on = 0; fprintf(stderr, "[autopilot] off: race over, pad drives now\n"); }
        over_prev = over;
    }
    return on;
}

/* Experimental steering wheel (ps3recomp/libs/input/pad_wheel_win.inc, MS_WHEEL=1):
 * the same getters return the wheel's steering and pedals at full resolution. */
extern "C" int cellPad_wheel_axis(int slot, float* out);
extern "C" void cellPad_wheel_speed(float mps);
extern "C" int cellPad_wheel_active(void);

/* The player's speed for the wheel's centring spring: Competitor +0x3D0 is its
 * position (x y z), differentiated over >= 0.1 s; jumps over 150 m/s (respawn)
 * are dropped. */
static void wheel_track_speed(uint32_t comp)
{
    static uint32_t last_comp;
    static LARGE_INTEGER last_t, freq;
    static float lp[3];
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float p[3];
    for (int i = 0; i < 3; i++) { uint32_t r = vm_read32(comp + 0x3D0 + 4 * i); memcpy(&p[i], &r, 4); }
    if (!(p[0] == p[0] && p[1] == p[1] && p[2] == p[2])) return;
    if (comp != last_comp || !last_t.QuadPart) { last_comp = comp; last_t = now; memcpy(lp, p, sizeof lp); return; }
    const double dt = (double)(now.QuadPart - last_t.QuadPart) / (double)freq.QuadPart;
    if (dt < 0.1) return;
    const double dx = p[0] - lp[0], dy = p[1] - lp[1], dz = p[2] - lp[2];
    const double v = sqrt(dx * dx + dy * dy + dz * dz) / dt;
    last_t = now; memcpy(lp, p, sizeof lp);
    if (v < 150.0) cellPad_wheel_speed((float)v);
}

/* slot: 0 Steer, 1 Yaw, 2 WeightShift, 3 Brake, 4 Accelerate, 5 Handbrake */
extern "C" int ms_autopilot_axis(ppu_context* ctx, int slot)
{
    if (slot < 0 || slot > 5) return 0;
    const uint32_t joy = (uint32_t)ctx->gpr[3];
    const uint32_t comp = joy - 0x1934u;
    if (joy < 0x10000000u) return 0;
    if (vm_read32(comp + 0x1FA8) != 0x01035258u) {            /* AIControls vtable: layout as expected? */
        static int said; if (ap_on() && said++ < 3) fprintf(stderr, "[autopilot] competitor 0x%08X not as expected\n", comp);
        return 0;
    }
    const uint32_t ai = vm_read32(comp + 0x1FAC);
    if (ai != comp + 0x1FC0u) return 0;
    g_player_comp = comp;   /* kept with the autopilot off too: ms_player_competitor */
    const int li = local_note(comp);
    /* The game is reading the player's driving controls: a race is on. Not on
     * the first-start Choose Your Driver screen (GitHub #23), which reads them
     * for a competitor that is not on a track: its track position (+0x2D0) is
     * -1 there, a segment index in a race. Latched on the competitor, so a -1
     * mid-race does not end the race. */
    { static uint32_t raced;
      if (vm_read32(comp + 0x2D0) != 0xFFFFFFFFu) raced = comp;
      if (comp == raced) g_drive_poll_ms = GetTickCount64(); }
    if (!ap_on()) {
        if (!cellPad_wheel_active()) return 0;
        if (slot == 0) wheel_track_speed(comp);
        float f;
        if (!cellPad_wheel_axis(slot, &f)) return 0;
        ctx->fpr[1] = f;
        return 1;
    }
    static const uint16_t off[6] = { 0x224, 0x224, 0x228, 0x22C, 0x230, 0x234 };
    if (slot == 0) ap_unstick(comp, li);
    const uint32_t raw = vm_read32(ai + off[slot]);
    float f; memcpy(&f, &raw, 4);
    if (!(f == f)) f = 0.0f;
    static float sgn = 0.0f;
    if (sgn == 0.0f) { const char* e = getenv("MS_AUTOPILOT_STEER"); sgn = (e && atof(e) < 0) ? -1.0f : 1.0f; }
    if (slot <= 1) f *= sgn;
    ctx->fpr[1] = f;
    static int logn = -1;
    if (logn < 0) { const char* e = getenv("MS_AUTOPILOT_LOG"); logn = e ? atoi(e) : 0; }
    if (logn && slot == 0) {
        static ULONGLONG last;
        const ULONGLONG now = GetTickCount64();
        if (now - last >= (ULONGLONG)logn) {
            last = now;
            float v[5]; for (int i = 0; i < 5; i++) { uint32_t r = vm_read32(ai + 0x224 + 4 * i); memcpy(&v[i], &r, 4); }
            fprintf(stderr, "[autopilot] comp 0x%08X steer %.3f shift %.3f brake %.3f accel %.3f hb %.3f\n",
                    comp, v[0], v[1], v[2], v[3], v[4]);
        }
    }
    return 1;
}

/* The local player's Competitor (the object whose JoyStickControls the game
 * reads), or 0 before the first race. For mods (ms.player_competitor). */
extern "C" uint32_t ms_player_competitor(void) { return g_player_comp; }

/* Start of the AI driver update func_000ACD90 (r3 = AI driver = competitor
 * +0x1FC0, r5 = competitor, r6, r7, f1 = dt), called per competitor from the
 * race loop around func_0003FE90. Diagnostic: which competitors get it. */
extern "C" void ms_autopilot_ai_update(ppu_context* ctx)
{
    if (!ap_on()) return;
    const uint32_t comp = (uint32_t)ctx->gpr[5];
    if (local_slot(comp) < 0) {
        if (!g_anchor) g_anchor = comp;
        if (comp == g_anchor) g_gen++;
        g_r7 = (uint32_t)ctx->gpr[7]; g_r2 = (uint32_t)ctx->gpr[2]; g_dt = ctx->fpr[1];
    }
    static int logn = -1;
    if (logn < 0) { const char* e = getenv("MS_AUTOPILOT_LOG"); logn = e ? atoi(e) : 0; }
    if (!logn) return;
    static ULONGLONG last; static int n;
    const ULONGLONG now = GetTickCount64();
    if (now - last >= (ULONGLONG)logn) { last = now; n = 0; }
    if (n++ < 14)
        fprintf(stderr, "[autopilot] ai_update ai 0x%08X comp 0x%08X r6 0x%08X r7 0x%08X dt %.4f\n",
                (unsigned)ctx->gpr[3], (unsigned)ctx->gpr[5], (unsigned)ctx->gpr[6], (unsigned)ctx->gpr[7], ctx->fpr[1]);
}

/* JoyStickControls Boost getter (func_007DE4C0): under the autopilot the pad's
 * boost is ignored (scripted runs hold Cross, which would boost until the
 * engine blows). MS_AUTOPILOT_BOOST=1 keeps the pad's boost. */
extern "C" int ms_autopilot_boost(ppu_context* ctx)
{
    if (!ap_on()) return 0;
    static int keep = -1;
    if (keep < 0) { const char* e = getenv("MS_AUTOPILOT_BOOST");
                    keep = !e ? 0 : (e[0] == '1') ? 1 : (!strcmp(e, "ai")) ? 2 : 0; }
    if (keep == 1) return 0;
    if (keep == 2) {
        /* MS_AUTOPILOT_BOOST=ai: the AI's own boost decision, through the
         * AIControls boost getter (func_007DE628: AI driver +0x238). */
        const uint32_t comp = (uint32_t)ctx->gpr[3] - 0x1934u;
        if ((uint32_t)ctx->gpr[3] >= 0x10000000u && vm_read32(comp + 0x1FA8) == 0x01035258u &&
            vm_read32(comp + 0x1FAC) == comp + 0x1FC0u) {
            ctx->gpr[3] = comp + 0x1FA8u;
            func_007DE628(ctx);
            while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
            /* The AI's boost answer flips on and off between calls, so the
             * exhaust flame flickered. Hold boost for MS_AUTOPILOT_BOOST_HOLD
             * ms (default 400, 0 = raw) after the AI last asked for it, so it
             * stays lit while the AI keeps asking. MS_AUTOPILOT_BOOST_LOG=1
             * logs the raw transitions (first 200). */
            static int hold_ms = -1, blog = -1;
            if (hold_ms < 0) { const char* h = getenv("MS_AUTOPILOT_BOOST_HOLD"); hold_ms = h ? atoi(h) : 400;
                               const char* l = getenv("MS_AUTOPILOT_BOOST_LOG"); blog = (l && l[0] == '1'); }
            /* Per local player: one shared hold made every split-screen player
             * boost whenever any one's AI asked, until their engines blew. */
            static ULONGLONG last_on[5]; static int prev[5] = { -1, -1, -1, -1, -1 }, ntr;
            const int sl = local_slot(comp) + 1;                  /* 0: not a local player */
            const ULONGLONG now = GetTickCount64();
            const int raw = (ctx->gpr[3] & 0xFF) != 0;
            if (blog && raw != prev[sl] && ntr++ < 200)
                fprintf(stderr, "[autopilot] AI boost raw %d at %llu ms (slot %d)\n", raw, (unsigned long long)now, sl - 1);
            prev[sl] = raw;
            if (raw) last_on[sl] = now;
            else if (hold_ms > 0 && last_on[sl] && now - last_on[sl] < (ULONGLONG)hold_ms) ctx->gpr[3] = 1;
            static int n; if (raw && n++ < 5) fprintf(stderr, "[autopilot] AI boost\n");
            return 1;
        }
    }
    ctx->gpr[3] = 0;
    return 1;
}

/* Start of func_000A97B8 (r3 AI driver, r4 competitor, r5, r6): the race
 * loop's per-AI pre-update. Keep r5/r6 for the player's own call. */
extern "C" void ms_autopilot_ai_pre(ppu_context* ctx)
{
    if (!ap_on()) return;
    if (local_slot((uint32_t)ctx->gpr[4]) >= 0) return;
    g_pre5 = (uint32_t)ctx->gpr[5]; g_pre6 = (uint32_t)ctx->gpr[6]; g_have_pre = 1;
}

/* Right after the race loop (func_0003FE90) fills its list of competitors
 * whose AI drivers it updates (r3 = count, [sp+0x150] = array, stored inline
 * on its stack from sp+0x154 with room for 57). Add the local player, so the
 * game runs the whole per-AI sequence (pre-update, update, post-update) for
 * its driver too. Works online as well, where the list is otherwise empty. */
extern "C" void ms_autopilot_list(ppu_context* ctx)
{
    if (!ap_on() || !g_player_comp) return;
    const uint32_t n = (uint32_t)ctx->gpr[3];
    const uint32_t arr = vm_read32((uint32_t)ctx->gpr[1] + 0x150);
    if (n >= 40 || arr != (uint32_t)ctx->gpr[1] + 0x154) {
        static int said; if (said++ < 3) fprintf(stderr, "[autopilot] AI list not as expected (n %u arr 0x%08X)\n", n, arr);
        return;
    }
    /* Every local player (split screen: up to four). */
    uint32_t m = n;
    for (int k = 0; k < 4; k++) {
        const uint32_t pc = g_locals[k];
        if (!pc || local_slot(pc) < 0) continue;
        bool there = false;
        for (uint32_t i = 0; i < m; i++) if (vm_read32(arr + 4 * i) == pc) { there = true; break; }
        if (there || vm_read32(pc + 0x1FA8) != 0x01035258u || m >= 56) continue;
        vm_write32(arr + 4 * m, pc); m++;
        static int said2; if (said2++ < 4) fprintf(stderr, "[autopilot] player 0x%08X added to the AI list (%u AI)\n", pc, n);
    }
    ctx->gpr[3] = m;
}

/* func_00040A24 asks the competitor manager how many AI competitors race
 * (r3) and skips the AI loop when there are none, as online. Under the
 * autopilot report at least one, so the loop runs and ms_autopilot_list can
 * add the player. */
extern "C" uint64_t ms_autopilot_ai_count(ppu_context* ctx)
{
    const uint64_t n = ctx->gpr[3];
    if (!ap_on() || !g_player_comp || (uint32_t)n != 0) return n;
    static int said; if (said++ < 1) fprintf(stderr, "[autopilot] no AI competitors: running the AI loop for the player\n");
    return 1;
}

