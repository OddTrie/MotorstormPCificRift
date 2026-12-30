#ifdef PORT_PROFILE_GENERATE
extern "C" int __llvm_profile_write_file(void);
#endif
extern "C" int host_env_install(void);   /* src/host_env.c: cached getenv */
/*
 * ps3recomp game project -- entry point template.
 *
 * This is the runner. It boots a lifted title through the toolkit's PPU
 * scaffold: allocate the flat guest VM, load the PPU ELF named on the command
 * line, register the lifted function table and the HLE NID handlers, start a
 * frame clock, and dispatch the entry OPD.
 *
 * The scaffold does the work; nothing below reimplements it. ppu_load_elf,
 * ppu_recomp_register, ppu_hle_init, ppu_sysprx_register, ppu_fs_register,
 * lv2_init_syscalls and ppu_run all come from the toolkit, compiled into this
 * project from PS3RECOMP_DIR (see CMakeLists.txt). What is left here is the
 * part a port owns: which backend to present through, how the frame clock is
 * paced, and whatever diagnostics the title turns out to need.
 *
 * runtime/ppu/tests/boot_main.cpp in the toolkit is the same boot in its
 * fully-instrumented form -- crash filter, hang watchdog, guest-PC sampling
 * profiler. Read it when a boot goes wrong; copy from it what the title
 * needs. It is deliberately not what a fresh project starts with.
 *
 * The one part that IS duplicated from it is the frame clock below, because a
 * port is expected to change its pacing and a shared one would be the wrong
 * shape for that. It was copied faithfully, comments and all. If a pacing bug
 * is fixed in one of the two, look at the other.
 *
 * This builds on Windows, macOS and Linux. CI builds and runs it against the
 * boot smoke title on the last two, and compile-checks it against clang-cl on
 * the first (tools/check_ppu_scaffold.py).
 */

/* The lifter's generated header, which declares ppu_context and the function
 * table. It comes first: everything below is written against that struct. */
#include "ppu_recomp.h"

/* The Win32 names -- Sleep, GetTickCount64, CreateThread, InterlockedIncrement,
 * VirtualAlloc, the scalar typedefs -- from one place. On Windows this is a
 * passthrough to <windows.h>; off Windows the toolkit's shim supplies the same
 * names over pthreads and mmap, so the call sites below are written once. */
#include "win32_compat.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <mutex>
#include <unordered_map>
#include <algorithm>

#include "../ps3recomp/include/ps3emu/ps3_ftrace.h"  /* PS3_FTRACE present/pump spans */
#include "../ps3recomp/runtime/platform/ps3_stdio.h"  /* ps3_stdio_init: log streams at start */

#ifndef _WIN32
#include <sys/mman.h>   /* mmap: the guest arena, see alloc_guest_vm */
#endif

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>   /* the main thread's run loop, see run_guest */
#include <pthread.h>
#endif

#ifdef _WIN32
/* timeBeginPeriod: <windows.h> arrives with WIN32_LEAN_AND_MEAN set, which
 * excludes the multimedia timer API, so it is asked for by name -- and after
 * windows.h, since timeapi.h uses UINT. No shim exists off Windows because
 * there is nothing to shim: the 15.6 ms default timer granularity this works
 * around is a Windows problem. */
#include <timeapi.h>
#include <io.h>         /* _dup2 / _get_osfhandle: PS3_LOG_FILE */
#if defined(PORT_PPU_FMA) || defined(PORT_SPU_NATIVE_RZ)
#include <intrin.h>
#endif
#endif

/* ---------------------------------------------------------------------------
 * What the scaffold gives this file
 * -----------------------------------------------------------------------*/
extern "C" {
uint32_t ppu_load_elf(const char* path);      /* ELF -> guest RAM, returns entry OPD */
void     ppu_recomp_register(void);           /* generated: lifted table -> address map */
void     ppu_hle_init(void);                  /* firmware import NID -> HLE handler */
void     ppu_sysprx_register(void);           /* boot-critical CRT (sys_initialize_tls, ...) */
void     ppu_fs_register(void);               /* cellFs over the real game directory */
void     lv2_init_syscalls(void);             /* the lv2 syscall table */
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);
void     mods_init(void);                     /* src/mods/mod_loader.cpp */
void     mods_on_frame(void);

/* This project's own: load whatever real system PRX modules the title needs
 * into guest RAM and register their exports. stubs.cpp has the empty version
 * a game with no lifted PRX wants. */
void     ps3_load_prx_modules(void);

extern const char* ppu_vfs_root;              /* host dir the PS3 mount points map into */
void     ps3_host_quit(const char* why);      /* cellSysutil.c: REQUEST_EXITGAME, then exit 0 */

/* sys_ppu_thread.c: the main thread's stack, as sys_ppu_thread_get_stack_information
 * reports it. Left at 0 it names VM_STACK_BASE, the first created thread's stack. */
extern uint32_t g_ppu_main_stack_addr;
extern uint32_t g_ppu_main_stack_size;

/* The status the guest handed to sys_process_exit. A title that exits that way
 * never returns through ppu_run, so this is only read on the path where the
 * entry function unwound instead. */
extern int     g_sys_process_exit_called;
extern int32_t g_sys_process_exit_code;

/* Host-provided symbols the runtime and the HLE libraries link against. */
uint8_t* vm_base = nullptr;

/* What is on screen, for the keyboard (cellPad.c). Found by comparing memory
 * snapshots of menus, races, the pause menu and results:
 *   0x01270000 (u32): 4 = race (late in loading to results, also Time Attack).
 *                     Front end: 3 after boot, but 0 after quitting a race
 *   0x010D581D (u8):  0 while paused
 *   0x0123FD92 (u8):  1 from race over until the next race starts
 * Everything that is not a race uses the menu keys. */
#include "../ps3recomp/libs/input/cellPad_ui.h"
#ifdef _WIN32
void settings_menu_init();                    /* settings_menu.cpp */
void     trophy_popup_init(void);             /* src/trophy_popup.cpp */
extern "C" void ms_autopilot_init(void);      /* drive_test.cpp */
int settings_menu_is_open();
/* GitHub #19: a Festival event started from the Festival page right after the
 * first event's results races with the mode word still 3, so W stayed d-pad Up
 * for the whole race. A race is also on while the game reads the player's
 * driving controls (drive_test.cpp hooks those reads), and stays on while paused. */
extern "C" unsigned long long ms_drive_poll_ms(void);
static int ms_race_on(uint32_t mode)
{
    if (mode == 4) return 1;
    static volatile int latch;
    const unsigned long long t = ms_drive_poll_ms();
    if (t && GetTickCount64() - t < 500) { latch = 1; return 1; }
    if (latch && !*(const volatile uint8_t*)(vm_base + 0x010D581Du)) return 1;   /* paused mid-race */
    latch = 0;
    return 0;
}
static int ms_ui_state(void)
{
    if (!vm_base) return CELLPAD_UI_DRIVING;
    if (settings_menu_is_open()) return CELLPAD_UI_HOST;
    const volatile uint8_t* m = vm_base + 0x01270000u;
    const uint32_t mode = (uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 | (uint32_t)m[2] << 8 | m[3];
    if (!ms_race_on(mode)) return CELLPAD_UI_MENU;
    if (!*(const volatile uint8_t*)(vm_base + 0x010D581Du)) return CELLPAD_UI_PAUSED;
    if (*(const volatile uint8_t*)(vm_base + 0x0123FD92u)) return CELLPAD_UI_MENU;
    return CELLPAD_UI_DRIVING;
}
/* A race event is loaded (0x01270000 == 4): racing, its results and its pause menu. */
static int ms_in_race(void)
{
    if (!vm_base || settings_menu_is_open()) return 0;
    const volatile uint8_t* m = vm_base + 0x01270000u;
    return ms_race_on((uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 | (uint32_t)m[2] << 8 | m[3]);
}
/* MS_UI_LOG=1 (diagnostic, GitHub #19): log every change of the values above
 * and of ms_ui_state(), polled every 20 ms. */
static DWORD WINAPI ms_ui_log_thread(LPVOID)
{
    int last[4] = { -1, -1, -1, -1 };
    const ULONGLONG t0 = GetTickCount64();
    for (;;) {
        Sleep(20);
        if (!vm_base) continue;
        const volatile uint8_t* m = vm_base + 0x01270000u;
        const int v[4] = { (int)((uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 | (uint32_t)m[2] << 8 | m[3]),
                           *(const volatile uint8_t*)(vm_base + 0x010D581Du),
                           *(const volatile uint8_t*)(vm_base + 0x0123FD92u), ms_ui_state() };
        if (!memcmp(v, last, sizeof v)) continue;
        memcpy(last, v, sizeof v);
        fprintf(stderr, "[ui-log] %.2fs mode %d running %d raceover %d -> ui %d\n",
                (GetTickCount64() - t0) / 1000.0, v[0], v[1], v[2], v[3]);
    }
}
#endif
extern uint32_t ppu_vm_size;                  /* ppu_loader.cpp: the OOB guard */

/* Guest-callback dispatch. g_ps3_guest_caller is the hook the HLE runtime
 * calls back into recompiled code through -- cellSysutil events and the GCM
 * vblank/flip handlers. ppu_guest_call does the OPD -> dispatch. */
typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);
extern ps3_guest_caller_fn g_ps3_guest_caller;
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t);

/* The GCM half of the frame clock. */
void     cellGcmTickVBlank(void);
void     cellGcmTickFlip(void);
int      cellGcm_take_flip_pending(void);
int      cellGcm_flip_ready_peek(void);
void     cellGcm_rsx_process_fifo(void);      /* drain get -> put */
unsigned cellGcm_flip_request_count(void);
void     cellGcm_fifo_kick_wait(unsigned ms); /* idle wait, woken by a fence kick */
void     cellGcm_fifo_kick_wait_us(unsigned us); /* same, high-resolution timer */
int      cellGcm_ref_parked(void);              /* a guest thread waits in cellGcm_ref_wait */
}

/* ---------------------------------------------------------------------------
 * RSX present backend
 * -----------------------------------------------------------------------*/
/* D3D12 on Windows, Metal on Apple, and the null backend's headless software
 * path anywhere else -- the same selection runtime/host/host_posix.c and the
 * toolkit's boot harness make. All three expose the same three entry points,
 * so the frame clock below is backend-agnostic. */
#if defined(_WIN32)
extern "C" int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_d3d12_backend_present(void);
extern "C" int  rsx_d3d12_backend_pump_messages(void);
#  define rsx_backend_init    rsx_d3d12_backend_init
#  define rsx_backend_present rsx_d3d12_backend_present
#  define rsx_backend_pump    rsx_d3d12_backend_pump_messages
#  define RSX_BACKEND_NAME    "D3D12"
#elif defined(__APPLE__)
extern "C" int  rsx_metal_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_metal_backend_present(void);
extern "C" int  rsx_metal_backend_pump_messages(void);
#  define rsx_backend_init    rsx_metal_backend_init
#  define rsx_backend_present rsx_metal_backend_present
#  define rsx_backend_pump    rsx_metal_backend_pump_messages
#  define RSX_BACKEND_NAME    "Metal"
#else
extern "C" int  rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_null_backend_present(void);
extern "C" int  rsx_null_backend_pump_messages(void);
#  define rsx_backend_init    rsx_null_backend_init
#  define rsx_backend_present rsx_null_backend_present
#  define rsx_backend_pump    rsx_null_backend_pump_messages
#  define RSX_BACKEND_NAME    "null (headless software)"
#endif

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/
/* The flat VM must span every region the PS3 memory map uses, not just the
 * game image: sys_ppu_thread_create puts thread stacks at 0xD0000000, so a
 * smaller arena makes every spawned thread's stack access out of bounds. */
#define VM_SIZE       0x100010000ull   /* the full 32-bit guest space + a 64K guard */
#define STACK_TOP     0x0FF00000u      /* main-thread stack, below the 0x10000000 segment */
#define STACK_SIZE    0x00100000u      /* what the main thread is told it has */
#define WINDOW_WIDTH  1280
#define WINDOW_HEIGHT 720

/* ---------------------------------------------------------------------------
 * Frame clock
 * -----------------------------------------------------------------------*/
/* On real hardware the RSX raises a vblank interrupt about 60 times a second
 * and that is what drives the game's frame loop. With no RSX it is synthesized
 * here: a host thread calls cellGcmTickVBlank/TickFlip, which invoke the
 * handlers the guest registered, and drains the GCM FIFO. Without this the
 * title initialises, registers its handlers and then waits forever.
 *
 * The ticks are driven off real elapsed time rather than off how long present()
 * took. A hidden or occluded window makes present block hard, and pacing the
 * ticks behind it paces the whole game behind it. */
static volatile LONG g_frames_presented = 0;

/* Frames handed to the backend at a guest FLIP boundary -- one per frame the
 * guest actually finished. The presents made before the guest's first flip, so
 * a fresh window is not left blank through a long boot, carry no guest frame
 * and are deliberately not counted. */
extern "C" unsigned ppu_boot_frames_presented(void)
{
    return (unsigned)g_frames_presented;
}

extern "C" { unsigned rsx_camlog_frame; }
/* Widescreen (GitHub issue 2): the 3D camera reads its aspect ratio every frame
 * from a 16:9 float in the EBOOT's data, next to a 4:3 one (0x010A6ED0, found by
 * poking it in a race: each new projection matrix follows it). The 16:9 picture
 * is stretched to fill the window, so giving the camera the window's own aspect
 * keeps the 3D scene in proportion: a 21:9 screen shows more to the sides instead
 * of stretching it. The HUD and menus keep their 16:9 layout. MS_WIDESCREEN=0
 * keeps 16:9 always. */
#ifdef _WIN32
extern "C" int rsx_host_client_size(unsigned* w, unsigned* h);   /* rsx_d3d12_backend.c */
extern "C" int rsx_multiscreen_layout(void);                       /* rsx_multiscreen.inc */
extern "C" float rsx_multiscreen_aspect_max(void);
static void widescreen_on_frame(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("MS_WIDESCREEN"); on = !(e && *e == '0'); }
    unsigned w, h;
    if (!on || !vm_base || !rsx_host_client_size(&w, &h)) return;
    float a = (float)w / (float)h;
    if (fabsf(a - 16.0f / 9.0f) < 0.01f) a = 16.0f / 9.0f;   /* a 16:9 window: the original value */
    /* Split screen on several monitors (MS_MULTISCREEN): two players get side-by-side
     * halves, and each half fills a whole monitor, so the camera gets twice the aspect. */
    if (rsx_multiscreen_layout() == 2) a *= 2.0f;
    /* Across several monitors: the widest view's value. Shadow casters, culling and
     * the like read this word directly (not through the getter ms_aspect_get hooks).
     * Each view's own camera is still set per view (ms_aspect_get). */
    { const float m = rsx_multiscreen_aspect_max(); if (m > a) a = m; }
    a = a < 0.25f ? 0.25f : a > 8.0f ? 8.0f : a;
    static uint32_t last;
    uint32_t bits; memcpy(&bits, &a, 4);
    if (bits == last) return;
    last = bits;
    *(volatile uint32_t*)(vm_base + 0x010A6ED0u) = _byteswap_ulong(bits);
    /* The game narrows the field of view (x0.762, func_0033BD1C) of any view wider than
     * 16:9 + 0.01 (0x010A3D1C), meant for the wide halves of split screen. An ultrawide
     * window passed that limit with one player: zoomed in, top and bottom cut off (GitHub
     * issue 36). The limit follows the window, so only a split view is still "wide". */
    const float lim = a * (1.7877777814865112f / (16.0f / 9.0f));
    uint32_t lb; memcpy(&lb, &lim, 4);
    *(volatile uint32_t*)(vm_base + 0x010A3D1Cu) = _byteswap_ulong(lb);
    fprintf(stderr, "[widescreen] window %ux%u: camera aspect %.4f\n", w, h, a);
}
#else
static void widescreen_on_frame(void) {}
#endif

/* The game's display-aspect getter (func_00437FA8, hooked by installer/common/regen_ppu.py):
 * fpr[1] holds 16:9 (or 4:3). A view's projection (func_0033AE38, which calls it from
 * 0x0033B0D8) has its viewport in r31+8: x, y, w, h at +4..+0x10, fractions of the frame.
 * Split screen on several monitors with two players on one screen (rsx_multiscreen.inc):
 * each of those players' quarters is shown over half that screen, 8:9, so their camera
 * gets half the aspect. */
