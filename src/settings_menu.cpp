/* The port's own settings page, opened from the game's Options menu and from
 * Options in the pause menu.
 *
 * The game's Options page (gui/options.gui) has a fourth entry, LANGUAGE, that
 * it hides unless the script function DisplayLanguageSelection says yes. At
 * boot, function descriptors in guest memory are pointed at host code:
 *   DisplayLanguageSelection  -> yes, once the entry has been turned into
 *                                PCIFIC (ms_menu_layout, one hook in lifted code)
 *   GameTypeSetDemo           -> open this page (no .gui file uses the name)
 * The pause menu's Options (gui/pausemenu-options.gui) has no spare entry, so
 * it gets a fourth row (add_pause_row). That page also hides itself on every
 * Cross, before the row's own action runs. So the rows report which one is
 * highlighted (GameTypeSetDemoSplitScreen: ours, GameTypeSetGui: another),
 * and the page asks WidgetHasFocus whether to hide. No .gui file uses those
 * names; they point at host code too.
 * Nothing on the disc changes. MS_SETTINGS_MENU=0 turns it off.
 *
 * The page is drawn with GDI into an image that the renderer copies over the
 * finished frame (rsx_host_overlay), so it also works in fullscreen and under
 * Proton. While it is open, cellPad hands its buttons here and the game sees
 * none. Settings are kept in launcher.ini, shared with the launcher. */
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ppu_recomp.h"
#include "win32_compat.h"
#ifdef _WIN32
#include <windows.h>
#include "ui_font.h"
#undef min
#undef max
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <time.h>
#include <vector>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
extern "C" uint8_t* vm_base;
extern "C" {
/* cellPad.c: gets port 0's digital buttons (DIGITAL1 | DIGITAL2 << 8); nonzero = hide them from the game. */
extern int (*volatile cellPad_host_menu_input)(unsigned buttons);
/* cellAudio.c: output gain, < 0 = not set yet. */
extern volatile float cellAudio_host_volume;
/* rsx_d3d12_backend.c: RGBA8 image to copy over the frame, or 0. */
extern int (*volatile rsx_host_overlay)(unsigned bw, unsigned bh, unsigned* w, unsigned* h,
                                        unsigned char* dst, unsigned pitch, unsigned cap);
void rsx_host_set_fullscreen(int on);
void rsx_host_set_vsync(int mode);
int rsx_host_vsync_choice(int mode);
/* rsx_d3d12_backend.c: squeeze for 2D overlays on a window not shaped like the frame. */
void rsx_host_hud_scale(float* sx, float* sy);
/* cellSaveData.c: asks whether another user's save may be removed (1) or the game quits (0). */
extern int (*volatile cellSaveData_host_foreign_prompt)(const char* dir);
}

#include "keybinds.h"
#include "pad_glyphs.h"

/* Trophies: the set read from the player's disc (sceNpTrophy.c) and the icon
 * and grade helpers of the unlock pop-up (src/trophy_popup.cpp). */
extern "C" {
int sceNpTrophy_host_count(void);
int sceNpTrophy_host_info(int id, const char** name, const char** detail, int* grade,
                          int* hidden, int* unlocked, unsigned long long* when);
int trophy_icon_bgra(int id, int w, int h, uint32_t* out);
const char* trophy_grade_name(int g);
unsigned trophy_grade_rgb(int g);
}
bool trophy_progress_get(int id, int earned_others, int total, double* frac, std::string* text);   /* trophy_progress.cpp */
extern "C" void update_notice_menu(void);   /* trophy_popup.cpp */
extern "C" int ms_mods_any_on(void);   /* mod_loader.cpp: no trophies (or online) while it is 1 */

#define SLOG(...) do { fprintf(stderr, "[settings] " __VA_ARGS__); fputc('\n', stderr); } while (0)

/* ---- settings ---- */
struct Setting {
    const char* key;                 /* launcher.ini */
    const char* label;
    const char* help;
    int lo, hi, step, def;
    bool live;
    int value, booted;
};
enum { S_FPS, S_VSYNC, S_RES, S_FULL, S_SHADOWS, S_EFFECTS, S_DETAIL, S_BLUR, S_DEBRIS, S_SHAKE, S_ZOOM, S_VOL, S_O3, S_LOGO, S_KBP, S_COUNT };
static Setting g_set[S_COUNT] = {
    { "fps", "Frame rate", "30 is the original speed. 60+ has no limit and is not steady yet.", 30, 60, 30, 30, false, 0, 0 },
    { "vsync", "VSync", "Pick a lower rate if your PC can't keep up. Off can tear, but 60+ has no limit.", 0, 4, 1, 1, true, 0, 0 },
    /* res_scale is held in halves (3 = 1.5x); launcher.ini keeps "1.5". */
    { "res_scale", "Resolution", "Higher is sharper, but needs a faster graphics card.", 2, 8, 1, 2, false, 0, 0 },
    { "fullscreen", "Fullscreen", "Fills the screen the game is on.", 0, 1, 1, 0, true, 0, 0 },
    /* Graphics: read by the mod loader at boot (src/mods/mod_loader.cpp, gfx_*). High is the game's own. */
    { "gfx_shadows", "Shadows", "Shadow sharpness and distance. Lower is faster; Ultra is sharpest.", 0, 3, 1, 2, false, 0, 0 },
    { "gfx_effects", "Effects", "Smoke, dust, mud spray and rain. Lower runs faster on a Steam Deck.", 0, 2, 1, 2, false, 0, 0 },
    { "gfx_detail", "Detail distance", "How far objects keep their detail. Ultra needs a fast CPU.", 0, 3, 1, 2, false, 0, 0 },
    { "gfx_motion_blur", "Motion blur", "Blur at high speed.", 0, 1, 1, 1, false, 0, 0 },
    { "gfx_debris", "Debris", "Flying wreckage from crashes.", 0, 1, 1, 1, false, 0, 0 },
    /* Camera: read by the mod loader at boot (src/mods/mod_loader.cpp, cam_*). On is the game's own. */
    { "cam_shake", "Camera shake", "The chase camera shakes at speed, most of all when boosting.", 0, 1, 1, 1, false, 0, 0 },
    { "cam_zoom", "Camera zoom", "The view widens as you speed up or boost. Off holds it wide.", 0, 1, 1, 1, false, 0, 0 },
    { "volume", "Volume", "Volume of the whole game. Music and effects are under Audio.", 0, 100, 5, 100, true, 0, 0 },
    { "fxc_o3", "Faster shaders", "Takes longer to prepare shaders the first time they are used.", 0, 1, 1, 1, false, 0, 0 },
    { "recomp_logo", "PCific logo", "Shows the PCific logo when the game starts.", 0, 1, 1, 1, false, 0, 0 },
    { "kb_player", "Keyboard player", "Split screen: which player the keyboard is beside controllers.", 0, 4, 1, 0, true, 0, 0 },
};
enum { R_NAME = S_COUNT, R_KEYS, R_PAD, R_TROPHY, R_COUNT };  /* the last rows: the online name, the keys, controller and trophy pages */
static std::mutex g_lock;
static char g_ini[MAX_PATH];
static std::atomic<bool> g_open{false};
static bool g_deaf, g_dirty;
/* Exit Game, the main menu's last entry (where MOTORSTORE was: the PlayStation
 * Store, which a PC cannot reach). It opens this page as a Yes / No question;
 * Yes quits the way closing the window does (ps3_host_quit: the game gets
 * REQUEST_EXITGAME and a save in flight is waited for). */
static bool g_qpage;
/* Another user's save (GitHub #32): the PS3's own message, shown while the
 * load waits in cellSaveData (foreign_prompt). g_fans: -1 waiting, 1 delete, 0 quit. */
static bool g_fpage;
static std::atomic<int> g_fans{-1};
/* Split screen on several monitors (ps3recomp/libs/video/rsx_multiscreen.inc): asked
 * after the game's 2/3/4 PLAYERS choice (SplitScreenSetNumPlayers) when more than one
 * monitor is connected. g_mstep 0: each controller (or the keyboard) takes a player
 * number with Cross, plugged in now or before (cellPad_claim); 1: one screen or a
 * screen each (g_msel); 2: which screen each player is on (g_mscreen). The answer is
 * kept in launcher.ini multiscreen, which at the next start also raises the
 * resolution for the bigger views (MS_MULTISCREEN). */
static bool g_mpage, g_ms_booted;
static int g_msel, g_mplayers, g_mmons, g_mstep, g_mrow;
static int g_mclaim[4];                        /* controller key per player, -1 free, -2 keyboard */
static int g_mscreen[4];                       /* screen per player, 0 = this one */
static int g_mnscr;
static float g_mdx[4], g_mdy[4];               /* each screen's place beside this one */
static unsigned g_mprev[40], g_mkbprev, g_mfprev[4];   /* buttons last seen, per controller key (+8); tests' PAD_FILE ports */
static int g_mctl_n = -1;
extern "C" void rsx_multiscreen_request(int on, int players, const int* screen_of);
extern "C" int rsx_multiscreen_monitors(void);
extern "C" int rsx_multiscreen_active(void);
extern "C" int rsx_multiscreen_screens(float* dx, float* dy, int max);
static std::atomic<unsigned> g_input_at{0};    /* GetTickCount of the last menu_input call */
extern "C" void ps3_host_quit(const char* why);   /* cellSysutil.c */
static int g_sel, g_first;                     /* selected row, first row shown */
static unsigned g_prev, g_version = 1;

/* ---- online name (launcher.ini name=, read by main at boot) ---- */
static std::string g_name, g_name_booted, g_os_name, g_edit;
static bool g_editing, g_name_bad, g_kb_prime;
static int g_cur;
static const char kChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

/* An online ID: 3-16 letters, digits, - or _, starting with a letter. */
static bool name_ok(const std::string& s)
{
    if (s.size() < 3 || s.size() > 16 || !isalpha((unsigned char)s[0])) return false;
    for (char c : s) if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
    return true;
}

static void edit_start()
{
    g_edit = g_name.empty() ? (name_ok(g_os_name) ? g_os_name : "Player") : g_name;
    g_cur = (int)g_edit.size() < 16 ? (int)g_edit.size() : 15;
    g_editing = true; g_name_bad = false; g_kb_prime = true; g_version++;
}

static void edit_end(bool keep)
{
    if (keep && !name_ok(g_edit)) { g_name_bad = true; g_version++; return; }
    if (keep && g_edit != g_name) { g_name = g_edit; g_dirty = true; }
    g_editing = false; g_name_bad = false; g_version++;
}

static void edit_insert(char c)
{
    if (g_edit.size() >= 16) return;
    g_edit.insert(g_edit.begin() + g_cur, c);    g_cur = std::min(g_cur + 1, 15);
    g_name_bad = false; g_version++;
}

/* Up/Down: the next or previous character at the cursor (past the end: a new one). */
static void edit_cycle(int dir)
{
    const int n = (int)sizeof kChars - 1;
    if (g_cur >= (int)g_edit.size()) {
        if (g_edit.size() < 16) { g_edit += dir > 0 ? 'A' : '_'; g_name_bad = false; g_version++; }
        return;
    }
    const char* p = strchr(kChars, g_edit[g_cur]);
    int i = p ? (int)(p - kChars) : 0;
    g_edit[g_cur] = kChars[((i + dir) % n + n) % n];
    g_name_bad = false; g_version++;
}

static void edit_delete(bool before)
{
    int at = before ? g_cur - 1 : g_cur;
    if (!before && at >= (int)g_edit.size()) at = (int)g_edit.size() - 1;
    if (at < 0 || at >= (int)g_edit.size()) return;
    g_edit.erase(g_edit.begin() + at);
    if (before || g_cur > (int)g_edit.size()) g_cur = std::max(0, g_cur - 1);
    g_name_bad = false; g_version++;
}

/* Typing on a keyboard while the name is edited. Letters are also pad
 * buttons (Z = Cross, X = Circle, ...), so while any of these keys is down
 * the pad's buttons are ignored. Only when the game's window has focus. */
static bool key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static bool edit_keyboard()
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (!fg || !GetWindowThreadProcessId(fg, &pid) || pid != GetCurrentProcessId()) return false;
    static bool was[256];
    if (g_kb_prime) {                          /* keys already down when editing began */
        g_kb_prime = false;
        for (int vk = 1; vk < 256; vk++) was[vk] = key_down(vk);
    }
    bool any = false;
    auto pressed = [&](int vk) {
        const bool d = key_down(vk), e = d && !was[vk];
        was[vk] = d; any |= d;
        return e;
    };
    const bool shift = key_down(VK_SHIFT);
    any |= shift;
    for (int vk = 'A'; vk <= 'Z'; vk++) if (pressed(vk)) edit_insert((char)(shift ? vk : vk - 'A' + 'a'));
    for (int vk = '0'; vk <= '9'; vk++) if (pressed(vk)) edit_insert((char)vk);
    for (int vk = VK_NUMPAD0; vk <= VK_NUMPAD9; vk++) if (pressed(vk)) edit_insert((char)('0' + vk - VK_NUMPAD0));
    if (pressed(VK_OEM_MINUS) || pressed(VK_SUBTRACT)) edit_insert(shift ? '_' : '-');
    if (pressed(VK_SPACE)) edit_insert('_');
    if (pressed(VK_BACK)) edit_delete(true);
    if (pressed(VK_DELETE)) edit_delete(false);
    if (pressed(VK_HOME)) { g_cur = 0; g_version++; }
    if (pressed(VK_END)) { g_cur = std::min((int)g_edit.size(), 15); g_version++; }
    const bool enter = pressed(VK_RETURN), esc = pressed(VK_ESCAPE);
    if (enter) edit_end(true);
    else if (esc) edit_end(false);
    return any;
}

