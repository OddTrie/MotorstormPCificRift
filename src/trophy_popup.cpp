/* Trophy unlock pop-up: a notice in the top-left corner of the game for each
 * trophy earned, with its icon, grade and name. The trophy set comes from the
 * player's own disc (ps3recomp/libs/network/sceNpTrophy.c reads TROPHY.TRP);
 * nothing of the game ships with the port.
 *
 * The notice is a host layer (rsx_host_layers_extra in rsx_d3d12_backend.c, the
 * slot beside the mod loader's), so it shows in windowed and fullscreen alike
 * and under Proton. MS_TROPHY_POPUP=0 turns it off.
 *
 * trophy_icon_dib() is shared with the trophy list (settings_menu.cpp). */
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#include "ui_font.h"
#include <wincodec.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include "update_check.h"

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

extern "C" {
typedef struct rsx_host_layer { int x, y, dw, dh; int w, h; const unsigned char* bgra; unsigned gen; } rsx_host_layer;
extern int  (*volatile rsx_host_layers_extra)(unsigned bw, unsigned bh, rsx_host_layer* out, int max);
extern void (*volatile rsx_host_layers_extra_release)(void);
/* sceNpTrophy.c */
extern void (*volatile sceNpTrophy_host_unlocked)(int id);
extern int  (*volatile sceNpTrophy_host_blocked)(void);
extern void (*volatile sceNpTrophy_host_refused)(int id);
int ms_mods_any_on(void);
extern volatile int cellPad_host_hold;     /* cellPad.c: a split-screen race waits for a controller */
int sceNpTrophy_host_count(void);
int sceNpTrophy_host_info(int id, const char** name, const char** detail, int* grade,
                          int* hidden, int* unlocked, unsigned long long* when);
const unsigned char* sceNpTrophy_host_icon(int id, unsigned* size);
}

#define TLOG(...) do { fprintf(stderr, "[trophy] " __VA_ARGS__); fputc('\n', stderr); } while (0)

/* ---- icons: the disc's PNGs, decoded with WIC ---- */

/* The trophy's icon (id -1: the game's) scaled to w x h, premultiplied BGRA,
 * top row first; empty when there is none. A picture of another shape (the game's icon is
 * wide) keeps its shape, centred with clear edges. */
extern "C" int trophy_icon_bgra(int id, int w, int h, uint32_t* out)
{
    unsigned size = 0;
    const unsigned char* png = sceNpTrophy_host_icon(id, &size);
    if (!png || !size || w <= 0 || h <= 0) return 0;
    static std::once_flag once;
    std::call_once(once, [] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); });
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return 0;
    int ok = 0;
    UINT sw = 0, sh = 0; int fw = w, fh = h;
    IWICStream* st = nullptr; IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr;
    IWICBitmapScaler* sc = nullptr; IWICFormatConverter* cv = nullptr;
    if (SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)png, size)) &&
        SUCCEEDED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&sw, &sh)) && sw && sh &&
        ((uint64_t)sw * h > (uint64_t)sh * w ? fh = std::max(1, (int)((uint64_t)sh * w / sw))
                                             : fw = std::max(1, (int)((uint64_t)sw * h / sh))) &&
        SUCCEEDED(f->CreateBitmapScaler(&sc)) &&
        SUCCEEDED(sc->Initialize(fr, (UINT)fw, (UINT)fh, WICBitmapInterpolationModeFant)) &&
        SUCCEEDED(f->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(sc, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
        (memset(out, 0, (size_t)w * h * 4),
         SUCCEEDED(cv->CopyPixels(nullptr, (UINT)w * 4, (UINT)w * (h - (h - fh) / 2) * 4 - (UINT)((w - fw) / 2) * 4,
                                  (BYTE*)(out + (size_t)((h - fh) / 2) * w + (w - fw) / 2)))))
        ok = 1;
    if (cv) cv->Release(); if (sc) sc->Release(); if (fr) fr->Release(); if (dec) dec->Release(); if (st) st->Release();
    f->Release();
    return ok;
}