extern "C" float rsx_multiscreen_aspect(int p);
extern "C" volatile unsigned long long rsx_split_view_ms;   /* rsx_d3d12_backend.c hud_pin_edges */
extern "C" volatile int rsx_split_view_layout;
/* The camera's shake (func_00372E98; r3 = camera, r4 = vehicle) compares how far the vehicle moved since the last
 * frame (+0x1B0) with the frame before (camera +0x9F0, times vehicle +0x10 / 30) and shakes when that jumps. The
 * distance also jumps with every longer or shorter frame, so a PC that drops frames shook about ten times as much.
 * While frames are uneven only a change of direction counts: the kept distance gets the new one's length. With even
 * frames nothing changes. MS_SHAKE_RATE=0: as before. */
extern "C" void ms_shake_rate(ppu_context* ctx)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("MS_SHAKE_RATE"); on = !e || atoi(e); }
    if (!on) return;
    static struct Cam { uint32_t cam; uint64_t last; float ms[6]; unsigned n; } cams[8];
    static unsigned next;
    const uint32_t cam = (uint32_t)ctx->gpr[3], veh = (uint32_t)ctx->gpr[4];
    unsigned i = 0;
    while (i < 8 && cams[i].cam != cam) i++;
    if (i == 8) { i = next++ & 7; cams[i] = Cam{}; cams[i].cam = cam; }
    Cam& c = cams[i];
    const uint64_t now = ps3_ft_now();
    c.ms[c.n++ % 6] = (float)((double)(now - c.last) / 1e6); c.last = now;
    float lo = 1e9f, hi = 0;
    for (float m : c.ms) { if (m < lo) lo = m; if (m > hi) hi = m; }
    if (hi < lo * 1.25f) return;
    auto rd = [](uint32_t a) { const uint32_t w = vm_read32(a); float f; memcpy(&f, &w, 4); return f; };
    float v = 0, k = 0;
    for (uint32_t a = 0; a < 12; a += 4) { const float x = rd(veh + 0x1B0 + a), y = rd(cam + 0x9F0 + a); v += x * x; k += y * y; }
    v = sqrtf(v) * rd(veh + 0x10) / 30.0f; k = sqrtf(k);
    if (!(k > 1e-3f) || !(v > 1e-3f) || v > k * 3 || k > v * 3) return;   /* standing still, a reset, a crash */
    for (uint32_t a = cam + 0x9F0; a < cam + 0x9FC; a += 4) {
        const float f = rd(a) * (v / k); uint32_t w; memcpy(&w, &f, 4); vm_write32(a, w);
    }
}

extern "C" void ms_aspect_get(ppu_context* ctx)
{
    /* Everyone else (shadow area, object culling): the widest view's value when it is
     * wider than the game's own, or a wider screen's sides lose their shadows. */
    if ((uint32_t)ctx->lr != 0x0033B0D8u) {
        const float m = rsx_multiscreen_aspect_max();
        if (m > ctx->fpr[1] + 0.01) ctx->fpr[1] = m;
    }
    /* A view half the frame wide: split screen (the HUD is placed differently). */
    if ((uint32_t)ctx->lr == 0x0033B0D8u) {
        float wh[2];
        for (int k = 0; k < 2; k++) { uint32_t v = _byteswap_ulong(*(uint32_t*)(vm_base + (uint32_t)ctx->gpr[31] + 8 + 0xC + k * 4)); memcpy(&wh[k], &v, 4); }
        if (fabsf(wh[0] - 0.5f) < 0.01f) {
            rsx_split_view_layout = fabsf(wh[1] - 0.5f) < 0.01f ? 4 : 2;
            rsx_split_view_ms = GetTickCount64();
        }
    }
    /* Each player's view takes the shape it is shown at (rsx_multiscreen_aspect: its
     * monitor's, half of it on a shared screen). The projection makes the view's
     * aspect fpr[1] x w / h (w, h its viewport fractions), so fpr[1] = shown x h / w. */
    const int lay = (uint32_t)ctx->lr == 0x0033B0D8u ? rsx_multiscreen_layout() : 0;
    if (lay == 2 || lay == 4) {
        const uint32_t b = (uint32_t)ctx->gpr[31] + 8;
        float f[5];
        for (int k = 0; k < 5; k++) { uint32_t v = _byteswap_ulong(*(uint32_t*)(vm_base + b + k * 4)); memcpy(&f[k], &v, 4); }
        int p = -1;
        if (lay == 4 && fabsf(f[3] - 0.5f) < 0.01f && fabsf(f[4] - 0.5f) < 0.01f)
            p = (f[1] >= 0.25f ? 1 : 0) + (f[2] >= 0.25f ? 2 : 0);
        else if (lay == 2 && fabsf(f[3] - 0.5f) < 0.01f && fabsf(f[4] - 1.0f) < 0.01f)
            p = f[1] >= 0.25f ? 1 : 0;
        const float shown = p >= 0 ? rsx_multiscreen_aspect(p) : 0.0f;
        if (shown > 0.0f) ctx->fpr[1] = (double)(shown * f[4] / f[3]);
    }
}

static void present_guest_frame(void)
{
    rsx_camlog_frame++;
    const uint64_t pt0 = ps3_ft_now();
    const uint64_t ft0 = PS3_FT_ON() ? pt0 : 0;
    rsx_backend_present();
    {   /* [pace] histogram of present-to-present intervals, every 600 presents. */
        static uint64_t last; static unsigned h[6], n;
        const uint64_t t = ps3_ft_now();
        if (last) {
            const uint64_t ms10 = (t - last) / 100000ull;   /* 0.1 ms */
            h[ms10 < 80 ? 0 : ms10 < 125 ? 1 : ms10 < 210 ? 2 : ms10 < 290 ? 3 : ms10 < 380 ? 4 : 5]++;
            /* [hitch] one line per present gap over 45 ms, with the time the
             * backend present itself took, to split guest stalls from host ones. */
            if (ms10 >= 450)
                fprintf(stderr, "[hitch] frame %u gap %.1f ms (present %.1f ms) t=%.2f s\n",
                        rsx_camlog_frame, ms10 / 10.0,
                        (double)(t - pt0) / 1e6, (double)t / 1e9);
        }
        last = t;
        if (++n % 600 == 0) {
            fprintf(stderr, "[pace] <8:%u 8-12:%u 12-21:%u 21-29:%u 29-38:%u >38:%u\n", h[0], h[1], h[2], h[3], h[4], h[5]);
            for (unsigned& x : h) x = 0;
        }
    }
    if (ft0) ps3_ft_span(PS3_FT_PRESENT, 0, 0, 0, ft0, ps3_ft_now());    /* This thread increments and guest threads read, so interlocked rather
     * than a volatile ++, which on arm64 is neither atomic nor a fence. */
    InterlockedIncrement(&g_frames_presented);
    mods_on_frame();         /* per-frame cheats and plugin hooks */
    widescreen_on_frame();
}

/* Race freeze (2026-11-04): log any render-thread call that blocks > 300 ms. */
static void host_timed_log(const char* name, ULONGLONG ms)
{
    fprintf(stderr, "[HOSTTIME] %s took %llu ms\n", name, (unsigned long long)ms);
    fflush(stderr);
}
#define HOST_TIMED(name, expr) do { ULONGLONG ht0_ = GetTickCount64(); expr; ULONGLONG htd_ = GetTickCount64() - ht0_; if (htd_ > 300) host_timed_log(name, htd_); } while (0)

extern "C" volatile int g_lat_flags;   /* sys_timer.c */
/* 60+ mode (MOTORSTORM_FPS=60 or more): with VSync the game may go as fast as the monitor (60, 120, 144...) or the lower rate picked, without it
 * the beat is 1000 Hz, so nothing holds it back. MS_FPS_LIMIT=<fps>: another beat (60: the old limit, for tests).
 * Online keeps to 60, the rate it was made and tested at. */
extern "C" double rsx_host_vsync_fps(void);
extern "C" void rsx_host_frame_sync(int plus, int online);
extern "C" int ms_online_active(void);
static bool motorstorm_60plus()
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("MOTORSTORM_FPS"); on = e && atoi(e) >= 60; }
    return on != 0;
}
static double motorstorm_beat_hz()
{
    static int lim = -1;
    if (lim < 0) { const char* e = getenv("MS_FPS_LIMIT"); lim = e ? std::clamp(atoi(e), 0, 1000) : 0; }
    if (lim) return lim;
    if (ms_online_active()) return 60;
    return rsx_host_vsync_fps();
}
static DWORD WINAPI frame_clock(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"frame clock");
    { const char* e = getenv("SMALL_CPU_PRIO");
      if (e && *e == '1') SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); }
    const char* title = getenv("PS3_TITLE");
    if (!title || !*title) title = "ps3recomp";

    int rsx_ok = (rsx_backend_init(WINDOW_WIDTH, WINDOW_HEIGHT, title) == 0);
    fprintf(stderr, "[rsx] %s backend init %s\n", RSX_BACKEND_NAME,
            rsx_ok ? "OK -- window open" : "FAILED");

    unsigned  last_flip = 0;
    const char* legacy_env = getenv("GCM_TICK_LEGACY");
    uint64_t tick_ns = legacy_env && legacy_env[0] == '1' ? 16000000ull : 1000000000ull / 60;
    const bool plus = motorstorm_60plus();
    uint64_t next_tick = ps3_ft_now();

    /* GCM_FAST_FLIP=0 turns this off. After presenting a flip the walker is
     * stopped at that flip, and the game's next fence sits just past it. Drain
     * again straight away instead of after pump + the next kick wait, so the
     * guest's next frame starts while the host is still pumping messages. */
    const char* ff_env = getenv("GCM_FAST_FLIP");
    const int fast_flip = !(ff_env && ff_env[0] == '0');
    const char* idle_env = getenv("GCM_IDLE_WAIT_MS");
    const int idle_requested = idle_env ? atoi(idle_env) : 1;
    const unsigned idle_ms = idle_requested < 0 ? 0 : idle_requested > 4 ? 4 : (unsigned)idle_requested;
    const char* pidle_env = getenv("GCM_PARKED_IDLE_US");
    const unsigned parked_idle_us = pidle_env ? (unsigned)atoi(pidle_env) : 500;
    /* GCM_EARLY_FLIP_MS=N (default off): complete a ready flip at once, not
     * at the next 16.7 ms tick, once N ms have passed since the last flip
     * completion. A 30 fps frame that runs 34 ms otherwise waits for the 50 ms
     * vblank. The vblank cadence itself is unchanged. */
    const char* ef_env = getenv("GCM_EARLY_FLIP_MS");
    const uint64_t early_ns = ef_env ? (uint64_t)(atof(ef_env) * 1e6) : 0;
    uint64_t last_flipdone = 0;
    if (early_ns) fprintf(stderr, "[rsx] early flip on, gap %.1f ms%c", early_ns / 1e6, 10);

    for (;;) {
        /* 60+ mode: the game shows a frame a vblank, so this beat is its limit. */
        if (plus) {
            rsx_host_frame_sync(!getenv("MS_FPS_LIMIT"), ms_online_active());
            const double hz = motorstorm_beat_hz(); static double hz_was = 60;
            tick_ns = (uint64_t)(1e9 / hz);
            if (hz != hz_was) { hz_was = hz; next_tick = ps3_ft_now(); fprintf(stderr, "[fps60] display beat %.1f Hz\n", hz); }
        }
        /* Was Sleep(4). A game thread whose fence wait finds the queue dry
         * signals the kick event; waiting on it drains on demand instead of
         * paying the whole 4 ms per fence. Same 4 ms ceiling otherwise. */
        const uint64_t before_wait = ps3_ft_now();
        const uint64_t until_tick = before_wait < next_tick ? next_tick - before_wait : 0;
        /* To the tick in microseconds (cellGcm_fifo_kick_wait_us): a 1 ms
         * timeout presented and ticked vblank up to ~1-2 ms late. */
        const uint64_t deadline_us = (until_tick + 999ull) / 1000ull;
        /* GCM_PARKED_IDLE_US (default 500, 0 = off): while the game thread is
         * parked on the ref register (GCM_REF_WAIT) no spin re-kicks the
         * walker, so look again on this shorter idle. Without it 30 FPS frame
         * pacing was looser than the spin's (12 LPs, frames > 36 ms per race:
         * spin 593, parked 658, parked + 500 us 504). */
        unsigned idle_us = idle_ms * 1000u;
        if (parked_idle_us && parked_idle_us < idle_us && cellGcm_ref_parked()) idle_us = parked_idle_us;
        const unsigned wait_us = deadline_us < (uint64_t)idle_us ? (unsigned)deadline_us : idle_us;
        HOST_TIMED("kick_wait", cellGcm_fifo_kick_wait_us(wait_us));
        uint64_t now = ps3_ft_now();

        if (early_ns && rsx_ok && now - last_flipdone >= early_ns && cellGcm_flip_ready_peek()) {
            cellGcmTickFlip();
            last_flipdone = now;
            if (cellGcm_take_flip_pending()) {
                HOST_TIMED("present(early)", present_guest_frame());
                last_flip = cellGcm_flip_request_count();
            }
            cellGcm_rsx_process_fifo();
        }

        int fired = 0;
        while ((long long)(now - next_tick) >= 0 && fired < 240) {
            if (early_ns && cellGcm_flip_ready_peek()) last_flipdone = now;
            cellGcmTickVBlank();
            cellGcmTickFlip();
            /* Present a pending flip BEFORE draining any further. The flip
             * fires at a get==put frame boundary on the guest thread, so the
             * batch held right now is exactly the completed frame; presenting
             * after the drain races the guest's next-frame writes and shows a
             * mixed one. */
            if (rsx_ok && cellGcm_take_flip_pending()) {
                HOST_TIMED("present(tick)", present_guest_frame());
                last_flip = cellGcm_flip_request_count();
            }
            /* Drain the FIFO every tick. This is what writes the RSX sync-fence
             * labels the game's per-frame logic blocks on, so it has to keep
             * advancing at 60 Hz even while present() throttles. */
            if (rsx_ok) cellGcm_rsx_process_fifo();
            next_tick += tick_ns;
            fired++;
        }
        if (fired >= 240) next_tick = now;   /* fell too far behind -- resync */

        /* Drain at the outer cadence too, not only on the 16 ms tick: titles
         * fence every render pass on a label the drain writes, and one wave of
         * those at 16 ms apiece paces the guest into single-figure frame rates.
         * The real RSX writes them in microseconds. */
        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                HOST_TIMED("present(outer)", present_guest_frame());
                last_flip = cellGcm_flip_request_count();
            }
            cellGcm_rsx_process_fifo();
            if (fast_flip && cellGcm_take_flip_pending()) {
                HOST_TIMED("present(fast)", present_guest_frame());
                last_flip = cellGcm_flip_request_count();
                cellGcm_rsx_process_fifo();
            }

            if (early_ns && cellGcm_flip_ready_peek()) {
                const uint64_t t = ps3_ft_now();
                if (t - last_flipdone >= early_ns && (long long)(next_tick - t) > 0) {
                    cellGcmTickFlip();
                    last_flipdone = t;
                    if (cellGcm_take_flip_pending()) {
                        HOST_TIMED("present(early)", present_guest_frame());
                        last_flip = cellGcm_flip_request_count();
                    }
                    cellGcm_rsx_process_fifo();
                }
            }

            int pump_rc_;
            HOST_TIMED("pump", pump_rc_ = rsx_backend_pump());
            if (pump_rc_ != 0) {
                rsx_ok = 0;              /* window closed */
                /* ...so quit, as the console's Quit Game does, instead of
                 * leaving the game running with no window. */
                ps3_host_quit("window closed");
                continue;
            }
            /* Present on a guest flip. A present on a fixed clock can catch the
             * drain mid-frame and flash a partial one. Before the first flip
             * present freely, so the window is not blank during boot. */
            unsigned fc = cellGcm_flip_request_count();
            if (fc != last_flip) {
                HOST_TIMED("present(flip)", present_guest_frame());
                last_flip = fc;
            } else if (fc == 0) {
                rsx_backend_present();
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * VFS root
 * -----------------------------------------------------------------------*/
/* Derive the directory holding PS3_GAME from the EBOOT path
 * <root>/PS3_GAME/USRDIR/EBOOT.elf -> <root>. $PS3_VFS_ROOT overrides. */
static char s_vfs_root[1024];

static void derive_vfs_root(const char* eboot)
{
    const char* env = getenv("PS3_VFS_ROOT");
    if (env && *env) { ppu_vfs_root = env; return; }

    strncpy(s_vfs_root, eboot, sizeof s_vfs_root - 1);
    for (char* p = s_vfs_root; *p; p++) if (*p == '\\') *p = '/';
    /* strip EBOOT.elf, USRDIR and PS3_GAME */
    for (int i = 0; i < 3; i++) { char* s = strrchr(s_vfs_root, '/'); if (s) *s = 0; }
    if (!s_vfs_root[0]) strcpy(s_vfs_root, ".");
    ppu_vfs_root = s_vfs_root;
}

/* ---------------------------------------------------------------------------
 * Guest VM
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
/* Demand-paging for the flat VM: reserve the whole 4 GB guest space, which
 * costs no commit, and commit each 64 KB page on first access. Every 32-bit
 * guest offset is then valid, so a garbage guest pointer reads zero instead of
 * killing the process. Faults outside the arena fall through untouched. */
#ifdef PORT_PPU_FASTMEM
/* PORT_PPU_FASTMEM: the lifted code stores without a range check
 * (ppu_recomp.h), so the first guest page is kept read-only and a store into
 * it lands here. vm_write* dropped those stores with a [null-write] note, and
 * so does this: skip the instruction. Only the store forms the lifted code
 * emits are decoded (mov r/m, reg and mov r/m, imm); any other instruction
 * makes the page writable for good and says so once. */
static volatile LONG s_null_ro;
static int x86_store_len(const uint8_t* ip)
{
    const uint8_t* p = ip;
    int o16 = 0;
    for (;; p++) {
        if (*p == 0x66) o16 = 1;
        else if (*p != 0x67 && *p != 0x2E && *p != 0x3E && *p != 0x26 &&
                 *p != 0x36 && *p != 0x64 && *p != 0x65) break;
    }
    if ((*p & 0xF0) == 0x40) p++;                          /* REX */
    const uint8_t op = *p++;
    int imm;
    if (op == 0x88 || op == 0x89) imm = 0;
    else if (op == 0xC6) imm = 1;
    else if (op == 0xC7) imm = o16 ? 2 : 4;
    else return 0;
    const uint8_t modrm = *p++;
    const int mod = modrm >> 6, rm = modrm & 7;
    if (mod == 3 || (op >= 0xC6 && ((modrm >> 3) & 7))) return 0;
    if (rm == 4) { const uint8_t sib = *p++; if (mod == 0 && (sib & 7) == 5) p += 4; }
    else if (mod == 0 && rm == 5) p += 4;                  /* rip-relative */
    p += mod == 1 ? 1 : mod == 2 ? 4 : 0;
    return (int)(p + imm - ip);
}
static bool vm_null_store(EXCEPTION_POINTERS* ep, uintptr_t off)
{
    if (!s_null_ro || off >= 0x1000 || ep->ExceptionRecord->ExceptionInformation[0] != 1)
        return false;
    const uintptr_t rip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    const int len = x86_store_len((const uint8_t*)rip);
    if (len > 0) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 8) {
            fprintf(stderr, "[null-write] store to guest 0x%08X DROPPED (exe+0x%llx)\n",
                    (unsigned)off, (unsigned long long)(rip - (uintptr_t)GetModuleHandleA(NULL)));
            fflush(stderr);
        }
        ep->ContextRecord->Rip += (DWORD64)len;
        return true;
    }
    DWORD old;
    if (InterlockedExchange(&s_null_ro, 0))
        VirtualProtect(vm_base, 0x1000, PAGE_READWRITE, &old);
    fprintf(stderr, "[null-write] unknown store form at exe+0x%llx: guest page 0 is now writable\n",
            (unsigned long long)(rip - (uintptr_t)GetModuleHandleA(NULL)));
    fflush(stderr);
    return true;
}
#endif
static LONG WINAPI vm_commit_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base  = (uintptr_t)vm_base;
#ifdef PORT_PPU_FASTMEM
        if (vm_base && fault >= base && vm_null_store(ep, fault - base))
            return EXCEPTION_CONTINUE_EXECUTION;