static std::string name_text()
{
    if (!g_editing) return g_name.empty() ? (g_os_name.empty() ? "Player" : g_os_name) : g_name;
    std::string s;
    for (int i = 0; i <= (int)g_edit.size() && i < 16; i++) {
        const char c = i < (int)g_edit.size() ? g_edit[i] : ' ';
        if (i == g_cur) { s += '['; s += c; s += ']'; } else if (i < (int)g_edit.size()) s += c;
    }
    return s;
}

/* Port 0's digital buttons as cellPad hands them to menu_input. */
enum { B_UP = 0x10, B_RIGHT = 0x20, B_DOWN = 0x40, B_LEFT = 0x80, B_START = 0x08, B_CIRCLE = 0x2000, B_CROSS = 0x4000, B_SQUARE = 0x8000 };

/* ---- keyboard controls (GitHub #22): launcher.ini [keys], src/keybinds.h ---- */
enum { K_RESET = CELLPAD_KB_COUNT, K_COUNT };   /* the last row: back to the defaults */
static int g_keys[CELLPAD_KB_COUNT][2];
static bool g_kpage, g_capture, g_kwait, g_keys_dirty, g_kprime;
static int g_ksel, g_kslot, g_kfirst;
static std::string g_kmsg;

static void keys_apply()
{
    for (int a = 0; a < CELLPAD_KB_COUNT; a++)
        for (int j = 0; j < 2; j++) cellPad_kb_bind[a][j] = g_keys[a][j];
}

static void keys_load()
{
    for (int a = 0; a < CELLPAD_KB_COUNT; a++) {
        g_keys[a][0] = kKbActions[a].def[0]; g_keys[a][1] = kKbActions[a].def[1];
        char v[64] = "";
        GetPrivateProfileStringA("keys", kKbActions[a].ini, "", v, sizeof v, g_ini);
        if (v[0] && !kb_parse_pair(v, g_keys[a])) SLOG("launcher.ini [keys] %s=%s: not a key, the default stays", kKbActions[a].ini, v);
    }
    keys_apply();
}

static void keys_save()
{
    for (int a = 0; a < CELLPAD_KB_COUNT; a++) {
        char v[64]; kb_format_pair(g_keys[a], v, sizeof v);
        if (!WritePrivateProfileStringA("keys", kKbActions[a].ini, v, g_ini))
            SLOG("could not write [keys] %s to %s (%lu)", kKbActions[a].ini, g_ini, GetLastError());
    }
}

static std::string key_text(int vk)
{
    char b[16]; const char* n = vk ? kb_display(vk, b, sizeof b) : nullptr;
    return n ? n : "-";
}

/* Keys that count as pressed while a new key is awaited: not mouse buttons, not
 * the left/right forms of Shift, Ctrl and Alt (their plain codes are read). */
static bool key_scannable(int vk) { return vk >= 8 && !(vk >= VK_LSHIFT && vk <= VK_RMENU); }
static bool game_focused()
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    return fg && GetWindowThreadProcessId(fg, &pid) && pid == GetCurrentProcessId();
}
static bool any_key_down()
{
    for (int vk = 8; vk < 256; vk++) if (key_scannable(vk) && (GetAsyncKeyState(vk) & 0x8000)) return true;
    return false;
}

/* The keys page's input. Keyboard keys are pad buttons too, so after a key is
 * taken every button is ignored until all keys are up. */
static int keys_input(unsigned btn, unsigned edge)
{
    if (g_kwait) {
        if (any_key_down()) return 1;
        g_kwait = false;
        return 1;
    }
    if (g_capture) {
        static bool was[256];
        if (g_kprime) { g_kprime = false; for (int vk = 0; vk < 256; vk++) was[vk] = key_down(vk); return 1; }
        int got = 0;
        const bool focus = game_focused();
        for (int vk = 8; vk < 256; vk++) {
            if (!key_scannable(vk)) continue;
            const bool d = focus && key_down(vk);
            if (d && !was[vk] && !got) got = vk;
            was[vk] = d;
        }
        if (got) {
            g_capture = false; g_kwait = true; g_version++;
            char nb[16];
            if (got == VK_ESCAPE) g_kmsg = "Not changed.";
            else if (kb_reserved(got)) g_kmsg = "F10 opens the mod menu, so it can't be used.";
            else if (!kb_name(got, nb, sizeof nb)) g_kmsg = "That key can't be used.";
            else {
                int was_on;
                kb_assign(g_keys, g_ksel, g_kslot, got, &was_on);
                keys_apply(); g_keys_dirty = true;
                g_kmsg = was_on >= 0 ? key_text(got) + " was on " + kKbActions[was_on].label + ": removed there." : "";
            }
            return 1;
        }
        if ((edge & B_CIRCLE) && !any_key_down()) { g_capture = false; g_kmsg = "Not changed."; g_version++; }
        return 1;
    }
    if (edge & B_UP)   { g_ksel = (g_ksel + K_COUNT - 1) % K_COUNT; g_kmsg.clear(); g_version++; }
    if (edge & B_DOWN) { g_ksel = (g_ksel + 1) % K_COUNT; g_kmsg.clear(); g_version++; }
    if (edge & (B_LEFT | B_RIGHT)) { g_kslot ^= 1; g_version++; }
    if (g_ksel == K_RESET) {
        if (edge & B_CROSS) {
            for (int a = 0; a < CELLPAD_KB_COUNT; a++) { g_keys[a][0] = kKbActions[a].def[0]; g_keys[a][1] = kKbActions[a].def[1]; }
            keys_apply(); g_keys_dirty = true; g_kmsg = "All keys are back to the defaults."; g_version++;
        }
    } else if (edge & B_CROSS) {
        g_capture = true; g_kprime = true; g_kmsg.clear(); g_version++;
    } else if (edge & B_SQUARE) {
        int was_on; kb_assign(g_keys, g_ksel, g_kslot, 0, &was_on);
        keys_apply(); g_keys_dirty = true; g_version++;
    }
    if (edge & (B_CIRCLE | B_START)) { g_kpage = false; g_kmsg.clear(); g_version++; }
    (void)btn;
    return 1;
}

/* ---- controller buttons (GitHub #22): launcher.ini [pad], src/keybinds.h ---- */
enum { P_RESET = CELLPAD_PB_COUNT, P_COUNT };   /* the last row: back to the defaults */
static int g_pad[CELLPAD_PB_COUNT];             /* game button -> physical button */
static bool g_ppage, g_pcap, g_pwait, g_pad_dirty;
static bool g_tpage, g_tdirect;                /* the trophy list; opened from the main menu */
static int g_tsel, g_tfirst;
static int trophy_page_input(unsigned edge)
{
    const int n = std::max(1, sceNpTrophy_host_count());
    if (edge & B_UP)   { g_tsel = (g_tsel + n - 1) % n; g_version++; }
    if (edge & B_DOWN) { g_tsel = (g_tsel + 1) % n; g_version++; }
    if (edge & B_LEFT)  { g_tsel = std::max(0, g_tsel - 5); g_version++; }
    if (edge & B_RIGHT) { g_tsel = std::min(n - 1, g_tsel + 5); g_version++; }
    if (edge & (B_CIRCLE | B_START)) {
        g_tpage = false;
        if (g_tdirect) { g_open = false; g_deaf = true; g_tdirect = false; }
        g_version++;
    }
    return 1;
}
static int g_psel, g_pfirst;
static unsigned g_pcap_at;
static std::string g_pmsg;

static void pad_apply() { for (int i = 0; i < CELLPAD_PB_COUNT; i++) cellPad_pad_bind[i] = g_pad[i]; }
static void pad_load()
{
    int b[CELLPAD_PB_COUNT]; pb_defaults(b);
    bool any = false;
    for (const PbAction& a : kPbActions) {
        char v[32] = "";
        GetPrivateProfileStringA("pad", a.ini, "", v, sizeof v, g_ini);
        if (!v[0]) continue;
        const int p = pb_parse(v);
        if (p < 0) { SLOG("launcher.ini [pad] %s=%s: not a button, the default stays", a.ini, v); continue; }
        b[a.bit] = p; any = true;
    }
    if (any && !pb_valid(b)) { SLOG("launcher.ini [pad]: two actions share a button, using the defaults"); pb_defaults(b); }
    memcpy(g_pad, b, sizeof g_pad);
    pad_apply();
}
static void pad_save()
{
    for (const PbAction& a : kPbActions)
        if (!WritePrivateProfileStringA("pad", a.ini, kPbIni[g_pad[a.bit]], g_ini))
            SLOG("could not write [pad] %s to %s (%lu)", a.ini, g_ini, GetLastError());
}
/* Names follow the pad in use: 0 Xbox, 1 PlayStation, 2 Nintendo. */
static int pb_kind()
{
    const int k = pad_glyph_kind();
    return k == GK_PS ? 1 : k == GK_SWITCH ? 2 : 0;
}

/* The controller page's input. The page moves with the game's buttons (so with
 * the bindings as they are); a new button is read from the pad as it is. */
static int pad_page_input(unsigned btn, unsigned edge)
{
    const unsigned raw = cellPad_host_pad_raw;
    if (g_pwait) {                             /* until the pad is let go */
        if (raw || btn) return 1;
        g_pwait = false;
        return 1;
    }
    if (g_pcap) {
        static unsigned held;
        if (g_pcap_at == 0) { g_pcap_at = GetTickCount(); held = raw; }
        held &= raw;                           /* down when asked: counts once let go */
        const unsigned fresh = raw & ~held;
        const bool esc = game_focused() && key_down(VK_ESCAPE);
        if (fresh) {
            int phys = 0; while (!(fresh >> phys & 1)) phys++;
            const int game = kPbActions[g_psel].bit;
            const int other = pb_assign(g_pad, game, phys);
            pad_apply(); g_pad_dirty = true;
            g_pmsg = other >= 0 ? std::string(kPbName[pb_kind()][phys]) + " was on " + kPbActions[pb_row(other)].label + ": swapped." : "";
            g_pcap = false; g_pwait = true; g_version++;
        } else if (esc || GetTickCount() - g_pcap_at > 6000) {
            g_pcap = false; g_pwait = esc; g_pmsg = "Not changed."; g_version++;
        }
        return 1;
    }
    if (edge & B_UP)   { g_psel = (g_psel + P_COUNT - 1) % P_COUNT; g_pmsg.clear(); g_version++; }
    if (edge & B_DOWN) { g_psel = (g_psel + 1) % P_COUNT; g_pmsg.clear(); g_version++; }
    if (edge & B_CROSS) {
        if (g_psel == P_RESET) { pb_defaults(g_pad); pad_apply(); g_pad_dirty = true; g_pmsg = "All buttons are back to the defaults."; }
        else { g_pcap = true; g_pcap_at = 0; g_pmsg.clear(); }
        g_version++;
        return 1;
    }
    if (edge & (B_CIRCLE | B_START)) { g_ppage = false; g_pmsg.clear(); g_version++; }
    return 1;
}

static std::string value_text(const Setting& s)
{
    char b[32];
    if (&s == &g_set[S_FPS]) snprintf(b, sizeof b, s.value >= 60 ? "%d+ fps" : "%d fps", s.value);
    else if (&s == &g_set[S_RES]) snprintf(b, sizeof b, "%gx (%dp)", s.value * 0.5, 360 * s.value);
    else if (&s == &g_set[S_VOL]) snprintf(b, sizeof b, "%d%%", s.value);
    else if (&s == &g_set[S_VSYNC]) {   /* 1 the screen's rate, 2 half, 3 a third, 4 60 */
        if (!s.value) return "Off";
        const int hz = s.value == 1 ? 0 : rsx_host_vsync_choice(s.value);
        if (hz) snprintf(b, sizeof b, "%d Hz", hz); else snprintf(b, sizeof b, "On (%d Hz)", rsx_host_vsync_choice(1));
    }
    else if (&s == &g_set[S_KBP]) { if (!s.value) return "Auto"; snprintf(b, sizeof b, "Player %d", s.value); }
    else if (&s == &g_set[S_SHADOWS] || &s == &g_set[S_EFFECTS] || &s == &g_set[S_DETAIL]) {
        static const char* const lv[4] = { "Low", "Medium", "High", "Ultra" };
        return lv[std::clamp(s.value, 0, 3)];
    }
    else return s.value ? "On" : "Off";
    return b;
}

/* What this run started with: the launcher passes the settings as environment
 * variables, which win over launcher.ini. */
static int boot_value(const Setting& s, const char* env)
{
    const char* e = env ? getenv(env) : nullptr;
    if (&s == &g_set[S_RES]) {   /* "1.5" -> 3 */
        char iv[16] = "";
        if (!(e && *e)) GetPrivateProfileStringA("launcher", s.key, "1", iv, sizeof iv, g_ini);
        const int v = (int)(atof(e && *e ? e : iv) * 2.0 + 0.5);
        return std::clamp(v == 7 ? 8 : v, s.lo, s.hi);
    }
    int v = e && *e ? atoi(e) : (int)GetPrivateProfileIntA("launcher", s.key, s.def, g_ini);
    return std::clamp(v, s.lo, s.hi);
}

