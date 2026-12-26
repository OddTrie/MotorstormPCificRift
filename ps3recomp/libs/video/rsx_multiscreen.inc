/* Split screen on several monitors. Included by rsx_d3d12_backend.c.
 *
 * The game still draws one frame with every player's view in it (halves for two players,
 * quadrants for three or four). Nothing is drawn twice, so it costs no guest CPU: each extra
 * monitor gets a borderless window whose swap chain receives a copy of one player's region,
 * and the main window shows only player 1's region (SetSourceSize). DXGI stretches each
 * region to its window. Outside split screen (menus) every extra window mirrors the frame.
 *
 * Fewer monitors than players: a screen can hold two players, side by side, each over
 * half the screen top to bottom; their cameras draw an 8:9 picture into their quadrant
 * (src/main.cpp, rsx_multiscreen_shared) that is stretched to fit. By default the last
 * screens are shared (3 players on 2 screens: player 1 alone, players 2 and 3 sharing;
 * 4 on 2: two each; 4 on 3: players 1 and 2 alone, 3 and 4 sharing); the pop-up can
 * put each player on a screen of their own choosing (rsx_multiscreen_request).
 *
 * The layout is read from the game's own draws: viewports covering half or a quarter of a
 * frame-sized render target. Two players are side by side, so each half is 8:9; the camera
 * is given twice the aspect (src/main.cpp, rsx_multiscreen_layout) so each half shows a 16:9
 * view that fills its monitor.
 *
 * The windows open when the player picks "a screen each" in the in-game pop-up
 * (src/settings_menu.cpp, after the game's 2/3/4 PLAYERS choice): rsx_multiscreen_request.
 * MS_MULTISCREEN (launcher.ini multiscreen, the last choice) only raises the resolution
 * scale at start (rsx_fp_decompiler.c) and pins the views' detail (src/mods/mod_loader.cpp):
 *   MS_MULTISCREEN=1      players 2..4 on the other monitors, in Windows' order
 *   MS_MULTISCREEN=3,2    player 2 on monitor 3, player 3 on monitor 2 (1-based, Windows' order)
 *   MS_MULTISCREEN_TEST=1 (dev) the windows as tiles beside the main window, from the start
 */

#include "../input/cellPad_ui.h"   /* cellPad_host_ui_state: is the game paused? */

#define MS_MAX_EXTRA 3

static struct {
    volatile LONG on;                    /* split across the windows (the player chose it) */
    int n;                               /* extra windows made (players 2..n+1) */
    HWND hwnd[MS_MAX_EXTRA];
    IDXGISwapChain3* sc[MS_MAX_EXTRA];
    ID3D12Resource* buf[MS_MAX_EXTRA][FRAME_COUNT];
    ID3D12Resource* tmp;                 /* the main window's two views, while it is shared */
    u32 tmp_w;                           /* its width (host pixels): RSZ(width) when it fits */
    u32 bw[MS_MAX_EXTRA], bh[MS_MAX_EXTRA];   /* each extra swap chain's buffer size */
    u32 ww[MS_MAX_EXTRA], wh[MS_MAX_EXTRA];   /* each extra window's size (its monitor's shape) */
    int layout;                          /* 1 full frame, 2 halves, 4 quadrants */
    int cand, cand_n;                    /* layout seen in the last frames (debounce) */
    u32 src_w, src_h;                    /* main swap chain's source size now (host pixels) */
    u32 xs_w[MS_MAX_EXTRA], xs_h[MS_MAX_EXTRA];   /* each extra swap chain's source size */
    int hidden[MS_MAX_EXTRA];            /* no player in the current layout */
    int copied;                          /* this frame's regions are in the extra buffers */
    int said;                            /* last assignment logged */
} s_ms;
static volatile LONG s_ms_seen;          /* this frame: 1 left half, 2 right half, 4<<q quadrant q */
static volatile LONG s_ms_players;       /* players in the split-screen race (the game's choice), 0 = unknown */
static volatile LONG s_ms_map[4] = { -1, -1, -1, -1 };   /* screen of each player (0 = the main window), -1 = ms_assign's own order */
static int s_ms_overlay;   /* the settings menu was drawn this frame */

/* From the draw recorder: one draw's viewport and its target's size (guest pixels). */
static __forceinline void ms_note_vp(u32 x, u32 y, u32 w, u32 h, u32 rtw, u32 rth)
{
    /* MS_VP_LOG=1: each new viewport/target shape seen (first 400), to see what a
     * split frame draws when the layout detection misses it. */
    { static int lg = -1; if (lg < 0) lg = getenv("MS_VP_LOG") ? 400 : 0;
      if (lg > 0 && s_ms.on) {
          static u32 seen[512]; static int ns;
          const u32 k = (x * 73856093u) ^ (y * 19349663u) ^ (w * 83492791u) ^ (h * 2654435761u) ^ (rtw * 40503u) ^ (rth * 69069u);
          int fresh = 1; for (int i = 0; i < ns; i++) if (seen[i] == k) { fresh = 0; break; }
          if (fresh && ns < 512) { seen[ns++] = k; lg--;
              fprintf(stderr, "[msvp] f=%llu vp %u,%u %ux%u rt %ux%u layout %d\n",
                      (unsigned long long)s_d3d.frame_count, x, y, w, h, rtw, rth, s_ms.layout); } } }
    if (!s_ms.on || rtw != s_d3d.width || rth != s_d3d.height || !w || !h) return;
    /* A player's view starts at a half's or quarter's corner and is 50-100% of its
     * size: the game's dynamic resolution shrinks the views when frames run long
     * (4-player race: 640x360 down to 526x296), and a tighter match lost the split. */
    LONG bit = 0;
    const u32 hw = rtw / 2, hh = rth / 2;
    const int wq = w <= hw && w * 2 >= hw;                        /* up to half the width */
    const int hf = h > hh && h <= rth;                            /* more than half the height */
    const int hq = h <= hh && h * 2 >= hh;                        /* up to half the height */
    if (wq && hq)      bit = (x == 0 || x == hw) && (y == 0 || y == hh)
                             ? (LONG)(4 << ((x ? 1 : 0) + (y ? 2 : 0))) : 0;
    else if (wq && hf) bit = x == 0 ? 1 : x == hw ? 2 : 0;
    if (bit && !(s_ms_seen & bit)) InterlockedOr(&s_ms_seen, bit);
}