#endif
        if (vm_base && fault >= base && fault < base + VM_SIZE) {
            void* page = (void*)(fault & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE))
                return EXCEPTION_CONTINUE_EXECUTION;
        }
        static volatile LONG reported;
        if (InterlockedExchange(&reported, 1) == 0) {
            uintptr_t rip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
            HMODULE mod = NULL;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)rip, &mod);
            char name[MAX_PATH] = "?";
            if (mod) GetModuleFileNameA(mod, name, sizeof name);
            fprintf(stderr, "[CRASH] access violation rip=%p (%s+0x%llx) %s addr=%p vm_base=%p tid=%lu\n",
                    (void*)rip, name, (unsigned long long)(rip - (uintptr_t)mod),
                    ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    (void*)fault, vm_base, GetCurrentThreadId());
            void* frames[32];
            USHORT n = RtlCaptureStackBackTrace(0, 32, frames, NULL);
            uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL);
            for (USHORT i = 0; i < n; i++)
                fprintf(stderr, "[CRASH]   #%u exe+0x%llx\n", i,
                        (unsigned long long)((uintptr_t)frames[i] - exe));
            fflush(stderr);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static bool alloc_guest_vm(void)
{
#ifdef _WIN32
    AddVectoredExceptionHandler(1, vm_commit_veh);
    /* VTX_CACHE=1: the RSX backend's cross-frame vertex cache learns which
     * guest pages were written each frame from GetWriteWatch. */
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#ifdef PORT_PPU_FASTMEM
    {   /* PS3_NULL_WRITE=0 lets null stores land, as vm_write* does. */
        const char* e = getenv("PS3_NULL_WRITE");
        DWORD old;
        if (vm_base && !(e && *e == '0') &&
            VirtualAlloc(vm_base, 0x10000, MEM_COMMIT, PAGE_READWRITE) &&
            VirtualProtect(vm_base, 0x1000, PAGE_READONLY, &old))
            s_null_ro = 1;
        static const char* const diag[] = { "PPU_RWATCH", "PPU_FORCE_READ_ADDR", "PPU_RVAL",
            "PPU_RVAL64", "PPU_HOTMAP", "PPU_HOTREAD", "PPU_SPINBT", "PPU_WVAL", "PPU_WWATCH",
            "PS3_WATCH", "PS3_NULL_SWEEP", 0 };
        for (int i = 0; diag[i]; i++)
            if (getenv(diag[i]))
                fprintf(stderr, "[vm] %s does not see inline guest accesses in a"
                                " PORT_PPU_FASTMEM build\n", diag[i]);
    }
#endif
#else
    /* No vectored exception handlers off Windows, so the arena is mapped up
     * front and lazily backed by the OS: only pages the title touches cost
     * anything. It spans the whole 32-bit space plus the guard, as on Windows.
     * It used to stop below 0xE0000000, but the raw SPU windows (local store
     * and problem-state registers, runtime/spu/spu_raw.c) live from there up.
     * Every load and store a title made into one was reported as an
     * out-of-bounds access and dropped, so a raw SPU was never loaded or
     * started, and sys_raw_spu_create, which clears the registers through
     * vm_base directly, wrote past the end of the mapping. With the whole
     * space backed, ppu_vm_size 0 also gives the loader's bounds check the
     * one-compare fast path Windows already has.
     *
     * mmap, not calloc: vm_commit() hands vm_base + addr to mprotect, which
     * takes page-aligned addresses only. glibc serves an allocation this big
     * from its own mmap chunk and returns a pointer 16 bytes past the page
     * start, so every commit failed with EINVAL and sys_memory_allocate
     * answered ENOMEM to every call. mmap's base is page-aligned and zeroed. */
    void* p = mmap(NULL, VM_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    vm_base = (p == MAP_FAILED) ? nullptr : (uint8_t*)p;
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#endif
    return vm_base != nullptr;
}

/* ---------------------------------------------------------------------------
 * Main
 * -----------------------------------------------------------------------*/
static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{
    /* Pacific Rift BCES00129: its vblank handler releases the display fence
     * after settings->interval ticks (normally two). Change that interval,
     * never timebase/sys_time. The root clock observer below selects elapsed time. Verify the handler and
     * TOC before touching this build's settings. Opt in while 60 is tested. */
    static int fps60 = -1;
    if (fps60 < 0) fps60 = motorstorm_60plus();
    if (fps60 && opd == 0x0108C588u && vm_read32(opd) == 0x00522448u &&
        vm_read32(opd + 4) == 0x010AFBE4u) {
        const uint32_t settings = vm_read32(0x010A91ACu);
        if (settings == 0x011478BCu && vm_read32(settings) == 2) {
            vm_write32(settings, 1);
            static int logged;
            if (!logged++) fprintf(stderr, "[fps60] Pacific Rift display interval 2 -> 1 (real-time clocks unchanged)\n");
        }
    }
    ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7);
}

/* Observe the root clock's existing system-time import, then let the original
 * HLE handler return unmodified real microseconds. The engine already has an
 * elapsed-time branch; its default fixed 33.333 ms step speeds up when display
 * interval alone is unlocked. Match the root update's saved caller so player,
 * replay and other independently configured clocks retain their own settings. */
extern "C" void ps3_hle_register_fast(uint32_t nid, int (*fn)(ppu_context*));
extern "C" int ps3_systime_fast(ppu_context* ctx);   /* 0 unless FAST_SYSTIME */
extern "C" int ps3_systime_fast_mode(void);
extern "C" int (*rsx_online_active)(void);   /* rsx_d3d12_backend.c, PSO_HOLD */
extern "C" const char* rsx_shader_list_text;    /* rsx_shader_warm.h */
extern "C" const char ms_shader_list[];         /* src/shader_list.cpp */
extern "C" int ms_online_active(void);          /* src/online/ms_lobby.cpp */
static int motorstorm_clock_observe(ppu_context* ctx);
/* Fair job-mutex handoff (MOTORSTORM_SYNC_FAIR, default OFF, =1 enables; A/B on 4E: 21.0 vs 22.8 ctl, no gain).
 * The main thread takes the job-system cellSyncMutex (0x16218D00 in a race) in
 * a guest loop: TryLock, usleep(1), retry. SPU jobs take the same mutex with a
 * ticket (GETLLAR/PUTLLC), and 2-5 of them are usually queued, so TryLock --
 * which only wins when the queue is empty -- failed for ~1.1 s of every 10 s
 * on 4 E-cores. The loop exits only on success, so at those call sites a
 * ticket Lock means the same thing, and main gets its turn in order. */
extern "C" int32_t cellSyncMutexLock(void* mutex);
static int motorstorm_sync_trylock_fair(ppu_context* ctx)
{
    const uint32_t lr = (uint32_t)ctx->lr;
    if (lr != 0x00A48B4Cu && lr != 0x00A49AD4u && lr != 0x00A48364u) return 0;
    const uint32_t ea = (uint32_t)ctx->gpr[3];
    if (!ea || (ea & 3)) return 0;
    ctx->gpr[3] = (uint64_t)(int64_t)cellSyncMutexLock((void*)(uintptr_t)ea);
    return 1;
}
extern "C" uint64_t ps3_system_time_us(void);
extern "C" void ppu_gcm_pump(void);
/* Camera stutter at 60 fps: the clocks stepped on raw elapsed time (17.3, 16.1,
 * 19.0 ms...) while every frame is shown for a whole number of 16.667 ms
 * vblanks, so motion per shown frame wobbled. Hand the switched clocks time
 * that advances in whole vblanks, rounding the real elapsed time so the error
 * never exceeds half a vblank: a frame that misses a vblank steps 33.3 ms,
 * exactly as long as it stays on screen. MOTORSTORM_DT_SNAP=0 turns it off.
 * The vblank is the monitor's (motorstorm_beat_hz); with VSync off a frame is shown at once, so time is the real time. */
static int motorstorm_dt_snap(ppu_context* ctx)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("MOTORSTORM_DT_SNAP"); on = !(e && e[0] == '0'); }
    if (!on || ctx->lr != 0x00435F50u) return 0;
    const uint32_t clock = (uint32_t)ctx->gpr[28];
    if (clock < 0x10000028u || clock >= 0x30000000u) return 0;
    const uint32_t settings = vm_read32(clock + 0x18u);
    if (settings != clock - 0x28u || vm_read32(settings + 0x1Cu) != 1u) return 0;
    struct Snap { uint32_t clock; uint64_t shown; double frac; };
    static Snap snaps[8];
    Snap* s = nullptr;
    for (Snap& e : snaps) if (e.clock == clock) { s = &e; break; }
    const uint64_t real = ps3_system_time_us();
    if (!s) { static unsigned next; s = &snaps[next++ & 7u]; *s = Snap{clock, real, 0.0}; }
    /* diff: how far real time is past the expected next vblank. Step one
     * vblank while it stays within 3/4 of a vblank either way (hysteresis, so
     * a steady 60 fps steps exactly 16.667 ms every frame); otherwise catch up
     * in whole vblanks, or hold one frame. Time never runs backwards. */
    const double hz = motorstorm_beat_hz(); const int64_t vb = (int64_t)(1e6 / hz);
    if (hz >= 1000) {                                    /* no vblanks to keep to */
        if (real > s->shown) s->shown = real;
        if (ps3_systime_fast_mode() != 2) ppu_gcm_pump();
        ctx->gpr[3] = s->shown;
        return 1;
    }
    const int64_t diff = (int64_t)(real - s->shown) - vb;
    static unsigned resyncs, holds, catchups;
    if (diff > 250000 || diff < -250000) {               /* pause, load or first call */
        if (real > s->shown) s->shown = real;
        resyncs++;
    } else {
        int64_t k = 1;
        if (diff > vb * 3 / 4) { k = 1 + (diff + vb / 2) / vb; catchups++; }
        else if (diff < -vb * 3 / 4) { k = 0; holds++; }
        s->frac += (double)k * 1000000.0 / hz;   /* whole microseconds, the rest kept */
        const uint64_t us = (uint64_t)s->frac; s->shown += us; s->frac -= (double)us;
    }
    { static unsigned n; if (!(++n % 1200)) fprintf(stderr, "[dtsnap] clock %08X drift %lld us resync %u hold %u catchup %u\n",
          clock, (long long)(real - s->shown), resyncs, holds, catchups); }
    if (ps3_systime_fast_mode() != 2) ppu_gcm_pump();
    ctx->gpr[3] = s->shown;
    return 1;
}
/* cellNetCtlGetState when offline (no PS3_NET_ONLINE). The runtime fails the
 * call, which LBP needs, but MotorStorm's online connect step (func_002A3CC4,
 * returns to 0x002A3D60) takes a failed call as "ask again" and the screen
 * stays on "communicating with server". A console with no network answers OK,
 * Disconnected, and then the step gives up and the game says so. Only that
 * call site gets it; the others keep the runtime's answer. */
extern "C" int ps3_netctl_online(void);
extern "C" int ms_lobby_start(void);   /* src/online/ms_lobby.cpp */
static int motorstorm_netctl_state(ppu_context* ctx)
{
    static uint32_t seen[8];
    const uint32_t lr = (uint32_t)ctx->lr;
    for (int i = 0; i < 8; i++) {
        if (seen[i] == lr) break;
        if (!seen[i]) { seen[i] = lr; fprintf(stderr, "[netctl] GetState called from 0x%08X\n", lr); break; }
    }
    if (lr != 0x002A3D60u || ps3_netctl_online()) return 0;
    const uint32_t state = (uint32_t)ctx->gpr[3];
    if (state < 0x10000u) return 0;
    vm_write32(state, 0);                       /* CELL_NET_CTL_STATE_Disconnected */
    ctx->gpr[3] = 0;
    static int said;
    if (!said++) fprintf(stderr, "[netctl] offline: online connect step told Disconnected\n");
    return 1;
}

/* MS_IDLE_YIELD (default 0): the game's task scheduler (func_005346A8) polls
 * for work and, when an iteration found none, re-reads the clock (wrapper
 * 0x00435EB0, called from 0x00534FE0) and polls again until ~11 ms have
 * passed: ~2.7M polls a second on the main thread, ~23% of its samples on the
 * PC (2026-12-10). The poll answers the same; only the host thread gives its
 * core away between polls. 1: SwitchToThread per poll. 2: once polls arrive
 * back to back (no work between them), a 50 us high-resolution sleep. */