static void save_changed()
{
    if (!g_dirty) return;
    g_dirty = false;
    for (Setting& s : g_set) {
        char v[16]; snprintf(v, sizeof v, "%d", s.value);
        if (&s == &g_set[S_RES]) {
            char cur[16] = "";
            snprintf(v, sizeof v, "%g", s.value * 0.5);
            GetPrivateProfileStringA("launcher", s.key, "", cur, sizeof cur, g_ini);
            if (strcmp(cur, v) && !WritePrivateProfileStringA("launcher", s.key, v, g_ini))
                SLOG("could not write %s to %s (%lu)", s.key, g_ini, GetLastError());
            continue;
        }
        if ((int)GetPrivateProfileIntA("launcher", s.key, -1, g_ini) != s.value &&
            !WritePrivateProfileStringA("launcher", s.key, v, g_ini))
            SLOG("could not write %s to %s (%lu)", s.key, g_ini, GetLastError());
    }
    char cur[64] = "";
    GetPrivateProfileStringA("launcher", "name", "", cur, sizeof cur, g_ini);
    if (g_name != g_name_booted && g_name != cur && !WritePrivateProfileStringA("launcher", "name", g_name.c_str(), g_ini))
        SLOG("could not write name to %s (%lu)", g_ini, GetLastError());
    SLOG("saved to %s", g_ini);
}

static void change(int dir)
{
    Setting& s = g_set[g_sel];
    int v = s.value + dir * s.step;
    if (g_sel == S_RES && v == 7) v += dir;   /* 1x 1.5x 2x 2.5x 3x 4x, as in the launcher */
    if (s.step == s.hi - s.lo) v = s.value == s.lo ? s.hi : s.lo;   /* two values: toggle */
    if (g_sel == S_VSYNC) {   /* the rates this screen has, from low to high */
        std::vector<std::pair<int, int>> c = { { 0, 0 } };   /* Hz, choice */
        for (int m = 1; m <= 4; m++) if (const int hz = rsx_host_vsync_choice(m)) c.push_back({ hz, m });
        std::sort(c.begin(), c.end());
        int k = (int)c.size() - 1;   /* a choice this screen does not have is shown as On */
        for (int i = 0; i < (int)c.size(); i++) if (c[i].second == s.value) k = i;
        v = c[std::clamp(k + dir, 0, (int)c.size() - 1)].second;
    }
    v = std::clamp(v, s.lo, s.hi);
    if (v == s.value) return;
    s.value = v; g_dirty = true; g_version++;
    if (g_sel == S_VOL) cellAudio_host_volume = v / 100.0f;
    if (g_sel == S_FULL) rsx_host_set_fullscreen(v);
    if (g_sel == S_VSYNC) rsx_host_set_vsync(v);
    if (g_sel == S_KBP) cellPad_kb_player = v;
}

/* The split-screen question's answer (g_lock held). */
static void ms_choose(int on)
{
    g_open = false; g_mpage = false; g_deaf = true; g_version++;
    cellPad_block_others = 0;
    rsx_multiscreen_request(on, g_mplayers, on && g_mstep == 2 ? g_mscreen : nullptr);
    if ((int)GetPrivateProfileIntA("launcher", "multiscreen", 0, g_ini) != on &&
        !WritePrivateProfileStringA("launcher", "multiscreen", on ? "1" : "0", g_ini))
        SLOG("could not write multiscreen to %s (%lu)", g_ini, GetLastError());
    SLOG("split screen: %d players %s", g_mplayers, on ? "across the monitors" : "on one screen");
}

/* Players' default screens: in order, the last screens shared (rsx_multiscreen.inc ms_assign). */
static void ms_default_screens()
{
    const int n = g_mplayers, scr = std::max(1, g_mnscr);
    const int used = std::min(n, scr), shared = std::min(n - used, used);
    for (int s = 0, p = 0; s < used; s++)
        for (int k = 0; k < (s >= used - shared ? 2 : 1) && p < n; k++) g_mscreen[p++] = s;
}
static bool ms_screens_ok()
{
    int c[4] = {0};
    for (int p = 0; p < g_mplayers; p++) if (++c[g_mscreen[p]] > 2) return false;
    return true;
}
/* Step 0: who presses Cross takes the first free player; Circle gives it back. All
 * players taken, player 1's Cross (or Start) goes on; Triangle from anyone skips. */
static void ms_claims_input(unsigned btn)
{
    const int n = cellPad_ctl_n;
    if (n != g_mctl_n) { g_mctl_n = n; g_version++; }
    int full = 1; for (int p = 0; p < g_mplayers; p++) full &= g_mclaim[p] != -1;
    static const int files = getenv("PAD_FILE") ? 4 : 0;   /* tests: PAD_FILE ports act as controllers 100+ */
    for (int i = -1 - files; i < n; i++) {
        const int f = i < -1 ? -2 - i : -1;
        const int key = f >= 0 ? 100 + f : i < 0 ? -2 : cellPad_ctl_key[i];
        const unsigned b = f >= 0 ? cellPad_file_btn[f] : i < 0 ? cellPad_ctl_kb : cellPad_ctl_btn[i];
        unsigned& pv = f >= 0 ? g_mfprev[f] : i < 0 ? g_mkbprev : g_mprev[(key + 8) & 31];
        const unsigned e = b & ~pv; pv = b;
        if (!e) continue;
        int mine = -1; for (int p = 0; p < g_mplayers; p++) if (g_mclaim[p] == key) mine = p;
        if (e & 0x1000) { ms_choose(rsx_multiscreen_active()); g_mstep = 0; return; }   /* Triangle: as it is */
        if (e & (B_CROSS | B_START)) {
            if (mine < 0) {
                for (int p = 0; p < g_mplayers; p++) if (g_mclaim[p] == -1) { g_mclaim[p] = key; g_version++; break; }
            } else if (mine == 0 && full) {
                for (int p = 0; p < 4; p++) cellPad_claim[p] = p < g_mplayers ? g_mclaim[p] : -1;
                for (int p = 0; p < g_mplayers; p++) if (g_mclaim[p] == -2) cellPad_kb_player = p + 1;
                SLOG("split screen: players' controllers %d %d %d %d", g_mclaim[0], g_mclaim[1], g_mclaim[2], g_mclaim[3]);
                g_mstep = 1; g_deaf = true; g_version++;
                return;
            }
        } else if ((e & B_CIRCLE) && mine >= 0) { g_mclaim[mine] = -1; g_version++; }
    }
    (void)btn;
}

/* ---- input (guest pad thread) ---- */
static int menu_input(unsigned btn)
{
    std::lock_guard<std::mutex> lk(g_lock);
    g_input_at = GetTickCount();
    if (!g_open) {
        if (g_deaf && !btn) g_deaf = false;    /* until the closing button is up */
        g_prev = btn;
        return g_deaf;
    }
    const unsigned now = GetTickCount();
    static unsigned rep_at;
    unsigned edge = btn & ~g_prev;
    const unsigned dirs = btn & (B_UP | B_DOWN | B_LEFT | B_RIGHT);
    if (edge & dirs) rep_at = now + 400;
    else if (dirs && (int)(now - rep_at) >= 0) { edge |= dirs; rep_at = now + 110; }
    g_prev = btn;
    if (g_deaf) {                              /* the press that opened the page */
        if (!btn) g_deaf = false;
        return 1;
    }
    if (g_fpage) {                             /* another user's save: Cross deletes, Circle quits */
        if (edge & B_CROSS) g_fans = 1;
        else if (edge & B_CIRCLE) g_fans = 0;
        if (g_fans >= 0) { g_open = false; g_fpage = false; g_deaf = true; g_version++; }
        return 1;
    }
    if (g_mpage) {                             /* split screen (port 0 = player 1 after step 0) */
        if (g_mstep == 0) ms_claims_input(btn);
        else if (g_mstep == 1) {
            if (edge & (B_UP | B_DOWN)) { g_msel ^= 1; g_version++; }
            else if ((edge & B_CROSS) && !g_msel) ms_choose(0);
            else if (edge & B_CROSS) { g_mstep = 2; g_mrow = 0; g_version++; }
            else if (edge & B_CIRCLE) { g_mstep = 0; g_version++; }
        } else {
            if (edge & B_UP) { g_mrow = (g_mrow + g_mplayers - 1) % g_mplayers; g_version++; }
            else if (edge & B_DOWN) { g_mrow = (g_mrow + 1) % g_mplayers; g_version++; }
            else if (edge & (B_LEFT | B_RIGHT)) {
                g_mscreen[g_mrow] = (g_mscreen[g_mrow] + ((edge & B_LEFT) ? g_mnscr - 1 : 1)) % g_mnscr; g_version++; }
            else if ((edge & (B_CROSS | B_START)) && ms_screens_ok()) ms_choose(1);
            else if (edge & B_CIRCLE) { g_mstep = 1; g_version++; }
        }
        return 1;
    }
    if (g_qpage) {                             /* Exit Game: Cross quits, Circle goes back */
        if (edge & B_CROSS) { SLOG("exit game"); ps3_host_quit("main menu: Exit Game"); }
        else if (edge & (B_CIRCLE | B_START)) { g_open = false; g_qpage = false; g_deaf = true; g_version++; }
        return 1;
    }
    if (g_kpage) return keys_input(btn, edge);
    if (g_ppage) return pad_page_input(btn, edge);
    if (g_tpage) return trophy_page_input(edge);
    if (g_editing) {
        static bool kb_was;
        const bool kb = edit_keyboard();
        if (kb || kb_was || !g_editing) {      /* keyboard in use: its keys are pad buttons too */
            kb_was = kb;
            if (!g_editing) g_deaf = true;     /* until Enter (Start) is up */
            return 1;
        }
        if (edge & B_UP) edit_cycle(+1);
        if (edge & B_DOWN) edit_cycle(-1);
        if (edge & B_LEFT && g_cur > 0) { g_cur--; g_version++; }
        if (edge & B_RIGHT && g_cur < std::min((int)g_edit.size(), 15)) { g_cur++; g_version++; }
        if (edge & B_SQUARE) edit_delete(false);
        if (edge & (B_CROSS | B_START)) edit_end(true);
        else if (edge & B_CIRCLE) edit_end(false);
        return 1;
    }
    if (edge & B_UP)   { g_sel = (g_sel + R_COUNT - 1) % R_COUNT; g_version++; }
    if (edge & B_DOWN) { g_sel = (g_sel + 1) % R_COUNT; g_version++; }
    if (g_sel == R_NAME) {
        if (edge & (B_CROSS | B_RIGHT | B_LEFT)) { edit_start(); return 1; }
    } else if (g_sel == R_KEYS) {
        if (edge & (B_CROSS | B_RIGHT)) {
            g_kpage = true; g_ksel = 0; g_kslot = 0; g_kfirst = 0; g_kmsg.clear(); g_version++;
            return 1;
        }
    } else if (g_sel == R_PAD) {
        if (edge & (B_CROSS | B_RIGHT)) {
            g_ppage = true; g_psel = 0; g_pfirst = 0; g_pmsg.clear(); g_version++;
            return 1;
        }
    } else if (g_sel == R_TROPHY) {
        if (edge & (B_CROSS | B_RIGHT)) {
            g_tpage = true; g_tsel = 0; g_tfirst = 0; g_version++;
            return 1;
        }
    } else {
        if (edge & B_LEFT) change(-1);
        if (edge & (B_RIGHT | B_CROSS)) change(+1);
    }
    if (edge & (B_CIRCLE | B_START)) {
        g_open = false; g_deaf = true; g_version++;
        if (g_keys_dirty) { g_keys_dirty = false; keys_save(); SLOG("keys saved to %s", g_ini); }
        if (g_pad_dirty) { g_pad_dirty = false; pad_save(); SLOG("controller buttons saved to %s", g_ini); }
        save_changed();
        SLOG("closed");
    }
    return 1;
}

static char g_game_version[40];   /* "Version 0.1.10", from version.txt next to launcher.ini (the installer writes it) */

/* ---- drawing (render thread) ---- */
static HDC g_dc; static HBITMAP g_bmp; static uint32_t* g_px; static int g_w, g_h; static unsigned g_drawn;
/* One footer hint: a button (PG_*) and what it does. On the keyboard the
 * button is drawn as the key bound to it (cap), else as the pad's own glyph. */
