/* The game's own button prompts, kept in step with the player's bindings
 * (GitHub #22).
 *
 * The prompts are textures: five 56x56 button icons (Cross, Circle, Square,
 * Triangle, Start), the "Press X to Skip" bar and two SELECT badges (the
 * "Reset To Track" strip and the invite icon). textures\*.rpl redraws them per
 * device (tools/make_glyphs.py). Those files show the default buttons; when the
 * player has moved one (launcher.ini [pad] or [keys]), the D3D12 backend hands
 * the image to rsx_host_repl_edit below and this draws the button that now does
 * the job, in the same style: a white symbol in a dark soft glow, or a black
 * badge with a white rim. Bindings at their defaults leave the shipped art.
 * The menu footer's Start, Cross and Circle (pause menu, front end) never had
 * .rpl art; they are drawn here for every device but the PlayStation pad.
 *
 * The Wireless Controller Options marker (a 28x28 Cross) is drawn the same way.
 * The pictures with several buttons in them (the first race's Default Controls,
 * the controller configuration layouts, Photo Mode's panel) redraw only the
 * buttons the player moved, over the make_glyphs.py art (slots_for). */
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>
#include "keybinds.h"

extern "C" {
extern int (*rsx_host_repl_edit)(uint32_t hash, uint32_t w, uint32_t h, int variant, uint8_t* rgba);
extern uint32_t (*rsx_host_repl_gen)(void);
}