static __forceinline int ms_shown(void) { return s_ms.layout; }

/* 1, 2 or 4 while split across monitors; 0 otherwise. */
int rsx_multiscreen_layout(void);
int rsx_multiscreen_layout(void) { return s_ms.on ? ms_shown() : 0; }

static LRESULT CALLBACK ms_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;      /* keyboard focus stays on the game */
    case WM_LBUTTONDOWN: SetForegroundWindow(GetWindow(hwnd, GW_OWNER)); return 0;   /* a click here goes back to the game */
    case WM_SETCURSOR: if (LOWORD(lp) == HTCLIENT) { SetCursor(NULL); return TRUE; } break;
    case WM_CLOSE: return 0;                          /* closes with the game */
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

typedef struct { RECT r[16]; int n; } MsMonitors;
static BOOL CALLBACK ms_enum_mon(HMONITOR m, HDC dc, LPRECT rc, LPARAM lp)
{
    (void)m; (void)dc;
    MsMonitors* l = (MsMonitors*)lp;
    if (l->n < 16) l->r[l->n++] = *rc;
    return TRUE;
}

/* Monitors connected now (the pop-up asks only when there are two or more). */
int rsx_multiscreen_monitors(void);
int rsx_multiscreen_monitors(void)
{
    if (!MS_SPLIT_EXTRAS) return 1;
    MsMonitors mons = {0};
    EnumDisplayMonitors(NULL, NULL, ms_enum_mon, (LPARAM)&mons);
    /* MS_MULTISCREEN=<list> uses only the listed monitors besides the main one. */
    const char* e = getenv("MS_MULTISCREEN");
    if (e && *e && strcmp(e, "1") && strcmp(e, "0")) {
        int k = 1; for (const char* c = e; *c; c++) if (*c == ',') k++;
        if (1 + k < mons.n) return 1 + k;
    }
    return mons.n;
}

static int ms_test(void) { const char* te = getenv("MS_MULTISCREEN_TEST"); return te && *te == '1'; }

static ID3D12Resource* ms_tex(u32 w, u32 h)
{
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Resource* r = NULL;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&r))) return NULL;
    return r;
}

/* The other monitors, in the order their windows are made: from MS_MULTISCREEN ("3,2"),
 * else every monitor but the main window's, in Windows' order. */