static void motorstorm_idle_yield(ppu_context* ctx)
{
    static int mode = -1;
    if (mode < 0) { const char* e = getenv("MS_IDLE_YIELD"); mode = e ? atoi(e) : 0; }
    if (!mode || (uint32_t)ctx->lr != 0x00435EC8u) return;
    if ((uint32_t)vm_read64(ctx->gpr[1] + 0xA0u) != 0x00534FE4u) return;
    if (mode == 1) { SwitchToThread(); return; }
    static thread_local LARGE_INTEGER last; static thread_local unsigned run;
    static thread_local HANDLE tmr; static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const long long gap_us = (now.QuadPart - last.QuadPart) * 1000000 / freq.QuadPart;
    last = now;
    run = gap_us < 20 ? run + 1 : 0;
    if (run < 32) return;
    if (!tmr) tmr = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due; due.QuadPart = -10LL * 50;
    if (tmr && SetWaitableTimer(tmr, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(tmr, INFINITE);
    else SwitchToThread();
    QueryPerformanceCounter(&last);
}
static int motorstorm_systime(ppu_context* ctx)
{
    motorstorm_idle_yield(ctx);
    return ps3_systime_fast(ctx);
}
static int motorstorm_clock_observer(ppu_context* ctx)
{
    motorstorm_idle_yield(ctx);
    motorstorm_clock_observe(ctx);
    if (motorstorm_dt_snap(ctx)) return 1;
    return ps3_systime_fast(ctx);   /* 0: the original system-time handler */
}
static int motorstorm_clock_observe(ppu_context* ctx)
{
    if (ctx->lr != 0x00435F50u || vm_read32(0x0108C588u) != 0x00522448u ||
        vm_read32(0x0108C58Cu) != 0x010AFBE4u) return 0;
    const uint32_t sp = (uint32_t)ctx->gpr[1];
    const uint32_t clock = (uint32_t)ctx->gpr[28];
    /* Two callers drive fixed-step clocks: the root update (sp+D0 0x00082D10)
     * and the race/world clock (0x001F76F8, e.g. 0x16B66490). Left fixed, the
     * race clock steps 33.333 ms per frame, so at 60 fps gameplay ran at 2x.
     * CLOCK_ALL=1 (diagnostic) switches every matching clock regardless. */
    static int call = -1; if (call < 0) { const char* e = getenv("CLOCK_ALL"); call = e && e[0] == '1'; }
    if (sp < 0x00010000u || sp > 0xFFFFFE00u || clock < 0x10000028u || clock >= 0x30000000u) return 0;
    /* MS_CLOCK_LOG=1 (diagnostic): log every distinct clock reaching here once. */
    { static int lg = -1; if (lg < 0) { const char* e = getenv("MS_CLOCK_LOG"); lg = e && e[0] == '1'; }
      if (lg) { static uint32_t seen[64]; static int n;
        bool f = false; for (int i = 0; i < n; i++) if (seen[i] == clock) { f = true; break; }
        if (!f && n < 64) { seen[n++] = clock; const uint32_t st = vm_read32(clock + 0x18u);
          fprintf(stderr, "[clocklog] clock 0x%08X settings 0x%08X step %llu hz %u scale %08X div %u mode %u sp+D0=%08llX\n",
                  clock, st, (unsigned long long)vm_read64(st), vm_read32(st + 0x10u), vm_read32(st + 0x14u),
                  vm_read32(st + 0x18u), vm_read32(st + 0x1Cu), (unsigned long long)vm_read64(sp + 0xD0u)); } } }
    { const uint64_t d0 = vm_read64(sp + 0xD0u);
      if (!call && d0 != 0x00082D10u && d0 != 0x001F76F8u) return 0; }
    const uint32_t settings = vm_read32(clock + 0x18u);
    if (settings != clock - 0x28u || vm_read64(settings) != 33333u ||
        vm_read32(settings + 0x10u) != 60u || vm_read32(settings + 0x14u) != 0x3F800000u ||
        vm_read32(settings + 0x18u) != 2u || vm_read32(settings + 0x1Cu) != 0u) return 0;
    vm_write32(settings + 0x1Cu, 1u);
    fprintf(stderr, "[fps60] root clock 0x%08X settings 0x%08X sp+D0=%08llX: fixed 33.333 ms -> elapsed time\n",
            clock, settings, (unsigned long long)vm_read64(sp + 0xD0u));
    return 0; /* Continue through the original system-time handler. */
}

/* Water rings (FP 0x022CD401) are spawned by guest 0x0039E60C once per
 * rendered frame per emitter, each record living ~0.6-2.5 s. At 60 fps twice
 * as many overlapping alpha rings stack up and read as extra white rings.
 * Under MOTORSTORM_FPS=60 let spawns through only on frames that start a new
 * 1/30 s bucket of the pool's own clock (obj+0x44), matching the 30 fps look.
 * Returns nonzero to skip the call (same as the function's full-pool exit). */
extern "C" int motorstorm_ring_spawn_skip(ppu_context* ctx)
{
    static int fps60 = -1;
    if (fps60 < 0) { const char* e = getenv("MOTORSTORM_FPS"); const char* o = getenv("RING_GATE");
                     fps60 = e && atoi(e) >= 60 && !(o && o[0] == '0'); }
    if (!fps60) return 0;
    const uint32_t obj = (uint32_t)ctx->gpr[3];
    if (obj < 0x00010000u || obj >= 0xF0000000u) return 0;
    uint32_t bits = vm_read32(obj + 0x44u); float now; memcpy(&now, &bits, 4);
    if (!(now >= 0.0f && now < 1.0e7f)) return 0;
    struct Slot { uint32_t obj; float now; int64_t bucket; int allow; };
    static Slot slots[64];
    Slot* s = nullptr;
    for (Slot& e : slots) if (e.obj == obj) { s = &e; break; }
    if (!s) { static unsigned next; s = &slots[next++ & 63u]; *s = Slot{obj, -1.0f, INT64_MIN, 1}; }
    if (now != s->now) {
        s->now = now;
        const int64_t bucket = (int64_t)floor((double)now * 30.0 + 0.25);
        s->allow = bucket != s->bucket;
        if (s->allow) s->bucket = bucket;
    }
    return !s->allow;
}

#ifdef _WIN32
/* ---- GitHub #11: water drag at 60 fps. MS_WATER_LOG=<file> (diagnostic):
 * ms2Physics vtable slots 0x158/0x15C (func_008CF818 body drag + flow coeff,
 * func_008D11F8 wheel drag) are wrapped to log their callers and values, and
 * a host thread logs the player Competitor's position (+0x3D0) on change.
 * MS_WATER_SCALE_B / MS_WATER_SCALE_W (with the log on) multiply the body /
 * wheel drag the getters return, to make one of them dominate a test. */
extern "C" uint32_t ms_player_competitor(void);
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
static FILE* g_wlog;
static CRITICAL_SECTION g_wlog_cs;
static float ms_f32(uint32_t ea) { const uint32_t b = vm_read32(ea); float f; memcpy(&f, &b, 4); return f; }
static void ms_water_note(const char* tag, ppu_context* ctx, uint32_t lr, uint32_t r3, uint32_t r4, float a, float b)
{
    if (!g_wlog) return;
    uint32_t chain[4] = {}; uint32_t sp = (uint32_t)ctx->gpr[1];
    static int walk = -1; if (walk < 0) { const char* e = getenv("MS_WATER_CHAIN"); walk = e && e[0] == '1'; }
    for (int i = 0; walk && i < 4 && sp >= 0x10000u && sp < 0xF0000000u; i++) {
        sp = (uint32_t)vm_read64(sp); if (sp < 0x10000u || sp >= 0xF0000000u) break;
        chain[i] = (uint32_t)vm_read64(sp + 0x10u);
    }
    /* Which Competitor field leads to this physics object? Search the player's
     * Competitor and one pointer level below it, once per object seen. */
    static uint32_t seen[256]; static unsigned nseen;
    bool fresh = true;
    for (unsigned i = 0; i < nseen; i++) if (seen[i] == r4) { fresh = false; break; }
    const uint32_t comp = ms_player_competitor();
    char path[64] = "";
    if (fresh && comp && nseen < 256) {
        seen[nseen++] = r4;
        for (uint32_t o = 0; o < 0x2400u && !path[0]; o += 4) {
            const uint32_t w = vm_read32(comp + o);
            if (w == r4) { snprintf(path, sizeof path, "+%X", o); break; }
            if (w < 0x10000000u || w >= 0x30000000u || (w & 3)) continue;
            for (uint32_t q = 0; q < 0x400u; q += 4)
                if (vm_read32(w + q) == r4) { snprintf(path, sizeof path, "+%X+%X", o, q); break; }
        }
    }
    EnterCriticalSection(&g_wlog_cs);
    if (path[0]) fprintf(g_wlog, "M\t%llu\t%s\t%08X\t%08X\n", (unsigned long long)ps3_system_time_us(), tag, r4, comp), fprintf(g_wlog, "M\tpath %s\n", path);
    fprintf(g_wlog, "%s\t%llu\t%08X\t%08X\t%08X\t%.6g\t%.6g\t%08X\t%08X\t%08X\t%08X\n", tag,
            (unsigned long long)ps3_system_time_us(), lr, r3, r4, a, b, chain[0], chain[1], chain[2], chain[3]);
    LeaveCriticalSection(&g_wlog_cs);
}
static void ms_water_body_hook(ppu_context* ctx)
{
    const uint32_t lr = (uint32_t)ctx->lr, r3 = (uint32_t)ctx->gpr[3], r4 = (uint32_t)ctx->gpr[4];
    const uint32_t r5 = (uint32_t)ctx->gpr[5], r6 = (uint32_t)ctx->gpr[6];
    { static int n; if (n++ < 3) fprintf(stderr, "[water] body hook lr %08X r3 %08X r4 %08X r5 %08X r6 %08X\n", lr, r3, r4, r5, r6); }
    func_008CF818(ctx);
    while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
    { static float k = -1.0f; if (k < 0.0f) { const char* e = getenv("MS_WATER_SCALE_B"); k = e ? (float)atof(e) : 1.0f; }
      if (k != 1.0f) { const float d = ms_f32(r5) * k; uint32_t b; memcpy(&b, &d, 4); vm_write32(r5, b); } }
    ms_water_note("B", ctx, lr, r3, r4, ms_f32(r5), ms_f32(r6));
}
static void ms_water_wheel_hook(ppu_context* ctx)
{
    const uint32_t lr = (uint32_t)ctx->lr, r3 = (uint32_t)ctx->gpr[3], r4 = (uint32_t)ctx->gpr[4];
    { static int n; if (n++ < 3) fprintf(stderr, "[water] wheel hook lr %08X r3 %08X r4 %08X\n", lr, r3, r4); }
    func_008D11F8(ctx);
    while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
    { static float k = -1.0f; if (k < 0.0f) { const char* e = getenv("MS_WATER_SCALE_W"); k = e ? (float)atof(e) : 1.0f; }
      if (k != 1.0f) ctx->fpr[1] = (double)(float)(ctx->fpr[1] * k); }
    ms_water_note("W", ctx, lr, r3, r4, (float)ctx->fpr[1], 0.0f);
}
static DWORD WINAPI ms_water_pos_thread(LPVOID)
{
    float last[3] = {};
    for (unsigned n = 1;; n++) {
        Sleep(1);
        if (!(n % 500)) { EnterCriticalSection(&g_wlog_cs); fflush(g_wlog); LeaveCriticalSection(&g_wlog_cs); }
        const uint32_t c = ms_player_competitor();
        if (!c) continue;
        const float p[3] = { ms_f32(c + 0x3D0u), ms_f32(c + 0x3D4u), ms_f32(c + 0x3D8u) };
        if (!memcmp(p, last, sizeof p)) continue;
        memcpy(last, p, sizeof p);
        EnterCriticalSection(&g_wlog_cs);
        fprintf(g_wlog, "P\t%llu\t%08X\t%.4f\t%.4f\t%.4f\n", (unsigned long long)ps3_system_time_us(), c, p[0], p[1], p[2]);
        LeaveCriticalSection(&g_wlog_cs);
    }
}
/* MS_WATER_DV=1 (with the log): around each buoyancy applyAction, log which
 * 16-byte fields of the action's entity (*(action+0x18)) changed and how, so
 * the per-step velocity change it makes can be summed per second. */
static void ms_water_dv_call(ppu_context* ctx, const char* tag, void (*fn)(ppu_context*))
{
    const uint32_t act = (uint32_t)ctx->gpr[3], si = (uint32_t)ctx->gpr[4];
    const uint32_t ent = vm_read32(act + 0x18u);
    const bool ok = g_wlog && ent >= 0x10000u && ent < 0xF0000000u;
    uint32_t before[0x100];
    if (ok) for (uint32_t i = 0; i < 0x100u; i++) before[i] = vm_read32(ent + i * 4u);
    fn(ctx);
    while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
    if (!ok) return;
    char line[1024]; int n = snprintf(line, sizeof line, "%s\t%llu\t%08X\t%08X\t%.6f", tag,
        (unsigned long long)ps3_system_time_us(), act, ent, ms_f32(si + 0x20u));
    int nv = 0;
    for (uint32_t v = 0; v < 0x40u && nv < 6; v++) {
        bool ch = false;
        for (uint32_t k = 0; k < 4; k++) if (vm_read32(ent + (v * 4u + k) * 4u) != before[v * 4u + k]) ch = true;
        if (!ch) continue;
        nv++;
        float b[3], a[3];
        for (uint32_t k = 0; k < 3; k++) { memcpy(&b[k], &before[v * 4u + k], 4); a[k] = ms_f32(ent + (v * 4u + k) * 4u); }
        n += snprintf(line + n, sizeof line - n, "\t%X:%.5g,%.5g,%.5g>%.5g,%.5g,%.5g", v * 16u, b[0], b[1], b[2], a[0], a[1], a[2]);
    }
    EnterCriticalSection(&g_wlog_cs);
    fprintf(g_wlog, "%s\n", line);
    LeaveCriticalSection(&g_wlog_cs);
}
static void ms_water_dv_body(ppu_context* ctx) { ms_water_dv_call(ctx, "DB", func_002F9DF0); }
static void ms_water_dv_wheel(ppu_context* ctx) { ms_water_dv_call(ctx, "DW", func_002F87C8); }
static void ms_water_log_init(void)
{
    const char* path = getenv("MS_WATER_LOG");
    if (!path || !*path) return;
    g_wlog = fopen(path, "w");
    if (!g_wlog) return;
    setvbuf(g_wlog, nullptr, _IOFBF, 1 << 20);
    InitializeCriticalSection(&g_wlog_cs);
    ppu_register_function(0x008CF818u, ms_water_body_hook);
    ppu_register_function(0x008D11F8u, ms_water_wheel_hook);
    if (getenv("MS_WATER_DV")) {
        ppu_register_function(0x002F9DF0u, ms_water_dv_body);
        ppu_register_function(0x002F87C8u, ms_water_dv_wheel);
    }
    CreateThread(NULL, 0, ms_water_pos_thread, NULL, 0, NULL);
    fprintf(stderr, "[water] logging to %s\n", path);
}
#endif

/* ---------------------------------------------------------------------------
 * Running the guest
 * -----------------------------------------------------------------------*/
#if defined(__APPLE__)
/* AppKit only runs on the process's main thread. The Metal backend creates
 * its window and pumps its events with dispatch_sync onto the main queue
 * when it is called from any other thread, as it is from the frame clock.
 * With the guest on the main thread nothing ever serviced that queue: the
 * frame clock blocked in its first rsx_backend_init, no vblank or flip was
 * ever delivered and the FIFO never drained. A title that waits for a flip
 * hangs there. So the guest runs on a thread of its own, with the same
 * 256 MB host stack every guest thread gets (sys_ppu_thread.c), and the
 * main thread turns the run loop until ppu_run returns. Headless runs never
 * touch the main queue, which is why CI does not see the difference. */
struct guest_run { uint32_t entry, stack_top; int rc; volatile int done; };

static void* guest_thread(void* arg)
{
    guest_run* g = (guest_run*)arg;
    g->rc = ppu_run(g->entry, g->stack_top);
    __atomic_store_n(&g->done, 1, __ATOMIC_RELEASE);
    CFRunLoopStop(CFRunLoopGetMain());
    return nullptr;
}

static int run_guest(uint32_t entry, uint32_t stack_top)
{
    static guest_run g;
    g.entry = entry; g.stack_top = stack_top; g.rc = 0; g.done = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u * 1024u * 1024u);
    pthread_t th;
    int err = pthread_create(&th, &attr, guest_thread, &g);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        fprintf(stderr, "[boot] could not start the guest thread (%d)\n", err);
        return -1;
    }
    /* Short slices: CFRunLoopStop only ends a run that is already going. */
    while (!__atomic_load_n(&g.done, __ATOMIC_ACQUIRE))
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    pthread_join(th, nullptr);
    return g.rc;
}
#else
static int run_guest(uint32_t entry, uint32_t stack_top) { return ppu_run(entry, stack_top); }
#endif

