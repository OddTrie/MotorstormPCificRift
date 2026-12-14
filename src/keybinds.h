/* Keyboard rebinding (GitHub #22): the actions of the driving layout, their
 * default keys, key names, and how launcher.ini keeps them.
 *
 * Shared by the game (src/settings_menu.cpp loads [keys] into cellPad_kb_bind
 * at boot and edits it on the PCific page) and the launcher's Controls dialog.
 * The order is cellPad_ui.h's CELLPAD_KB_* order.
 *
 * launcher.ini:
 *   [keys]
 *   cross=Space,Z         two keys
 *   steer_left=A          one key
 *   look_up=none          no key
 * A missing entry (or one that does not parse) keeps the default. */
#pragma once
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <string>
#include "../ps3recomp/libs/input/cellPad_ui.h"
#ifndef VK_SHIFT
#include <windows.h>
#endif

struct KbAction { const char* ini; const char* label; int def[2]; };

static const KbAction kKbActions[CELLPAD_KB_COUNT] = {
    { "accelerate",  "Accelerate (R2)",         { 'W', 0 } },
    { "brake",       "Brake / reverse (L2)",    { 'S', 0 } },
    { "steer_left",  "Steer left",              { 'A', 0 } },
    { "steer_right", "Steer right",             { 'D', 0 } },
    { "cross",       "Boost / confirm (Cross)", { VK_SPACE, 'Z' } },
    { "circle",      "Back (Circle)",           { VK_BACK, 'X' } },
    { "square",      "Square",                  { VK_SHIFT, 0 } },
    { "triangle",    "Triangle",                { 'R', 0 } },
    { "l1",          "L1",                      { 'Q', 0 } },
    { "r1",          "R1",                      { 'E', 0 } },
    { "l3",          "L3",                      { 'N', 0 } },
    { "r3",          "R3",                      { 'C', 0 } },
    { "pause",       "Pause (Start)",           { VK_ESCAPE, VK_RETURN } },
    { "select",      "Reset to track (Select)", { VK_TAB, 0 } },
    { "menu_up",     "D-pad up",                { VK_UP, 0 } },
    { "menu_down",   "D-pad down",              { VK_DOWN, 0 } },
    { "menu_left",   "D-pad left (also steers)",  { VK_LEFT, 0 } },
    { "menu_right",  "D-pad right (also steers)", { VK_RIGHT, 0 } },
    { "look_up",     "Look up",                 { 'I', 0 } },
    { "look_down",   "Look down",               { 'K', 0 } },
    { "look_left",   "Look left",               { 'J', 0 } },
    { "look_right",  "Look right",              { 'L', 0 } },
};

/* Keys a binding cannot use: F10 opens the mod menu. */
static inline bool kb_reserved(int vk) { return vk == VK_F10; }

struct KbName { int vk; const char* name; };
static const KbName kKbNames[] = {
    { VK_SPACE, "Space" }, { VK_RETURN, "Enter" }, { VK_ESCAPE, "Esc" }, { VK_TAB, "Tab" },
    { VK_BACK, "Backspace" }, { VK_SHIFT, "Shift" }, { VK_CONTROL, "Ctrl" }, { VK_MENU, "Alt" },
    { VK_CAPITAL, "CapsLock" },
    { VK_UP, "Up" }, { VK_DOWN, "Down" }, { VK_LEFT, "Left" }, { VK_RIGHT, "Right" },
    { VK_INSERT, "Insert" }, { VK_DELETE, "Delete" }, { VK_HOME, "Home" }, { VK_END, "End" },
    { VK_PRIOR, "PageUp" }, { VK_NEXT, "PageDown" },
    { VK_ADD, "Num+" }, { VK_SUBTRACT, "Num-" }, { VK_MULTIPLY, "Num*" }, { VK_DIVIDE, "Num/" },
    { VK_DECIMAL, "Num." },
    { VK_OEM_1, "Semicolon" }, { VK_OEM_7, "Quote" }, { VK_OEM_COMMA, "Comma" }, { VK_OEM_PERIOD, "Period" },
    { VK_OEM_2, "Slash" }, { VK_OEM_4, "LBracket" }, { VK_OEM_6, "RBracket" }, { VK_OEM_5, "Backslash" },
    { VK_OEM_3, "Grave" }, { VK_OEM_MINUS, "Minus" }, { VK_OEM_PLUS, "Equals" },
    { VK_OEM_8, "Oem8" }, { VK_OEM_102, "Oem102" },   /* Oem102: the < > key beside left Shift */
};