static int ms_pick(RECT* out, int max, RECT* mainr_out, int* idx)
{
    const char* e = getenv("MS_MULTISCREEN");
    MsMonitors mons = {0};
    EnumDisplayMonitors(NULL, NULL, ms_enum_mon, (LPARAM)&mons);
    MONITORINFO mi = { sizeof mi };
    RECT mainr = {0};
    if (GetMonitorInfoA(MonitorFromWindow(s_d3d.hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) mainr = mi.rcMonitor;
    int np = 0;
    if (e && *e && strcmp(e, "1") && strcmp(e, "0")) {   /* a list: "3,2" or one monitor "2" */
        for (const char* p = e; *p && np < max; ) {
            int k = atoi(p);
            if (k >= 1 && k <= mons.n && !EqualRect(&mons.r[k - 1], &mainr)) { idx[np] = k - 1; out[np++] = mons.r[k - 1]; }
            while (*p && *p != ',') p++;
            if (*p == ',') p++;
        }
    } else {
        for (int i = 0; i < mons.n && np < max; i++)
            if (!EqualRect(&mons.r[i], &mainr)) { idx[np] = i; out[np++] = mons.r[i]; }
    }
    if (mainr_out) *mainr_out = mainr;
    return np;
}

/* Screens for the pop-up: 1 + the other monitors (at most 4), each one's centre relative to
 * the main window's monitor, in monitor widths/heights (-1 = one to the left). */
int rsx_multiscreen_screens(float* dx, float* dy, int max);
int rsx_multiscreen_screens(float* dx, float* dy, int max)
{
    RECT r[MS_MAX_EXTRA], m; int idx[MS_MAX_EXTRA];
    const int np = ms_pick(r, MS_MAX_EXTRA, &m, idx);
    const float mw = (float)(m.right - m.left), mh = (float)(m.bottom - m.top);
    if (max > 0) { dx[0] = dy[0] = 0.0f; }
    for (int i = 0; i < np && i + 1 < max; i++) {
        dx[i + 1] = mw > 0 ? ((r[i].left + r[i].right) - (m.left + m.right)) * 0.5f / mw : 0.0f;
        dy[i + 1] = mh > 0 ? ((r[i].top + r[i].bottom) - (m.top + m.bottom)) * 0.5f / mh : 0.0f;
    }
    return 1 + np;
}

/* Makes the extra windows (window thread), on the monitors ms_pick lists. */
static void ms_create_impl(void);
static void ms_create(void)
{
    /* The game is not DPI aware: on a monitor with Windows scaling (a 4K screen at
     * 150%) its windows are drawn at the scaled-down size and blown up. The extra
     * windows are made per-monitor aware instead (rects in real pixels while this
     * runs), so each shows at its own monitor's resolution, whatever the mix. */
    typedef DPI_AWARENESS_CONTEXT (WINAPI* SetCtx)(DPI_AWARENESS_CONTEXT);
    static SetCtx set = (SetCtx)-1;
    if (set == (SetCtx)-1) set = (SetCtx)(void*)GetProcAddress(GetModuleHandleA("user32.dll"), "SetThreadDpiAwarenessContext");
    DPI_AWARENESS_CONTEXT was = set ? set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) : NULL;
    ms_create_impl();
    if (set && was) set(was);
}
static void ms_create_impl(void)
{
    MsMonitors mons = {0};
    EnumDisplayMonitors(NULL, NULL, ms_enum_mon, (LPARAM)&mons);
    RECT picked[MS_MAX_EXTRA]; int pick[MS_MAX_EXTRA];
    int np = ms_pick(picked, MS_MAX_EXTRA, NULL, pick);
    /* MS_MULTISCREEN_TEST=1 (dev): the extra windows as 560x315 tiles on the main window's
     * monitor, to the right of a 1280x720 main window, so a test covers no other screen.
     * MS_MULTISCREEN_TEST_N=<1-3> makes fewer (shared-screen tests). */
    RECT tile[MS_MAX_EXTRA];
    const int test = ms_test();
    if (test) {
        RECT wr; GetWindowRect(s_d3d.hwnd, &wr);
        const char* tn = getenv("MS_MULTISCREEN_TEST_N");
        np = tn ? atoi(tn) : MS_MAX_EXTRA;
        if (np < 1 || np > MS_MAX_EXTRA) np = MS_MAX_EXTRA;
        for (int i = 0; i < np; i++) {
            tile[i].left = wr.right + 10; tile[i].top = wr.top + i * 325;
            tile[i].right = tile[i].left + 560; tile[i].bottom = tile[i].top + 315;
        }
    }
    if (!np) { printf("[multiscreen] no other monitor to use (%d found)\n", mons.n); fflush(stdout); return; }

    static int registered;
    if (!registered) {
        WNDCLASSEXA wc = { sizeof wc };
        wc.lpfnWndProc = ms_wndproc;
        wc.hInstance = GetModuleHandle(NULL);
        wc.lpszClassName = "ps3recomp_ms";
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.hIcon = LoadIcon(GetModuleHandle(NULL), MAKEINTRESOURCE(1));
        RegisterClassExA(&wc);
        registered = 1;
    }
    if (!s_ms.tmp) { s_ms.tmp_w = RSZ(s_d3d.width); s_ms.tmp = ms_tex(s_ms.tmp_w, RSZ(s_d3d.height / 2)); }

    IDXGIFactory2* f = NULL;
    if (FAILED(CreateDXGIFactory2(0, &IID_IDXGIFactory2, (void**)&f))) return;
    for (int i = 0; i < np; i++) {
        RECT m = test ? tile[i] : picked[i];
        /* MS_MULTISCREEN_SHAPE=<w/h> (dev): the window that shape, centred on its
         * monitor, to try a 16:10 (1.6) or ultrawide (2.37) screen on a 16:9 one. */
        if (getenv("MS_MULTISCREEN_SHAPE")) {
            const double a = atof(getenv("MS_MULTISCREEN_SHAPE"));
            const LONG mw = m.right - m.left, mh = m.bottom - m.top;
            if (a > 0.2 && a < 6.0) {
                if (a < (double)mw / mh) { const LONG nw = (LONG)(mh * a); m.left += (mw - nw) / 2; m.right = m.left + nw; }
                else                     { const LONG nh = (LONG)(mw / a); m.top += (mh - nh) / 2; m.bottom = m.top + nh; }
            }
        }
        char title[64]; snprintf(title, sizeof title, "MotorStorm PCific Rift - Screen %d", i + 2);
        HWND h = CreateWindowExA(WS_EX_NOACTIVATE, "ps3recomp_ms", title, WS_POPUP,
                                 m.left, m.top, m.right - m.left, m.bottom - m.top,
                                 s_d3d.hwnd, NULL, GetModuleHandle(NULL), NULL);   /* owned: comes to the front, and is minimized, with the main window */
        if (!h) break;
        DXGI_SWAP_CHAIN_DESC1 d = {0};
        d.Width = RSZ(s_d3d.width); d.Height = RSZ(s_d3d.height);
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = FRAME_COUNT;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.Scaling = DXGI_SCALING_STRETCH;
        IDXGISwapChain1* sc1 = NULL;
        if (FAILED(f->lpVtbl->CreateSwapChainForHwnd(f, (IUnknown*)s_d3d.cmd_queue, h, &d, NULL, NULL, &sc1))) {
            DestroyWindow(h); break;
        }
        f->lpVtbl->MakeWindowAssociation(f, h, DXGI_MWA_NO_ALT_ENTER);
        HRESULT hr = sc1->lpVtbl->QueryInterface(sc1, &IID_IDXGISwapChain3, (void**)&s_ms.sc[s_ms.n]);
        sc1->lpVtbl->Release(sc1);
        if (FAILED(hr)) { DestroyWindow(h); break; }
        for (u32 b = 0; b < FRAME_COUNT; b++)
            s_ms.sc[s_ms.n]->lpVtbl->GetBuffer(s_ms.sc[s_ms.n], b, &IID_ID3D12Resource, (void**)&s_ms.buf[s_ms.n][b]);
        s_ms.xs_w[s_ms.n] = d.Width; s_ms.xs_h[s_ms.n] = d.Height;
        s_ms.bw[s_ms.n] = d.Width; s_ms.bh[s_ms.n] = d.Height;
        s_ms.ww[s_ms.n] = (u32)(m.right - m.left); s_ms.wh[s_ms.n] = (u32)(m.bottom - m.top);
        s_ms.hidden[s_ms.n] = 1;
        s_ms.hwnd[s_ms.n++] = h;
        printf("[multiscreen] screen %d -> monitor %d (%ldx%ld at %ld,%ld)\n", i + 2, test ? 0 : pick[i] + 1,
               m.right - m.left, m.bottom - m.top, m.left, m.top);
    }
    f->lpVtbl->Release(f);
    fflush(stdout);
}

/* Window thread (WM_APP_MULTISCREEN): split across the monitors, or back to one screen.
 * The windows are made the first time and kept (hidden) after. */
static void ms_set(int on)
{
    if (on) {
        if (!s_ms.n) ms_create();
        if (!s_ms.n) return;
        s_ms.layout = 1; s_ms.cand = 1; s_ms.cand_n = 0; s_ms.said = 0;
        MemoryBarrier();
        InterlockedExchange(&s_ms.on, 1);
        printf("[multiscreen] on: %d extra screen%s, %ld players\n", s_ms.n, s_ms.n == 1 ? "" : "s", (long)s_ms_players);
        SetForegroundWindow(s_d3d.hwnd);
    } else {
        if (!s_ms.on) return;
        InterlockedExchange(&s_ms.on, 0);
        for (int i = 0; i < s_ms.n; i++) { ShowWindowAsync(s_ms.hwnd[i], SW_HIDE); s_ms.hidden[i] = 1; }
        printf("[multiscreen] off: one screen\n");
    }
    fflush(stdout);
}

/* Any thread: the in-game pop-up's answer. players: the game's player count (2-4).
 * screen_of: each player's screen (0 = the main window, 1.. the others), or NULL for
 * the default order. */
/* Real pixels per desktop unit on r's monitor: the game is not DPI aware, so on a
 * monitor with Windows scaling (a 4K screen at 150%) its rects are smaller. */
static double ms_px_scale(const RECT* r)
{
    MONITORINFOEXA mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
    if (!GetMonitorInfoA(MonitorFromRect(r, MONITOR_DEFAULTTONEAREST), (MONITORINFO*)&mi)) return 1.0;
    DEVMODEA dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    const LONG lw = mi.rcMonitor.right - mi.rcMonitor.left;
    if (!EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) || lw <= 0 || !dm.dmPelsWidth) return 1.0;
    return (double)dm.dmPelsWidth / (double)lw;
}
/* The scale (in halves) at which each player's part of the frame has as many pixels
 * as the screen part showing it: the screens' own resolutions decide (two 4K screens,
 * four players: quarters 360 tall shown 2160 tall want 6x, held at 4x). */