#ifdef _WIN32
#include <tlhelp32.h>
#include <vector>
extern "C" volatile unsigned long g_gcm_drain_tid, g_d3d_worker_tid;
#include <algorithm>
#include <functional>
/* TWATCH debug: a hardware write watch (DR0) on one guest word, armed from
 * rsx_commands.c. Each hit logs the host RIP and the lifted guest function
 * whose host code holds it (nearest lower entry in function_table). */
extern "C" void (*g_dbg_watch_arm)(unsigned);
extern "C" volatile uint32_t g_cap_req_min, g_cap_req_n, g_cap_req_stride;
static uint64_t s_watch_host;
static std::pair<uintptr_t, const func_entry*>* s_fsorted;
static size_t s_fcount;
static volatile LONG s_watch_hits;
static const func_entry* host_to_guest(uintptr_t rip)
{
    size_t lo = 0, hi = s_fcount;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (s_fsorted[m].first <= rip) lo = m + 1; else hi = m; }
    return lo ? s_fsorted[lo - 1].second : NULL;
}
/* rwatch (debug console): read/write watches on up to two guest dwords
 * (DR0/DR1). Logs each distinct host RIP once, with its exe offset (for
 * MotorStormPR.map) and the nearest lifted guest function. */
static uint64_t s_rw_host[2];
static uintptr_t s_rw_seen[64];
static volatile LONG s_rw_nseen, s_rw_hits;
static LONG WINAPI rwatch_veh(EXCEPTION_POINTERS* ep)
{
    DWORD64 dr6 = ep->ContextRecord->Dr6;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(dr6 & 3) || !s_rw_host[0])
        return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Dr6 = 0;
    int slot = (dr6 & 1) ? 0 : 1;
    uintptr_t rip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    LONG h = InterlockedIncrement(&s_rw_hits);
    if (h > 200000) { ep->ContextRecord->Dr7 &= ~0xFull; return EXCEPTION_CONTINUE_EXECUTION; }
    const ppu_context* watch_ctx = NULL;
    const DWORD64 possible_ctx[] = {ep->ContextRecord->Rbx, ep->ContextRecord->Rsi,
            ep->ContextRecord->Rdi, ep->ContextRecord->R12, ep->ContextRecord->R13,
            ep->ContextRecord->R14, ep->ContextRecord->R15};
        for (unsigned ci = 0; ci < sizeof possible_ctx / sizeof possible_ctx[0]; ci++) {
            const uintptr_t ptr = (uintptr_t)possible_ctx[ci];
            MEMORY_BASIC_INFORMATION mi;
            if (!ptr || (ptr & 7u) || !VirtualQuery((void*)ptr, &mi, sizeof mi) ||
                mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
                ptr + sizeof(ppu_context) > (uintptr_t)mi.BaseAddress + mi.RegionSize) continue;
            const ppu_context* c = (const ppu_context*)ptr;
            if (c->gpr[2] != 0x0109FBF0u && c->gpr[2] != 0x010AFBE4u) continue;
            watch_ctx = c;
            break;
        }
    static int clock_only = -1;
    if (clock_only < 0) clock_only = getenv("RWATCH_CLOCK") ? 1 : 0;
    if (clock_only && (!watch_ctx || (watch_ctx->lr != 0x002160A0u &&
        watch_ctx->lr != 0x002160B0u && watch_ctx->lr != 0x00336544u)))
        return EXCEPTION_CONTINUE_EXECUTION;
    const uintptr_t key = rip ^ (watch_ctx ? (uintptr_t)watch_ctx->lr << 32 : 0);
    LONG n = s_rw_nseen;
    for (LONG i = 0; i < n && i < 64; i++) if (s_rw_seen[i] == key) return EXCEPTION_CONTINUE_EXECUTION;
    LONG k = InterlockedIncrement(&s_rw_nseen) - 1;
    if (k < 64) {
        s_rw_seen[k] = key;
        const func_entry* fe = host_to_guest(rip);
        uint32_t be = _byteswap_ulong(*(volatile uint32_t*)s_rw_host[slot]); float v; memcpy(&v, &be, 4);
        fprintf(stderr, "[RWATCH] dr%d guest=0x%08llX rip=exe+0x%llx func_%08llX+0x%llx val=%08X (%.4f) hit=%ld tid=%lu\n", slot,
                (unsigned long long)(s_rw_host[slot] - (uint64_t)(uintptr_t)vm_base),
                (unsigned long long)(rip - (uintptr_t)GetModuleHandleA(NULL)),
                fe ? (unsigned long long)fe->addr : 0ull, fe ? (unsigned long long)(rip - (uintptr_t)fe->func) : 0ull,
                be, v, h, GetCurrentThreadId());
        if (watch_ctx) {
            fprintf(stderr, "[RWATCH-ctx] r3=%08X r20=%08X r28=%08X r29=%08X r31=%08X f1=%.9f lr=%08X tid=%u sp=%08X\n",
                (unsigned)watch_ctx->gpr[3], (unsigned)watch_ctx->gpr[20], (unsigned)watch_ctx->gpr[28],
                (unsigned)watch_ctx->gpr[29], (unsigned)watch_ctx->gpr[31], watch_ctx->fpr[1], (unsigned)watch_ctx->lr,
                (unsigned)watch_ctx->thread_id, (unsigned)watch_ctx->gpr[1]);
            /* Lifted leaf bodies can end the native unwind before the caller.
             * Follow the guest backchain too, using bounded host reads so a
             * stale/partial frame only truncates this explicit diagnostic. */
            uint64_t guest_sp = (uint32_t)watch_ctx->gpr[1];
            fprintf(stderr, "[RWATCH-gueststack] tid=%u lr=%08X", (unsigned)watch_ctx->thread_id, (unsigned)watch_ctx->lr);
            for (int depth = 0; depth < 8; ++depth) {
                uint64_t raw_next = 0, raw_lr = 0; SIZE_T got = 0;
                if (guest_sp < 0x10000u || guest_sp > 0xFFFFFFE0u || (guest_sp & 15u) ||
                    !ReadProcessMemory(GetCurrentProcess(), vm_base + guest_sp, &raw_next, sizeof raw_next, &got) || got != sizeof raw_next) break;
                const uint64_t next = __builtin_bswap64(raw_next);
                if (next <= guest_sp || next > 0xFFFFFFE0u || next - guest_sp > 0x1000000u || (next & 15u) ||
                    !ReadProcessMemory(GetCurrentProcess(), vm_base + next + 0x10u, &raw_lr, sizeof raw_lr, &got) || got != sizeof raw_lr) break;
                fprintf(stderr, " %08llX", (unsigned long long)__builtin_bswap64(raw_lr));
                guest_sp = next;
            }
            fprintf(stderr, "\n");
        }
        /* Unwind the interrupted thread, rather than the handler's own stack,
         * so a shared conversion helper can be traced back to its caller. */
        CONTEXT walk = *ep->ContextRecord;
        fprintf(stderr, "[RWATCH-stack]");
        for (int depth = 0; depth < 6 && walk.Rip && walk.Rsp; depth++) {
            const func_entry* caller = host_to_guest((uintptr_t)walk.Rip);
            fprintf(stderr, " exe+0x%llx/func_%08llX",
                (unsigned long long)(walk.Rip - (uintptr_t)GetModuleHandleA(NULL)),
                caller ? (unsigned long long)caller->addr : 0ull);
            DWORD64 image_base = 0, establisher = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(walk.Rip, &image_base, NULL);
            if (!rf) break;
            PVOID handler_data = NULL;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, walk.Rip, rf, &walk,
                             &handler_data, &establisher, NULL);
        }
        fprintf(stderr, "\n");
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static DWORD WINAPI rwatch_arm_thread(LPVOID)
{
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te; int armed = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
        if (!h) continue;
        if (SuspendThread(h) != (DWORD)-1) {
            CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(h, &c)) {
                c.Dr0 = s_rw_host[0]; c.Dr1 = s_rw_host[1] ? s_rw_host[1] : s_rw_host[0];
                /* L0/L1, read-or-write (RW=3), 4 bytes (LEN=3) */
                c.Dr7 = (c.Dr7 & ~0xFF000Full) | 1ull | 4ull | (0xFull << 16) | (0xFull << 20);
                if (SetThreadContext(h, &c)) armed++;
            }
            ResumeThread(h);
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    fprintf(stderr, "[RWATCH] armed on %d threads\n", armed);
    return 0;
}
static LONG WINAPI watch_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Dr6 = 0;
    LONG n = InterlockedIncrement(&s_watch_hits);
    if (n <= 24) {
        uintptr_t rip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
        const func_entry* fe = host_to_guest(rip);
        uint32_t raw = *(volatile uint32_t*)s_watch_host;
        uint32_t be = _byteswap_ulong(raw); float v; memcpy(&v, &be, 4);
        fprintf(stderr, "[TWATCH] hit %ld rip=%p (+0x%llx) guest=0x%08llX %s val=%.5f raw=%08X tid=%lu\n", n, (void*)rip,
                fe ? (unsigned long long)(rip - (uintptr_t)fe->func) : 0ull, fe ? (unsigned long long)fe->addr : 0ull,
                fe && fe->name ? fe->name : "?", v, be, GetCurrentThreadId());
    }
    if (n == 24) {   /* enough: clear DR7 on this thread so the game runs on */
        ep->ContextRecord->Dr7 = 0;
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static DWORD WINAPI watch_arm_thread(LPVOID)
{
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te; int armed = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
        if (!h) continue;
        if (SuspendThread(h) != (DWORD)-1) {
            CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(h, &c)) {
                c.Dr0 = s_watch_host;
                c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1ull | (1ull << 16) | (3ull << 18);  /* L0, write, 4 bytes */
                if (SetThreadContext(h, &c)) armed++;
            }
            ResumeThread(h);
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    fprintf(stderr, "[TWATCH] armed on %d threads\n", armed);
    return 0;
}
static void dbg_watch_arm(unsigned guest)
{
    s_fcount = (size_t)function_table_count;
    s_fsorted = new std::pair<uintptr_t, const func_entry*>[s_fcount];
    for (size_t i = 0; i < s_fcount; i++) s_fsorted[i] = { (uintptr_t)function_table[i].func, &function_table[i] };
    std::sort(s_fsorted, s_fsorted + s_fcount, [](auto& a, auto& b) { return a.first < b.first; });
    s_watch_host = (uint64_t)(uintptr_t)(vm_base + guest);
    fprintf(stderr, "[TWATCH] arming write watch on guest 0x%08X\n", guest);
    AddVectoredExceptionHandler(1, watch_veh);
    HANDLE t = CreateThread(NULL, 0, watch_arm_thread, NULL, 0, NULL);
    WaitForSingleObject(t, INFINITE); CloseHandle(t);
}

/* PS3_DEBUG=<file>: a cut-down copy of boot_main.cpp's debug console. Write
 * `threads` (or `mem <hex> [len]`) into <file>; the answer is appended to
 * <file>.out and stderr. `threads` lists the HLE each guest thread is inside,
 * every guest thread's lr, and each host thread's RIP plus the lifted
 * functions found on its host stack. Formatting while a thread is suspended
 * goes into a buffer only: that thread may hold the CRT stream lock. */
extern "C" const char* g_hle_inflight[];    /* ppu_hle.cpp; 64 entries */
extern "C" void ppu_report_guest_lrs(void); /* ppu_loader.cpp; to stderr */
extern "C" void sys_event_dump_queues(void); /* sys_event.c; to stderr */
extern "C" void spu_taskset_dump_signals(void); /* spu_workload.c; to stderr */
static char   s_dbg_buf[1 << 20];
static size_t s_dbg_n;
static void dbg_put(const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(s_dbg_buf + s_dbg_n, sizeof s_dbg_buf - s_dbg_n, fmt, ap);
    va_end(ap);
    if (n > 0) s_dbg_n = (std::min)(s_dbg_n + (size_t)n, sizeof s_dbg_buf - 1);
}
static void dbg_sort_funcs(void)
{
    if (s_fsorted) return;
    s_fcount = (size_t)function_table_count;
    s_fsorted = new std::pair<uintptr_t, const func_entry*>[s_fcount];
    for (size_t i = 0; i < s_fcount; i++) s_fsorted[i] = { (uintptr_t)function_table[i].func, &function_table[i] };
    std::sort(s_fsorted, s_fsorted + s_fcount, [](auto& a, auto& b) { return a.first < b.first; });
}
static void dbg_threads(HMODULE self)
{
    dbg_sort_funcs();
    for (unsigned t = 0; t < 64u; t++)
        if (g_hle_inflight[t]) dbg_put("  guest-tid %-3u inside %s\n", t, g_hle_inflight[t]);
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!th) continue;
        SuspendThread(th);
        CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(th, &ctx)) {
            HMODULE m = NULL;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)ctx.Rip, &m);
            char path[MAX_PATH] = "?";
            if (m) GetModuleFileNameA(m, path, sizeof path);
            const char* base = strrchr(path, '\\');
            dbg_put("  hosttid %5lu rip in %s+0x%llX\n", (unsigned long)te.th32ThreadID, base ? base + 1 : path,
                    (unsigned long long)(ctx.Rip - (uintptr_t)m));
            /* Lifted functions whose host code holds a return address on this
             * stack (stack-scan hits: some false positives). */
            MEMORY_BASIC_INFORMATION mbi;
            const uint64_t* sp = (const uint64_t*)ctx.Rsp;
            if (VirtualQuery(sp, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
                !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                size_t maxk = (std::min<size_t>)(((uintptr_t)mbi.BaseAddress + mbi.RegionSize - (uintptr_t)sp) / 8,
                                               0x200000 / 8);
                int found = 0;
                for (size_t k = 0; k < maxk && found < 24; k++) {
                    const func_entry* fe = host_to_guest((uintptr_t)sp[k]);
                    if (!fe || fe == s_fsorted[s_fcount - 1].second || sp[k] - (uintptr_t)fe->func > 0x4000) continue;
                    dbg_put("      func_%08X+0x%llX\n", (unsigned)fe->addr,
                            (unsigned long long)(sp[k] - (uintptr_t)fe->func));
                    found++;
                }
            }
        }
        ResumeThread(th);
        CloseHandle(th);
    }
    CloseHandle(snap);
}
static DWORD WINAPI dbg_console(LPVOID param)
{
    const char* path = (const char*)param;
    char outpath[1024]; snprintf(outpath, sizeof outpath, "%s.out", path);
    HMODULE self = GetModuleHandleA(NULL);
    fprintf(stderr, "[dbg] console on '%s'\n", path);
    for (;;) {
        Sleep(200);
        FILE* f = fopen(path, "rb");
        if (!f) continue;
        char cmd[256] = {0};
        bool got = fgets(cmd, sizeof cmd, f) != NULL;
        fclose(f);
        if (!got) continue;
        if (char* nl = strpbrk(cmd, "\r\n")) *nl = 0;
        if (!cmd[0]) continue;
        if (FILE* t = fopen(path, "wb")) fclose(t);
        s_dbg_n = 0; s_dbg_buf[0] = 0;
        dbg_put("\n[dbg] > %s  (t=%llu ms)\n", cmd, (unsigned long long)GetTickCount64());
        unsigned a = 0, b = 0;
        if (!strncmp(cmd, "threads", 7)) {
            fprintf(stderr, "[dbg] guest threads, by guest lr:\n");
            ppu_report_guest_lrs();
            sys_event_dump_queues();
            spu_taskset_dump_signals();
            dbg_threads(self);
        } else if (!strncmp(cmd, "clock-settings", 14)) {
            /* Read-only diagnostic: find fixed-step settings in committed
             * guest RAM. Never touch reserved/guard pages (the VM commits on
             * fault), and never change the running clocks. */
            const uintptr_t base = (uintptr_t)vm_base;
            const uint64_t limit = 0x30000000ull;
            unsigned matches = 0;
            for (uint64_t at = 0x01000000ull; at < limit;) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery((const void*)(base + at), &mi, sizeof mi)) break;
                const uint64_t end_raw = (uintptr_t)mi.BaseAddress + mi.RegionSize - base;
                const uint64_t end = end_raw < limit ? end_raw : limit;
                if (end <= at) break;
                if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
                    for (uint64_t p = (at + 3) & ~3ull; p + 0x24 <= end; p += 4) {
                        const uint32_t hz = vm_read32(p + 0x10);
                        const uint32_t scale_bits = vm_read32(p + 0x14);
                        if (hz >= 1 && hz <= 240 && scale_bits >= 0x3DCCCCCDu && scale_bits <= 0x40800000u &&
                            vm_read32(p + 0x18) >= 1 && vm_read32(p + 0x18) <= 4 && vm_read32(p + 0x1C) <= 1 &&
                            vm_read32(p) == 0 && vm_read32(p + 4) >= 1000 && vm_read32(p + 4) <= 150000) {
                            float scale; memcpy(&scale, &scale_bits, sizeof scale);
                            dbg_put("  clock-settings 0x%08X dt=%uus hz=%u interval=%u scale=%.3f elapsed=%u\n",
                                (unsigned)p, vm_read32(p + 4), hz, vm_read32(p + 0x18), scale, vm_read32(p + 0x1C));
                            if (++matches == 32) break;
                        }
                    }
                }
                if (matches == 32) break;
                at = end;
            }
            dbg_put("  clock-settings: %u matches (committed guest RAM only)\n", matches);
        } else if (sscanf(cmd, "mem %x %u", &a, &b) >= 1) {
            if (!b || b > 4096) b = 64;
            for (unsigned o = 0; o < b; o += 16) {
                dbg_put("  0x%08X ", a + o);
                for (unsigned i = 0; i < 16 && o + i < b; i++) dbg_put("%02X ", vm_base[(size_t)a + o + i]);
                dbg_put("\n");
            }
        } else if (sscanf(cmd, "rwatch %x %x", &a, &b) >= 1) {
            dbg_sort_funcs();
            s_rw_host[0] = (uint64_t)(uintptr_t)(vm_base + (a & ~3u));
            s_rw_host[1] = b ? (uint64_t)(uintptr_t)(vm_base + (b & ~3u)) : 0;
            static bool veh; if (!veh) { AddVectoredExceptionHandler(1, rwatch_veh); veh = true; }
            HANDLE t = CreateThread(NULL, 0, rwatch_arm_thread, NULL, 0, NULL);
            WaitForSingleObject(t, INFINITE); CloseHandle(t);
            dbg_put("  rwatch on 0x%08X 0x%08X (unique RIPs -> stderr [RWATCH])\n", a & ~3u, b & ~3u);
#ifdef PORT_PROFILE_GENERATE
        } else if (!strcmp(cmd, "profile-save")) {
            dbg_put("  LLVM local profile write returned %d\n", __llvm_profile_write_file());
#endif
        } else if (!strncmp(cmd, "dump ", 5)) {
            /* dump <hex addr> <hex len> <file>: raw guest memory to a file, for
             * comparing against a reference emulator. The range must be mapped. */
            unsigned da = 0, dl = 0; char fn[512] = {0};
            if (sscanf(cmd + 5, "%x %x %511[^\n]", &da, &dl, fn) == 3 && dl) {
                FILE* df = fopen(fn, "wb");
                size_t wr = df ? fwrite(vm_base + (size_t)da, 1, dl, df) : 0;
                if (df) fclose(df);
                dbg_put("  dump 0x%08X +0x%X -> %s (%llu bytes)\n", da, dl, fn, (unsigned long long)wr);
            } else dbg_put("  usage: dump <hex addr> <hex len> <file>\n");
        } else if (!strncmp(cmd, "cap", 3)) {
            unsigned m = 500, n = 1, st = 1;
            sscanf(cmd + 3, "%u %u %u", &m, &n, &st);
            g_cap_req_min = m; g_cap_req_stride = st ? st : 1; g_cap_req_n = n;
            dbg_put("  capturing %u frame(s) with >= %u draws, stride %u, to rsxcap/frame_1NN\n", n, m, st);
        } else dbg_put("  commands: threads | clock-settings | mem <hex> [len] | rwatch <hex> [hex] | cap <mindraws> [count] [stride]\n");
        fwrite(s_dbg_buf, 1, s_dbg_n, stderr); fflush(stderr);
        if (FILE* o = fopen(outpath, "ab")) { fwrite(s_dbg_buf, 1, s_dbg_n, o); fclose(o); }
    }
}
#endif