struct Hint { int g; int act; const char* label; int vk = 0; };   /* keycap: act (CELLPAD_KB_*), else vk */
static int g_painted_kind = -1;
static void paint(int w, int h)
{
    const int u = std::max(1, h / 100);        /* sizes follow the page height */
    auto font = [&](int size, int weight) {
        return CreateFontA(-size, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name()); };
    HFONT big = font(7 * u, FW_BOLD), row = font(5 * u, FW_SEMIBOLD), small_ = font(4 * u, FW_NORMAL);
    HGDIOBJ old = SelectObject(g_dc, big);
    auto fill = [&](int l, int t, int r, int b, COLORREF c) {
        RECT x = { l, t, r, b }; HBRUSH br = CreateSolidBrush(c); FillRect(g_dc, &x, br); DeleteObject(br); };
    auto text = [&](int l, int t, int r, int b, COLORREF c, const char* s, UINT f) {
        RECT x = { l, t, r, b }; SetTextColor(g_dc, c);
        DrawTextW(g_dc, kb_wide(s).c_str(), -1, &x, f | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX); };
    const COLORREF lava = RGB(255, 190, 0), white = RGB(240, 240, 240), dim = RGB(165, 165, 165);
    SetBkMode(g_dc, TRANSPARENT);
    const int kind = pad_glyph_kind();
    g_painted_kind = kind;
    /* the button hints along the bottom, for the device used last */
    auto hints = [&](const char* lead, std::initializer_list<Hint> hs) {
        const int yc = 96 * u, gh = 5 * u;
        int x = 5 * u;
        SelectObject(g_dc, small_);
        auto label = [&](const char* s, COLORREF c) {
            SIZE sz; GetTextExtentPoint32A(g_dc, s, (int)strlen(s), &sz);
            text(x, yc - 3 * u, x + sz.cx + 2, yc + 3 * u, c, s, DT_LEFT);
            x += sz.cx;
        };
        if (lead) { label(lead, white); x += 4 * u; }
        for (const Hint& hn : hs) {
            if (kind == GK_KBM && hn.vk) {
                x += pad_glyph_draw(g_dc, x, yc, gh, PG_KEY, kind, RGB(14, 14, 14), key_text(hn.vk).c_str());
            } else if (kind == GK_KBM && hn.act >= 0) {
                int vk = g_keys[hn.act][0] ? g_keys[hn.act][0] : g_keys[hn.act][1];
                if (hn.g == PG_DPAD_UD || hn.g == PG_DPAD_LR) {   /* two keys: up/down or left/right */
                    const int a2 = hn.act + 1;
                    const int vk2 = g_keys[a2][0] ? g_keys[a2][0] : g_keys[a2][1];
                    x += pad_glyph_draw(g_dc, x, yc, gh, PG_KEY, kind, RGB(14, 14, 14), key_text(vk).c_str()) + u / 2;
                    vk = vk2;
                }
                x += pad_glyph_draw(g_dc, x, yc, gh, PG_KEY, kind, RGB(14, 14, 14), key_text(vk).c_str());
            } else {
                x += pad_glyph_draw(g_dc, x, yc, gh, hn.g, kind, RGB(14, 14, 14));
            }
            x += u + u / 2;
            label(hn.label, dim);
            x += 4 * u;
        }
    };
    if (g_fpage) {                             /* the PS3's own message: plain, black, two rules */
        fill(0, 0, w, h, RGB(0, 0, 0));
        fill(0, 18 * u, w, 18 * u + std::max(1, u / 4), RGB(110, 110, 110));
        fill(0, 82 * u, w, 82 * u + std::max(1, u / 4), RGB(110, 110, 110));
        SelectObject(g_dc, small_);
        text(5 * u, 34 * u, w - 5 * u, 40 * u, white, "The save data was created by another user and cannot be used.", DT_CENTER);
        text(5 * u, 43 * u, w - 5 * u, 49 * u, white, "Select OK to delete the save data or press Circle to quit.", DT_CENTER);
        fill(w / 2 - 7 * u, 60 * u, w / 2 + 7 * u, 67 * u, RGB(60, 60, 60));
        SelectObject(g_dc, row);
        text(w / 2 - 7 * u, 60 * u, w / 2 + 7 * u, 67 * u, white, "OK", DT_CENTER);
        hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "OK" }, { PG_EAST, CELLPAD_KB_CIRCLE, "quit game" } });
        SelectObject(g_dc, old);
        DeleteObject(big); DeleteObject(row); DeleteObject(small_);
        GdiFlush();
        return;
    }
    fill(0, 0, w, h, RGB(14, 14, 14));
    fill(0, 0, w, u, lava);
    if (g_mpage) {
        text(5 * u, 3 * u, w - 5 * u, 13 * u, lava, "SPLIT SCREEN", DT_LEFT);
        static const COLORREF pcol[4] = { RGB(235, 50, 40), RGB(90, 215, 220), RGB(225, 225, 60), RGB(235, 235, 235) };
        if (g_mstep == 0) {
            SelectObject(g_dc, row);
            text(5 * u, 16 * u, w - 5 * u, 24 * u, white, "Each player: press join on your own controller.", DT_CENTER);
            int full = 1;
            for (int p = 0; p < g_mplayers; p++) {
                const int y = 28 * u + p * 11 * u, k = g_mclaim[p];
                full &= k != -1;
                fill(20 * u, y, w - 20 * u, y + 9 * u, k != -1 ? RGB(44, 44, 44) : RGB(26, 26, 26));
                char pn[16]; snprintf(pn, sizeof pn, "Player %d", p + 1);
                SelectObject(g_dc, row);
                text(23 * u, y + u, w / 2, y + 8 * u, pcol[p], pn, DT_LEFT);
                char who[48];
                if (k == -1) snprintf(who, sizeof who, "waiting...");
                else if (k == -2) snprintf(who, sizeof who, "Keyboard");
                else if (k >= 100) snprintf(who, sizeof who, "Test pad %d", k - 99);
                else if (k < 16) snprintf(who, sizeof who, "Controller %d", k + 1);
                else snprintf(who, sizeof who, "Controller %d", k - 16 + 5);
                text(w / 2, y + u, w - 23 * u, y + 8 * u, k == -1 ? dim : white, who, DT_RIGHT);
            }
            SelectObject(g_dc, small_);
            char st[96];
            snprintf(st, sizeof st, full ? "Everyone is in. Player 1: press join again to go on." : "%d controller%s connected. Plug in more at any time.",
                     g_mctl_n < 0 ? 0 : g_mctl_n, g_mctl_n == 1 ? "" : "s");
            text(5 * u, 74 * u, w - 5 * u, 80 * u, full ? white : dim, st, DT_CENTER);
            hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "join" }, { PG_EAST, CELLPAD_KB_CIRCLE, "leave" },
                             { PG_NORTH, CELLPAD_KB_TRIANGLE, "skip" } });
        } else if (g_mstep == 1) {
            SelectObject(g_dc, row);
            char q[96]; snprintf(q, sizeof q, "%d players, %d screens. How do you want to play?", g_mplayers, g_mmons);
            text(5 * u, 17 * u, w - 5 * u, 25 * u, white, q, DT_CENTER);
            const char* const title[2] = { "All on this screen", "Each player on a screen (experimental)" };
            const char* const sub[2] = { "The game's own split screen.", "Uses more GPU power: needs a good graphics card." };
            for (int i = 0; i < 2; i++) {
                const int y = 31 * u + i * 19 * u;
                const bool sel = i == g_msel;
                fill(12 * u, y, w - 12 * u, y + 16 * u, sel ? lava : RGB(44, 44, 44));
                SelectObject(g_dc, row);
                text(16 * u, y + u, w - 16 * u, y + 8 * u, sel ? RGB(0, 0, 0) : white, title[i], DT_LEFT);
                SelectObject(g_dc, small_);
                text(16 * u, y + 8 * u, w - 16 * u, y + 15 * u, sel ? RGB(40, 30, 0) : dim, sub[i], DT_LEFT);
            }
            hints(nullptr, { { PG_DPAD_UD, CELLPAD_KB_UP, "choose" }, { PG_SOUTH, CELLPAD_KB_CROSS, "OK" },
                             { PG_EAST, CELLPAD_KB_CIRCLE, "back" } });
        } else {
            SelectObject(g_dc, row);
            text(5 * u, 16 * u, w - 5 * u, 24 * u, white, "Which screen is each player on?", DT_CENTER);
            for (int p = 0; p < g_mplayers; p++) {
                const int y = 28 * u + p * 11 * u;
                const bool sel = p == g_mrow;
                fill(20 * u, y, w - 20 * u, y + 9 * u, sel ? lava : RGB(44, 44, 44));
                char pn[16]; snprintf(pn, sizeof pn, "Player %d", p + 1);
                SelectObject(g_dc, row);
                text(23 * u, y + u, w / 2, y + 8 * u, sel ? RGB(0, 0, 0) : pcol[p], pn, DT_LEFT);
                const int sc = g_mscreen[p];
                const float dx = g_mdx[sc], dy = g_mdy[sc];
                char where[64];
                if (!sc) snprintf(where, sizeof where, "\u25C0  This screen  \u25B6");
                else snprintf(where, sizeof where, "\u25C0  Screen %d (%s)  \u25B6", sc + 1,
                              dx <= -0.5f ? (dx <= -1.5f ? "2nd to the left" : "left") : dx >= 0.5f ? (dx >= 1.5f ? "2nd to the right" : "right")
                              : dy < 0 ? "above" : "below");
                text(23 * u + (w - 46 * u) * 3 / 10, y + u, w - 23 * u, y + 8 * u, sel ? RGB(0, 0, 0) : white, where, DT_RIGHT);
            }
            SelectObject(g_dc, small_);
            const bool ok = ms_screens_ok();
            text(5 * u, 72 * u, w - 5 * u, 78 * u, ok ? dim : RGB(235, 80, 60),
                 ok ? "Two players on a screen share it side by side." : "At most two players on a screen.", DT_CENTER);
            hints(nullptr, { { PG_DPAD_UD, CELLPAD_KB_UP, "player" }, { PG_DPAD_LR, CELLPAD_KB_LEFT, "screen" },
                             { PG_SOUTH, CELLPAD_KB_CROSS, "play" }, { PG_EAST, CELLPAD_KB_CIRCLE, "back" } });
        }
        SelectObject(g_dc, old);
        DeleteObject(big); DeleteObject(row); DeleteObject(small_);
        GdiFlush();
        return;
    }
    if (g_qpage) {
        text(5 * u, 3 * u, w - 5 * u, 13 * u, lava, "EXIT GAME", DT_LEFT);
        SelectObject(g_dc, row);
        text(5 * u, 40 * u, w - 5 * u, 48 * u, white, "Close the game and go back to the desktop?", DT_CENTER);
        SelectObject(g_dc, small_);
        text(5 * u, 50 * u, w - 5 * u, 56 * u, dim, "A race that is not finished is not saved.", DT_CENTER);
        hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "exit" }, { PG_EAST, CELLPAD_KB_PAUSE, "back" } });
        SelectObject(g_dc, old);
        DeleteObject(big); DeleteObject(row); DeleteObject(small_);
        GdiFlush();
        return;
    }
    if (g_tpage) {                             /* the trophy list: icon, grade, name, what to do, when earned */
        text(5 * u, 3 * u, w - 5 * u, 13 * u, lava, "TROPHIES", DT_LEFT);
        const int n = sceNpTrophy_host_count();
        int got[5] = {0}, all[5] = {0};
        for (int t = 0; t < n; t++) {
            int g = 4, un = 0;
            sceNpTrophy_host_info(t, nullptr, nullptr, &g, nullptr, &un, nullptr);
            g = g >= 1 && g <= 4 ? g : 4;
            all[g]++; all[0]++; if (un) { got[g]++; got[0]++; }
        }
        SelectObject(g_dc, small_);
        if (n <= 0) {
            text(5 * u, 20 * u, w - 5 * u, 30 * u, white, "No trophy list yet: it is read from the game disc once a game has started.", DT_LEFT);
            hints(nullptr, { { PG_EAST, CELLPAD_KB_PAUSE, "back" } });
            SelectObject(g_dc, old);
            DeleteObject(big); DeleteObject(row); DeleteObject(small_);
            GdiFlush();
            return;
        }
        char prog[64]; snprintf(prog, sizeof prog, "%d / %d earned   %d%%", got[0], all[0], all[0] ? got[0] * 100 / all[0] : 0);
        text(w / 2, 3 * u, w - 5 * u, 13 * u, white, prog, DT_RIGHT);
        const int top = 15 * u, rh = 11 * u, shown = 6;
        g_tsel = std::clamp(g_tsel, 0, n - 1);
        if (g_tsel < g_tfirst) g_tfirst = g_tsel;
        if (g_tsel >= g_tfirst + shown) g_tfirst = g_tsel - shown + 1;
        g_tfirst = std::clamp(g_tfirst, 0, std::max(0, n - shown));
        HFONT detail_f = font(4 * u, FW_NORMAL);
        auto width = [&](const char* t) {
            const std::wstring ws = kb_wide(t); SIZE z{}; GetTextExtentPoint32W(g_dc, ws.c_str(), (int)ws.size(), &z); return (int)z.cx; };
        for (int t = g_tfirst; t < n && t < g_tfirst + shown; t++) {
            const char* name = ""; const char* det = ""; int g = 4, hid = 0, un = 0; unsigned long long when = 0;
            sceNpTrophy_host_info(t, &name, &det, &g, &hid, &un, &when);
            const int y = top + (t - g_tfirst) * rh, yb = y + rh - u / 2;
            const bool sel = t == g_tsel;
            const COLORREF bg = sel ? RGB(70, 60, 20) : RGB(44, 44, 44);
            fill(4 * u, y, w - 4 * u, yb, bg);
            const unsigned gc = trophy_grade_rgb(g);
            COLORREF gcol = RGB(gc >> 16 & 255, gc >> 8 & 255, gc & 255);
            if (!un) gcol = RGB((GetRValue(gcol) + 90) / 3, (GetGValue(gcol) + 90) / 3, (GetBValue(gcol) + 90) / 3);
            fill(4 * u, y, 5 * u, yb, gcol);
            /* icon, composited over the row (locked ones darkened) */
            const int ic = rh - 3 * u, ix = 7 * u, iy = y + u, dsz = ic * 2;
            static std::vector<uint32_t> buf; buf.assign((size_t)dsz * dsz, 0);
            if (trophy_icon_bgra(t, dsz, dsz, buf.data())) {
                for (uint32_t& c : buf) {
                    const uint32_t a = c >> 24, ia = 255 - a;
                    uint32_t b = (c & 255) + (GetBValue(bg) * ia + 127) / 255, gg = (c >> 8 & 255) + (GetGValue(bg) * ia + 127) / 255,
                             r = (c >> 16 & 255) + (GetRValue(bg) * ia + 127) / 255;
                    if (!un) { const uint32_t l = (r * 3 + gg * 6 + b) / 10; r = gg = b = (l + GetRValue(bg)) / 3; }
                    c = std::min(255u, b) | std::min(255u, gg) << 8 | std::min(255u, r) << 16;
                }
                BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = dsz; bi.bmiHeader.biHeight = -dsz;
                bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
                SetStretchBltMode(g_dc, HALFTONE);
                StretchDIBits(g_dc, ix, iy, ic, ic, 0, 0, dsz, dsz, buf.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            }
            const int tx = ix + ic + 2 * u, rx = w - 7 * u;
            double pf = 0; std::string pt;
            const bool has_p = !un && trophy_progress_get(t, got[0], n, &pf, &pt);
            const bool masked = hid && !un;
            char right[64];
            if (un && when) { time_t tt = (time_t)when; struct tm lt; localtime_s(&lt, &tt); char d[24]; strftime(d, sizeof d, "%Y-%m-%d", &lt); snprintf(right, sizeof right, "%s   %s", trophy_grade_name(g), d); }
            else snprintf(right, sizeof right, "%s", trophy_grade_name(g));
            /* the right column first: the name and the description get all the width it leaves */
            SelectObject(g_dc, detail_f);
            const int rw = width(right), pw = has_p ? std::max(24 * u, width(pt.c_str())) : 0;
            text(rx - rw - 2, y, rx, y + 6 * u, gcol, right, DT_RIGHT);
            SelectObject(g_dc, row);
            text(tx, y - u, rx - rw - 2 * u, y + 6 * u + u / 2, un ? white : dim, masked ? "Hidden trophy" : name, DT_LEFT);   /* 7 u: room for g and y */
            const char* const what = masked ? "Keep playing to find out." : det;
            const int dr = has_p ? rx - pw - 2 * u : rx;
            SelectObject(g_dc, detail_f);
            HFONT fit_f = nullptr;                 /* a long description in smaller letters, not cut off */
            for (int sz = 4 * u - 1; width(what) > dr - tx && sz >= 5 * u / 2; sz--) {
                SelectObject(g_dc, detail_f); if (fit_f) DeleteObject(fit_f);
                fit_f = font(sz, FW_NORMAL); SelectObject(g_dc, fit_f);
            }
            text(tx, y + 5 * u - u / 2, dr, yb, dim, what, DT_LEFT);
            SelectObject(g_dc, detail_f); if (fit_f) DeleteObject(fit_f);
            if (has_p) {   /* how far along: text over a thin bar */
                const int bx0 = rx - 24 * u, by = yb - u - u / 2, bh = std::max(2, u / 2);
                fill(bx0, by, rx, by + bh, RGB(70, 70, 70));
                fill(bx0, by, bx0 + (int)((rx - bx0) * std::clamp(pf, 0.0, 1.0)), by + bh, lava);
                SelectObject(g_dc, detail_f);
                text(rx - pw - 2, y + 5 * u - u / 2, rx, by, white, pt.c_str(), DT_RIGHT);   /* can be wider than the bar: "57.6 / 500 km" in Arial (Wine) */
            }
        }
        DeleteObject(detail_f);
        SelectObject(g_dc, small_);
        char by[128];
        snprintf(by, sizeof by, "Platinum %d/%d     Gold %d/%d     Silver %d/%d     Bronze %d/%d",
                 got[1], all[1], got[2], all[2], got[3], all[3], got[4], all[4]);
        text(5 * u, 82 * u, w - 5 * u, 88 * u, white, by, DT_LEFT);
        char pos[32]; snprintf(pos, sizeof pos, "%d / %d", g_tsel + 1, n);
        text(5 * u, 88 * u, w - 5 * u, 93 * u, dim, pos, DT_LEFT);
        if (ms_mods_any_on())
            text(5 * u + width(pos) + 3 * u, 88 * u, w - 5 * u, 93 * u, RGB(255, 110, 80), "Mods are on: no trophies are earned until they are off (F10).", DT_LEFT);
        hints(nullptr, { { PG_EAST, CELLPAD_KB_PAUSE, "back" } });
        SelectObject(g_dc, old);
        DeleteObject(big); DeleteObject(row); DeleteObject(small_);
        GdiFlush();
        return;
    }
    if (g_ppage) {                             /* the controller page: action, the button that does it */
        text(5 * u, 3 * u, w - 5 * u, 13 * u, lava, "CONTROLLER BUTTONS", DT_LEFT);
        const int top = 15 * u, rh = 7 * u, shown = 9, pk = pb_kind();
        if (g_psel < g_pfirst) g_pfirst = g_psel;
        if (g_psel >= g_pfirst + shown) g_pfirst = g_psel - shown + 1;
        g_pfirst = std::clamp(g_pfirst, 0, std::max(0, P_COUNT - shown));
        const int c1 = w * 62 / 100, cr = w - 4 * u;
        SelectObject(g_dc, row);
        for (int i = g_pfirst; i < P_COUNT && i < g_pfirst + shown; i++) {
            const int y = top + (i - g_pfirst) * rh, yb = y + rh - u;
            const bool sel = i == g_psel;
            if (i == P_RESET) {
                fill(4 * u, y, cr, yb, sel ? lava : RGB(44, 44, 44));
                text(7 * u, y, cr, yb, sel ? RGB(0, 0, 0) : white, "Back to the default buttons", DT_LEFT);
                continue;
            }
            fill(4 * u, y, c1 - u / 2, yb, sel ? RGB(70, 60, 20) : RGB(44, 44, 44));
            text(7 * u, y, c1 - u, yb, white, kPbActions[i].label, DT_LEFT);
            const COLORREF cb = sel ? (g_pcap ? RGB(255, 225, 120) : lava) : RGB(44, 44, 44);
            fill(c1, y, cr, yb, cb);
            if (sel && g_pcap) { text(c1, y, cr, yb, RGB(0, 0, 0), "press a button", DT_CENTER); continue; }
            const int phys = g_pad[kPbActions[i].bit];
            const int face = phys == 14 ? PG_SOUTH : phys == 13 ? PG_EAST : phys == 15 ? PG_WEST : phys == 12 ? PG_NORTH : -1;
            const int gh = rh - u - u / 2, cx = (c1 + cr) / 2, yc = (y + yb) / 2;
            if (face >= 0) pad_glyph_draw(g_dc, cx - gh / 2, yc, gh, face, pk == 1 ? GK_PS : pk == 2 ? GK_SWITCH : GK_XBOX, cb);
            else text(c1, y, cr, yb, sel ? RGB(0, 0, 0) : white, kPbName[pk][phys], DT_CENTER);
        }
        SelectObject(g_dc, small_);
        char pos[32]; snprintf(pos, sizeof pos, "%d / %d", g_psel + 1, P_COUNT);
        text(w / 2, 3 * u, w - 5 * u, 13 * u, dim, pos, DT_RIGHT);
        const char* help = !g_pmsg.empty() ? g_pmsg.c_str()
            : g_psel == P_RESET ? "Puts every button back to how the pad came."
            : "Picking a button that is in use swaps the two.";
        text(5 * u, 82 * u, w - 5 * u, 88 * u, white, help, DT_LEFT);
        text(5 * u, 88 * u, w - 5 * u, 93 * u, dim, "Controllers only: the keyboard has its own page. Sticks stay as they are.", DT_LEFT);
        if (g_pcap) hints("Press the new button on the controller    (Esc: cancel)", {});
        else if (g_psel == P_RESET) hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "reset" }, { PG_EAST, CELLPAD_KB_PAUSE, "back" } });
        else hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "change" }, { PG_EAST, CELLPAD_KB_PAUSE, "back" } });
        SelectObject(g_dc, old);
        DeleteObject(big); DeleteObject(row); DeleteObject(small_);
        GdiFlush();
        return;
    }
    if (g_kpage) {                             /* the keys page: action, first key, second key */
        text(5 * u, 3 * u, w - 5 * u, 13 * u, lava, "KEYBOARD CONTROLS", DT_LEFT);
        const int top = 15 * u, rh = 7 * u, shown = 9;
        if (g_ksel < g_kfirst) g_kfirst = g_ksel;
        if (g_ksel >= g_kfirst + shown) g_kfirst = g_ksel - shown + 1;
        g_kfirst = std::clamp(g_kfirst, 0, std::max(0, K_COUNT - shown));
        const int c1 = w * 55 / 100, c2 = w * 77 / 100, cr = w - 4 * u;
        SelectObject(g_dc, row);
        for (int i = g_kfirst; i < K_COUNT && i < g_kfirst + shown; i++) {
            const int y = top + (i - g_kfirst) * rh, yb = y + rh - u;
            const bool sel = i == g_ksel;
            if (i == K_RESET) {
                fill(4 * u, y, cr, yb, sel ? lava : RGB(44, 44, 44));
                text(7 * u, y, cr, yb, sel ? RGB(0, 0, 0) : white, "Back to the default keys", DT_LEFT);
                continue;
            }
            fill(4 * u, y, c1 - u / 2, yb, sel ? RGB(70, 60, 20) : RGB(44, 44, 44));
            text(7 * u, y, c1 - u, yb, white, kKbActions[i].label, DT_LEFT);
            for (int j = 0; j < 2; j++) {
                const int l = j ? c2 : c1, r = j ? cr : c2 - u / 2;
                const bool cell = sel && g_kslot == j;
                fill(l, y, r, yb, cell ? (g_capture ? RGB(255, 225, 120) : lava) : RGB(44, 44, 44));
                const std::string v = cell && g_capture ? "press a key" : key_text(g_keys[i][j]);
                text(l, y, r, yb, cell ? RGB(0, 0, 0) : white, v.c_str(), DT_CENTER);
            }
        }
        SelectObject(g_dc, small_);
        char pos[32]; snprintf(pos, sizeof pos, "%d / %d", g_ksel + 1, K_COUNT);
        text(w / 2, 3 * u, w - 5 * u, 13 * u, dim, pos, DT_RIGHT);
        const char* help = !g_kmsg.empty() ? g_kmsg.c_str()
            : g_ksel == K_RESET ? "Puts every key back to how the game came."
            : g_ksel <= CELLPAD_KB_BRAKE || g_ksel == CELLPAD_KB_PAUSE
                ? "The first key also works in menus; the second only in races."
                : "Changes apply right away and are saved when you leave the page.";
        text(5 * u, 82 * u, w - 5 * u, 88 * u, white, help, DT_LEFT);
        text(5 * u, 88 * u, w - 5 * u, 93 * u, dim, "Keyboard only: controllers have their own page.", DT_LEFT);
        if (g_capture) hints("Press the new key", { { PG_EAST, CELLPAD_KB_PAUSE, "cancel" } });
        else if (g_ksel == K_RESET) hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "reset" }, { PG_EAST, CELLPAD_KB_PAUSE, "back" } });
        else hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "change" }, { PG_WEST, CELLPAD_KB_SQUARE, "remove" },
                              { PG_DPAD_LR, CELLPAD_KB_LEFT, "column" }, { PG_EAST, CELLPAD_KB_PAUSE, "back" } });
        SelectObject(g_dc, old);
        DeleteObject(big); DeleteObject(row); DeleteObject(small_);
        GdiFlush();
        return;
    }
    text(5 * u, 3 * u, w - 5 * u, 13 * u, lava, "PCIFIC SETTINGS", DT_LEFT);
    const int top = 15 * u, rh = 9 * u, shown = 7;   /* rows on the page; the list scrolls */
    if (g_sel < g_first) g_first = g_sel;
    if (g_sel >= g_first + shown) g_first = g_sel - shown + 1;
    g_first = std::clamp(g_first, 0, std::max(0, R_COUNT - shown));
    bool restart = false;
    for (int i = 0; i < R_COUNT; i++) {
        const bool is_name = i == R_NAME;
        if (i == R_KEYS || i == R_PAD || i == R_TROPHY) {   /* open the keys / controller / trophy pages; nothing to restart for */
            if (i < g_first || i >= g_first + shown) continue;
            const int y = top + (i - g_first) * rh;
            const bool sel = i == g_sel;
            fill(4 * u, y, w - 4 * u, y + rh - u, sel ? lava : RGB(44, 44, 44));
            SelectObject(g_dc, row);
            text(7 * u, y, w / 2, y + rh - u, sel ? RGB(0, 0, 0) : white,
                 i == R_KEYS ? "Keyboard controls" : i == R_PAD ? "Controller buttons" : "Trophies", DT_LEFT);
            char tv[48] = "Change";
            if (i == R_TROPHY) {
                const int tn = sceNpTrophy_host_count(); int tg = 0;
                for (int t = 0; t < tn; t++) { int un = 0; sceNpTrophy_host_info(t, nullptr, nullptr, nullptr, nullptr, &un, nullptr); tg += un; }
                if (tn > 0) snprintf(tv, sizeof tv, "%d / %d", tg, tn); else snprintf(tv, sizeof tv, "View");
            }
            std::string tvs = sel ? std::string(tv) + "  >" : std::string(tv);
            text(w / 2, y, w - 7 * u, y + rh - u, sel ? RGB(0, 0, 0) : white, tvs.c_str(), DT_RIGHT);
            continue;
        }
        const Setting* s = is_name ? nullptr : &g_set[i];
        const bool changed_ = is_name ? g_name != g_name_booted : !s->live && s->value != s->booted;
        if (i < g_first || i >= g_first + shown) { restart |= changed_; continue; }
        const int y = top + (i - g_first) * rh;
        const bool sel = i == g_sel, changed = changed_;
        restart |= changed;
        fill(4 * u, y, w - 4 * u, y + rh - u, sel ? (is_name && g_editing ? RGB(255, 225, 120) : lava) : RGB(44, 44, 44));
        SelectObject(g_dc, row);
        text(7 * u, y, w / 2, y + rh - u, sel ? RGB(0, 0, 0) : white, is_name ? "Player name" : s->label, DT_LEFT);
        std::string v = is_name ? name_text() : value_text(*s);
        if (changed && !(is_name && g_editing)) v += " *";
        if (sel && !(is_name && g_editing)) v = "<  " + v + "  >";
        text(w / 2, y, w - 7 * u, y + rh - u, sel ? RGB(0, 0, 0) : white, v.c_str(), DT_RIGHT);
    }
    SelectObject(g_dc, small_);
    char pos[96];   /* "Version 0.1.10   3 / 12": the version shares the row counter's corner */
    snprintf(pos, sizeof pos, "%s%s%d / %d", g_game_version, g_game_version[0] ? "   " : "", g_sel + 1, R_COUNT);
    text(w / 2, 3 * u, w - 5 * u, 13 * u, dim, pos, DT_RIGHT);
    SelectObject(g_dc, small_);
    const char* help = g_sel == R_NAME
        ? (g_name_bad ? "A name needs 3 to 16 letters, digits, - or _, and must start with a letter."
                      : "Your name in the game, as on Choose Your Driver, and in online lobbies and races.")
        : g_sel == R_KEYS ? "Choose the keys for driving and menus. They change right away."
        : g_sel == R_PAD ? "Choose which controller button does what. They change right away."
        : g_sel == R_TROPHY ? "The trophies you have earned, and the ones still to get."
        : g_set[g_sel].help;
    text(5 * u, 82 * u, w - 5 * u, 88 * u, g_name_bad && g_sel == R_NAME ? RGB(255, 110, 80) : white, help, DT_LEFT);
    text(5 * u, 88 * u, w - 5 * u, 93 * u, restart ? lava : dim,
         restart ? "* Restart the game to use this setting." : "Volume, VSync and Fullscreen change right away. The others need a restart.", DT_LEFT);
    if (g_editing && kind == GK_KBM)
        hints("Type your name", { { PG_KEY, -1, "done", VK_RETURN }, { PG_KEY, -1, "delete", VK_BACK },
                                  { PG_KEY, -1, "cancel", VK_ESCAPE } });
    else if (g_editing)
        hints(nullptr, { { PG_DPAD_UD, -1, "letter" }, { PG_DPAD_LR, -1, "move" }, { PG_WEST, -1, "delete" },
                         { PG_SOUTH, -1, "done" }, { PG_EAST, -1, "cancel" } });
    else if (g_sel == R_NAME) hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "edit" }, { PG_EAST, CELLPAD_KB_PAUSE, "save and go back" } });
    else if (g_sel == R_KEYS || g_sel == R_PAD || g_sel == R_TROPHY) hints(nullptr, { { PG_SOUTH, CELLPAD_KB_CROSS, "open" }, { PG_EAST, CELLPAD_KB_PAUSE, "save and go back" } });
    else hints(nullptr, { { PG_DPAD_LR, CELLPAD_KB_LEFT, "change" }, { PG_EAST, CELLPAD_KB_PAUSE, "save and go back" } });
    SelectObject(g_dc, old);
    DeleteObject(big); DeleteObject(row); DeleteObject(small_);
    GdiFlush();
}