static int ms_need_scale2(int players, const int* screen_of)
{
    RECT ex[MS_MAX_EXTRA], m; int idx[MS_MAX_EXTRA];
    const int np = ms_pick(ex, MS_MAX_EXTRA, &m, idx), screens = 1 + np;
    double sw[1 + MS_MAX_EXTRA] = {0}, sh[1 + MS_MAX_EXTRA] = {0};
    RECT c;
    if (s_d3d.hwnd && GetClientRect(s_d3d.hwnd, &c) && c.right > 0) {
        POINT o = { 0, 0 }; ClientToScreen(s_d3d.hwnd, &o);
        const RECT cr = { o.x, o.y, o.x + c.right, o.y + c.bottom };
        const double f = ms_px_scale(&cr);
        sw[0] = c.right * f; sh[0] = c.bottom * f;
    }
    for (int i = 0; i < np; i++) {
        const double f = ms_px_scale(&ex[i]);
        sw[i + 1] = (ex[i].right - ex[i].left) * f; sh[i + 1] = (ex[i].bottom - ex[i].top) * f;
    }
    int cnt[1 + MS_MAX_EXTRA] = {0};
    for (int p = 0; p < players && p < 4; p++) {
        int s = screen_of && screen_of[p] >= 0 && screen_of[p] < screens ? screen_of[p] : (p < screens ? p : screens - 1);
        cnt[s]++;
    }
    const double gw = s_d3d.width / 2.0, gh = players == 2 ? (double)s_d3d.height : s_d3d.height / 2.0;
    double need = 1.0;
    for (int s = 0; s < screens; s++) {
        if (!cnt[s] || gw <= 0 || gh <= 0) continue;
        const double nw = sw[s] / cnt[s] / gw, nh = sh[s] / gh;
        if (nw > need) need = nw; if (nh > need) need = nh;
    }
    int n2 = (int)ceil(need * 2.0 - 0.05);
    if (n2 > 8) n2 = 8;
    printf("[multiscreen] screens want x%g (%d players)\n", n2 * 0.5, players); fflush(stdout);
    return n2;
}
void rsx_multiscreen_request(int on, int players, const int* screen_of);
void rsx_multiscreen_request(int on, int players, const int* screen_of)
{
    if (!MS_SPLIT_EXTRAS) return;
    if (players >= 2 && players <= 4) InterlockedExchange(&s_ms_players, players);
    for (int p = 0; p < 4; p++) InterlockedExchange(&s_ms_map[p], screen_of && p < players ? screen_of[p] : -1);
    /* The sharper picture for the other monitors, from the next frame (res_scale_apply). */
    rsx_res_scale2_split(on ? ms_need_scale2(players >= 2 ? players : (int)s_ms_players, screen_of) : 0);
    if (s_d3d.hwnd) PostMessageA(s_d3d.hwnd, WM_APP_MULTISCREEN, (WPARAM)(on != 0), 0);
}
/* Player p (0-based) shares a screen with another player now: the camera gives that
 * view a 8:9 picture, which fills its half of the screen (src/main.cpp). */