/* ---- GitHub #11: water slows you down more at 60 fps (fix).
 * The body water action (Havok buoyancy action, applyAction func_002F9DF0,
 * called once per physics step for every vehicle) takes away about the same
 * speed each step at low speed whatever the step length (measured, Kanaloa Bay,
 * 20 cars: ~0.20 m/s per step at both 30 and 60 fps), so 60 fps steps it twice
 * as often and the cars brake harder in water: 2x at 20-40 km/h, 1.1-1.5x
 * faster. The game was
 * tuned at 30 Hz steps. With steps shorter than that, this one action is run
 * at the 30 Hz rhythm: it is skipped until the steps add up to 1/30 s, then
 * run once with that sum as its step length (a copy of the step info on the
 * guest stack, so the shared one is untouched). The rest of the physics keeps
 * its own steps. 30 fps (1/30 s steps) is unchanged. MS_WATER_FIX=0: off. */
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
static void (*g_water_body_inner)(ppu_context*) = func_002F9DF0;
static bool g_water_fix_on, g_water_fix_w;
static std::mutex g_water_fix_lock;
static std::unordered_map<uint32_t, float> g_water_fix_acc;          /* action -> step time not yet given to it */
static float ms_gf32(uint32_t ea) { const uint32_t b = vm_read32(ea); float f; memcpy(&f, &b, 4); return f; }
static void ms_water_body_fix(ppu_context* ctx)
{
    const uint32_t act = (uint32_t)ctx->gpr[3], si = (uint32_t)ctx->gpr[4];
    const float kStep = 1.0f / 30.0f, dt = ms_gf32(si + 0x20u);
    if (!(dt > 0.0f) || dt >= kStep * 0.95f) {          /* 30 fps or slower: as the game was made */
        g_water_body_inner(ctx);
        while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
        return;
    }
    float sum;
    {
        std::lock_guard<std::mutex> lk(g_water_fix_lock);
        if (g_water_fix_acc.size() > 4096) g_water_fix_acc.clear();   /* actions of old races */
        float& a = g_water_fix_acc[act];
        a += dt;
        if (a < kStep * 0.95f) return;                  /* not this step */
        sum = a < 2.0f * kStep ? a : 2.0f * kStep;
        a = 0.0f;
    }
    /* The step info with the summed step length, on the guest stack above the
     * callee's frame (its back chain and LR save stay below the copy). */
    const uint64_t sp = ctx->gpr[1];
    ctx->gpr[1] = sp - 0x180u;
    const uint32_t copy = (uint32_t)ctx->gpr[1] + 0x100u;
    for (uint32_t i = 0; i < 0x40u; i += 4) vm_write32(copy + i, vm_read32(si + i));
    uint32_t b; memcpy(&b, &sum, 4); vm_write32(copy + 0x20u, b);
    ctx->gpr[4] = copy;
    g_water_body_inner(ctx);
    while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
    ctx->gpr[1] = sp;
}
/* The wheel water action (func_002F87C8) writes each wheel's water drag to
 * wheel +0x210 every step, and the wheel code spends it per step: measured at
 * 60 fps it was still ~80% of the 30 fps value per step, so wheels in water
 * braked ~1.6x as hard per second. Scaled here by the step's share of 1/30 s.
 * MS_WATER_FIX_W=0: off. */
static void (*g_water_wheel_inner)(ppu_context*) = func_002F87C8;
static void ms_water_wheel_fix(ppu_context* ctx)
{
    const uint32_t act = (uint32_t)ctx->gpr[3], si = (uint32_t)ctx->gpr[4];
    const float kStep = 1.0f / 30.0f, dt = ms_gf32(si + 0x20u);
    g_water_wheel_inner(ctx);
    while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
    if (!(dt > 0.0f) || dt >= kStep * 0.95f) return;
    const uint32_t wheel = vm_read32(act + 0x18u);
    if (wheel < 0x10000u || wheel >= 0xF0000000u) return;
    const float d = ms_gf32(wheel + 0x210u) * (dt / kStep);
    uint32_t b; memcpy(&b, &d, 4); vm_write32(wheel + 0x210u, b);
}
static void ms_water_fix_init(void)
{
    const char* e = getenv("MS_WATER_FIX");
    if (e && e[0] == '0') { fprintf(stderr, "[water] 60 fps water drag fix off (MS_WATER_FIX=0)\n"); return; }
    g_water_fix_on = true;
    ppu_register_function(0x002F9DF0u, ms_water_body_fix);
    const char* w = getenv("MS_WATER_FIX_W");
    if (!(w && w[0] == '0')) { g_water_fix_w = true; ppu_register_function(0x002F87C8u, ms_water_wheel_fix); }
}