namespace {

enum { V_KBM = 0, V_XBOX, V_PS, V_SWITCH, V_GENERIC };
enum { T_ICON, T_SKIP, T_RESET, T_MAIL, T_FOOT, T_PILL, T_SLOTS };
/* T_SLOTS: a picture with several buttons in it; bit = which SlotSet */
enum { SS_LOAD, SS_MENU, SS_TILT, SS_PHOTO, SS_TOGGLE };
struct Tex { uint32_t hash, w, h; int type, bit; };
/* hashes as tools/make_glyphs.py names them; bit = the game button shown */
const Tex kTex[] = {
    { 0x27F74D7B, 56, 56, T_ICON, 14 },   /* Cross */
    { 0x180AC7D3, 56, 56, T_ICON, 13 },   /* Circle */
    { 0xC3C93545, 56, 56, T_ICON, 15 },   /* Square */
    { 0x08030ED7, 56, 56, T_ICON, 12 },   /* Triangle */
    { 0xF7AE7DF7, 56, 56, T_ICON, 3 },    /* Start */
    { 0x0715148F, 500, 84, T_SKIP, 14 },  /* Press Cross to Skip */
    { 0x886ADE89, 600, 100, T_RESET, 0 }, /* SELECT Reset To Track */
    { 0x69B3222F, 600, 100, T_RESET, 0 }, /* the same in split screen (a shorter strip) */
    { 0x09EF4679, 120, 84, T_MAIL, 0 },   /* invite icon's SELECT */
    /* the menu footer (pause and front end): these never had .rpl art, so they
     * are drawn for every device but the PlayStation one, bound or not */
    { 0x6B6EAF39, 80, 80, T_FOOT, 3 },    /* Start: Resume */
    { 0x87A83C2D, 40, 40, T_FOOT, 14 },   /* Cross: Select */
    { 0x0A213213, 40, 40, T_FOOT, 13 },   /* Circle: Back */
    { 0x7736DEEB, 28, 28, T_FOOT, 14 },   /* Cross: Wireless Controller Options marker */
    { 0xEF5AC74D, 60, 28, T_PILL, 11 },   /* R1: Invite Friends (Online menu) */
    /* pictures: only the buttons the player moved are redrawn */
    { 0x65B4BAF9, 1280, 720, T_SLOTS, SS_LOAD },    /* Default Controls (first race) */
    { 0x2F274C5B, 1280, 720, T_SLOTS, SS_MENU },    /* Controller Configuration, layouts 1-2 */
    { 0x15C72F17, 1280, 720, T_SLOTS, SS_TILT },    /* Controller Configuration, layout 3 */
    { 0xED8AEF13, 388, 432, T_SLOTS, SS_PHOTO },    /* Photo Mode panel */
    { 0x1C62FDCD, 388, 432, T_SLOTS, SS_TOGGLE },   /* Photo Mode's Toggle Overlay strip */
};

/* The keyboard key the art shows for a game button, and its action. The art's
 * keys: Space, Esc (Circle: the menus' back key), Shift, R, Enter (Start), Tab. */
int kb_action(int bit, int* slot)
{
    *slot = 0;
    switch (bit) {
    case 14: return CELLPAD_KB_CROSS;
    case 13: return CELLPAD_KB_PAUSE;              /* Esc: back in menus */
    case 15: return CELLPAD_KB_SQUARE;
    case 12: return CELLPAD_KB_TRIANGLE;
    case 3:  *slot = 1; return CELLPAD_KB_PAUSE;   /* Enter */
    case 0:  return CELLPAD_KB_SELECT;
    case 9:  return CELLPAD_KB_ACCEL;
    case 8:  return CELLPAD_KB_BRAKE;
    case 10: return CELLPAD_KB_L1;
    case 11: return CELLPAD_KB_R1;
    case 1:  return CELLPAD_KB_L3;
    case 2:  return CELLPAD_KB_R3;
    case 4:  return CELLPAD_KB_UP;
    case 6:  return CELLPAD_KB_DOWN;
    case 7:  return CELLPAD_KB_LEFT;
    case 5:  return CELLPAD_KB_RIGHT;
    }
    if (bit >= 100) return bit - 100;              /* a keyboard-only action */
    return -1;
}
int kb_key(int bit, bool def)
{
    int slot; const int a = kb_action(bit, &slot);
    if (a < 0) return 0;
    return def ? kKbActions[a].def[slot] : cellPad_kb_bind[a][slot];
}

/* What to draw for game button `bit` on this device: the physical button (pads)
 * or key (keyboard); false when the art already shows it. */
bool moved(int bit, int variant, int* what)
{
    if (variant == V_KBM) {
        const int vk = kb_key(bit, false);
        *what = vk;
        return vk != kb_key(bit, true);
    }
    if (bit >= 100) { *what = bit; return false; }  /* keyboard-only */
    const int p = cellPad_pad_bind[bit] & 15;
    *what = p;
    return p != bit;
}

/* Short labels for a physical button, by device. */
const char* pad_label(int p, int variant)
{
    static const char* const xb[16] = { "VIEW", "LS", "RS", "MENU", "UP", "RIGHT", "DOWN", "LEFT",
                                        "LT", "RT", "LB", "RB", "Y", "B", "A", "X" };
    static const char* const ps[16] = { "SHARE", "L3", "R3", "OPTIONS", "UP", "RIGHT", "DOWN", "LEFT",
                                        "L2", "R2", "L1", "R1", "TRIANGLE", "CIRCLE", "CROSS", "SQUARE" };
    static const char* const sw[16] = { "-", "LS", "RS", "+", "UP", "RIGHT", "DOWN", "LEFT",
                                        "ZL", "ZR", "L", "R", "X", "A", "B", "Y" };
    return (variant == V_PS ? ps : variant == V_SWITCH ? sw : xb)[p & 15];
}
std::string key_label(int vk)
{
    char b[16]; const char* n = vk ? kb_display(vk, b, sizeof b) : nullptr;
    std::string s = n ? n : "-";
    for (char& c : s) if ((unsigned char)c < 0x80) c = (char)toupper((unsigned char)c);
    return s;
}

/* ---- a supersampled GDI canvas: white drawn on black is the coverage ---- */
struct Canvas {
    int w, h; HDC dc = nullptr; HBITMAP bm = nullptr; uint32_t* px = nullptr; HGDIOBJ old = nullptr;
    Canvas(int w_, int h_) : w(w_), h(h_)
    {
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        dc = CreateCompatibleDC(nullptr);
        bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        px = (uint32_t*)bits;
        old = SelectObject(dc, bm);
        if (px) memset(px, 0, (size_t)w * h * 4);
        SetBkMode(dc, TRANSPARENT);
        SetGraphicsMode(dc, GM_ADVANCED);
    }
    ~Canvas() { if (dc) { SelectObject(dc, old); DeleteDC(dc); } if (bm) DeleteObject(bm); }
    uint8_t at(int x, int y) const { return (uint8_t)(px[(size_t)y * w + x] & 0xFF); }
    uint8_t red(int x, int y) const { return (uint8_t)((px[(size_t)y * w + x] >> 16) & 0xFF); }
};

HFONT font(double px, bool italic = false)
{
    return CreateFontA(-(int)lround(px), 0, 0, 0, FW_BOLD, italic, 0, 0, DEFAULT_CHARSET, 0, 0,
                       ANTIALIASED_QUALITY, 0, "Arial");
}
void fill_rrect(HDC dc, double l, double t, double r, double b, double rad, COLORREF fillc,
                COLORREF line = 0, double lw = 0)
{
    HBRUSH br = CreateSolidBrush(fillc);
    HPEN pen = lw > 0 ? CreatePen(PS_INSIDEFRAME, (int)lround(lw), line) : (HPEN)GetStockObject(NULL_PEN);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    RoundRect(dc, (int)lround(l), (int)lround(t), (int)lround(r), (int)lround(b), (int)lround(2 * rad), (int)lround(2 * rad));
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(br); if (lw > 0) DeleteObject(pen);
}
void ring(HDC dc, double cx, double cy, double r, double lw)
{
    HPEN pen = CreatePen(PS_SOLID, (int)lround(lw), RGB(255, 255, 255));
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Ellipse(dc, (int)lround(cx - r), (int)lround(cy - r), (int)lround(cx + r), (int)lround(cy + r));
    SelectObject(dc, op); SelectObject(dc, ob); DeleteObject(pen);
}
/* Text centred on (cx, cy), shrunk until it is at most maxw wide (and, for one
 * character, until its ink is at most maxh tall). One character is centred on
 * its ink, not its line, so marks above it (Å, Ä) stay inside a badge. */
void text_fit(HDC dc, const char* s, double cx, double cy, double px, double maxw, COLORREF c,
              bool italic = false, double maxh = 0)
{
    const std::wstring ws = kb_wide(s);
    const bool one = ws.size() == 1;
    HFONT f = nullptr; SIZE sz{}; double dy = 0;
    for (;; px -= 0.5) {
        if (f) DeleteObject(f);
        f = font(px, italic);
        HGDIOBJ o = SelectObject(dc, f);
        GetTextExtentPoint32W(dc, ws.c_str(), (int)ws.size(), &sz);
        double ink = 0; dy = 0;
        if (one) {
            GLYPHMETRICS gm{}; const MAT2 m = { {0, 1}, {0, 0}, {0, 0}, {0, 1} }; TEXTMETRICW tm{};
            if (GetGlyphOutlineW(dc, ws[0], GGO_METRICS, &gm, 0, nullptr, &m) != GDI_ERROR && GetTextMetricsW(dc, &tm)) {
                ink = gm.gmBlackBoxY;
                dy = sz.cy / 2.0 - (tm.tmAscent - gm.gmptGlyphOrigin.y + gm.gmBlackBoxY / 2.0);
            }
        }
        SelectObject(dc, o);
        if ((sz.cx <= maxw && (maxh <= 0 || ink <= maxh)) || px < 6) break;
    }
    HGDIOBJ o = SelectObject(dc, f);
    SetTextColor(dc, c);
    RECT r = { (int)lround(cx - sz.cx), (int)lround(cy - sz.cy + dy), (int)lround(cx + sz.cx), (int)lround(cy + sz.cy + dy) };
    DrawTextW(dc, ws.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, o); DeleteObject(f);
}
void poly(HDC dc, const POINT* p, int n, bool filled, double lw)
{
    HPEN pen = CreatePen(PS_SOLID, (int)lround(lw), RGB(255, 255, 255));
    HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, filled ? (HGDIOBJ)br : GetStockObject(NULL_BRUSH));
    Polygon(dc, p, n);
    SelectObject(dc, op); SelectObject(dc, ob); DeleteObject(pen); DeleteObject(br);
}