static int ms_assign(int layout, int pl[1 + MS_MAX_EXTRA][2], int cnt[1 + MS_MAX_EXTRA]);
int rsx_multiscreen_shared(int p);
int rsx_multiscreen_shared(int p)
{
    if (!s_ms.on || ms_shown() != 4 || p < 0 || p > 3) return 0;
    int pl[1 + MS_MAX_EXTRA][2], cnt[1 + MS_MAX_EXTRA];
    ms_assign(4, pl, cnt);
    for (int k = 0; k <= s_ms.n; k++) if (cnt[k] == 2 && (pl[k][0] == p || pl[k][1] == p)) return 1;
    return 0;
}
/* The shape (width / height) player p's view is shown at: its screen's shape, half
 * of it when two players share that screen; 0 = not split across screens. The
 * camera takes it (src/main.cpp ms_aspect_get), so a 16:10 or ultrawide monitor
 * gets a picture of its own shape rather than a stretched 16:9 one. */
int rsx_host_client_size(unsigned* w, unsigned* h);
float rsx_multiscreen_aspect(int p);
float rsx_multiscreen_aspect(int p)
{
    const int layout = ms_shown();
    if (!s_ms.on || (layout != 2 && layout != 4) || p < 0 || p > 3) return 0.0f;
    int pl[1 + MS_MAX_EXTRA][2], cnt[1 + MS_MAX_EXTRA];
    ms_assign(layout, pl, cnt);
    for (int s = 0; s <= s_ms.n; s++)
        for (int k = 0; k < cnt[s]; k++) {
            if (pl[s][k] != p) continue;
            unsigned w = 0, h = 0;
            if (s == 0) { if (!rsx_host_client_size(&w, &h)) return 0.0f; }
            else { w = s_ms.ww[s - 1]; h = s_ms.wh[s - 1]; }
            if (!w || !h) return 0.0f;
            return (float)w / (float)h / (float)cnt[s];
        }
    return 0.0f;
}
/* The widest view's camera value (shape x h / w of its viewport): what the game's
 * other users of the aspect (shadow area, object culling) get, so a wider
 * screen's sides have shadows and objects too. 0 = not split across screens. */
float rsx_multiscreen_aspect_max(void);
float rsx_multiscreen_aspect_max(void)
{
    const int layout = ms_shown();
    if (!s_ms.on || (layout != 2 && layout != 4)) return 0.0f;
    float m = 0.0f;
    for (int p = 0; p < (layout == 2 ? 2 : 4); p++) {
        const float a = rsx_multiscreen_aspect(p) * (layout == 2 ? 2.0f : 1.0f);
        if (a > m) m = a;
    }
    return m;
}
int rsx_multiscreen_active(void);
int rsx_multiscreen_active(void) { return s_ms.on != 0; }

/* Called once on the window's thread after the main swap chain exists. */
static void ms_init(void)
{
    const char* e = getenv("MS_MULTISCREEN");
    if (MS_SPLIT_EXTRAS && ms_test() && e && *e && !(e[0] == '0' && !e[1])) ms_set(1);   /* dev: from the start */
}

/* Player p's region (0-based) in guest pixels for a layout. */
static void ms_region(int layout, int p, u32* x, u32* y, u32* w, u32* h)
{
    const u32 W = s_d3d.width, H = s_d3d.height;
    if (layout == 2)      { *w = W / 2; *h = H;     *x = p ? W / 2 : 0;    *y = 0; }
    else if (layout == 4) { *w = W / 2; *h = H / 2; *x = (p & 1) * (W / 2); *y = (p >> 1) * (H / 2); }
    else                  { *w = W;     *h = H;     *x = 0;                *y = 0; }
}

/* Which players each screen shows (screen 0 = the main window): pl[s][0..cnt-1]. With
 * fewer screens than players the last ones take two each. */