/* A key's name, or nullptr for a key bindings do not take (mouse buttons, ...). */
static inline const char* kb_name(int vk, char* buf, size_t n)
{
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) { snprintf(buf, n, "%c", vk); return buf; }
    if (vk >= VK_F1 && vk <= VK_F24) { snprintf(buf, n, "F%d", vk - VK_F1 + 1); return buf; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { snprintf(buf, n, "Num%d", vk - VK_NUMPAD0); return buf; }
    for (const KbName& k : kKbNames) if (k.vk == vk) return k.name;
    return nullptr;
}

/* A key's name as the player's keyboard shows it, UTF-8, for display only:
 * punctuation keys (on Nordic boards Æ Ø Å, on German Ä Ö Ü...) take the
 * character the current layout gives them; the ini keeps kb_name's names,
 * which do not depend on the layout. nullptr as kb_name. */
static inline const char* kb_display(int vk, char* buf, size_t n)
{
    const bool oem = (vk >= VK_OEM_1 && vk <= VK_OEM_3) || (vk >= VK_OEM_4 && vk <= VK_OEM_8) || vk == VK_OEM_102;
    if (oem && kb_name(vk, buf, n)) {
        /* the layout of the window in front: the caller may be a render thread,
         * which does not follow the player's layout switches */
        const HWND fg = GetForegroundWindow();
        const HKL hkl = GetKeyboardLayout(fg ? GetWindowThreadProcessId(fg, nullptr) : 0);
        wchar_t w[2] = { (wchar_t)(MapVirtualKeyExW((UINT)vk, MAPVK_VK_TO_CHAR, hkl) & 0x7FFF), 0 };
        if (w[0] > L' ') {
            CharUpperW(w);
            if (WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, (int)n, nullptr, nullptr) > 0) return buf;
        }
    }
    return kb_name(vk, buf, n);
}