/* The symbol of an icon (56x56 at scale S), white on the canvas. As in
 * make_glyphs.py: Xbox / Nintendo face buttons are a letter in a ring, keys and
 * other buttons a keycap with their name, PlayStation face buttons the shapes. */
void icon_symbol(Canvas& cv, double S, double C, int variant, int what)
{
    HDC dc = cv.dc;
    const COLORREF W = RGB(255, 255, 255);
    auto keycap = [&](const std::string& lab) {
        /* one character: a square key; two (RT, LB, L2...): a chunkier key with
         * a bigger label, so it reads in the small menu icons; longer: wide */
        const int n = (int)kb_wide(lab.c_str()).size();   /* characters, not UTF-8 bytes */
        const double hw = (n > 2 ? 16 : n == 2 ? 15 : 14) * S, hh = (n > 2 ? 10 : n == 2 ? 12 : 13) * S;
        const double bw = (n > 1 ? 2.0 : 2.4) * S, fs = (n > 2 ? 10 : n == 2 ? 14 : 17) * S;
        /* the face in blue: render_icon makes blue-only pixels solid black */
        fill_rrect(dc, C - hw, C - hh, C + hw, C + hh, (n > 1 ? 4 : 5) * S, RGB(0, 0, 255), W, bw);
        text_fit(dc, lab.c_str(), C, C + 0.5 * S, fs, 2 * hw - 2 * bw - 2 * S, W);
    };
    if (variant == V_KBM) { keycap(key_label(what)); return; }
    const int p = what & 15;
    if (p >= 12) {                               /* face buttons */
        if (variant == V_PS) {
            const double lw = 2.6 * S;
            if (p == 14) {                       /* cross */
                HPEN pen = CreatePen(PS_SOLID, (int)lround(lw), W); HGDIOBJ op = SelectObject(dc, pen);
                const double a = 8.5 * S;
                MoveToEx(dc, (int)(C - a), (int)(C - a), nullptr); LineTo(dc, (int)(C + a), (int)(C + a));
                MoveToEx(dc, (int)(C + a), (int)(C - a), nullptr); LineTo(dc, (int)(C - a), (int)(C + a));
                SelectObject(dc, op); DeleteObject(pen);
            } else if (p == 13) ring(dc, C, C, 9.5 * S, lw);
            else if (p == 15) {
                const double a = 8.5 * S;
                const POINT q[4] = { { (LONG)(C - a), (LONG)(C - a) }, { (LONG)(C + a), (LONG)(C - a) },
                                     { (LONG)(C + a), (LONG)(C + a) }, { (LONG)(C - a), (LONG)(C + a) } };
                poly(dc, q, 4, false, lw);
            } else {
                const POINT q[3] = { { (LONG)C, (LONG)(C - 10 * S) }, { (LONG)(C + 10 * S), (LONG)(C + 7.5 * S) },
                                     { (LONG)(C - 10 * S), (LONG)(C + 7.5 * S) } };
                poly(dc, q, 3, false, lw);
            }
            return;
        }
        ring(dc, C, C, 14.5 * S, 2.6 * S);
        text_fit(dc, pad_label(p, variant), C, C + 0.5 * S, 18 * S, 20 * S, W);
        return;
    }
    if (p >= 4 && p <= 7) {                      /* d-pad, the pressed arm solid */
        const double a = 11 * S, t = 4.2 * S;
        const POINT q[12] = {
            { (LONG)(C - t), (LONG)(C - a) }, { (LONG)(C + t), (LONG)(C - a) }, { (LONG)(C + t), (LONG)(C - t) },
            { (LONG)(C + a), (LONG)(C - t) }, { (LONG)(C + a), (LONG)(C + t) }, { (LONG)(C + t), (LONG)(C + t) },
            { (LONG)(C + t), (LONG)(C + a) }, { (LONG)(C - t), (LONG)(C + a) }, { (LONG)(C - t), (LONG)(C + t) },
            { (LONG)(C - a), (LONG)(C + t) }, { (LONG)(C - a), (LONG)(C - t) }, { (LONG)(C - t), (LONG)(C - t) } };
        poly(dc, q, 12, false, 1.8 * S);
        RECT arm = p == 4 ? RECT{ (LONG)(C - t), (LONG)(C - a), (LONG)(C + t), (LONG)(C - t) }
                 : p == 6 ? RECT{ (LONG)(C - t), (LONG)(C + t), (LONG)(C + t), (LONG)(C + a) }
                 : p == 7 ? RECT{ (LONG)(C - a), (LONG)(C - t), (LONG)(C - t), (LONG)(C + t) }
                          : RECT{ (LONG)(C + t), (LONG)(C - t), (LONG)(C + a), (LONG)(C + t) };
        HBRUSH br = CreateSolidBrush(W); FillRect(dc, &arm, br); DeleteObject(br);
        return;
    }
    if ((variant == V_XBOX || variant == V_GENERIC) && p == 3) {   /* Menu: three bars in a ring */
        ring(dc, C, C, 14.5 * S, 2.6 * S);
        for (int k = -1; k <= 1; k++) {
            RECT r = { (LONG)(C - 7 * S), (LONG)(C + k * 5 * S - 1.2 * S), (LONG)(C + 7 * S), (LONG)(C + k * 5 * S + 1.2 * S) };
            HBRUSH br = CreateSolidBrush(W); FillRect(dc, &r, br); DeleteObject(br);
        }
        return;
    }
    if (variant == V_SWITCH && (p == 0 || p == 3)) {               /* - and + in a ring */
        ring(dc, C, C, 14.5 * S, 2.6 * S);
        RECT h = { (LONG)(C - 7 * S), (LONG)(C - 1.5 * S), (LONG)(C + 7 * S), (LONG)(C + 1.5 * S) };
        HBRUSH br = CreateSolidBrush(W); FillRect(dc, &h, br);
        if (p == 3) { RECT v = { (LONG)(C - 1.5 * S), (LONG)(C - 7 * S), (LONG)(C + 1.5 * S), (LONG)(C + 7 * S) }; FillRect(dc, &v, br); }
        DeleteObject(br);
        return;
    }
    keycap(pad_label(p, variant));
}