static int ms_assign(int layout, int pl[1 + MS_MAX_EXTRA][2], int cnt[1 + MS_MAX_EXTRA])
{
    const int screens = 1 + s_ms.n;
    int players = layout == 2 ? 2 : layout == 4 ? (s_ms_players == 3 ? 3 : 4) : 1;
    for (int s = 0; s < screens; s++) cnt[s] = 0;
    /* Not split (menus, loading): the whole frame, on the screens the players will be on only. */
    if (layout == 1) {
        int rp[1 + MS_MAX_EXTRA][2], rc[1 + MS_MAX_EXTRA];
        const int np = (int)s_ms_players;
        if (np >= 2) ms_assign(np == 2 ? 2 : 4, rp, rc);
        for (int s = 0; s < screens; s++) { pl[s][0] = 0; cnt[s] = s == 0 || (np >= 2 && rc[s] > 0); }
        return 1;
    }
    /* The players' own choice (the pop-up), when every player has a screen there and
     * none holds more than two. */
    { int ok = 1, c2[1 + MS_MAX_EXTRA] = {0};
      for (int p = 0; p < players && ok; p++) {
          const int m = (int)s_ms_map[p];
          if (m < 0 || m >= screens || c2[m] >= 2) ok = 0; else c2[m]++;
      }
      if (ok) {
          for (int p = 0; p < players; p++) { const int m = (int)s_ms_map[p]; pl[m][cnt[m]++] = p; }
          int u = 0; for (int k = 0; k < screens; k++) u += cnt[k] > 0;
          return u;
      } }
    const int used = players < screens ? players : screens;
    int shared = players - used;            /* screens with two players, at the end */
    if (shared > used) shared = used;
    int p = 0;
    for (int s = 0; s < used; s++) {
        const int k = s >= used - shared ? 2 : 1;
        for (int j = 0; j < k && p < players; j++) pl[s][cnt[s]++] = p++;
    }
    return used;
}

/* Render thread, before a batch is drawn: the pause menu's draws (mdup), made for the whole
 * frame, are drawn once in each player's view instead, by viewport: each screen keeps its
 * player's picture with the whole menu over it. The copies share the original's vertices and
 * constants (cb_slot). On a screen of another shape the menu keeps its own (16:9), centred. */
static void ms_menu_expand(void)
{
    u32 n = t_batch->draw_count < MAX_DRAWS ? t_batch->draw_count : MAX_DRAWS, m = 0;
    for (u32 d = 0; d < n; d++) if (t_batch->draws[d].is_vp && !t_batch->draws[d].is_clear && t_batch->draws[d].mdup) m++;
    if (!m) return;
    const int layout = rsx_multiscreen_layout();
    const int nv = layout == 2 ? 2 : layout == 4 ? (s_ms_players == 3 ? 3 : 4) : 0;
    if (!nv || n + m * (u32)(nv - 1) > MAX_DRAWS) return;
    u32 to = n + m * (u32)(nv - 1);
    t_batch->draw_count = to;
    for (u32 d = n; d-- > 0;) {
        const int dup = t_batch->draws[d].is_vp && !t_batch->draws[d].is_clear ? t_batch->draws[d].mdup : 0;
        if (!dup) { to--; if (to != d) t_batch->draws[to] = t_batch->draws[d]; continue; }
        const D3D12DrawRecord o = t_batch->draws[d];
        for (int p = nv; p-- > 0;) {
            D3D12DrawRecord* r = &t_batch->draws[--to];
            *r = o; r->mdup = 0; r->pview = (u8)(p + 1);
            if (o.mdvb[p]) r->vb_byte_offset = o.mdvb[p];
            ms_region(layout, p, &r->vp_x, &r->vp_y, &r->vp_w, &r->vp_h);
            r->sc_x = r->vp_x; r->sc_y = r->vp_y; r->sc_w = r->vp_w; r->sc_h = r->vp_h;
            const float S = rsx_multiscreen_aspect(p) * 9.0f / 16.0f;
            if (dup == 5 && S > 1.02f) ;                              /* right across any screen */
            else if (dup >= 3 && S > 1.02f) {
                /* A strip from the edge (behind "Paused", behind the buttons) still reaches the
                 * edge of a wider screen: its inner end sits where the rest of the menu is. */
                const float in = dup == 3 ? o.mdx1 : -o.mdx0;          /* the inner end, seen from the strip's edge at -1 */
                const float k = (in / S + 1.0f) / (in + 1.0f);
                const u32 w = (u32)(r->vp_w * k);                      /* inside the view: a viewport past the picture is not used */
                if (dup == 4) r->vp_x += r->vp_w - w;
                r->vp_w = w;
            }
            else if (dup == 1 && S > 1.02f)      { const u32 w = (u32)(r->vp_w / S); r->vp_x += (r->vp_w - w) / 2; r->vp_w = w; }
            else if (dup != 2 && S > 0.0f && S < 0.98f) { const u32 h = (u32)(r->vp_h * S); r->vp_y += (r->vp_h - h) / 2; r->vp_h = h; }
        }
    }
}