/* UTF-8 -> UTF-16, for drawing. */
static inline std::wstring kb_wide(const char* s)
{
    std::wstring w;
    if (!s || !*s) return w;
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return w;
    w.resize((size_t)n - 1);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

/* The generic key for a left/right one (the game reads Shift, not Left Shift). */
static inline int kb_generic(int vk)
{
    switch (vk) {
    case VK_LSHIFT: case VK_RSHIFT: return VK_SHIFT;
    case VK_LCONTROL: case VK_RCONTROL: return VK_CONTROL;
    case VK_LMENU: case VK_RMENU: return VK_MENU;
    }
    return vk;
}

/* One key name ("W", "Space", "none"): its code, 0 for none, -1 if unknown. */
static inline int kb_parse(const char* s)
{
    char b[16]; size_t n = 0;
    while (*s == ' ') s++;
    while (*s && *s != ',' && n + 1 < sizeof b) b[n++] = *s++;
    while (n && b[n - 1] == ' ') n--;
    b[n] = 0;
    if (!n || !_stricmp(b, "none")) return 0;
    if (n == 1 && isalnum((unsigned char)b[0])) return toupper((unsigned char)b[0]);
    for (int vk = 1; vk < 256; vk++) {
        char t[16]; const char* nm = kb_name(vk, t, sizeof t);
        if (nm && !_stricmp(nm, b)) return vk;
    }
    return -1;
}

/* "W,2" / "A" / "none,2" / "none" -> out[2]; false (out untouched) if it does
 * not parse. The first key matters: for accelerate, brake and pause it is the
 * one that follows the screen. */
static inline bool kb_parse_pair(const char* s, int out[2])
{
    while (*s == ' ') s++;
    if (!*s) return false;
    int k[2] = { kb_parse(s), 0 };
    if (const char* c = strchr(s, ',')) k[1] = kb_parse(c + 1);
    for (int v : k) if (v < 0 || kb_reserved(v)) return false;
    if (k[1] == k[0]) k[1] = 0;
    out[0] = k[0]; out[1] = k[1];
    return true;
}

/* out[2] -> "W,2" / "A" / "none,2" / "none". */
static inline void kb_format_pair(const int k[2], char* buf, size_t n)
{
    char a[16], b[16];
    const char* x = k[0] ? kb_name(k[0], a, sizeof a) : nullptr;
    const char* y = k[1] ? kb_name(k[1], b, sizeof b) : nullptr;
    if (y) snprintf(buf, n, "%s,%s", x ? x : "none", y);
    else snprintf(buf, n, "%s", x ? x : "none");
}

/* Put vk (0 = clear) on action a's slot. The key leaves any other slot it was
 * on; *was is the other action it left (or -1). */
static inline void kb_assign(int (*bind)[2], int a, int slot, int vk, int* was)
{
    *was = -1;
    for (int i = 0; i < CELLPAD_KB_COUNT; i++)
        for (int j = 0; j < 2; j++)
            if (vk && bind[i][j] == vk && !(i == a && j == slot)) { bind[i][j] = 0; if (i != a) *was = i; }
    bind[a][slot] = vk;
}

/* ---- Controller rebinding: which physical button presses each game button.
 * Buttons are numbered by their CELL_PAD_CTRL_* bit (0 Select ... 15 Square);
 * cellPad_pad_bind[game] = physical. Every game button always has exactly one
 * physical button (choosing one that is taken swaps the two), so no binding
 * can leave the menus without Cross or Start.
 *
 * launcher.ini, the PlayStation names of the physical buttons:
 *   [pad]
 *   accelerate=cross      Cross / A accelerates
 *   cross=r2              and R2 / RT boosts (the swap)
 * A missing entry keeps the default; a set that does not swap cleanly is
 * dropped whole. */
struct PbAction { int bit; const char* ini; const char* label; };
static const PbAction kPbActions[CELLPAD_PB_COUNT] = {
    { 9,  "accelerate", "Accelerate (R2)" },
    { 8,  "brake",      "Brake / reverse (L2)" },
    { 14, "cross",      "Boost / confirm (Cross)" },
    { 13, "circle",     "Back (Circle)" },
    { 15, "square",     "Square" },
    { 12, "triangle",   "Triangle" },
    { 10, "l1",         "L1" },
    { 11, "r1",         "R1" },
    { 1,  "l3",         "L3" },
    { 2,  "r3",         "R3" },
    { 3,  "pause",      "Pause (Start)" },
    { 0,  "select",     "Reset to track (Select)" },
    { 4,  "dpad_up",    "D-pad up" },
    { 6,  "dpad_down",  "D-pad down" },
    { 7,  "dpad_left",  "D-pad left" },
    { 5,  "dpad_right", "D-pad right" },
};
/* ini names of the physical buttons, by bit */
static const char* const kPbIni[CELLPAD_PB_COUNT] = {
    "select", "l3", "r3", "start", "up", "right", "down", "left",
    "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square" };
/* display names by pad kind (0 Xbox, 1 PlayStation, 2 Nintendo) */
static const char* const kPbName[3][CELLPAD_PB_COUNT] = {
    { "View", "LS", "RS", "Menu", "D-pad up", "D-pad right", "D-pad down", "D-pad left",
      "LT", "RT", "LB", "RB", "Y", "B", "A", "X" },
    { "Share", "L3", "R3", "Options", "Up", "Right", "Down", "Left",
      "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square" },
    { "-", "LS", "RS", "+", "Up", "Right", "Down", "Left",
      "ZL", "ZR", "L", "R", "X", "A", "B", "Y" } };

/* "A / Cross": both names, for the launcher (which cannot tell the pad). */
static inline void pb_both_name(int phys, char* buf, size_t n)
{
    phys &= 15;
    if (!strcmp(kPbName[0][phys], kPbName[1][phys])) snprintf(buf, n, "%s", kPbName[0][phys]);
    else if (phys >= 4 && phys <= 7) snprintf(buf, n, "%s", kPbName[0][phys]);
    else snprintf(buf, n, "%s / %s", kPbName[0][phys], kPbName[1][phys]);
}

static inline int pb_parse(const char* s)
{
    while (*s == ' ') s++;
    for (int i = 0; i < CELLPAD_PB_COUNT; i++) {
        const size_t l = strlen(kPbIni[i]);
        if (!_strnicmp(s, kPbIni[i], l) && (s[l] == 0 || s[l] == ' ' || s[l] == '\r' || s[l] == '\n')) return i;
    }
    return -1;
}

static inline void pb_defaults(int* bind) { for (int i = 0; i < CELLPAD_PB_COUNT; i++) bind[i] = i; }

/* Game button `game` (a bit) gets physical button `phys`; the game button that
 * had it takes game's old one. Returns that other game button, or -1. */
static inline int pb_assign(int* bind, int game, int phys)
{
    if (bind[game] == phys) return -1;
    for (int j = 0; j < CELLPAD_PB_COUNT; j++)
        if (j != game && bind[j] == phys) { bind[j] = bind[game]; bind[game] = phys; return j; }
    bind[game] = phys;
    return -1;
}

/* Each physical button used once. */
static inline bool pb_valid(const int* bind)
{
    unsigned seen = 0;
    for (int i = 0; i < CELLPAD_PB_COUNT; i++) {
        if (bind[i] < 0 || bind[i] >= CELLPAD_PB_COUNT || (seen >> bind[i] & 1)) return false;
        seen |= 1u << bind[i];
    }
    return true;
}

/* The action row of a game button. */
static inline int pb_row(int bit)
{
    for (int r = 0; r < CELLPAD_PB_COUNT; r++) if (kPbActions[r].bit == bit) return r;
    return 0;
}