/* Grade names and colours (SCE_NP_TROPHY_GRADE_*: 1 platinum .. 4 bronze). */
extern "C" const char* trophy_grade_name(int g)
{
    return g == 1 ? "Platinum" : g == 2 ? "Gold" : g == 3 ? "Silver" : "Bronze";
}
extern "C" unsigned trophy_grade_rgb(int g)   /* 0xRRGGBB */
{
    return g == 1 ? 0xB8D4E8 : g == 2 ? 0xF2C14E : g == 3 ? 0xC9CED6 : 0xC9814A;
}

/* ---- the notice ---- */

static std::mutex g_lock;
static std::deque<int> g_queue;            /* trophies waiting to be shown */
static int g_cur = -1;                     /* shown now */
static ULONGLONG g_until = 0;              /* when it goes */
static std::vector<uint32_t> g_px;         /* its pixels */
static int g_w = 0, g_h = 0, g_scale_h = 0;
static unsigned g_gen = 0;
static const ULONGLONG kShowMs = 5000, kShowUpdateMs = 9000;
static const int kUpdate = 0x20000;        /* in g_queue: "a new version is out", not a trophy */
static const int kPad = 0x40000;           /* | 1: a player's controller is gone, | 2: back, press a button */
static std::string g_update;               /* that version, "" = none known */
static bool g_menu_seen, g_update_told;

static void on_unlock(int id)
{
    std::lock_guard<std::mutex> lk(g_lock);
    g_queue.push_back(id);
    const char* name = nullptr; int grade = 0;
    sceNpTrophy_host_info(id, &name, nullptr, &grade, nullptr, nullptr, nullptr);
    TLOG("earned #%d (%s) %s", id, trophy_grade_name(grade), name ? name : "");
}

/* A trophy the game earned while mods are on: not recorded (sceNpTrophy.c); one
 * notice per trophy, so the player knows why. */
static const int kRefused = 0x10000;
static void on_refused(int id)
{
    static std::vector<bool> said;
    std::lock_guard<std::mutex> lk(g_lock);
    if (id < 0 || id >= 4096) return;
    if ((int)said.size() <= id) said.resize(id + 1);
    if (said[id]) return;
    said[id] = true;
    g_queue.push_back(id | kRefused);
    TLOG("not earned #%d: mods are on", id);
}

/* A newer release: told once per start, at the main menu. Players who start the game without
 * the launcher (Steam Deck, a shortcut) have no other way to hear of it. */
static void update_tell_locked()
{
    if (!g_menu_seen || g_update_told || g_update.empty()) return;
    g_update_told = true;
    g_queue.push_back(kUpdate);
}
extern "C" void update_notice_menu(void)   /* settings_menu.cpp: the main menu is up */
{
    std::lock_guard<std::mutex> lk(g_lock);
    g_menu_seen = true;
    update_tell_locked();
}
static void update_check_start()
{
    char on[8] = "1", ini[MAX_PATH];
    if (GetFullPathNameA("launcher.ini", sizeof ini, ini, nullptr)) GetPrivateProfileStringA("launcher", "update_check", "1", on, sizeof on, ini);
    const char* e = getenv("MS_UPDATE_CHECK");         /* 0 from the launcher, which looks itself */
    const char* rl = getenv("RECOMPLAUNCHER");         /* it updates the game */
    if (on[0] == '0' || (e && *e == '0') || (rl && *rl == '1')) return;
    HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        const std::string v = update_newer(update_have(L"version.txt"));
        if (v.empty()) return 0;
        fprintf(stderr, "[update] version %s is out\n", v.c_str());
        std::lock_guard<std::mutex> lk(g_lock);
        g_update = v;
        update_tell_locked();
        return 0;
    }, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