/* Two players' quadrants side by side in the top half of dst. */
static void ms_copy_pair(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src, int a, int b)
{
    const u32 qw = RSZ(s_d3d.width / 2), qh = RSZ(s_d3d.height / 2);
    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = dst; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = src; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const int pp[2] = { a, b };
    for (int k = 0; k < 2; k++) {
        u32 x, y, w, h; ms_region(4, pp[k], &x, &y, &w, &h);
        D3D12_BOX box = { RSZ(x), RSZ(y), 0, RSZ(x) + qw, RSZ(y) + qh, 1 };
        cl->lpVtbl->CopyTextureRegion(cl, &dl, k ? qw : 0, 0, 0, &sl, &box);
    }
}

static void ms_barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x = {0};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.pResource = r; x.Transition.StateBefore = a; x.Transition.StateAfter = b;
    cl->lpVtbl->ResourceBarrier(cl, 1, &x);
}

/* Before the backbuffer goes to PRESENT (it is a RENDER_TARGET here): settle this frame's
 * layout and copy each extra screen's players into that screen's window. */
static void ms_frame_copy(ID3D12GraphicsCommandList* cl, u32 fi)
{
    s_ms.copied = 0;
    if (!s_ms.on) {
        /* Back to one screen: the main window shows the whole frame again. */
        if (s_ms.src_w && (s_ms.src_w != RSZ(s_d3d.width) || s_ms.src_h != RSZ(s_d3d.height))) {
            s_ms.src_w = RSZ(s_d3d.width); s_ms.src_h = RSZ(s_d3d.height);
            s_d3d.swap_chain->lpVtbl->SetSourceSize(s_d3d.swap_chain, s_ms.src_w, s_ms.src_h);
        }
        InterlockedExchange(&s_ms_seen, 0);
        return;
    }
    if (!(t_is_worker ? t_batch->present : s_present_this_frame)) return;
    const LONG seen = InterlockedExchange(&s_ms_seen, 0);
    if (s_dbg_last_draws) {
        int q = 0;
        for (int i = 0; i < 4; i++) q += (seen >> (2 + i)) & 1;
        const int l = q >= 2 ? 4 : (seen & 3) == 3 ? 2 : 1;
        if (l == s_ms.cand) { if (s_ms.cand_n < 1000) s_ms.cand_n++; }
        else { s_ms.cand = l; s_ms.cand_n = 1; }
        /* A few frames in a row before switching: a menu frame with one half-sized draw
         * must not flip the screens. Leaving split screen waits longer (about a second):
         * a race had a few frames without the players' viewports (4-player test, ms4a). */
        /* The split of the race's own player count switches at once: the first frames after
         * loading are slow, and four of them showed every screen the whole split picture
         * for about a second. */
        const int fits = (s_ms.cand == 2 && s_ms_players == 2) || (s_ms.cand == 4 && s_ms_players > 2);
        if (s_ms.cand != s_ms.layout && s_ms.cand_n >= (s_ms.cand == 1 ? 30 : fits ? 1 : 4)) {
            s_ms.layout = s_ms.cand;
            printf("[multiscreen] layout %s\n", s_ms.layout == 4 ? "quadrants" : s_ms.layout == 2 ? "halves" : "full frame");
        }
    }
    /* The settings menu (host_overlay_draw) is copied unscaled into the middle of the
     * frame: while it is open, player 1's screen shows the whole frame, menu included. */
    const int layout = s_ms_overlay ? 1 : ms_shown();
    s_ms_overlay = 0;
    int pl[1 + MS_MAX_EXTRA][2], cnt[1 + MS_MAX_EXTRA];
    ms_assign(layout, pl, cnt);
    { const int key = layout * 1000 + (int)s_ms_players * 100 + cnt[0] * 10 + (s_ms.n > 0 ? cnt[1] : 0);
      if (layout > 1 && key != s_ms.said) { s_ms.said = key;
          for (int s = 0; s <= s_ms.n; s++)
              if (cnt[s]) printf("[multiscreen] screen %d: player %d%s%s\n", s + 1, pl[s][0] + 1,
                                 cnt[s] > 1 ? " and player " : "", cnt[s] > 1 ? (pl[s][1] == 1 ? "2" : pl[s][1] == 2 ? "3" : "4") : "");
          fflush(stdout); } }
    const int main_pair = layout == 4 && cnt[0] == 2 && s_ms.tmp && s_ms.tmp_w == RSZ(s_d3d.width);
    u32 x, y, w, h;
    u32 mw, mh;
    if (main_pair) { mw = 2 * RSZ(s_d3d.width / 2); mh = RSZ(s_d3d.height / 2); }
    else { ms_region(layout, layout == 1 ? 0 : pl[0][0], &x, &y, &w, &h); mw = RSZ(w); mh = RSZ(h); }
    if (mw != s_ms.src_w || mh != s_ms.src_h) {
        s_ms.src_w = mw; s_ms.src_h = mh;
        s_d3d.swap_chain->lpVtbl->SetSourceSize(s_d3d.swap_chain, s_ms.src_w, s_ms.src_h);
    }

    ID3D12Resource* bb = s_d3d.render_targets[fi];
    D3D12_RESOURCE_BARRIER b[1 + MS_MAX_EXTRA] = {0};
    for (int i = 0; i <= s_ms.n; i++) {
        b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    b[0].Transition.pResource = bb;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12Resource* dst[MS_MAX_EXTRA];
    for (int i = 0; i < s_ms.n; i++) {
        dst[i] = s_ms.buf[i][s_ms.sc[i]->lpVtbl->GetCurrentBackBufferIndex(s_ms.sc[i])];
        b[1 + i].Transition.pResource = dst[i];
        b[1 + i].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b[1 + i].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    cl->lpVtbl->ResourceBarrier(cl, 1 + s_ms.n, b);
    for (int i = 0; i < s_ms.n; i++) {
        const int s = i + 1;
        const int used = cnt[s] > 0;
        if (used != !s_ms.hidden[i]) {
            ShowWindowAsync(s_ms.hwnd[i], used ? SW_SHOWNOACTIVATE : SW_HIDE);
            s_ms.hidden[i] = !used;
        }
        if (!used) continue;
        /* Made at the old scale and not resized yet (res_scale_apply, next frame). */
        if (s_ms.bw[i] != RSZ(s_d3d.width) || s_ms.bh[i] != RSZ(s_d3d.height)) continue;
        u32 sw, shh;
        if (cnt[s] == 2) {
            ms_copy_pair(cl, dst[i], bb, pl[s][0], pl[s][1]);
            sw = 2 * RSZ(s_d3d.width / 2); shh = RSZ(s_d3d.height / 2);   /* 32:9 -> the window: each view 8:9 */
        } else {
            ms_region(layout, layout == 1 ? 0 : pl[s][0], &x, &y, &w, &h);
            D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
            dl.pResource = dst[i]; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.pResource = bb;     sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_BOX box = { RSZ(x), RSZ(y), 0, RSZ(x + w), RSZ(y + h), 1 };
            cl->lpVtbl->CopyTextureRegion(cl, &dl, 0, 0, 0, &sl, &box);
            sw = RSZ(w); shh = RSZ(h);
        }
        if (sw != s_ms.xs_w[i] || shh != s_ms.xs_h[i]) {
            s_ms.xs_w[i] = sw; s_ms.xs_h[i] = shh;
            s_ms.sc[i]->lpVtbl->SetSourceSize(s_ms.sc[i], sw, shh);
        }
    }
    if (main_pair) {
        /* The main screen shared (4 players on 2 screens): its two views side by side in
         * the top half of the backbuffer, through tmp (a copy may not overlap itself);
         * the source size shows that half over the whole window. */
        const int a = pl[0][0], c = pl[0][1];
        D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
        dl.pResource = s_ms.tmp; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sl.pResource = bb;       sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const u32 qw = RSZ(s_d3d.width / 2), qh = RSZ(s_d3d.height / 2);
        const int pp[2] = { a, c };
        for (int k = 0; k < 2; k++) {
            ms_region(4, pp[k], &x, &y, &w, &h);
            D3D12_BOX box = { RSZ(x), RSZ(y), 0, RSZ(x) + qw, RSZ(y) + qh, 1 };
            cl->lpVtbl->CopyTextureRegion(cl, &dl, k ? qw : 0, 0, 0, &sl, &box);
        }
        ms_barrier(cl, s_ms.tmp, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ms_barrier(cl, bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        { D3D12_TEXTURE_COPY_LOCATION bl = {0}, kl = {0};
          bl.pResource = bb; bl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
          kl.pResource = s_ms.tmp; kl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
          D3D12_BOX all = { 0, 0, 0, 2 * qw, qh, 1 };
          cl->lpVtbl->CopyTextureRegion(cl, &bl, 0, 0, 0, &kl, &all); }
        ms_barrier(cl, s_ms.tmp, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;   /* flipped back below */
    }
    for (int i = 0; i <= s_ms.n; i++) {
        const D3D12_RESOURCE_STATES t = b[i].Transition.StateBefore;
        b[i].Transition.StateBefore = b[i].Transition.StateAfter;
        b[i].Transition.StateAfter  = t;
    }
    cl->lpVtbl->ResourceBarrier(cl, 1 + s_ms.n, b);
    s_ms.copied = 1;
}

/* Before the main present: in split screen (2 or 4 views), hold frames to a steady pace,
 * 30 fps by default. Uncapped it swung between 15 and 35 and looked laggier than a steady
 * 30. MS_FPS_CAP=<fps> changes it, 0 turns it off. Sleeps to ~1.5 ms short, then spins. */
static void ms_pace(void)
{
    static int cap = -1;
    if (cap < 0) { const char* e = getenv("MS_FPS_CAP"); cap = e ? atoi(e) : 30; }
    if (!s_ms.on || s_ms.layout < 2 || cap <= 0) return;
    static LARGE_INTEGER f, next;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    const LONGLONG step = f.QuadPart / cap;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!next.QuadPart || now.QuadPart > next.QuadPart + step) next.QuadPart = now.QuadPart;   /* late: restart */
    else {
        for (;;) {
            QueryPerformanceCounter(&now);
            const LONGLONG left = next.QuadPart - now.QuadPart;
            if (left <= 0) break;
            const LONGLONG ms = left * 1000 / f.QuadPart;
            if (ms >= 2) Sleep((DWORD)(ms - 1)); else YieldProcessor();
        }
    }
    next.QuadPart += step;
}

/* After the main present: show the copies. Interval 0 so the main window's vsync is the
 * only wait in the frame. */
static void ms_present(void)
{
    if (!s_ms.copied) return;
    for (int i = 0; i < s_ms.n; i++) if (!s_ms.hidden[i]) s_ms.sc[i]->lpVtbl->Present(s_ms.sc[i], 0, 0);
    s_ms.copied = 0;
}