static int overlay(unsigned bw, unsigned bh, unsigned* pw, unsigned* ph,
                   unsigned char* dst, unsigned pitch, unsigned cap)
{
    std::lock_guard<std::mutex> lk(g_lock);
    if (!g_open) return 0;
    /* lw x lh is the page's own size; on a window wider (or narrower) than the
     * frame it is drawn squeezed into w x h, which the stretch to the window
     * turns back into its own shape (rsx_host_hud_scale). */
    const int lh = (int)(bh * 3 / 4), lw = std::min((int)bw, lh * 4 / 3);
    float sx, sy; rsx_host_hud_scale(&sx, &sy);
    const int w = std::max(1, (int)(lw * sx + 0.5f)), h = std::max(1, (int)(lh * sy + 0.5f));
    *pw = (unsigned)w; *ph = (unsigned)h;
    if (!dst) return 1;                        /* size query */
    if ((uint64_t)pitch * (unsigned)h > cap) return 0;
    if (w != g_w || h != g_h) {
        if (g_bmp) { DeleteDC(g_dc); DeleteObject(g_bmp); g_dc = nullptr; g_bmp = nullptr; }
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        g_dc = CreateCompatibleDC(nullptr);
        g_bmp = g_dc ? CreateDIBSection(g_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        if (!g_bmp) { if (g_dc) DeleteDC(g_dc); g_dc = nullptr; g_w = g_h = 0; return 0; }
        SelectObject(g_dc, g_bmp);
        g_px = (uint32_t*)bits; g_w = w; g_h = h; g_drawn = 0;
    }
    if (pad_glyph_kind() != g_painted_kind) g_version++;   /* hints follow the device used last */
    if (g_drawn != g_version) {
        SetGraphicsMode(g_dc, GM_ADVANCED);
        const XFORM xf = { (float)w / lw, 0, 0, (float)h / lh, 0, 0 };
        SetWorldTransform(g_dc, &xf);
        paint(lw, lh);
        ModifyWorldTransform(g_dc, nullptr, MWT_IDENTITY);
        g_drawn = g_version;
    }
    for (int y = 0; y < h; y++) {              /* B,G,R,x -> R,G,B,A */
        const uint32_t* s = g_px + (size_t)y * w;
        uint32_t* d = (uint32_t*)(dst + (size_t)y * pitch);
        for (int x = 0; x < w; x++) {
            const uint32_t c = s[x];
            d[x] = 0xFF000000u | (c & 0xFF00u) | (c >> 16 & 0xFFu) | (c & 0xFFu) << 16;
        }
    }
    return 1;
}

/* ---- another user's save (cellSaveData.c calls this on the loading thread) ---- */
extern "C" int32_t cellPadGetData(uint32_t port_no, void* data_guest);
static int foreign_prompt(const char* dir)
{
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_open = true; g_fpage = true; g_deaf = true; g_fans = -1;
        g_qpage = g_kpage = g_ppage = g_tpage = g_editing = false; g_version++;
    }
    SLOG("save %s was made by another user: asking", dir);
    /* The game may not read the pad on its loading screen: when nothing has
     * come through menu_input for a while, read port 0 here (into the unused
     * guest gap after the menu's data), which hands the buttons to menu_input. */
    enum : uint32_t { EA_PADBUF = 0x0102F800u };
    while (g_fans < 0) {
        Sleep(30);
        if (GetTickCount() - g_input_at > 150) cellPadGetData(0, (void*)(uintptr_t)EA_PADBUF);
    }
    const int a = g_fans;
    SLOG("save %s: %s", dir, a ? "delete" : "quit");
    if (!a) CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        ps3_host_quit("another user's save: quit"); return 0; }, nullptr, 0, nullptr));
    return a;
}