int main(int argc, char** argv)
{
    host_env_install();
#if defined(PORT_SPU_NATIVE_RZ_ASSUME)
    /* The lifted SPU modules are compiled for RZ unconditionally; ensure the
     * runtime enters that mode even when the executable is launched directly. */
#  if defined(_WIN32)
    if (_putenv_s("SPU_FLOAT_RZ", "1") != 0) {
#  else
    if (setenv("SPU_FLOAT_RZ", "1", 1) != 0) {
#  endif
        fprintf(stderr, "Could not enable the required SPU_FLOAT_RZ mode.\n");
        return 2;
    }
#endif
#if defined(_WIN32)
    /* One extra SPURS host lane (6 total): race start is bound by the 5
     * saturated job lanes; +1 lane measured +2-3 fps there (agentE xl1a/xl1b
     * vs bs1a/bs1b, 2026-11-26). 7+ lanes hang the race load. 0 disables. */
    if (!getenv("SPURS_EXTRA_LANES")) _putenv_s("SPURS_EXTRA_LANES", "1");
    /* Sticky lanes: a lane whose policy module found work re-admits the same
     * workload itself (no coordinator hop). 6+6 runs: race 57.3 vs 54.9, start
     * 46.2 (4) / 47.4 (16) vs 45.1 (agentE stkN, stxN vs ctlTN, 2026-11-26).
     * SPURS_STICKY=0 disables. */
    if (!getenv("SPURS_STICKY")) _putenv_s("SPURS_STICKY", "16");
    /* Online: with EOS set up (eos.ini), the Medius lobby runs in-process
     * (src/online/ms_lobby.cpp) and the game's Online menu works. */
    if (ms_lobby_start()) fprintf(stderr, "[lobby] online lobby enabled (EOS)\n");
#endif
#if (defined(PORT_PPU_FMA) || defined(PORT_SPU_NATIVE_RZ)) && defined(_WIN32)
    int cpu_features[4]; __cpuid(cpu_features, 1);
    if (!(cpu_features[2] & (1 << 12)) ||
        !IsProcessorFeaturePresent(PF_AVX_INSTRUCTIONS_AVAILABLE)) {
        fprintf(stderr, "This optional build requires AVX/FMA. Rebuild with -DPORT_PPU_FMA=OFF -DPORT_SPU_NATIVE_RZ=OFF.\n");
        return 2;
    }
#endif
#if defined(PORT_PPU_VMX_FMA4) && defined(_WIN32)
    if ((cpu_features[2] & ((1 << 9) | (1 << 19))) != ((1 << 9) | (1 << 19))) {
        fprintf(stderr, "This optional VMX build requires SSSE3/SSE4.1. Rebuild with -DPORT_PPU_VMX_FMA4=OFF.\n");
        return 2;
    }
#endif
#if defined(PORT_SPU_NATIVE_RZ) && defined(_WIN32)
    __cpuidex(cpu_features, 7, 0);
    if (!(cpu_features[1] & (1 << 5))) {
        fprintf(stderr, "This optional SPU build requires AVX2. Rebuild with -DPORT_SPU_NATIVE_RZ=OFF.\n");
        return 2;
    }
    { const char* mode = getenv("SPU_FLOAT_RZ");
      if (mode && mode[0] == '1' && !mode[1])
          fprintf(stderr, "[spu-fp] native AVX2/FMA SPU arithmetic, RZ/FTZ/DAZ; caller mode restored on return\n"); }
#endif
    if (argc < 2) {
        printf("usage: %s <PPU ELF>\n", argv[0]);
        return 2;
    }

#ifdef _WIN32
#pragma comment(lib, "winmm.lib")
    /* 1 ms timer resolution. The default granularity is about 15.6 ms, which
     * inflates every shorter wait the title makes and throttles the whole
     * thing. POSIX timers are already fine-grained. */
    timeBeginPeriod(1);
    /* TIMER_RES_US=<n> (LOWEND test, default off): ask for an n-us system
     * timer resolution (NtSetTimerResolution, 500 is the usual floor). Waitable
     * timer sleeps fire on that tick: on small CPUs (SMALL_CPU) a guest
     * usleep(250) lock back-off measured ~890 us and a 30 us JobBatchHandler
     * poll ~750 us at the 1 ms tick (4 E-core proxy, lw4d1). */
    if (const char* tr = getenv("TIMER_RES_US"); tr && atoi(tr) > 0) {
        typedef LONG (NTAPI *SetTR)(ULONG, BOOLEAN, PULONG);
        SetTR st = (SetTR)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtSetTimerResolution");
        ULONG cur = 0;
        LONG r = st ? st((ULONG)atoi(tr) * 10u, TRUE, &cur) : -1;
        fprintf(stderr, "[timer] NtSetTimerResolution(%d us) -> 0x%lx, now %lu.%lu us\n", atoi(tr), (unsigned long)r,
                cur / 10, cur % 10);
    }
    /* Windows 11 drops that 1 ms request while the window is hidden, minimised
     * or behind another window, and every Sleep/timer wait goes back to
     * 15.6 ms. Opting out of timer-resolution power throttling keeps it.
     * Looked up by name: older SDK headers lack the constants. */
    {
        struct { ULONG Version, ControlMask, StateMask; } pt = { 1, 0x4, 0 };
        /* PS3_QOS_HIGH=1 (LOWEND test, default off): also opt out of
         * execution-speed throttling (EcoQoS), so an unfocused or covered
         * game window keeps high-QoS scheduling and clocks (hybrid CPUs
         * steer low-QoS threads to E-cores and a lower EPP). */
        if (const char* q = getenv("PS3_QOS_HIGH"); q && atoi(q) > 0) {
            pt.ControlMask |= 0x1;
            fprintf(stderr, "[timer] execution-speed throttling opt-out (PS3_QOS_HIGH)\n");
        }
        typedef BOOL (WINAPI *SetPI)(HANDLE, int, LPVOID, DWORD);
        SetPI spi = (SetPI)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
        if (spi && !spi(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &pt, sizeof pt))
            fprintf(stderr, "[timer] power throttling opt-out failed (%lu)\n", GetLastError());
    }
    /* PS3_LOG_FILE: write stdout and stderr there. Under Proton/Wine the game
     * gets no usable std handles, so without this its log is lost. */
    if (const char* lf = getenv("PS3_LOG_FILE"); lf && *lf) {
        if (freopen(lf, "a", stdout)) {
            _dup2(_fileno(stdout), _fileno(stderr));
            SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(_fileno(stdout)));
            SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
        }
    }
    /* Buffered streams, copied to the log files by a background thread and
     * flushed every 50 ms, at exit and on a crash (ps3recomp ps3_stdio.c).
     * This used to set both unbuffered, which writes the log one character at
     * a time on the main thread: a log on a drive that stalled writes held the
     * start-up past the start script's 30 s window check (GitHub #17). The
     * guest run's own call is then a no-op. */
    ps3_stdio_init();
    /* Online name: name= in launcher.ini (set in the launcher or on the PCific
     * settings page), unless PS3_NP_ONLINE_ID is set already. Before anything
     * reads that variable. */
    if (const char* id = getenv("PS3_NP_ONLINE_ID"); !id || !*id) {
        char path[MAX_PATH], nm[64] = "";
        if (GetFullPathNameA("launcher.ini", sizeof path, path, nullptr))
            GetPrivateProfileStringA("launcher", "name", "", nm, sizeof nm, path);
        if (*nm) _putenv_s("PS3_NP_ONLINE_ID", nm);
    }
    /* PCORE_ISOLATE=1 (experimental, default off): give "ppu main" and
     * "ppu JobBatchHandler" each a physical P-core of their own (first LP)
     * and keep every other thread of the process off those two cores, so the
     * critical-path threads never share a core with an HT sibling. */
    if (getenv("PCORE_ISOLATE") && atoi(getenv("PCORE_ISOLATE")) > 0) {
        CreateThread(NULL, 0, [](LPVOID) -> DWORD {
            DWORD_PTR all = 0, coreA = 0, coreB = 0, lpA = 0, lpB = 0;
            { ULONG len = 0; GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
              std::vector<char> buf(len);
              if (GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf.data(), len, &len, GetCurrentProcess(), 0)) {
                  BYTE top = 0;
                  for (ULONG o = 0; o < len; o += ((PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o))->Size) {
                      auto* s = (PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o);
                      if (s->CpuSet.EfficiencyClass > top) top = s->CpuSet.EfficiencyClass; }
                  int ca = -1, cb = -1;
                  for (ULONG o = 0; o < len; o += ((PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o))->Size) {
                      auto* s = (PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o);
                      if (s->CpuSet.Group != 0) continue;
                      DWORD_PTR bit = (DWORD_PTR)1 << s->CpuSet.LogicalProcessorIndex;
                      all |= bit;
                      if (s->CpuSet.EfficiencyClass != top) continue;
                      int c = s->CpuSet.CoreIndex;
                      /* skip the first P-core: OS/interrupt work favours it */
                      if (ca < 0 && c != 0) ca = c;
                      else if (cb < 0 && c != 0 && c != ca) cb = c;
                      if (c == ca) { coreA |= bit; if (!lpA) lpA = bit; }
                      if (c == cb) { coreB |= bit; if (!lpB) lpB = bit; } } } }
            /* PCORE_ISOLATE=2: also give each "spurs pm" lane the first LP of a
             * P-core of its own (cores after main/jbh, then core 0); other
             * threads may use everything except those pinned LPs. */
            static int s_iso; s_iso = atoi(getenv("PCORE_ISOLATE"));
            std::vector<DWORD_PTR> laneLp; DWORD_PTR pinned = lpA | lpB;
            if (s_iso >= 2) {
                ULONG len = 0; GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
                std::vector<char> buf(len);
                if (GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf.data(), len, &len, GetCurrentProcess(), 0)) {
                    BYTE top = 0;
                    for (ULONG o = 0; o < len; o += ((PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o))->Size) {
                        auto* s = (PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o);
                        if (s->CpuSet.EfficiencyClass > top) top = s->CpuSet.EfficiencyClass; }
                    std::vector<int> seen;
                    for (int pass = 0; pass < 2; pass++)
                    for (ULONG o = 0; o < len; o += ((PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o))->Size) {
                        auto* s = (PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o);
                        if (s->CpuSet.Group != 0 || s->CpuSet.EfficiencyClass != top) continue;
                        int c = s->CpuSet.CoreIndex;
                        if ((pass == 0) == (c == 0)) continue;
                        DWORD_PTR bit = (DWORD_PTR)1 << s->CpuSet.LogicalProcessorIndex;
                        if ((bit & coreA) || (bit & coreB)) continue;
                        if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
                        seen.push_back(c); laneLp.push_back(bit); pinned |= bit; } } }
            DWORD_PTR rest = s_iso >= 2 ? all & ~pinned : all & ~coreA & ~coreB;
            size_t laneNext = 0;
            fprintf(stderr, "[isolate] main %llx jbh %llx rest %llx\n", (unsigned long long)lpA,
                    (unsigned long long)lpB, (unsigned long long)rest);
            std::vector<DWORD> done; DWORD self = GetCurrentThreadId();
            for (;;) {
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                if (snap != INVALID_HANDLE_VALUE) {
                    THREADENTRY32 te; te.dwSize = sizeof te;
                    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self) continue;
                        if (std::find(done.begin(), done.end(), te.th32ThreadID) != done.end()) continue;
                        HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION | THREAD_SET_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                        if (!h) continue;
                        DWORD_PTR m = rest; PWSTR d = NULL; bool named = false;
                        if (SUCCEEDED(GetThreadDescription(h, &d)) && d) {
                            if (!wcscmp(d, L"ppu main")) m = lpA;
                            else if (!wcscmp(d, L"ppu JobBatchHandler")) m = lpB;
                            else if (!wcscmp(d, L"spurs pm") && laneNext < laneLp.size()) m = laneLp[laneNext++];
                            named = d[0] != 0;
                            LocalFree(d); }
                        if (m && SetThreadAffinityMask(h, m)) {
                            if (m != rest) fprintf(stderr, "[isolate] tid %lu -> %llx\n", te.th32ThreadID, (unsigned long long)m);
                            /* unnamed threads may get named later; recheck them */
                            if (named || m != rest) done.push_back(te.th32ThreadID); }
                        CloseHandle(h);
                    }
                    CloseHandle(snap);
                }
                Sleep(1000);
            }
        }, NULL, 0, NULL);
    }
    /* PCORE_THREADS=1|2: steer the frame's critical-path threads (ppu main,
     * ppu JobBatchHandler, the FIFO drain, the D3D worker) onto P-cores.
     * 1 = CPU-set preference (soft), 2 = hard affinity. Experimental. */
    { const char* pc = getenv("PCORE_THREADS");
      /* 3|4 = as 1|2, plus the SPURS lanes and SPU task threads. */
      static int s_lanes;
      if (pc && pc[0] >= '1' && pc[0] <= '4') {
          static int s_mode; s_mode = pc[0] - '0';
          if (s_mode >= 3) { s_lanes = 1; s_mode -= 2; }
          CreateThread(NULL, 0, [](LPVOID) -> DWORD {
              ULONG ids[64]; ULONG nid = 0; DWORD_PTR mask = 0;
              { ULONG len = 0; GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
                std::vector<char> buf(len);
                if (GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf.data(), len, &len, GetCurrentProcess(), 0)) {
                    BYTE top = 0;
                    for (ULONG o = 0; o < len; o += ((PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o))->Size) {
                        auto* s = (PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o);
                        if (s->CpuSet.EfficiencyClass > top) top = s->CpuSet.EfficiencyClass; }
                    for (ULONG o = 0; o < len; o += ((PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o))->Size) {
                        auto* s = (PSYSTEM_CPU_SET_INFORMATION)(buf.data() + o);
                        if (s->CpuSet.EfficiencyClass == top && nid < 64) {
                            ids[nid++] = s->CpuSet.Id;
                            if (s->CpuSet.Group == 0) mask |= (DWORD_PTR)1 << s->CpuSet.LogicalProcessorIndex; } } } }
              fprintf(stderr, "[pcore] mode %d, %lu P-core sets, mask %llx\n", s_mode, nid, (unsigned long long)mask);
              std::vector<DWORD> done;
              for (;;) {
                  Sleep(2000);
                  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                  if (snap == INVALID_HANDLE_VALUE) continue;
                  THREADENTRY32 te; te.dwSize = sizeof te;
                  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                      if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
                      if (std::find(done.begin(), done.end(), te.th32ThreadID) != done.end()) continue;
                      HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION | THREAD_SET_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                      if (!h) continue;
                      bool want = te.th32ThreadID == g_gcm_drain_tid || te.th32ThreadID == g_d3d_worker_tid;
                      PWSTR d = NULL;
                      if (!want && SUCCEEDED(GetThreadDescription(h, &d)) && d) {
                          want = !wcscmp(d, L"ppu main") || !wcscmp(d, L"ppu JobBatchHandler") ||
                                 (s_lanes && (!wcscmp(d, L"spurs pm") || !wcsncmp(d, L"spu ", 4) ||
                                              !wcscmp(d, L"spu job")));
                          LocalFree(d); }
                      if (want) {
                          BOOL r = s_mode == 1 ? SetThreadSelectedCpuSets(h, ids, nid) : SetThreadAffinityMask(h, mask) != 0;
                          fprintf(stderr, "[pcore] tid %lu -> %s\n", te.th32ThreadID, r ? "ok" : "fail");
                          done.push_back(te.th32ThreadID); }
                      CloseHandle(h);
                  }
                  CloseHandle(snap);
              }
          }, NULL, 0, NULL);
      } }
    /* THREAD_SPLIT=<lanes>,<main>,<rest> (hex affinity masks, probe only):
     * SPURS lanes / SPU threads -> lanes, ppu main + JobBatchHandler -> main,
     * every other thread -> rest. Default off. */
    { const char* ts = getenv("THREAD_SPLIT");
      static DWORD_PTR s_tl, s_tm, s_tr;
      if (ts && sscanf(ts, "%llx,%llx,%llx", (unsigned long long*)&s_tl, (unsigned long long*)&s_tm, (unsigned long long*)&s_tr) == 3) {
          CreateThread(NULL, 0, [](LPVOID) -> DWORD {
              Sleep(5000); /* let the launcher's process affinity land first */
              SetThreadAffinityMask(GetCurrentThread(), s_tr);
              fprintf(stderr, "[split] lanes %llx main %llx rest %llx\n", (unsigned long long)s_tl,
                      (unsigned long long)s_tm, (unsigned long long)s_tr);
              std::vector<DWORD> done; DWORD self = GetCurrentThreadId();
              for (;;) {
                  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                  if (snap != INVALID_HANDLE_VALUE) {
                      THREADENTRY32 te; te.dwSize = sizeof te;
                      for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                          if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self) continue;
                          if (std::find(done.begin(), done.end(), te.th32ThreadID) != done.end()) continue;
                          HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION | THREAD_SET_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                          if (!h) continue;
                          DWORD_PTR m = s_tr; PWSTR d = NULL; bool named = false;
                          if (SUCCEEDED(GetThreadDescription(h, &d)) && d) {
                              if (!wcscmp(d, L"ppu main") || !wcscmp(d, L"ppu JobBatchHandler")) m = s_tm;
                              else if (!wcscmp(d, L"spurs pm") || !wcsncmp(d, L"spu ", 4) || !wcscmp(d, L"spu job")) m = s_tl;
                              named = d[0] != 0;
                              LocalFree(d); }
                          if (SetThreadAffinityMask(h, m)) {
                              if (m != s_tr) fprintf(stderr, "[split] tid %lu -> %llx\n", te.th32ThreadID, (unsigned long long)m);
                              if (named) done.push_back(te.th32ThreadID); }
                          CloseHandle(h);
                      }
                      CloseHandle(snap);
                  }
                  Sleep(500);
              }
          }, NULL, 0, NULL);
      } }
    /* Small CPUs (8 logical processors or fewer, e.g. the Steam Deck's 4 cores /
     * 8 threads). SMALL_CPU=0 turns this off, =1 forces it on.
     *  - USLEEP_SUBMS_SLEEP=1: guest sub-ms usleeps block on the timer instead
     *    of the SwitchToThread spin. During the intro movie "ppu main" (polling
     *    the Bink decode with usleep(10)) and "ppu Multistream" (usleep(800))
     *    spun ~1.7 of the Deck's 4 cores in sched_yield.
     *  - Hot SPU task isolation: up to two "spu job" threads that stay above
     *    95% of a core (the Bink decoder during a movie, the loader's zlib task;
     *    released after 2 s below 85%: SMALL_CPU_ISO_ON / SMALL_CPU_ISO_OFF)
     *    each get a physical core to themselves (one LP; its SMT sibling idle)
     *    and every other thread is kept off those cores until their load drops. The Bink task needs ~36 ms per 33.4 ms
     *    frame on the Deck at best, and Bink falls into its catch-up path
     *    (decode, no flip) as soon as it is behind: the intro sat at ~7 fps.
     *    Deck intro, 2026-12-03: baseline ~7; sleeps only 7..60 after loading;
     *    sleeps + isolation mostly 28..60. */
    {
        const char* sc = getenv("SMALL_CPU");
        DWORD ncpu = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        /* Count what this process may run on: a process started with a
         * smaller affinity mask (a test stand-in, or a user limiting the game)
         * is that small a CPU. */
        { DWORD_PTR pm = 0, sm = 0;
          if (GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) && pm) {
              DWORD n = 0; for (DWORD_PTR m = pm; m; m &= m - 1) n++;
              if (n < ncpu) ncpu = n;
          } }
        const bool small = sc && *sc ? atoi(sc) > 0 : ncpu <= 8;
        /* SMALL_CPU_NOBOOST=1 (LOWEND test, default off): no dynamic priority
         * boosts on wait completion, so a woken SPU lane does not preempt the
         * thread it shares a core with ahead of its quantum. */
        if (const char* nb = getenv("SMALL_CPU_NOBOOST"); nb && atoi(nb) > 0) {
            SetProcessPriorityBoost(GetCurrentProcess(), TRUE);
            fprintf(stderr, "[small-cpu] dynamic priority boost off (SMALL_CPU_NOBOOST)\n");
        }
        if (small) {
            /* Sub-ms sleeps block only with 4 logical processors or fewer
             * (SMALL_CPU_SLEEP_LPS, default 4), and always under Wine. With 4
             * the yield-spin takes a core share the SPU lanes need; with more
             * the high-resolution timer's ~0.5 ms floor costs more than the
             * spin, since every short wait of the main thread (job-lock
             * back-off, job polls) becomes one. Race mean, 60 mode, affinity
             * set from launch (2026-12-21):
             *   4 E-cores:            block 31.5, spin 28.6
             *   6 E-cores:            block 35.2, spin 39.2 (small path off 41.5)
             *   8 E-cores:            block 36.7 / 34.5, spin 45.5 (off 47.5)
             *   4 P-cores + SMT (8):  block 41.5, spin 50.5
             * Under Wine, sleeps of 20 us and longer take NtDelayExecution in
             * sys_timer.c first, so this only reaches the shortest polls; it
             * is part of what brought the Deck's intro movie up, so it stays. */
            static const int sleep_lps = [] { const char* e = getenv("SMALL_CPU_SLEEP_LPS"); return e && *e ? atoi(e) : 4; }();
            HMODULE ntm = GetModuleHandleA("ntdll.dll");
            const bool wine = ntm && GetProcAddress(ntm, "wine_get_version") != NULL;
            const bool block = wine || (int)ncpu <= sleep_lps;
            fprintf(stderr, "[small-cpu] %lu logical processors%s: sub-ms sleeps %s, hot SPU task isolation on\n",
                    ncpu, wine ? " (wine)" : "", block ? "block" : "spin");
            if (block && !getenv("USLEEP_SUBMS_SLEEP")) _putenv_s("USLEEP_SUBMS_SLEEP", "1");
            /* With 4 or fewer the guest main thread shares its core with SPU
             * lanes while every other thread waits for it: run it above normal,
             * like the draw encoder. 4 E-cores, switched every 1.5 s within one
             * race: about +1% FPS, and slow frames a little shorter. Lowering the
             * encoder to normal as well gave ~+3% but made the slowest 5% of
             * frames 2-8% longer on Mudslide and Razorback, so it stays.
             * The FIFO walker and the encoder go one step higher still: in 30 FPS
             * mode at defaults (4 E-cores, 11 races, switched within each) frames
             * over 36 ms in heavy stretches fell from 24.6% to 17.9%. Every other
             * order was worse, SPU tasks first by 13%.
             * SMALL_CPU_PRIO=0 turns it off. Not under Wine (untested). */
            if (!wine && (int)ncpu <= sleep_lps && !getenv("SMALL_CPU_PRIO")) _putenv_s("SMALL_CPU_PRIO", "1");
            /* The blocking sleeps above last 0.5-0.9 ms however short the guest
             * asked, and main slept through every job hand-off. Two waits end on
             * an event instead (sys_timer.c): 1 = the guest spinlock back-off,
             * 2 = the JobBatchHandler poll. With SMALL_CPU_PRIO, the SPU task
             * threads and the FIFO walker run above normal too: main waits for
             * the tasks, and the encoder already ran above them. 4 E-cores,
             * switched every 1.5 s within a race, both together: 32.2 -> 40.0 FPS
             * at Low (Mudslide, Sugar Rush), 24.9 -> 29.9 at defaults (Cascade,
             * Colossus). GUEST_LOCK_WAKE=0 turns the events off. */
            if (!wine && (int)ncpu <= sleep_lps) { const char* e = getenv("GUEST_LOCK_WAKE"); g_lat_flags = e && *e ? atoi(e) : 3; }
            /* Task threads re-read four shared lines ~700k times/s while 6-7
             * threads want 4 cores. Park after 16 unchanged re-reads, not 512:
             * +2-3% FPS on 4 E-cores (5 of 5 runs, switched within the race). */
            if (!wine && (int)ncpu <= sleep_lps && !getenv("SPU_SPIN_SLEEP")) _putenv_s("SPU_SPIN_SLEEP", "16");
            /* Six SPURS lanes on four cores only preempt each other: work goes to
             * the first four (cellSpurs.c spurs_lane_limit). SPURS_LANE_LIMIT=0 off. */
            if (!wine && (int)ncpu <= sleep_lps && !getenv("SPURS_LANE_LIMIT")) _putenv_s("SPURS_LANE_LIMIT", "4");
            /* Park sooner on the SPU line lock (spu_coherency.c, 256 spins otherwise). */
            if (!wine && (int)ncpu <= sleep_lps && !getenv("LOCKLINE_SPIN")) _putenv_s("LOCKLINE_SPIN", "48");
            /* Lean SPU indirect-branch dispatch, as the Linux launch.sh sets it.
             * 4 E-core proxy 2026-12-10: 27.3/26.9 vs 26.4/25.9 race; desktop
             * (32 LPs) flat, so only here. SPU_IB_FAST=0 turns it off. */
            if (!getenv("SPU_IB_FAST")) _putenv_s("SPU_IB_FAST", "1");
            const char* iso = getenv("SMALL_CPU_ISOLATE");
            if (!iso || atoi(iso) > 0) CreateThread(NULL, 0, [](LPVOID) -> DWORD {
                /* Cores to give away: up to two physical cores, from the last
                 * (core 0 takes the most interrupt and OS work), leaving at
                 * least two for everything else. Two because the loader's zlib
                 * task is pegged when the intro starts: with one core, it held
                 * it and the Bink task stayed shared until it fell far behind. */
                struct Slot { DWORD_PTR core; DWORD tid; int cool; };
                std::vector<Slot> slots;
                DWORD_PTR proc = 0;
                /* The process mask is read again each pass: something (a
                 * launcher, the user, a test) may set it after start, and masks
                 * built from the old one are refused for every thread. */
                auto build_slots = [&](DWORD_PTR p) {
                    std::vector<DWORD_PTR> cores;
                    { DWORD len = 0; GetLogicalProcessorInformation(NULL, &len);
                      std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> li(len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION) + 1);
                      if (GetLogicalProcessorInformation(li.data(), &len))
                          for (size_t i = 0; i < len / sizeof(li[0]); i++)
                              if (li[i].Relationship == RelationProcessorCore && (li[i].ProcessorMask & p))
                                  cores.push_back(li[i].ProcessorMask & p); }
                    std::sort(cores.begin(), cores.end(), std::greater<DWORD_PTR>());
                    const size_t nslot = cores.size() >= 4 ? 2 : cores.size() == 3 ? 1 : 0;
                    slots.clear();
                    for (size_t i = 0; i < nslot; i++) slots.push_back({cores[i], 0, 0});
                    return nslot;
                };
                { DWORD_PTR sys = 0; GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys); }
                if (!build_slots(proc)) fprintf(stderr, "[small-cpu] no spare core to isolate\n");
                struct T { DWORD tid; ULONGLONG busy; int hot; int named; bool job; };
                std::vector<T> seen;                                    /* every thread of ours */
                std::vector<std::pair<DWORD, DWORD_PTR>> applied;   /* non-slot threads: mask set */
                const DWORD self = GetCurrentThreadId();
                const DWORD period = 500;
                auto in_slot = [&](DWORD tid) {
                    for (auto& s : slots) if (s.tid == tid) return true;
                    return false;
                };
                /* Our own threads only. This used a Toolhelp snapshot, which
                 * lists every thread on the system: 15-25 ms of kernel time a
                 * pass on a 4-core stand-in, plus an OpenThread per thread for
                 * each query. NtGetNextThread walks this process alone and
                 * hands back one handle per thread (Windows 7+, Wine 6+). */
                typedef LONG (NTAPI *next_thread_fn)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
                static next_thread_fn next_thread =
                    getenv("SMALL_CPU_SNAPSHOT") ? NULL :   /* A/B: the old system-wide listing */
                    (next_thread_fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread");
                const ACCESS_MASK rights = THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION |
                                           THREAD_SET_INFORMATION | THREAD_SET_LIMITED_INFORMATION;
                auto each_thread = [&](auto&& fn) {
                    if (next_thread) {
                        HANDLE h = NULL, nx = NULL; bool any = false;
                        while (next_thread(GetCurrentProcess(), h, rights, 0, 0, &nx) >= 0) {
                            if (h) CloseHandle(h);
                            h = nx; any = true;
                            const DWORD tid = GetThreadId(h);
                            if (tid && tid != self) fn(tid, h);
                        }
                        if (h) CloseHandle(h);
                        if (any) return;
                        next_thread = NULL;   /* not implemented here: snapshot from now on */
                    }
                    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                    if (snap == INVALID_HANDLE_VALUE) return;
                    const DWORD pid = GetCurrentProcessId();
                    THREADENTRY32 te; te.dwSize = sizeof te;
                    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
                        HANDLE h = OpenThread(rights, FALSE, te.th32ThreadID);
                        if (!h) continue;
                        fn(te.th32ThreadID, h);
                        CloseHandle(h);
                    }
                    CloseHandle(snap);
                };
                static const bool pass_log = getenv("SMALL_CPU_PASS_LOG") != NULL;
                LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
                double pass_ms = 0; int npass = 0;
                for (;;) {
                    Sleep(period);
                    LARGE_INTEGER q0, q2; QueryPerformanceCounter(&q0);
                    { DWORD_PTR p = 0, sys = 0;
                      if (GetProcessAffinityMask(GetCurrentProcess(), &p, &sys) && p && p != proc) {
                          fprintf(stderr, "[small-cpu] process mask %llx -> %llx: slots rebuilt\n",
                                  (unsigned long long)proc, (unsigned long long)p);
                          for (auto& sl : slots) if (sl.tid)   /* free the isolated threads */
                              if (HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, sl.tid)) {
                                  SetThreadAffinityMask(h, p); CloseHandle(h); }
                          proc = p; applied.clear();   /* the system already narrowed every thread */
                          build_slots(proc);
                      } }
                    DWORD_PTR rest = proc;
                    for (auto& s : slots) if (s.tid) rest &= ~s.core;
                    std::vector<DWORD> alive, cand;
                    each_thread([&](DWORD tid, HANDLE h) {
                        alive.push_back(tid);
                        /* every thread outside a slot stays off the slot cores */
                        if (!in_slot(tid)) {
                            auto ap = std::find_if(applied.begin(), applied.end(), [&](auto& x) { return x.first == tid; });
                            const DWORD_PTR have = ap == applied.end() ? proc : ap->second;
                            if (have != rest && SetThreadAffinityMask(h, rest)) {
                                if (ap == applied.end()) applied.push_back({tid, rest}); else ap->second = rest;
                            }
                        }
                        auto it = std::find_if(seen.begin(), seen.end(), [&](const T& t) { return t.tid == tid; });
                        if (it == seen.end()) { seen.push_back({tid, 0, 0, 0, false}); it = seen.end() - 1; }
                        /* a name is set once, early: stop asking after a few passes */
                        if (!it->named || (!it->job && it->named < 4)) {
                            PWSTR d = NULL;
                            if (SUCCEEDED(GetThreadDescription(h, &d)) && d) {
                                if (d[0]) { it->job = !wcscmp(d, L"spu job"); it->named++; }
                                LocalFree(d); }
                        }
                        if (!it->job) return;
                        FILETIME c, e, k, u; ULONGLONG busy = 0;
                        if (GetThreadTimes(h, &c, &e, &k, &u))
                            busy = (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                                   (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
                        if (!it->busy) { it->busy = busy; return; }
                        const ULONGLONG used = busy - it->busy;   /* 100 ns units */
                        it->busy = busy;
                        /* Isolate above iso_on% of a core, release after 2 s below
                         * iso_off%. The race's audio task runs ~74% for the whole
                         * race; with the old 85/30 rule it kept a physical core to
                         * itself and the rest of the game shared three (Deck,
                         * 2026-12-06: releasing it raised the race ~+15%). The
                         * movie and loader tasks this is for run at 98-100%. */
                        static const int iso_on = [] { const char* e = getenv("SMALL_CPU_ISO_ON"); return e ? atoi(e) : 95; }();
                        static const int iso_off = [] { const char* e = getenv("SMALL_CPU_ISO_OFF"); return e ? atoi(e) : 85; }();
                        it->hot = used * 100 >= (ULONGLONG)period * 10000 * iso_on ? it->hot + 1 : 0;
                        bool slotted = false;
                        for (auto& s : slots) if (s.tid == tid) {
                            slotted = true;
                            s.cool = used * 100 < (ULONGLONG)period * 10000 * iso_off ? s.cool + 1 : 0;
                        }
                        if (!slotted && it->hot >= 2) cand.push_back(tid);
                    });
                    auto gone = [&](DWORD t) { return std::find(alive.begin(), alive.end(), t) == alive.end(); };
                    seen.erase(std::remove_if(seen.begin(), seen.end(), [&](const T& t) { return gone(t.tid); }), seen.end());
                    applied.erase(std::remove_if(applied.begin(), applied.end(), [&](auto& x) { return gone(x.first); }), applied.end());
                    auto set_mask = [&](DWORD tid, DWORD_PTR m) {
                        HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid);
                        if (!h) return false;
                        const bool ok = SetThreadAffinityMask(h, m) != 0;
                        CloseHandle(h); return ok;
                    };
                    for (auto& s : slots) {
                        if (s.tid && (gone(s.tid) || s.cool >= 4)) {   /* exited, or 2 s below iso_off */
                            const bool live = !gone(s.tid);
                            if (live && set_mask(s.tid, proc)) applied.push_back({s.tid, proc});
                            fprintf(stderr, "[small-cpu] spu job tid %lu released (%s)\n", s.tid, live ? "idle" : "exited");
                            s.tid = 0; s.cool = 0;
                        }
                        if (!s.tid && !cand.empty() && set_mask(cand.front(), s.core & (~s.core + 1))) {
                            s.tid = cand.front(); s.cool = 0;
                            applied.erase(std::remove_if(applied.begin(), applied.end(), [&](auto& x) { return x.first == s.tid; }), applied.end());
                            fprintf(stderr, "[small-cpu] spu job tid %lu isolated on LP mask %llx (core %llx)\n",
                                    s.tid, (unsigned long long)(s.core & (~s.core + 1)), (unsigned long long)s.core);
                            cand.erase(cand.begin());
                        }
                    }
                    /* the others move on the next pass; the watcher now */
                    DWORD_PTR r2 = proc;
                    for (auto& s : slots) if (s.tid) r2 &= ~s.core;
                    SetThreadAffinityMask(GetCurrentThread(), r2);
                    if (pass_log) { QueryPerformanceCounter(&q2);
                        pass_ms += (q2.QuadPart - q0.QuadPart) * 1e3 / qf.QuadPart;
                        if (++npass == 20) { fprintf(stderr, "[small-cpu] pass %.2f ms avg, %zu threads (%s)\n",
                                                     pass_ms / 20, alive.size(), next_thread ? "own threads" : "snapshot");
                                             npass = 0; pass_ms = 0; } }
                }
            }, NULL, 0, NULL);
        }
    }
