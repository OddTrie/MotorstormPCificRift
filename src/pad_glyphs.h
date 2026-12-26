/* Button glyphs for the overlays (mod menu, PCific settings page): keyboard
 * keycaps, a d-pad and face buttons drawn for the device in use (Xbox letters,
 * PlayStation shapes, Nintendo letters, plain white on other pads).
 * cellPad_host_glyph_kind() says which device was used last. */
#pragma once
#include <windows.h>
#include "ui_font.h"
#include <string.h>
#include <algorithm>
#include <string>

extern "C" int cellPad_host_glyph_kind(void);

enum { GK_KBM = 0, GK_XBOX = 1, GK_PS = 2, GK_SWITCH = 3, GK_GENERIC = 4 };
enum { PG_KEY, PG_DPAD_UD, PG_DPAD_LR, PG_SOUTH, PG_EAST, PG_WEST, PG_NORTH };

/* The device kind, with "nothing known yet" read as kbm. */
inline int pad_glyph_kind()
{
    const int k = cellPad_host_glyph_kind();
    return k < 0 || k > GK_GENERIC ? GK_KBM : k;
}

/* Draws glyph g (PG_KEY: a keycap reading cap) with its left edge at x,
 * centred on yc, H pixels tall; returns its width. Painted at 4x and scaled
 * down with HALFTONE, which smooths the edges. */