/* ---- the game's side ---- */
/* Unused guest code addresses (the segment ends at 0x1028AC8) for the host functions. */
enum : uint32_t { EA_SHOW = 0x0102F000u, EA_OPEN = 0x0102F010u, EA_HIDE = 0x0102F020u,
                  EA_OURS = 0x0102F030u, EA_OTHER = 0x0102F040u, EA_QUIT = 0x0102F050u };
/* Same gap, after the pause menu row's data: the main menu's five rows and Exit Game's data. */
enum : uint32_t { EA_MAIN = 0x0102E800u };
/* Same gap: the data of the pause menu's extra row. */
enum : uint32_t { EA_ROWS = 0x0102E000u };
enum : uint32_t { OPD_SHOW = 0x0107C390u, FN_SHOW = 0x0076E4C8u,    /* DisplayLanguageSelection */
                  OPD_OPEN = 0x0107C3D8u, FN_OPEN = 0x0076E870u,    /* GameTypeSetDemo */
                  OPD_HIDE = 0x0107C778u, FN_HIDE = 0x00771790u,    /* WidgetHasFocus */
                  OPD_OURS = 0x0107C3E0u, FN_OURS = 0x0076E8D8u,    /* GameTypeSetDemoSplitScreen */
                  OPD_OTHER = 0x0107C3F0u, FN_OTHER = 0x0076E9A8u,  /* GameTypeSetGui */
                  /* no page of the game calls it; it returns nothing */
                  OPD_QUIT = 0x0107C2F0u, FN_QUIT = 0x0076DC08u,    /* SetJustRacedMotorstorm */
                  OPD_TROPHY = 0x0107C328u, FN_TROPHY = 0x0076DEF8u, /* InitPlayerRankProgress, also unused */
                  EA_TROPHY = 0x0102F070u };