#endif

    printf("=== ps3recomp game runner ===\n");

    if (!alloc_guest_vm()) {
        fprintf(stderr, "ERROR: could not allocate the guest address space\n");
        return 1;
    }

    uint32_t entry = ppu_load_elf(argv[1]);
    if (!entry) {
        fprintf(stderr, "ERROR: could not load %s\n", argv[1]);
        return 1;
    }

    derive_vfs_root(argv[1]);
    printf("[boot] VFS root: %s\n", ppu_vfs_root);

    ppu_recomp_register();   /* lifted function table -> address map */
    ps3_load_prx_modules();  /* this game's lifted system PRX, if it has any */
    ppu_hle_init();          /* firmware import NID -> HLE handlers */
    ppu_sysprx_register();   /* boot-critical CRT */
    rsx_online_active = ms_online_active;
    rsx_shader_list_text = ms_shader_list;
    { const char* fps = getenv("MOTORSTORM_FPS"); const char* mode = getenv("MOTORSTORM_CLOCK");
      if (fps && atoi(fps) >= 60 && !(mode && !strcmp(mode, "fixed")))
          ps3_hle_register_fast(0x8461E528u, motorstorm_clock_observer);
      else if (getenv("MS_IDLE_YIELD") && ps3_systime_fast_mode())
          ps3_hle_register_fast(0x8461E528u, motorstorm_systime); }
    ps3_hle_register_fast(0x8B3EBA69u, motorstorm_netctl_state);   /* cellNetCtlGetState */
    { const char* e = getenv("MOTORSTORM_SYNC_FAIR");
      if (e && e[0] == '1') ps3_hle_register_fast(0xD06918C4u, motorstorm_sync_trylock_fair); }
    ppu_fs_register();       /* cellFs over the game directory */
    lv2_init_syscalls();     /* the lv2 syscall table */
#ifdef _WIN32
    cellPad_host_ui_state = ms_ui_state;   /* W/S/Esc in menus */
    cellPad_host_in_race = ms_in_race;     /* W/S also drive on race screens (#19) */
#endif
    settings_menu_init();    /* PCIFIC entry in the game's Options */
    ms_autopilot_init();     /* drive test: death cam skip (MS_AUTOPILOT=1 only) */
    ms_water_fix_init();     /* GitHub #11: water drag at 60 fps */
#ifdef _WIN32
    if (getenv("MS_UI_LOG")) CreateThread(NULL, 0, ms_ui_log_thread, NULL, 0, NULL);
#endif
#ifdef _WIN32
    ms_water_log_init();     /* MS_WATER_LOG diagnostic (GitHub #11) */
#endif
    mods_init();             /* mods/: file, texture, shader overrides, cheats, plugins */
    trophy_popup_init();     /* trophy notices */

    /* Install the guest-callback hook, then start the frame clock. It no-ops
     * until the title registers its vblank and flip handlers during init. */
    g_ps3_guest_caller = harness_guest_caller;
#ifdef _WIN32
    if (getenv("TWATCH")) g_dbg_watch_arm = dbg_watch_arm;
    if (const char* dp = getenv("PS3_DEBUG"); dp && *dp) {
        static char dbgpath[1024]; snprintf(dbgpath, sizeof dbgpath, "%s", dp);
        CreateThread(NULL, 0, dbg_console, dbgpath, 0, NULL);
    }
#endif
    CreateThread(NULL, 4u * 1024 * 1024, frame_clock, NULL, 0, NULL);

    printf("\n[boot] dispatching entry OPD 0x%08X (stack top 0x%08X)\n\n",
           entry, STACK_TOP);

    /* A title that reads its own stack bounds (to find data its parent left
     * below the top, say) gets the stack it really runs on. */
    g_ppu_main_stack_addr = STACK_TOP - STACK_SIZE;
    g_ppu_main_stack_size = STACK_SIZE;

    /* PS3_SAMPLE=<ms> (+PS3_SAMPLE_MAIN=1): host-side sampling profiler from
     * the toolkit; a no-op unless the env var is set. Called on this thread so
     * "main" means the guest main thread. */
    { extern void ps3_sampler_start(void); ps3_sampler_start(); }
    { const char* e = getenv("SMALL_CPU_PRIO");
      if (e && *e == '1') SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); }
    int rc = run_guest(entry, STACK_TOP);
    printf("\n[boot] ppu_run returned %d (entry function unwound)\n", rc);

    /* A title that called sys_process_exit never reaches this line: that path
     * ends in the host exit(). Getting here means the entry function returned
     * instead, so hand back the status the guest published if it published
     * one. Returning a hardcoded 0 would report success for a run that never
     * got anywhere. */
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
}