/* Separable box blur on a byte plane, radius r, in place. */
void box_blur(std::vector<float>& a, int w, int h, int r)
{
    std::vector<float> t(a.size());
    for (int y = 0; y < h; y++) {
        float s = 0; int n = 0;
        for (int x = -r; x < w + r; x++) {
            if (x + r < w && x + r >= 0) { s += a[(size_t)y * w + x + r]; n++; }
            if (x - r - 1 >= 0) { s -= a[(size_t)y * w + x - r - 1]; n--; }
            if (x >= 0 && x < w) t[(size_t)y * w + x] = n ? s / n : 0;
        }
    }
    for (int x = 0; x < w; x++) {
        float s = 0; int n = 0;
        for (int y = -r; y < h + r; y++) {
            if (y + r < h && y + r >= 0) { s += t[(size_t)(y + r) * w + x]; n++; }
            if (y - r - 1 >= 0) { s -= t[(size_t)(y - r - 1) * w + x]; n--; }
            if (y >= 0 && y < h) a[(size_t)y * w + x] = n ? s / n : 0;
        }
    }
}

/* A size x size icon (RGBA8): the symbol (drawn for 56x56, times k) in white
 * over a dark soft glow, as make_glyphs.py's render(). */
void render_icon(int variant, int what, uint8_t* out, int size = 56, double k = 1.0)
{
    const int S = 4, N = size * S;
    Canvas cv(N, N);
    if (!cv.px) { memset(out, 0, (size_t)size * size * 4); return; }
    icon_symbol(cv, S * k, N / 2.0, variant, what);
    /* red = the white symbol, blue = it or a solid black face */
    std::vector<float> m((size_t)N * N), g((size_t)N * N), f((size_t)N * N);
    for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
        m[(size_t)y * N + x] = cv.red(x, y) / 255.f; f[(size_t)y * N + x] = cv.at(x, y) / 255.f; }
    /* glow: dilate by 2 px, blur ~2.2 px, x1.25 */
    const int dr = (int)lround(2 * S * k);
    std::vector<float> d1((size_t)N * N);
    for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
        float v = 0; for (int k = -dr; k <= dr; k++) { const int xx = x + k; if (xx >= 0 && xx < N) v = std::max(v, m[(size_t)y * N + xx]); }
        d1[(size_t)y * N + x] = v; }
    for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
        float v = 0; for (int k = -dr; k <= dr; k++) { const int yy = y + k; if (yy >= 0 && yy < N) v = std::max(v, d1[(size_t)yy * N + x]); }
        g[(size_t)y * N + x] = v; }
    for (int i = 0; i < 3; i++) box_blur(g, N, N, std::max(1, (int)lround(5 * k)));
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            float c = 0, a = 0;
            for (int j = 0; j < S; j++) for (int i = 0; i < S; i++) {
                const size_t k = (size_t)(y * S + j) * N + x * S + i;
                const float mm = m[k], gg = std::max(f[k], std::min(1.f, g[k] * 1.25f));
                c += mm; a += mm + gg * (1 - mm);
            }
            c /= S * S; a /= S * S;
            uint8_t* o = out + ((size_t)y * size + x) * 4;
            const uint8_t cv8 = (uint8_t)lround(255 * std::min(1.f, a > 0 ? c / a : 0.f));
            o[0] = o[1] = o[2] = cv8; o[3] = (uint8_t)lround(255 * a);
        }
}

/* src over dst (straight alpha, RGBA8), src at (ox, oy). */
void over(uint8_t* dst, int dw, int dh, const uint8_t* src, int sw, int sh, int ox, int oy)
{
    for (int y = 0; y < sh; y++) {
        const int ty = oy + y; if (ty < 0 || ty >= dh) continue;
        for (int x = 0; x < sw; x++) {
            const int tx = ox + x; if (tx < 0 || tx >= dw) continue;
            const uint8_t* s = src + ((size_t)y * sw + x) * 4;
            uint8_t* d = dst + ((size_t)ty * dw + tx) * 4;
            const float sa = s[3] / 255.f, da = d[3] / 255.f, oa = sa + da * (1 - sa);
            for (int c = 0; c < 3; c++)
                d[c] = (uint8_t)lround(oa > 0 ? (s[c] * sa + d[c] * da * (1 - sa)) / oa : 0);
            d[3] = (uint8_t)lround(oa * 255);
        }
    }
}

/* A layer the size of the image from a canvas drawn at S x: colour from `col`,
 * coverage from `cov` (both drawn the same, cov in white). */