static uint32_t rd32(uint32_t a)
{
    const uint8_t* p = vm_base + a;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void wr32(uint32_t a, uint32_t v)
{
    uint8_t* p = vm_base + a;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool g_ready, g_patched;
static std::atomic<bool> g_row_lit{false};     /* our row in the pause menu is highlighted */

/* Turn the LANGUAGE widget (options.lyt) into ours. Everything is checked
 * before the first write, and each new text fits where the old one was. */
static bool patch_widget(uint8_t* label, uint8_t* lim)
{
    static const char kAct[] = "TransitionPage", kPage[] = "options-language", kHelp[] = "Info Box 1 text\0" "3701";
    uint8_t* const end = std::min(label + 420, lim);
    uint8_t* act = std::search(label, end, kAct, kAct + sizeof kAct);
    uint8_t* page = std::search(label, end, kPage, kPage + sizeof kPage);
    uint8_t* help = std::search(label, end, kHelp, kHelp + sizeof kHelp);
    /* The name has one byte of padding, which ExecuteFunction needs. */
    if (act == end || page == end || help == end || act[15] != 0xFF) return false;
    /* The text on screen: { id 3540 (LANGUAGE), font name, -1, ... }. */
    static const uint8_t kId[] = { 0, 0, 0x0D, 0xD4 };
    uint8_t* id = nullptr;
    for (uint8_t* q = label; q + 12 <= std::min(label + 0x500, lim); q++)
        if (!memcmp(q, kId, 4) && (q[8] & q[9] & q[10] & q[11]) == 0xFF) { id = q; break; }
    if (!id) return false;
    /* 1725 = "Settings", which the game has in every language. (An id that
     * does not exist shows "TEXT NOT FOUND.", not the widget's name.) */
    id[2] = 1725 >> 8; id[3] = 1725 & 0xFF;
    memcpy(act, "ExecuteFunction", 16);
    memcpy(page, "GameTypeSetDemo", 16);
    memcpy(help + 16, "2414", 4);              /* the main menu's text for OPTIONS */
    memcpy(label, "PCIFIC\0", 8);             /* its name; not shown */
    return true;
}

/* Give pausemenu-options.lyt (AUDIO, DISPLAY, WIRELESS CONTROLLER) a fourth
 * row. A layout starts with { widget count, widgets }, its pointers are guest
 * addresses by now, and the game makes one widget per record:
 *   widget (0x8C): +00 position, +2C child count, +30 children,
 *                  +3C confirm event, +40 highlight event, +84 text, +88 name
 *   event:  { first action, action count, 0, actions }
 *   action: { name, argument count, arguments, next count, { next action } }
 *           (-1 = end; TestBoolean has two: { if false, if true })
 *   text:   { text id, font name, ... }
 * The four rows go to EA_ROWS: the three as they are and a copy of DISPLAY
 * with its own position, text, name and action. Only then is the list's
 * count and pointer changed. [base, end) is committed memory.
 *
 * The page's own Cross event (layout +4C) is: sound, then SetInVisible. The
 * game shows the page again when the page opened from it closes, but ours is
 * not one of its pages. It runs before the row's confirm event. The new event
 * is: sound, WidgetHasFocus (guest_hide), TestBoolean, and SetInVisible only
 * if that is true. The rows' highlight events (a sound) also say whether the
 * highlighted row is ours. */
static bool add_pause_row(uint32_t base, uint32_t end)
{
    enum : uint32_t { REC = 0x8C, XF = EA_ROWS + 4 * REC, TEXT = XF + 0x30, EVENT = TEXT + 0x40,
                      ACTION = EVENT + 0x10, ARGS = ACTION + 0x14, NEXT = ARGS + 4,
                      PEVENT = NEXT + 4, PACT = PEVENT + 0x10, PARGS = PACT + 4 * 0x14,
                      PNEXT = PARGS + 4, FOCUS = PNEXT + 4 * 4,   /* 2 x 0x48: ours, the others' */
                      STR = FOCUS + 2 * 0x48 };
    auto in = [&](uint32_t a, uint32_t n) { return a >= base && a < end && n <= end - a; };
    auto is = [&](uint32_t a, const char* s) {
        const uint32_t n = (uint32_t)strlen(s) + 1;
        return in(a, n) && !memcmp(vm_base + a, s, n); };
    if (!in(base, 8)) return false;
    const uint32_t n = rd32(base), top = rd32(base + 4);
    if (!n || n > 64 || !in(top, n * REC) || !in(base, 0x50)) return false;
    for (uint32_t w = top; w < top + n * REC; w += REC) {
        const uint32_t rows = rd32(w + 0x30);
        if (rd32(w + 0x2C) != 3 || !in(rows, 3 * REC)) continue;
        const uint32_t d = rows + REC;         /* DISPLAY */
        const uint32_t ev = rd32(d + 0x3C), xf = rd32(d), text = rd32(d + 0x84);
        if (!is(rd32(d + 0x88), "DISPLAY") || !in(ev, 0x10) || rd32(ev + 4) != 1) continue;
        const uint32_t act = rd32(ev + 12);
        if (!in(act, 0x14) || !is(rd32(act), "PushPage") || rd32(act + 4) != 3) continue;
        const uint32_t args = rd32(act + 8);
        if (!in(args, 4) || !is(rd32(args), "pausemenu-options-display")) continue;
        if (!in(xf, 0x30) || !in(text, 0x40) || rd32(text) != 1958) return false;   /* DISPLAY */
        const uint32_t pev = rd32(base + 0x4C);
        if (!in(pev, 0x10) || rd32(pev) != 1 || rd32(pev + 4) != 2) return false;
        const uint32_t pa = rd32(pev + 12);
        if (!in(pa, 0x28) || !is(rd32(pa), "SetInVisible") || !is(rd32(pa + 0x14), "PlaySoundEvent")) return false;
        const uint32_t n0 = rd32(pa + 0x10), n1 = rd32(pa + 0x24);
        if (rd32(pa + 0x0C) != 1 || rd32(pa + 0x20) != 1 || !in(n0, 4) || !in(n1, 4) ||
            rd32(n0) != 0xFFFFFFFFu || rd32(n1) != 0) return false;
        const uint32_t hev = rd32(d + 0x40);
        if (!in(hev, 0x10) || rd32(hev) != 0 || rd32(hev + 4) != 1) return false;
        const uint32_t ha = rd32(hev + 12);
        if (!in(ha, 0x14) || !is(rd32(ha), "PlaySoundEvent") || rd32(ha + 0x0C) != 1) return false;

        uint8_t* const m = vm_base;
        memcpy(m + EA_ROWS, m + rows, 3 * REC);
        const uint32_t r = EA_ROWS + 3 * REC;
        memcpy(m + r, m + d, REC);
        memcpy(m + XF, m + xf, 0x30);
        memcpy(m + TEXT, m + text, 0x40);
        const float pos[2] = { -0.2734f, -0.2321f };   /* the other rows' spacing */
        for (int k = 0; k < 2; k++) { uint32_t v; memcpy(&v, &pos[k], 4); wr32(XF + 4 * k, v); }
        wr32(TEXT, 1725);                      /* "Settings" */
        static const char kAct[] = "ExecuteFunction", kFn[] = "GameTypeSetDemo", kName[] = "PCIFIC",
                          kHide[] = "WidgetHasFocus", kTest[] = "TestBoolean",
                          kOurs[] = "GameTypeSetDemoSplitScreen", kOther[] = "GameTypeSetGui";
        memcpy(m + STR, kAct, sizeof kAct);
        memcpy(m + STR + 0x10, kFn, sizeof kFn);
        memcpy(m + STR + 0x20, kName, sizeof kName);
        memcpy(m + STR + 0x30, kHide, sizeof kHide);
        memcpy(m + STR + 0x40, kTest, sizeof kTest);
        memcpy(m + STR + 0x50, kOurs, sizeof kOurs);
        memcpy(m + STR + 0x70, kOther, sizeof kOther);
        wr32(EVENT, 0); wr32(EVENT + 4, 1); wr32(EVENT + 8, 0); wr32(EVENT + 12, ACTION);
        wr32(ACTION, STR); wr32(ACTION + 4, 1); wr32(ACTION + 8, ARGS); wr32(ACTION + 12, 1); wr32(ACTION + 16, NEXT);
        wr32(ARGS, STR + 0x10); wr32(NEXT, 0xFFFFFFFFu);
        wr32(r, XF); wr32(r + 0x3C, EVENT); wr32(r + 0x84, TEXT); wr32(r + 0x88, STR + 0x20);

        memcpy(m + PACT, m + pa, 0x28);        /* 0 SetInVisible, 1 the sound */
        wr32(PACT + 0x24, PNEXT);              /* 1 -> 2 */
        const uint32_t a2 = PACT + 0x28, a3 = PACT + 0x3C;
        wr32(a2, STR); wr32(a2 + 4, 1); wr32(a2 + 8, PARGS); wr32(a2 + 12, 1); wr32(a2 + 16, PNEXT + 4);
        wr32(a3, STR + 0x40); wr32(a3 + 4, 0); wr32(a3 + 8, PNEXT + 8); wr32(a3 + 12, 2); wr32(a3 + 16, PNEXT + 8);
        wr32(PARGS, STR + 0x30);
        wr32(PNEXT, 2); wr32(PNEXT + 4, 3); wr32(PNEXT + 8, 0xFFFFFFFFu); wr32(PNEXT + 12, 0);
        wr32(PEVENT, 1); wr32(PEVENT + 4, 4); wr32(PEVENT + 8, 0); wr32(PEVENT + 12, PACT);

        for (uint32_t k = 0; k < 2; k++) {     /* event (0x10), 2 actions (0x28), argument, 2 nexts */
            const uint32_t f = FOCUS + k * 0x48, b = f + 0x10, arg = f + 0x38, nx = f + 0x3C;
            wr32(f, 0); wr32(f + 4, 2); wr32(f + 8, 0); wr32(f + 12, b);
            memcpy(m + b, m + ha, 0x14);       /* 0: the sound */
            wr32(b + 0x10, nx);
            wr32(b + 0x14, STR); wr32(b + 0x18, 1); wr32(b + 0x1C, arg); wr32(b + 0x20, 1); wr32(b + 0x24, nx + 4);
            wr32(arg, STR + (k ? 0x70 : 0x50));
            wr32(nx, 1); wr32(nx + 4, 0xFFFFFFFFu);
        }
        for (uint32_t k = 0; k < 4; k++) wr32(EA_ROWS + k * REC + 0x40, k == 3 ? FOCUS : FOCUS + 0x48);
        g_row_lit = false;
        wr32(base + 0x4C, PEVENT);
        wr32(w + 0x30, EA_ROWS); wr32(w + 0x2C, 4);
        return true;
    }
    return false;
}

/* The main menu (mainmenu.lyt) gets two rows under OPTIONS: Trophies and Exit Game.
 * Main_menu is a widget with four children (THE FESTIVAL, WRECKREATION,
 * GARAGE, OPTIONS; records as in add_pause_row, +44 = unhighlight event).
 * The six rows go to EA_MAIN: the four as they are and two copies of OPTIONS,
 * each a row lower, with the game's own texts (2860 "Trophies", 3246 "Exit Game",
 * in every language) and their own events:
 *   Cross:     OPTIONS' select sound, ExecuteFunction(<ours>): InitPlayerRankProgress
 *              (guest_trophies: the trophy list) or SetJustRacedMotorstorm (guest_quit:
 *              the Yes / No page). No game script calls those, and they return
 *              nothing (one that returns a string, like GetSpinnerItemAtNegativeOffset,
 *              crashes the menu);
 *   highlight: OPTIONS' highlight sound, ScrollTextReset and SetTranslatedText
 *              of the info bar, with the row's text;
 *   unhighlight: none (OPTIONS' hides OPTIONS' pictures, which these rows never show).
 * MOTORSTORE, the PlayStation Store, is a separate widget the game keeps hidden.
 * Everything is checked before the first write. */
static int add_main_row(uint32_t base, uint32_t end)   /* 1 added, 0 not the main menu, -1 unexpected */
{
    enum : uint32_t { REC = 0x8C, ROWS = EA_MAIN, NROWS = 6, EXTRA = ROWS + NROWS * REC,
                      /* one block per new row */
                      XF = 0, TEXT = XF + 0x30, CEV = TEXT + 0x40, CACT = CEV + 0x10, CARG = CACT + 2 * 0x14,
                      CNEXT = CARG + 4, HEV = CNEXT + 8, HACT = HEV + 0x10, HARG = HACT + 3 * 0x14,
                      HNEXT = HARG + 8, STR = HNEXT + 12, BLOCK = STR + 0x50 };
    static_assert(EXTRA + 2 * BLOCK <= 0x0102F000u, "main menu data runs into the host functions");
    auto in = [&](uint32_t a, uint32_t n) { return a >= base && a < end && n <= end - a; };
    auto is = [&](uint32_t a, const char* s) {
        const uint32_t n = (uint32_t)strlen(s) + 1;
        return in(a, n) && !memcmp(vm_base + a, s, n); };
    if (!in(base, 8)) return 0;
    const uint32_t n = rd32(base), top = rd32(base + 4);
    if (!n || n > 64 || !in(top, n * REC)) return 0;
    for (uint32_t w = top; w < top + n * REC; w += REC) {
        if (!is(rd32(w + 0x88), "Main_menu")) continue;
        const uint32_t rows = rd32(w + 0x30);
        if (rd32(w + 0x2C) == NROWS && rows == ROWS) return 1;      /* done already */
        if (rd32(w + 0x2C) != 4 || !in(rows, 4 * REC)) return -1;
        const uint32_t o = rows + 3 * REC;                             /* OPTIONS */
        const uint32_t xf = rd32(o), text = rd32(o + 0x84), cev = rd32(o + 0x3C), hev = rd32(o + 0x40);
        if (!is(rd32(o + 0x88), "OPTIONS") || !in(xf, 0x30) || !in(text, 0x40) || rd32(text) != 2647) return -1;
        if (!in(rows + 2 * REC, REC) || !in(rd32(rows + 2 * REC), 8)) return -1;
        /* Cross: { TransitionPage options, PlaySoundEvent optionselect, ... } */
        if (!in(cev, 0x10) || rd32(cev + 4) < 2) return -1;
        const uint32_t ca = rd32(cev + 12);
        if (!in(ca, 2 * 0x14) || !is(rd32(ca), "TransitionPage") || !is(rd32(ca + 0x14), "PlaySoundEvent") ||
            rd32(ca + 0x14 + 4) != 1) return -1;
        /* highlight: { SetVisible, SetVisible, PlaySoundEvent, ScrollTextReset, SetTranslatedText } */
        if (!in(hev, 0x10) || rd32(hev + 4) != 5) return -1;
        const uint32_t ha = rd32(hev + 12);
        if (!in(ha, 5 * 0x14) || !is(rd32(ha + 2 * 0x14), "PlaySoundEvent") ||
            !is(rd32(ha + 3 * 0x14), "ScrollTextReset") || !is(rd32(ha + 4 * 0x14), "SetTranslatedText") ||
            rd32(ha + 4 * 0x14 + 4) != 2) return -1;
        const uint32_t targ = rd32(ha + 4 * 0x14 + 8);
        if (!in(targ, 8)) return -1;

        uint8_t* const m = vm_base;
        memcpy(m + ROWS, m + rows, 4 * REC);
        float step[2], at[2];                  /* GARAGE -> OPTIONS, and OPTIONS */
        {
            const uint32_t gxf = rd32(rows + 2 * REC);
            uint32_t v;
            for (int k = 0; k < 2; k++) {
                float g, op;
                v = rd32(gxf + 4 * k); memcpy(&g, &v, 4);
                v = rd32(xf + 4 * k);  memcpy(&op, &v, 4);
                step[k] = op - g; at[k] = op;
            }
        }
        static const struct { int text; const char* fn; const char* name; const char* id; } kRow[2] = {
            { 2860, "InitPlayerRankProgress", "TROPHIES", "2860" },   /* "Trophies" */
            { 3246, "SetJustRacedMotorstorm", "EXITGAME", "3246" },   /* "Exit Game" */
        };
        for (uint32_t j = 0; j < 2; j++) {
            const uint32_t b = EXTRA + j * BLOCK, r = ROWS + (4 + j) * REC;
            memcpy(m + r, m + o, REC);
            memcpy(m + b + XF, m + xf, 0x30);
            memcpy(m + b + TEXT, m + text, 0x40);
            for (int k = 0; k < 2; k++) {
                const float p = at[k] + step[k] * (float)(j + 1);
                uint32_t v; memcpy(&v, &p, 4); wr32(b + XF + 4 * k, v);
            }
            wr32(b + TEXT, (uint32_t)kRow[j].text);
            memcpy(m + b + STR, "ExecuteFunction", 16);
            memcpy(m + b + STR + 0x10, kRow[j].fn, strlen(kRow[j].fn) + 1);
            memcpy(m + b + STR + 0x30, kRow[j].name, strlen(kRow[j].name) + 1);
            memcpy(m + b + STR + 0x40, kRow[j].id, strlen(kRow[j].id) + 1);
            /* Cross: 0 the sound -> 1 ExecuteFunction */
            const uint32_t c = b + CACT;
            memcpy(m + c, m + ca + 0x14, 0x14);
            wr32(c + 12, 1); wr32(c + 16, b + CNEXT);
            wr32(c + 0x14, b + STR); wr32(c + 0x18, 1); wr32(c + 0x1C, b + CARG); wr32(c + 0x20, 1); wr32(c + 0x24, b + CNEXT + 4);
            wr32(b + CARG, b + STR + 0x10);
            wr32(b + CNEXT, 1); wr32(b + CNEXT + 4, 0xFFFFFFFFu);
            wr32(b + CEV, 0); wr32(b + CEV + 4, 2); wr32(b + CEV + 8, 0); wr32(b + CEV + 12, c);
            /* highlight: 0 the sound -> 1 ScrollTextReset -> 2 SetTranslatedText <text> */
            const uint32_t h = b + HACT;
            memcpy(m + h, m + ha + 2 * 0x14, 3 * 0x14);
            wr32(h + 12, 1); wr32(h + 16, b + HNEXT);
            wr32(h + 0x14 + 12, 1); wr32(h + 0x14 + 16, b + HNEXT + 4);
            wr32(h + 0x28 + 8, b + HARG); wr32(h + 0x28 + 12, 1); wr32(h + 0x28 + 16, b + HNEXT + 8);
            wr32(b + HARG, rd32(targ)); wr32(b + HARG + 4, b + STR + 0x40);
            wr32(b + HNEXT, 1); wr32(b + HNEXT + 4, 2); wr32(b + HNEXT + 8, 0xFFFFFFFFu);
            wr32(b + HEV, 0); wr32(b + HEV + 4, 3); wr32(b + HEV + 8, 0); wr32(b + HEV + 12, h);
            wr32(r, b + XF); wr32(r + 0x3C, b + CEV); wr32(r + 0x40, b + HEV); wr32(r + 0x44, 0);
            wr32(r + 0x84, b + TEXT); wr32(r + 0x88, b + STR + 0x30);
        }
        wr32(w + 0x30, ROWS); wr32(w + 0x2C, NROWS);
        return 1;
    }
    return 0;
}

/* Called at the start of func_005BF6D0 (hand edit in the lifted code, see
 * installer/common/regen_ppu.py), which builds a page's widgets from its
 * layout (r4). It copies the texts and looks the actions up by name, so this
 * is the last moment to change them. The page is read from the disc again
 * each time it opens. */
extern "C" void ms_menu_layout(ppu_context* ctx)
{
    if (!g_ready) return;
    static const uint8_t pat[] = "kab_plain41\0LANGUAGE";          /* includes the final NUL */
    const uint32_t at = (uint32_t)ctx->gpr[4];
    if (at < 0x10000000u || at >= 0x40000000u) return;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(vm_base + at, &mi, sizeof mi) || mi.State != MEM_COMMIT || mi.Protect != PAGE_READWRITE) return;
    uint8_t* const b = vm_base + at;
    uint8_t* const e = std::min(b + 0x4000, (uint8_t*)mi.BaseAddress + mi.RegionSize);
    if (add_pause_row(at, (uint32_t)(e - vm_base))) {
        static int said_row;
        if (said_row++ < 3) SLOG("pause menu entry added (layout 0x%08X)", (unsigned)at);
        return;
    }
    {   /* the main menu's layout runs past 0x4000 bytes */
        uint8_t* const e2 = std::min(b + 0x8000, (uint8_t*)mi.BaseAddress + mi.RegionSize);
        static const char kMain[] = "Main_menu";
        if (std::search(b, e2, kMain, kMain + sizeof kMain) != e2) {
            const int r = add_main_row(at, (uint32_t)(e2 - vm_base));
            static int said_main;
            if (r && said_main++ < 3) SLOG("main menu Trophies and Exit Game: %s", r > 0 ? "added" : "not as expected");
            if (r > 0) update_notice_menu();   /* a newer release is told here */
            if (r) return;
        }
    }
    uint8_t* p = std::search(b, e, pat, pat + sizeof pat);
    if (p == e) return;
    g_patched = patch_widget(p + 12, e);
    static int said;
    if (said++ < 3) SLOG("Options entry at 0x%08X: %s", (unsigned)(p + 12 - vm_base), g_patched ? "added" : "not as expected");
}

/* DisplayLanguageSelection: shown only when the entry is ours. */
static void guest_show(ppu_context* ctx)
{
    ctx->gpr[3] = g_patched ? 1 : 0;
}

/* Highlight events of the rows in the pause menu's Options. */
static void guest_ours(ppu_context*)  { g_row_lit = true; }
static void guest_other(ppu_context*) { g_row_lit = false; }

/* WidgetHasFocus, asked by the pause menu's Options on Cross: hide that page?
 * Not when Cross is on our row. */
static void guest_hide(ppu_context* ctx)
{
    ctx->gpr[3] = g_row_lit ? 0 : 1;
    static int said;
    if (said++ < 8) SLOG("hide the pause menu's Options: %s", ctx->gpr[3] ? "yes" : "no");
}

/* SetJustRacedMotorstorm: the main menu's Exit Game. */
/* SplitScreenSetNumPlayers, the 2/3/4 PLAYERS page's function (GUI function table:
 * OPD 0x0107CBC8 -> 0x00774EC8, r4 = players). After the game's own work, ask how the
 * players are shown when there is more than one monitor (g_mpage). */
enum : uint32_t { OPD_SSNUM = 0x0107CBC8u, FN_SSNUM = 0x00774EC8u, EA_SSNUM = 0x0102F060u };
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
/* The game's own record: +26D4 game type (3 = split screen, GameTypeSetWreckreationSplitScreen),
 * +23C4 players. SplitScreenSetNumPlayers gets it in r3; it stays where it is. */
static std::atomic<uint32_t> g_ssobj{0};
static uint32_t ss_u32(uint32_t ea)
{
    const volatile uint8_t* m = vm_base + ea;
    return (uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 | (uint32_t)m[2] << 8 | m[3];
}
static int split_on(void)
{
    const uint32_t o = g_ssobj;
    const int on = o && vm_base && ss_u32(o + 0x26D4u) == 3 && ss_u32(o + 0x23C4u) >= 2;
    static int last = -1;
    const int key = o && vm_base ? (int)(ss_u32(o + 0x26D4u) << 8 | (ss_u32(o + 0x23C4u) & 0xFF)) : 0;
    if (key != last) { last = key; SLOG("game type %d, %d players: split screen %s", key >> 8, key & 0xFF, on ? "on" : "off"); }
    return on;
}
static void guest_ssnum(ppu_context* ctx)
{
    g_ssobj = (uint32_t)ctx->gpr[3];
    const int n = (int)(uint32_t)ctx->gpr[4];
    func_00774EC8(ctx);
    while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
    const int mons = rsx_multiscreen_monitors();
    SLOG("split screen: %d players chosen, %d monitor%s", n, mons, mons == 1 ? "" : "s");
    if (n < 2 || n > 4) return;
    std::lock_guard<std::mutex> lk(g_lock);
    g_mplayers = n;
    if (mons < 2) {                            /* nothing to ask; a monitor was unplugged since */
        if (rsx_multiscreen_active()) rsx_multiscreen_request(0, n, nullptr);
        return;
    }
    if (g_open) return;
    g_mmons = mons;
    g_mnscr = std::min(4, rsx_multiscreen_screens(g_mdx, g_mdy, 4));
    g_msel = rsx_multiscreen_active() || GetPrivateProfileIntA("launcher", "multiscreen", 0, g_ini) == 1;
    g_mstep = 0; g_mrow = 0; g_mctl_n = -1;
    for (int p = 0; p < 4; p++) g_mclaim[p] = -1;
    for (int k = 0; k < 40; k++) g_mprev[k] = ~0u;   /* a button held now is not a press */
    g_mkbprev = ~0u;
    for (int k = 0; k < 4; k++) g_mfprev[k] = ~0u;
    ms_default_screens();
    cellPad_block_others = 1;
    g_open = true; g_mpage = true; g_deaf = true;
    g_qpage = g_fpage = g_kpage = g_ppage = g_tpage = g_editing = false; g_version++;
}

/* InitPlayerRankProgress: the main menu's Trophies. Back from the list goes to the menu. */
static void guest_trophies(ppu_context*)
{
    std::lock_guard<std::mutex> lk(g_lock);
    g_open = true; g_deaf = true; g_qpage = g_kpage = g_ppage = g_editing = false;
    g_tpage = true; g_tdirect = true; g_tsel = 0; g_tfirst = 0; g_sel = R_TROPHY; g_version++;
    SLOG("trophies opened");
}

static void guest_quit(ppu_context*)
{
    std::lock_guard<std::mutex> lk(g_lock);
    g_open = true; g_qpage = true; g_deaf = true; g_version++;
    SLOG("Exit Game asked");
}

static void guest_open(ppu_context*)
{
    std::lock_guard<std::mutex> lk(g_lock);
    g_open = true; g_deaf = true; g_qpage = false; g_sel = 0; g_first = 0; g_kpage = g_capture = g_kwait = false; g_ppage = g_pcap = g_pwait = false; g_tpage = g_tdirect = false; g_version++;
    SLOG("opened");
}

extern "C" int settings_menu_is_open() { return g_open; }

/* The launcher's volume slider, moved while the game runs: it writes launcher.ini, and a volume
 * there that differs from the last one read is taken over at once. */
static DWORD WINAPI volume_watch(LPVOID)
{
    WIN32_FILE_ATTRIBUTE_DATA a = {}; FILETIME last = {};
    int seen = (int)GetPrivateProfileIntA("launcher", "volume", -1, g_ini);
    if (GetFileAttributesExA(g_ini, GetFileExInfoStandard, &a)) last = a.ftLastWriteTime;
    for (;;) {
        Sleep(500);
        if (!GetFileAttributesExA(g_ini, GetFileExInfoStandard, &a) || !CompareFileTime(&a.ftLastWriteTime, &last)) continue;
        last = a.ftLastWriteTime;
        const int v = (int)GetPrivateProfileIntA("launcher", "volume", -1, g_ini);
        if (v < 0 || v > 100 || v == seen) continue;
        seen = v;
        std::lock_guard<std::mutex> lk(g_lock);
        if (g_set[S_VOL].value == v) continue;
        g_set[S_VOL].value = v; cellAudio_host_volume = v / 100.0f; g_version++;
        SLOG("volume %d%% (launcher.ini)", v);
    }
}

extern "C" void settings_menu_init()
{
    if (!GetFullPathNameA("launcher.ini", sizeof g_ini, g_ini, nullptr)) return;
    keys_load();             /* the keyboard's keys, with or without this page */
    pad_load();              /* and the controller's buttons */
    cellPad_split_on = split_on;       /* the keyboard is a player of its own only in split screen */
    cellPad_kb_player = boot_value(g_set[S_KBP], "MS_KB_PLAYER");   /* also with the menu off */
    /* MS_TROPHY_PAGE=<n>: open the trophy list on trophy n once the set is read (testing). */
    if (const char* tp = getenv("MS_TROPHY_PAGE")) {
        static int at; at = atoi(tp);
        CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            for (int i = 0; i < 600 && sceNpTrophy_host_count() <= 0; i++) Sleep(500);
            Sleep(5000);
            std::lock_guard<std::mutex> lk(g_lock);
            g_open = true; g_deaf = true; g_sel = R_TROPHY; g_tpage = true; g_tsel = at; g_tfirst = 0; g_version++;
            return 0;
        }, nullptr, 0, nullptr));
    }
    const char* off = getenv("MS_SETTINGS_MENU");
    if (off && *off == '0') return;
    if (FILE* vf = fopen("version.txt", "r")) {
        char v[32] = "";
        if (fgets(v, sizeof v, vf)) {
            v[strcspn(v, "\r\n \t")] = 0;
            if (v[0]) snprintf(g_game_version, sizeof g_game_version, "Version %s", v);
        }
        fclose(vf);
    }
    static const char* const env[S_COUNT] = { "MOTORSTORM_FPS", "D3D12_VSYNC", "RSX_RES_SCALE", "PS3_FULLSCREEN",
                                              "MS_GFX_SHADOWS", "MS_GFX_EFFECTS", "MS_GFX_DETAIL",
                                              "MS_GFX_MOTION_BLUR", "MS_GFX_DEBRIS", "MS_CAM_SHAKE", "MS_CAM_ZOOM",
                                              "PS3_VOLUME", "FXC_O3", "MS_RECOMP_LOGO", "MS_KB_PLAYER" };
    for (int i = 0; i < S_COUNT; i++) {
        Setting& s = g_set[i];
        s.value = s.booted = i == S_FULL ? (getenv(env[i]) && *getenv(env[i]) == '1') : boot_value(s, env[i]);
    }
    g_set[S_FPS].value = g_set[S_FPS].booted = g_set[S_FPS].value >= 60 ? 60 : 30;
    cellPad_kb_player = g_set[S_KBP].value;
    CloseHandle(CreateThread(nullptr, 0, volume_watch, nullptr, 0, nullptr));
    {   /* main has put launcher.ini's name in PS3_NP_ONLINE_ID, unless it was set */
        const char* id = getenv("PS3_NP_ONLINE_ID");
        char nm[64] = "";
        if (id && *id) snprintf(nm, sizeof nm, "%s", id);
        else GetPrivateProfileStringA("launcher", "name", "", nm, sizeof nm, g_ini);
        g_name = g_name_booted = nm;
        const char* os = getenv("USERNAME");
        g_os_name = os ? os : "";
    }
    if (rd32(OPD_SHOW) != FN_SHOW || rd32(OPD_OPEN) != FN_OPEN || rd32(OPD_HIDE) != FN_HIDE ||
        rd32(OPD_OURS) != FN_OURS || rd32(OPD_OTHER) != FN_OTHER || rd32(OPD_QUIT) != FN_QUIT ||
        rd32(OPD_TROPHY) != FN_TROPHY) {
        SLOG("unexpected game executable: no Options entry");
        return;
    }
    ppu_register_function(EA_SHOW, guest_show);
    ppu_register_function(EA_OPEN, guest_open);
    ppu_register_function(EA_HIDE, guest_hide);
    ppu_register_function(EA_OURS, guest_ours);
    ppu_register_function(EA_OTHER, guest_other);
    ppu_register_function(EA_QUIT, guest_quit);
    ppu_register_function(EA_TROPHY, guest_trophies);
    wr32(OPD_SHOW, EA_SHOW);
    wr32(OPD_OPEN, EA_OPEN);
    wr32(OPD_HIDE, EA_HIDE);
    wr32(OPD_OURS, EA_OURS);
    wr32(OPD_OTHER, EA_OTHER);
    wr32(OPD_QUIT, EA_QUIT);
    wr32(OPD_TROPHY, EA_TROPHY);
    { const char* m = getenv("MS_MULTISCREEN"); g_ms_booted = m && *m && strcmp(m, "0") != 0; }
    if (rd32(OPD_SSNUM) == FN_SSNUM) { ppu_register_function(EA_SSNUM, guest_ssnum); wr32(OPD_SSNUM, EA_SSNUM); }
    else SLOG("unexpected game executable: no split-screen question");
    cellPad_host_menu_input = menu_input;
    rsx_host_overlay = overlay;
    cellSaveData_host_foreign_prompt = foreign_prompt;
    g_ready = true;
    SLOG("ready (%s)", g_ini);
}
#else
extern "C" void ms_menu_layout(ppu_context*) {}
extern "C" void settings_menu_init() {}
#endif