/* Paints trophy `id` (| kRefused: not earned, mods on) for a backbuffer bh pixels tall. */
static void paint(int id, int bh)
{
    const int padn = id & kPad ? id & 3 : 0;
    const bool update = id == kUpdate || padn, refused = !update && (id & kRefused) != 0;
    id = update ? -1 : id & (kRefused - 1);          /* -1: the game's own icon */
    const float s = std::max(0.5f, bh / 720.0f);
    const int h = (int)(76 * s), pad = (int)(10 * s), icon = h - 2 * pad;
    int w = (int)(360 * s);
    const char* name = nullptr; int grade = 4;
    char uline[64];
    if (padn) name = padn == 1 ? "Turn it back on to continue" : "Press a button on it to continue";
    else if (update) { snprintf(uline, sizeof uline, "Version %s is out", g_update.c_str()); name = uline; }
    else sceNpTrophy_host_info(id, &name, nullptr, &grade, nullptr, nullptr, nullptr);

    if (update) {                                    /* our own lines are one row: the box is as wide as they are */
        HDC md = CreateCompatibleDC(nullptr);
        HFONT mf = CreateFontA(-(int)(19 * s), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name());
        HGDIOBJ mo = SelectObject(md, mf); SIZE z{};
        GetTextExtentPoint32A(md, name, (int)strlen(name), &z);
        SelectObject(md, mo); DeleteObject(mf); DeleteDC(md);
        w = std::max(w, (int)z.cx + icon + 3 * pad + (int)(12 * s));
    }

    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bmp) { if (dc) DeleteDC(dc); g_w = g_h = 0; return; }
    HGDIOBJ old = SelectObject(dc, bmp);
    uint32_t* px = (uint32_t*)bits;

    /* panel: dark, rounded, with a grade-coloured edge on the left */
    const unsigned gc = update ? 0xFFA83C : refused ? 0x8A8F98 : trophy_grade_rgb(grade);
    const COLORREF edge = RGB(gc >> 16 & 255, gc >> 8 & 255, gc & 255);
    memset(px, 0, (size_t)w * h * 4);
    HBRUSH panel = CreateSolidBrush(RGB(22, 24, 28));
    HPEN pen = CreatePen(PS_SOLID, std::max(1, (int)s), RGB(70, 74, 82));
    SelectObject(dc, panel); SelectObject(dc, pen);
    RoundRect(dc, 0, 0, w, h, (int)(14 * s), (int)(14 * s));
    HBRUSH eb = CreateSolidBrush(edge);
    RECT er = { (int)(2 * s), (int)(8 * s), (int)(6 * s), h - (int)(8 * s) };
    FillRect(dc, &er, eb);

    /* icon */
    const int ix = pad + (int)(6 * s), iy = pad;
    std::vector<uint32_t> ic((size_t)icon * icon);
    const bool have_icon = trophy_icon_bgra(id, icon, icon, ic.data()) != 0;

    /* text */
    SetBkMode(dc, TRANSPARENT);
    const int tx = ix + icon + pad;
    HFONT f_small = CreateFontA(-(int)(15 * s), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name());
    HFONT f_big = CreateFontA(-(int)(19 * s), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name());
    SelectObject(dc, f_small);
    SetTextColor(dc, edge);
    char line1[64];
    if (padn) snprintf(line1, sizeof line1, padn == 1 ? "Controller disconnected" : "Controller connected");
    else if (update) snprintf(line1, sizeof line1, "Update available on GitHub");
    else if (refused) snprintf(line1, sizeof line1, "Not earned: mods are on");
    else snprintf(line1, sizeof line1, "%s trophy earned", trophy_grade_name(grade));
    RECT r1 = { tx, pad, w - pad, pad + (int)(22 * s) };
    DrawTextA(dc, line1, -1, &r1, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, f_big);
    SetTextColor(dc, refused ? RGB(170, 170, 170) : RGB(240, 240, 240));
    wchar_t wname[160] = L"";
    MultiByteToWideChar(CP_UTF8, 0, name ? name : "", -1, wname, 160);
    RECT r2 = { tx, pad + (int)(22 * s), w - pad, h - pad };
    DrawTextW(dc, wname, -1, &r2, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX | DT_EDITCONTROL);
    GdiFlush();

    /* GDI leaves alpha 0: the panel is opaque inside its rounded shape. The
     * corners stay clear (still all-zero), the icon goes on top as drawn. */
    for (int i = 0; i < w * h; i++) if (px[i]) px[i] |= 0xFF000000u;
    {   /* fill the panel's inside (GDI drew it with alpha 0, colour may be 0 only at the corners) */
        HRGN rg = CreateRoundRectRgn(0, 0, w + 1, h + 1, (int)(14 * s), (int)(14 * s));
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++)
            if (PtInRegion(rg, x, y)) px[(size_t)y * w + x] |= 0xFF000000u;
        DeleteObject(rg);
    }
    if (have_icon)
        for (int y = 0; y < icon; y++) for (int x = 0; x < icon; x++) {
            uint32_t c = ic[(size_t)y * icon + x];
            const uint32_t a = c >> 24;
            if (refused) {                     /* grey */
                const uint32_t l = ((c >> 16 & 255) * 3 + (c >> 8 & 255) * 6 + (c & 255)) / 10 * 2 / 3;
                c = a << 24 | l << 16 | l << 8 | l;
            }
            uint32_t& d = px[(size_t)(iy + y) * w + ix + x];
            if (a == 255) { d = c; continue; }
            const uint32_t ia = 255 - a;   /* premultiplied over */
            uint32_t o = 0;
            for (int k = 0; k < 32; k += 8) o |= std::min(255u, (c >> k & 255) + ((d >> k & 255) * ia + 127) / 255) << k;
            d = o;
        }

    SelectObject(dc, old);
    DeleteObject(f_small); DeleteObject(f_big); DeleteObject(eb); DeleteObject(panel); DeleteObject(pen);
    g_px.assign(px, px + (size_t)w * h);
    DeleteObject(bmp); DeleteDC(dc);
    g_w = w; g_h = h; g_scale_h = bh; g_gen++;
}