std::vector<uint8_t> layer(const Canvas& col, const Canvas& cov, int w, int h, int S)
{
    std::vector<uint8_t> l((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float r = 0, g = 0, b = 0, a = 0;
            for (int j = 0; j < S; j++) for (int i = 0; i < S; i++) {
                const uint32_t c = col.px[(size_t)(y * S + j) * col.w + x * S + i];
                b += (float)(c & 0xFF); g += (float)((c >> 8) & 0xFF); r += (float)((c >> 16) & 0xFF);
                a += (float)cov.at(x * S + i, y * S + j);
            }
            uint8_t* o = &l[((size_t)y * w + x) * 4];
            const float n = (float)(S * S);
            a /= n;
            o[3] = (uint8_t)lround(a);
            const float k = a > 0 ? 255.f / a : 0;   /* colour was drawn over black */
            o[0] = (uint8_t)std::min(255.f, r / n * k); o[1] = (uint8_t)std::min(255.f, g / n * k); o[2] = (uint8_t)std::min(255.f, b / n * k);
        }
    return l;
}

/* The black SELECT badge with a white rim and the label (make_glyphs.py
 * select_badge), drawn over the image. */
void badge(uint8_t* img, int w, int h, double cx, double cy, double bw, double bh, double angle,
           double r, double line, const std::string& label)
{
    const int S = 4;
    Canvas col(w * S, h * S), cov(w * S, h * S);
    if (!col.px || !cov.px) return;
    for (Canvas* cv : { &col, &cov }) {
        if (angle != 0) {
            const double a = angle * 3.14159265358979 / 180, c = cos(a), s = sin(a), X = cx * S, Y = cy * S;
            const XFORM xf = { (float)c, (float)-s, (float)s, (float)c, (float)(X - X * c - Y * s), (float)(Y + X * s - Y * c) };
            SetWorldTransform(cv->dc, &xf);
        }
        const bool m = cv == &cov;
        const COLORREF black = m ? RGB(255, 255, 255) : RGB(0, 0, 0), white = RGB(255, 255, 255);
        const double l = (cx - bw / 2) * S, t = (cy - bh / 2) * S, rr = (cx + bw / 2) * S, b = (cy + bh / 2) * S;
        fill_rrect(cv->dc, l - 2 * S, t - 2 * S, rr + 2 * S, b + 2 * S, (r + 2) * S, black);
        fill_rrect(cv->dc, l, t, rr, b, r * S, black, white, line * S);
        /* one character (B, Å...) bigger, so marks like Å's ring survive the
         * game drawing the strip small */
        const double fpx = (kb_wide(label.c_str()).size() == 1 ? 0.88 : 0.5) * bh;
        text_fit(cv->dc, label.c_str(), cx * S, cy * S, fpx * S, (bw - 2 * line - 6) * S, white,
                 false, (bh - 2 * line - 5) * S);
    }
    const std::vector<uint8_t> l = layer(col, cov, w, h, S);
    over(img, w, h, l.data(), w, h, 0, 0);
}

/* A black pill with the button's name in white italics, the size of the game's
 * "R1" (Online's Invite Friends): the image is drawn anew. */
void pill(uint8_t* img, int w, int h, const std::string& label)
{
    const int S = 4;
    Canvas col(w * S, h * S), cov(w * S, h * S);
    if (!col.px || !cov.px) return;
    memset(img, 0, (size_t)w * h * 4);
    fill_rrect(cov.dc, 2.0 * S, 1.5 * S, 57.5 * S, 23.5 * S, 6.0 * S, RGB(255, 255, 255));
    text_fit(col.dc, label.c_str(), 29.75 * S, 12.5 * S, 17.0 * S, 47.0 * S, RGB(255, 255, 255), true, 16.0 * S);
    const std::vector<uint8_t> l = layer(col, cov, w, h, S);
    over(img, w, h, l.data(), w, h, 0, 0);
}

/* The "Press X to Skip" bar: a dark pill over the button, then the icon. */
void skip_bar(uint8_t* img, int w, int h, int variant, int what)
{
    const int S = 4, cx = 232, cy = 38, hw = variant == V_KBM ? 27 : 19;
    Canvas col(w * S, h * S), cov(w * S, h * S);
    if (!col.px || !cov.px) return;
    fill_rrect(cov.dc, (cx - hw) * S, (cy - 19) * S, (cx + hw) * S, (cy + 19) * S, 19 * S, RGB(255, 255, 255));
    const std::vector<uint8_t> l = layer(col, cov, w, h, S);
    over(img, w, h, l.data(), w, h, 0, 0);
    uint8_t ic[56 * 56 * 4];
    render_icon(variant, what, ic);
    over(img, w, h, ic, 56, 56, cx - 28, cy - 28);
}

/* ---- pictures with several buttons (make_glyphs.py controls_overlay,
 * photo_overlay, toggle_overlay): the art shows the default buttons; a moved
 * one is erased and drawn again as the button that now does the job. */
enum { ST_BADGE, ST_KEYR, ST_GLYPH, ST_SMALL };
enum { ER_INTERP, ER_CLEAR };
struct Slot {
    int bit;                  /* game button; 100 + CELLPAD_KB_* for keyboard-only */
    int x0, y0, x1, y1;       /* what to erase (the icon and its shadow) */
    double cx, cy;            /* centre; for ST_KEYR the right edge and centre y */
    int style, size;          /* size: the glyph's, or the badge's height */
    int er;
    bool kbm_only;
};

/* The buttons in one picture, in its own pixels (make_glyphs.py places them). */
std::vector<Slot> slots_for(int set, int variant)
{
    std::vector<Slot> v;
    const bool kb = variant == V_KBM;
    if (set == SS_PHOTO) {
        const struct { int bit; double cx, cy; int x0, y0, x1, y1; } sh[] = {
            { 10, 269.5, 92, 244, 79, 295, 106 }, { 8, 325.5, 92, 300, 78, 351, 106 },
            { 11, 269.5, 122, 244, 108, 295, 136 }, { 9, 325.5, 122, 300, 108, 351, 136 } };
        for (auto& q : sh) v.push_back({ q.bit, q.x0, q.y0, q.x1, q.y1, q.cx, q.cy, ST_BADGE, kb ? 21 : 22, ER_CLEAR, false });
        v.push_back({ 7, 302, 141, 325, 169, 314, 155, ST_GLYPH, 32, ER_CLEAR, false });
        v.push_back({ 5, 325, 141, 348, 169, 336, 155, ST_GLYPH, 32, ER_CLEAR, false });
        /* the keyboard art's keycaps (ESC, SPACE) are wider than the shapes */
        v.push_back({ 12, 302, 233, 344, 262, 322.5, 247.5, ST_GLYPH, 52, ER_CLEAR, false });
        v.push_back({ 13, 302, 284, 345, 314, 323.5, 299, ST_GLYPH, 52, ER_CLEAR, false });
        v.push_back({ 14, 302, 316, 346, 345, 324, 330.5, ST_GLYPH, 52, ER_CLEAR, false });
        return v;
    }
    if (set == SS_TOGGLE) {
        v.push_back({ 15, kb ? 309 : 315, 38, kb ? 343 : 337, 61, 326, 49.5, ST_SMALL, 19, ER_INTERP, false });
        return v;
    }
    const int dy = set == SS_LOAD ? 0 : 49, l3y = set == SS_TILT ? 323 : 339;
    const bool arrows = set != SS_TILT;
    const struct { int bit; double cx, cy; int x0, y0, x1, y1; } sh[] = {
        { 8, 390, 164, 357, 150, 415, 178 }, { 10, 387, 195, 358, 181, 418, 209 },
        { 9, 897, 164, 867, 150, 925, 178 }, { 11, 897, 196, 867, 182, 925, 210 } };
    for (auto& q : sh) v.push_back({ q.bit, q.x0, q.y0 + dy, q.x1, q.y1 + dy, q.cx, q.cy + dy, ST_BADGE, kb ? 18 : 20, ER_INTERP, false });
    /* L3 is shown twice (Toggle Player Names: L3, L3) in one erase box */
    v.push_back({ 1, 319, l3y - 15 + dy, 391, l3y + 19 + dy, 343, (double)l3y + dy, ST_BADGE, kb ? 18 : 27, ER_INTERP, false });
    v.push_back({ 1, 0, 0, 0, 0, 377, (double)l3y + dy, ST_BADGE, kb ? 18 : 27, ER_INTERP, false });
    v.push_back({ 2, 876, 462 + dy, 907, 493 + dy, 891, 477.0 + dy, ST_BADGE, kb ? 18 : 27, ER_INTERP, false });
    v.push_back({ 3, 526, 473 + dy, 564, 505 + dy, 563, 489.0 + dy, ST_KEYR, kb ? 17 : 22, ER_INTERP, false });
    v.push_back({ 0, 526, 506 + dy, 564, 537 + dy, 563, 521.0 + dy, ST_KEYR, kb ? 17 : 22, ER_INTERP, false });
    const int fy[4][2] = { { 12, 261 }, { 13, 292 }, { 14, 323 }, { 15, 355 } };
    for (auto& f : fy)
        v.push_back({ f[0], 895, f[1] - 15 + dy, 928, f[1] + 15 + dy, kb ? 927.0 : 911.0, (double)f[1] + dy,
                      kb ? ST_KEYR : ST_GLYPH, kb ? 18 : 40, ER_INTERP, false });
    if (arrows) {          /* the keyboard art's A D for steering and rotating */
        for (int cy : { 244, 275 }) {
            v.push_back({ 100 + CELLPAD_KB_STEER_L, 346, cy - 12 + dy, 368, cy + 12 + dy, 358, (double)cy + dy, ST_BADGE, 17, ER_INTERP, true });
            v.push_back({ 100 + CELLPAD_KB_STEER_R, 368, cy - 12 + dy, 389, cy + 12 + dy, 379, (double)cy + dy, ST_BADGE, 17, ER_INTERP, true });
        }
    }
    return v;
}

/* Hide part of the image: each row blends the pixels just outside it, as
 * make_glyphs.py erase(), or clears it. */
void erase_box(uint8_t* img, int w, int h, int x0, int y0, int x1, int y1, int mode)
{
    x0 -= 2; y0 -= 2; x1 += 2; y1 += 2;
    if (x0 < 2 || y0 < 0 || x1 > w - 2 || y1 > h || x1 <= x0) return;
    for (int y = y0; y < y1; y++) {
        uint8_t* row = img + (size_t)y * w * 4;
        if (mode == ER_CLEAR) { memset(row + (size_t)x0 * 4, 0, (size_t)(x1 - x0) * 4); continue; }
        float a[4], b[4];
        for (int c = 0; c < 4; c++) {
            a[c] = (row[(x0 - 1) * 4 + c] + row[(x0 - 2) * 4 + c]) / 2.f;
            b[c] = (row[x1 * 4 + c] + row[(x1 + 1) * 4 + c]) / 2.f;
        }
        for (int x = x0; x < x1; x++) {
            const float t = (x - x0 + 0.5f) / (x1 - x0);
            for (int c = 0; c < 4; c++) row[x * 4 + c] = (uint8_t)lround(a[c] + (b[c] - a[c]) * t);
        }
    }
}

/* What a moved button is called in a badge. The generic art keeps the game's
 * PlayStation badges, so it names buttons the PlayStation way. */
std::string slot_label(int variant, int what)
{
    if (variant == V_KBM) return key_label(what);
    if (variant == V_PS || variant == V_GENERIC) {
        static const char* const ps[16] = { "SELECT", "L3", "R3", "START", "UP", "RIGHT", "DOWN", "LEFT",
                                            "L2", "R2", "L1", "R1", "", "", "", "" };
        return ps[what & 15];
    }
    return pad_label(what, variant);
}

/* The white badge with a black rim and black text (Art.badge / Art.key). */
void white_badge(uint8_t* img, int w, int h, double cx, double cy, double bh, double minw, double fs,
                 double pad, double r, bool italic, const std::string& label, double maxw, bool right)
{
    const int S = 4;
    const std::wstring ws = kb_wide(label.c_str());
    double tw;
    { Canvas m(8, 8); HFONT f = font(fs * S, italic); HGDIOBJ o = SelectObject(m.dc, f); SIZE sz{};
      GetTextExtentPoint32W(m.dc, ws.c_str(), (int)ws.size(), &sz); SelectObject(m.dc, o); DeleteObject(f);
      tw = sz.cx / (double)S; }
    const double bw = std::min(maxw, std::max(minw, tw + pad));
    if (right) cx -= bw / 2;
    const int ox = (int)floor(cx - bw / 2) - 4, oy = (int)floor(cy - bh / 2) - 4;
    const int lw = (int)ceil(bw) + 10, lh = (int)ceil(bh) + 10;
    Canvas col(lw * S, lh * S), cov(lw * S, lh * S);
    if (!col.px || !cov.px) return;
    const double l = (cx - bw / 2 - ox) * S, t = (cy - bh / 2 - oy) * S, rr = l + bw * S, b = t + bh * S;
    fill_rrect(cov.dc, l + 2 * S, t + 2 * S, rr + 2 * S, b + 2 * S, r * S, RGB(110, 110, 110));
    fill_rrect(cov.dc, l, t, rr, b, r * S, RGB(255, 255, 255));
    fill_rrect(col.dc, l, t, rr, b, r * S, RGB(255, 255, 255), RGB(0, 0, 0), 2 * S);
    text_fit(col.dc, label.c_str(), (l + rr) / 2, (t + b) / 2, fs * S, (bw - 6) * S, RGB(0, 0, 0), italic);
    const std::vector<uint8_t> ly = layer(col, cov, lw, lh, S);
    over(img, w, h, ly.data(), lw, lh, ox, oy);
}

void draw_slot(uint8_t* img, int w, int h, const Slot& s, int variant, int what)
{
    const bool kb = variant == V_KBM;
    const bool face = !kb && (what & 15) >= 12 && what < 100;
    auto glyph = [&](int n) {
        std::vector<uint8_t> ic((size_t)n * n * 4);
        render_icon(variant, what, ic.data(), n, n / 56.0);
        over(img, w, h, ic.data(), n, n, (int)lround(s.cx - n / 2.0), (int)lround(s.cy - n / 2.0));
    };
    if (s.style == ST_GLYPH) { glyph(s.size); return; }
    /* a face button has no name to put in a PlayStation-style badge */
    if (face && (variant == V_PS || variant == V_GENERIC)) {
        Slot g = s; if (s.style == ST_KEYR) g.cx = s.cx - 16;
        const int n = s.size + 12;
        std::vector<uint8_t> ic((size_t)n * n * 4);
        render_icon(variant, what, ic.data(), n, n / 56.0);
        over(img, w, h, ic.data(), n, n, (int)lround(g.cx - n / 2.0), (int)lround(g.cy - n / 2.0));
        return;
    }
    const std::string lab = slot_label(variant, what);
    const int n = (int)kb_wide(lab.c_str()).size();
    if (s.style == ST_SMALL) {
        if (kb) white_badge(img, w, h, s.cx, s.cy, n > 1 ? 15 : 17, 17, n > 1 ? 7.5 : 11, n > 1 ? 7 : 6, 3, false, lab, 44, false);
        else white_badge(img, w, h, s.cx, s.cy, 19, 19, n > 1 ? 9 : 12, 6, 4, false, lab, 40, false);
        return;
    }
    if (s.style == ST_KEYR) {
        if (kb) white_badge(img, w, h, s.cx, s.cy, n > 1 ? s.size - 2 : s.size, s.size, n > 1 ? 7.5 : 11,
                            n > 1 ? 7 : 6, 3, false, lab, 60, true);
        else white_badge(img, w, h, s.cx, s.cy, 22, 28, n == 1 ? 17 : 10, 14, 6, false, lab, 60, true);
        return;
    }
    if (kb) white_badge(img, w, h, s.cx + (s.size == 18 && (s.bit == 1) ? 3 : 0), s.cy, n > 1 ? s.size - 2 : s.size,
                        s.size + 1, n > 1 ? 7.5 : 12, n > 1 ? 7 : 6, 3, false, lab, 44, false);
    else {
        const bool stick = s.size == 27;
        white_badge(img, w, h, s.cx, s.cy, s.size, stick ? 27 : (s.size == 22 ? 44 : 40), stick ? 11 : 13,
                    14, s.size / 2.0, true, lab, stick ? 34 : 56, false);
    }
}

/* ---- the keyboard picture (make_glyphs.py draw_pad): the keys some action
 * uses are lit (white, named), the rest grey. */
struct PicKey { const char* lab; int vk; double wu; };
const PicKey kPicRows[5][16] = {
    { {"ESC", VK_ESCAPE, 1}, {"1", '1', 1}, {"2", '2', 1}, {"3", '3', 1}, {"4", '4', 1}, {"5", '5', 1},
      {"6", '6', 1}, {"7", '7', 1}, {"8", '8', 1}, {"9", '9', 1}, {"0", '0', 1}, {"-", VK_OEM_MINUS, 1},
      {"=", VK_OEM_PLUS, 1}, {"BKSP", VK_BACK, 2} },
    { {"TAB", VK_TAB, 1.5}, {"Q", 'Q', 1}, {"W", 'W', 1}, {"E", 'E', 1}, {"R", 'R', 1}, {"T", 'T', 1},
      {"Y", 'Y', 1}, {"U", 'U', 1}, {"I", 'I', 1}, {"O", 'O', 1}, {"P", 'P', 1}, {"[", VK_OEM_4, 1},
      {"]", VK_OEM_6, 1}, {"\\", VK_OEM_5, 1.5} },
    { {"CAPS", VK_CAPITAL, 1.75}, {"A", 'A', 1}, {"S", 'S', 1}, {"D", 'D', 1}, {"F", 'F', 1}, {"G", 'G', 1},
      {"H", 'H', 1}, {"J", 'J', 1}, {"K", 'K', 1}, {"L", 'L', 1}, {";", VK_OEM_1, 1}, {"'", VK_OEM_7, 1},
      {"ENTER", VK_RETURN, 2.25} },
    { {"SHIFT", VK_SHIFT, 2.25}, {"Z", 'Z', 1}, {"X", 'X', 1}, {"C", 'C', 1}, {"V", 'V', 1}, {"B", 'B', 1},
      {"N", 'N', 1}, {"M", 'M', 1}, {",", VK_OEM_COMMA, 1}, {".", VK_OEM_PERIOD, 1}, {"/", VK_OEM_2, 1},
      {"RSHIFT", VK_RSHIFT, 2.75} },
    { {"CTRL", VK_CONTROL, 1.25}, {"WIN", VK_LWIN, 1.25}, {"ALT", VK_MENU, 1.25}, {"SPACE", VK_SPACE, 5.75},
      {"RALT", VK_RMENU, 1.25}, {"<", -1, 1}, {"^v", -1, 1}, {">", -1, 1}, {"RCTRL", VK_RCONTROL, 1.25} },
};

bool key_used(int vk, bool def)
{
    for (int a = 0; a < CELLPAD_KB_COUNT; a++)
        for (int j = 0; j < 2; j++)
            if ((def ? kKbActions[a].def[j] : cellPad_kb_bind[a][j]) == vk) return true;
    return false;
}

/* Redraw the keys whose lit state differs from the art's (the defaults').
 * rgba null: just say whether any does. */
bool kb_picture(uint8_t* img, int w, int h, int dy)
{
    const double ox = 448, oy = 222 + dy, u = 25.6, rp = 29, kh = 26;
    bool any = false;
    for (int ri = 0; ri < 5; ri++) {
        double x = ox; const double y = oy + ri * rp;
        for (const PicKey& k : kPicRows[ri]) {
            if (!k.lab) break;
            const double x0 = x + 1.5, x1 = x + k.wu * u - 1.5;
            x += k.wu * u;
            if (k.vk < 0) continue;                      /* the arrow keys stay */
            const bool lit = key_used(k.vk, false);
            if (lit == key_used(k.vk, true)) continue;
            any = true;
            if (!img) continue;
            const int S = 4, lx = (int)floor(x0) - 1, ly = (int)floor(y) - 1;
            const int lw = (int)ceil(x1 - x0) + 3, lh = (int)ceil(kh) + 3;
            Canvas col(lw * S, lh * S), cov(lw * S, lh * S);
            if (!col.px || !cov.px) continue;
            /* black first, so the old key's corners go */
            fill_rrect(cov.dc, (x0 - lx - 0.5) * S, (y - ly - 0.5) * S, (x1 - lx + 0.5) * S, (y + kh - ly + 0.5) * S, 0, RGB(255, 255, 255));
            const COLORREF face = lit ? RGB(255, 255, 255) : RGB(72, 72, 72);
            fill_rrect(col.dc, (x0 - lx) * S, (y - ly) * S, (x1 - lx) * S, (y + kh - ly) * S, 4 * S, face);
            if (lit) {
                std::string lab = k.lab;
                if (lab.size() == 1) lab = key_label(k.vk);      /* the layout's name: Ø, Æ... */
                const double fs = kb_wide(lab.c_str()).size() == 1 ? 12 : 8.5;
                text_fit(col.dc, lab.c_str(), ((x0 + x1) / 2 - lx) * S, (y + kh / 2 - ly) * S, fs * S,
                         (x1 - x0 - 3) * S, RGB(0, 0, 0), false, (kh - 6) * S);
            }
            const std::vector<uint8_t> l = layer(col, cov, lw, lh, S);
            over(img, w, h, l.data(), lw, lh, lx, ly);
        }
    }
    return any;
}

/* Any slot of this picture moved?  rgba: redraw those. */
int edit_slots(int set, uint32_t w, uint32_t h, int variant, uint8_t* rgba)
{
    const std::vector<Slot> v = slots_for(set, variant);
    bool any = false;
    std::vector<int> whats(v.size(), -1);
    for (size_t i = 0; i < v.size(); i++) {
        const Slot& s = v[i];
        if (s.kbm_only && variant != V_KBM) continue;
        int what;
        bool mv;
        if (s.bit >= 100) {
            if (variant != V_KBM) continue;
            const int a = s.bit - 100;
            what = cellPad_kb_bind[a][0]; mv = what != kKbActions[a].def[0];
        } else mv = moved(s.bit, variant, &what);
        if (mv) { whats[i] = what; any = true; }
    }
    const bool pic = variant == V_KBM && set <= SS_TILT;
    const int pdy = set == SS_LOAD ? 0 : 49;
    if (pic && kb_picture(nullptr, (int)w, (int)h, pdy)) any = true;
    if (!any) return 0;
    if (!rgba) return 1;
    if (pic) kb_picture(rgba, (int)w, (int)h, pdy);
    for (size_t i = 0; i < v.size(); i++)
        if (whats[i] >= 0 && v[i].x1 > v[i].x0)
            erase_box(rgba, (int)w, (int)h, v[i].x0, v[i].y0, v[i].x1, v[i].y1, v[i].er);
    for (size_t i = 0; i < v.size(); i++)
        if (whats[i] >= 0) draw_slot(rgba, (int)w, (int)h, v[i], variant, whats[i]);
    return 1;
}

const Tex* find(uint32_t hash, uint32_t w, uint32_t h)
{
    for (const Tex& t : kTex) if (t.hash == hash && t.w == w && t.h == h) return &t;
    return nullptr;
}

int edit(uint32_t hash, uint32_t w, uint32_t h, int variant, uint8_t* rgba)
{
    if (variant == -1) {   /* the backend asks whether it is one of ours */
        if (hash) return find(hash, w, h) != nullptr;
        for (const Tex& t : kTex) if (t.w == w && t.h == h) return 1;
        return 0;
    }
    const Tex* t = find(hash, w, h);
    if (!t || variant < V_KBM || variant > V_GENERIC) return 0;
    if (t->type == T_SLOTS) return edit_slots(t->bit, w, h, variant, rgba);
    int what;
    const bool mv = moved(t->bit, variant, &what);
    /* the footer and the pill never had .rpl art: drawn for every device whose
     * art is not the PlayStation one, bound or not (generic keeps PS names) */
    if (t->type == T_FOOT ? (variant == V_PS && !mv)
        : t->type == T_PILL ? ((variant == V_PS || variant == V_GENERIC) && !mv) : !mv) return 0;
    if (!rgba) return 1;
    switch (t->type) {
    case T_ICON: render_icon(variant, what, rgba); break;
    case T_FOOT: render_icon(variant, what, rgba, (int)w, w >= 40 ? 0.92 : 0.8); break;
    case T_SKIP: skip_bar(rgba, (int)w, (int)h, variant, what); break;
    case T_PILL: pill(rgba, (int)w, (int)h, slot_label(variant, what)); break;
    case T_RESET: case T_MAIL: {
        const std::string lab = variant == V_KBM ? key_label(what) : pad_label(what, variant);
        if (t->type == T_RESET) badge(rgba, (int)w, (int)h, hash == 0x69B3222Fu ? 151 : 149, 45.5, 68, 34, 6.5, 7, 2.6, lab);
        else badge(rgba, (int)w, (int)h, 72, 57, 56, 22, 0, 4, 2.2, lab);
        break;
    }
    }
    return 1;
}

/* Changes whenever a binding the prompts show changes. */
uint32_t gen()
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < CELLPAD_PB_COUNT; i++) { h ^= (uint32_t)cellPad_pad_bind[i]; h *= 16777619u; }
    for (int a = 0; a < CELLPAD_KB_COUNT; a++) for (int j = 0; j < 2; j++) { h ^= (uint32_t)cellPad_kb_bind[a][j]; h *= 16777619u; }
    /* and the keyboard layout, which names keys like Ø (kb_display) */
    const HWND fg = GetForegroundWindow();
    h ^= (uint32_t)(uintptr_t)GetKeyboardLayout(fg ? GetWindowThreadProcessId(fg, nullptr) : 0); h *= 16777619u;
    return h;
}

struct Reg { Reg() { rsx_host_repl_edit = edit; rsx_host_repl_gen = gen; } } s_reg;

} // namespace