inline int pad_glyph_draw(HDC dc, int x, int yc, int H, int g, int kind, COLORREF bg, const char* cap = nullptr)
{
    const int Q = 4;
    auto mk = [](int px, int weight) {
        return CreateFontA(-std::max(6, px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name()); };
    const int cap_px = H * 11 / 18, let_px = H * 12 / 18;
    int W = H;
    std::wstring wcap;                           /* cap is UTF-8 (Ø, Ä...) */
    if (g == PG_KEY) {
        if (!cap) cap = "?";
        const int wn = MultiByteToWideChar(CP_UTF8, 0, cap, -1, nullptr, 0);
        if (wn > 1) { wcap.resize((size_t)wn - 1); MultiByteToWideChar(CP_UTF8, 0, cap, -1, &wcap[0], wn); }
        HFONT f1 = mk(cap_px, FW_SEMIBOLD);
        SIZE sz; HGDIOBJ o = SelectObject(dc, f1);
        GetTextExtentPoint32W(dc, wcap.c_str(), (int)wcap.size(), &sz); SelectObject(dc, o); DeleteObject(f1);
        W = std::max(H, (int)sz.cx + H * 10 / 18);
    }
    HDC md = CreateCompatibleDC(dc);
    HBITMAP bm = CreateCompatibleBitmap(dc, W * Q, H * Q);
    HGDIOBJ ob = SelectObject(md, bm);
    RECT all = { 0, 0, W * Q, H * Q };
    HBRUSH bgb = CreateSolidBrush(bg); FillRect(md, &all, bgb); DeleteObject(bgb);
    SetBkMode(md, TRANSPARENT);
    HFONT capf = mk(cap_px * Q, FW_SEMIBOLD), letf = mk(let_px * Q, FW_BOLD);
    HGDIOBJ of = SelectObject(md, capf);
    auto pen = [&](COLORREF c, int w) { LOGBRUSH lb = { BS_SOLID, c, 0 };
        return ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, w, &lb, 0, NULL); };
    auto letter = [&](const char* t, COLORREF c) {
        SelectObject(md, letf); SetTextColor(md, c);
        DrawTextA(md, t, -1, &all, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX); };
    const int S = H * Q;
    if (g == PG_KEY) {                           /* keyboard key */
        HPEN p = pen(RGB(150, 156, 172), std::max(2, S * 5 / 72)); HBRUSH b = CreateSolidBrush(RGB(44, 48, 62));
        HGDIOBJ op = SelectObject(md, p), obr = SelectObject(md, b);
        RoundRect(md, 3, 3, W * Q - 3, S - 3, S / 3, S / 3);
        SelectObject(md, op); SelectObject(md, obr); DeleteObject(p); DeleteObject(b);
        SelectObject(md, capf); SetTextColor(md, RGB(236, 238, 244));
        RECT tr = all; tr.bottom -= Q;           /* a hair above centre looks centred */
        DrawTextW(md, wcap.c_str(), -1, &tr, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    } else if (g == PG_DPAD_UD || g == PG_DPAD_LR) {   /* d-pad, the two used arms lit */
        const int t = S * 30 / 100, m = S * 8 / 100;
        RECT hb = { m, (S - t) / 2, S - m, (S + t) / 2 }, vb = { (S - t) / 2, m, (S + t) / 2, S - m };
        HBRUSH dim = CreateSolidBrush(RGB(92, 98, 114)), lit = CreateSolidBrush(RGB(230, 232, 238));
        if (g == PG_DPAD_UD) { FillRect(md, &hb, dim); FillRect(md, &vb, lit); }
        else                 { FillRect(md, &vb, dim); FillRect(md, &hb, lit); }
        DeleteObject(dim); DeleteObject(lit);
    } else {                                     /* face button */
        HBRUSH b = CreateSolidBrush(RGB(40, 44, 58)); HGDIOBJ obr = SelectObject(md, b), op = SelectObject(md, GetStockObject(NULL_PEN));
        Ellipse(md, 0, 0, S, S);
        SelectObject(md, obr); SelectObject(md, op); DeleteObject(b);
        if (kind == GK_XBOX)
            letter(g == PG_SOUTH ? "A" : g == PG_EAST ? "B" : g == PG_WEST ? "X" : "Y",
                   g == PG_SOUTH ? RGB(110, 200, 80) : g == PG_EAST ? RGB(238, 84, 72)
                   : g == PG_WEST ? RGB(80, 150, 240) : RGB(240, 200, 60));
        else if (kind == GK_SWITCH)              /* Nintendo: B bottom, A right, Y left, X top */
            letter(g == PG_SOUTH ? "B" : g == PG_EAST ? "A" : g == PG_WEST ? "Y" : "X", RGB(226, 228, 234));
        else {                                   /* PlayStation shapes; plain white on other pads */
            const bool ps = kind == GK_PS;
            const COLORREF c = !ps ? RGB(226, 228, 234)
                : g == PG_SOUTH ? RGB(130, 178, 246) : g == PG_EAST ? RGB(246, 98, 98)
                : g == PG_WEST ? RGB(236, 130, 200) : RGB(90, 210, 160);
            HPEN p = pen(c, S * 10 / 100); HGDIOBJ op2 = SelectObject(md, p), ob2 = SelectObject(md, GetStockObject(NULL_BRUSH));
            if (g == PG_SOUTH) {
                const int a = S * 31 / 100, z = S - a;
                MoveToEx(md, a, a, NULL); LineTo(md, z, z); MoveToEx(md, z, a, NULL); LineTo(md, a, z);
            } else if (g == PG_EAST) {
                const int a = S * 28 / 100;
                Ellipse(md, a, a, S - a, S - a);
            } else if (g == PG_WEST) {
                const int a = S * 30 / 100;
                Rectangle(md, a, a, S - a, S - a);
            } else {
                const POINT t[4] = { { S / 2, S * 26 / 100 }, { S * 74 / 100, S * 68 / 100 },
                                     { S * 26 / 100, S * 68 / 100 }, { S / 2, S * 26 / 100 } };
                Polyline(md, t, 4);
            }
            SelectObject(md, op2); SelectObject(md, ob2); DeleteObject(p);
        }
    }
    SelectObject(md, of); DeleteObject(capf); DeleteObject(letf);
    SetStretchBltMode(dc, HALFTONE); SetBrushOrgEx(dc, 0, 0, NULL);
    StretchBlt(dc, x, yc - H / 2, W, H, md, 0, 0, W * Q, H * Q, SRCCOPY);
    SelectObject(md, ob); DeleteObject(bm); DeleteDC(md);
    return W;
}