static int layers(unsigned bw, unsigned bh, rsx_host_layer* out, int max)
{
    int n = 0;
    g_lock.lock();                         /* given back in release() */
    const ULONGLONG now = GetTickCount64();
    const int hold = cellPad_host_hold, padid = !hold ? -1 : kPad | (hold == 1 ? 1 : 2);
    if (g_cur >= 0 && (g_cur & kPad) && g_cur != padid) g_cur = -1;
    if (padid >= 0 && g_cur != padid) {
        if (g_cur >= 0) g_queue.push_front(g_cur);     /* shown again afterwards */
        g_cur = padid; g_until = ~0ull;
        paint(g_cur, (int)bh);
    }
    if (g_cur >= 0 && now >= g_until) g_cur = -1;
    if (g_cur < 0 && !g_queue.empty()) {
        g_cur = g_queue.front(); g_queue.pop_front();
        g_until = now + (g_cur == kUpdate ? kShowUpdateMs : kShowMs);
        paint(g_cur, (int)bh);
        TLOG("notice #%d up, %dx%d on %ux%u", g_cur, g_w, g_h, bw, bh);
    } else if (g_cur >= 0 && g_scale_h != (int)bh) {
        paint(g_cur, (int)bh);
    }
    if (n < 0) n = 0;
    if (g_cur >= 0 && g_w > 0 && n < max) {
        rsx_host_layer& o = out[n++];
        const int margin = (int)(24 * std::max(0.5f, bh / 720.0f));
        /* top left: the race timer is top right */
        o.x = margin; o.y = margin;
        if (g_cur & kPad) { o.x = ((int)bw - g_w) / 2; o.y = (int)(bh * 0.8f); }   /* below the pause menu */
        o.w = g_w; o.h = g_h; o.dw = g_w; o.dh = g_h;
        o.bgra = (const unsigned char*)g_px.data(); o.gen = g_gen;
    }
    return n;
}

static void release()
{
    g_lock.unlock();
}

extern "C" void trophy_progress_start(void);   /* trophy_progress.cpp */
extern "C" void trophy_popup_init(void)
{
    const char* e = getenv("MS_TROPHY_POPUP");
    if (e && e[0] == '0') { TLOG("pop-up off (MS_TROPHY_POPUP=0)"); return; }
    rsx_host_layers_extra_release = release;
    rsx_host_layers_extra = layers;
    sceNpTrophy_host_unlocked = on_unlock;
    sceNpTrophy_host_refused = on_refused;
    sceNpTrophy_host_blocked = ms_mods_any_on;   /* mod_loader.cpp: also keeps the game offline */
    trophy_progress_start();
    update_check_start();
    /* MS_TROPHY_TEST=<id>: show that trophy's notice once the set is read (testing;
     * the "not earned" one when mods are on). */
    const char* t = getenv("MS_TROPHY_TEST");
    if (t && *t) {
        static int id; id = atoi(t);
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            for (int i = 0; i < 600 && sceNpTrophy_host_count() <= 0; i++) Sleep(500);
            Sleep(15000);
            if (ms_mods_any_on()) on_refused(id); else on_unlock(id);
            return 0;
        }, nullptr, 0, nullptr);
    }
}
#else
extern "C" void trophy_popup_init(void) {}
#endif
