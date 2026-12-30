/* MotorStorm PCific Rift launcher.
 *
 * One window: turn mods on and off and set their load order (mods/mods.toml),
 * run a mod's build script, turn cheats from patches.txt files on and off,
 * and pick the screen, frame rate and volume. Play saves everything and
 * starts tools/play60.ps1 with no console window.
 *
 * mods.toml is written in the same format the game writes (mod_loader.cpp,
 * save_config_locked), so the game and the launcher can both edit it. The
 * lists are locked while the game runs, because the game rewrites the file
 * when F10 changes something; it is read again when the game exits.
 * Display, FPS and volume are kept in launcher.ini next to play.bat. */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <uxtheme.h>
#include <commdlg.h>
#include <shlobj.h>
#include <cstdint>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../keybinds.h"
#include "../update_check.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "msimg32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using std::string;
using std::wstring;

/* ---------------------------------------------------------------- text */
static wstring W(const string& s)
{
    if (s.empty()) return L"";
    UINT cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) { cp = CP_ACP; n = MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0); }
    wstring w(n, 0);
    MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static string U(const wstring& w)
{
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static string trim(const string& s)
{
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == string::npos ? "" : s.substr(a, b - a + 1);
}
static string lower(string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
static string unquote(string s)
{
    s = trim(s);
    if (s.size() >= 2 && (s[0] == '"' || s[0] == '\'') && s.back() == s[0]) s = s.substr(1, s.size() - 2);
    return s;
}
static string strip_comment(const string& s)    /* '#' outside quotes */
{
    bool q = false;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '"') q = !q;
        else if (s[i] == '#' && !q) return s.substr(0, i);
    }
    return s;
}
static std::vector<string> read_lines(const wstring& path)
{
    std::vector<string> out;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return out;
    string all; char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) all.append(buf, n);
    fclose(f);
    if (all.size() >= 3 && (unsigned char)all[0] == 0xEF && (unsigned char)all[1] == 0xBB && (unsigned char)all[2] == 0xBF) all.erase(0, 3);
    size_t p = 0;
    while (p <= all.size()) {
        size_t e = all.find('\n', p);
        if (e == string::npos) { if (p < all.size()) out.push_back(all.substr(p)); break; }
        out.push_back(all.substr(p, e - p));
        p = e + 1;
    }
    for (auto& l : out) if (!l.empty() && l.back() == '\r') l.pop_back();
    return out;
}

/* ---------------------------------------------------------------- files */
static bool is_file(const wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static bool is_dir(const wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static ULONGLONG ft64(const FILETIME& t) { return ((ULONGLONG)t.dwHighDateTime << 32) | t.dwLowDateTime; }
static ULONGLONG mtime(const wstring& p)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    return GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d) ? ft64(d.ftLastWriteTime) : 0;
}
/* Every file below dir: relative lowercase paths with '/', and the newest write time. */
static void walk(const wstring& dir, const string& rel, std::vector<string>& out, ULONGLONG& newest)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        string r = rel.empty() ? lower(U(n)) : rel + "/" + lower(U(n));
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) walk(dir + L"\\" + n, r, out, newest);
        else { out.push_back(r); newest = std::max(newest, ft64(fd.ftLastWriteTime)); }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static int count_glob(const wstring& pattern)
{
    WIN32_FIND_DATAW fd; int n = 0;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n++; while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

/* ---------------------------------------------------------------- model */
struct Cheat { string name, desc; bool on = false; };
struct Mod {
    string id, title, version, author, desc;
    bool enabled = true;
    wstring dir, build_script;           /* build_script: build.py or remix.py, if any */
    std::vector<string> files;           /* under files/, lowercase, '/' separated */
    ULONGLONG built = 0;                 /* newest build output, 0 = none */
    int ntex = 0, ndll = 0;
    bool lua = false;
    std::vector<Cheat> cheats;
};

static wstring g_root, g_mods_dir;
static std::vector<Mod> g_mods;
static std::vector<std::pair<string, bool>> g_orphan_cheats;   /* in mods.toml, no mod has them */

static void load_patches(Mod& m)
{
    Cheat* cur = nullptr;
    for (auto raw : read_lines(m.dir + L"\\patches.txt")) {
        string s = trim(strip_comment(raw));
        if (s.empty()) continue;
        if (s[0] == '[' && s.back() == ']') {
            m.cheats.push_back(Cheat{trim(s.substr(1, s.size() - 2)), "", false});
            cur = &m.cheats.back();
            continue;
        }
        if (!cur) {                       /* lines before the first section: always-on group */
            m.cheats.push_back(Cheat{m.title.empty() ? m.id : m.title, "Always-on patches of this mod", true});
            cur = &m.cheats.back();
        }
        size_t eq = s.find('=');
        if (eq == string::npos) continue;
        string k = lower(trim(s.substr(0, eq))), v = unquote(s.substr(eq + 1));
        if (k == "default") cur->on = lower(v) == "on" || lower(v) == "true" || v == "1";
        else if (k == "desc" || k == "description") cur->desc = v;
    }
}

static void scan_mod(Mod& m)
{
    m.dir = g_mods_dir + L"\\" + W(m.id);
    m.title = m.version = m.author = m.desc = "";
    for (auto raw : read_lines(m.dir + L"\\mod.toml")) {
        string s = trim(strip_comment(raw)); size_t eq = s.find('=');
        if (eq == string::npos) continue;
        string k = lower(trim(s.substr(0, eq))), v = unquote(s.substr(eq + 1));
        if (k == "name") m.title = v; else if (k == "version") m.version = v;
        else if (k == "author") m.author = v; else if (k == "description") m.desc = v;
    }
    m.build_script.clear();
    for (const wchar_t* b : {L"build.py", L"remix.py"})
        if (is_file(m.dir + L"\\" + b)) { m.build_script = b; break; }
    m.files.clear(); m.built = 0;
    walk(m.dir + L"\\files", "", m.files, m.built);
    ULONGLONG e = mtime(m.dir + L"\\expect.lua");      /* build output that is not under files/ */
    m.built = std::max(m.built, e);
    m.ntex = count_glob(m.dir + L"\\textures\\*.rpl");
    m.ndll = count_glob(m.dir + L"\\*.dll");
    m.lua = is_file(m.dir + L"\\main.lua");
    m.cheats.clear();
    load_patches(m);
}

/* Same rules as the game: listed mods in order, then unlisted folders (on). */
static void load_config()
{
    std::vector<std::pair<string, bool>> order;
    std::map<string, bool> cheat_on;
    std::vector<std::pair<string, bool>> cheat_order;
    string sec;
    for (auto raw : read_lines(g_mods_dir + L"\\mods.toml")) {
        string s = trim(strip_comment(raw));
        if (s.empty()) continue;
        if (s[0] == '[') { sec = lower(trim(s.substr(1, s.find(']') - 1))); continue; }
        size_t eq = s.rfind('=');
        if (eq == string::npos) continue;
        string k = unquote(s.substr(0, eq)), v = lower(trim(s.substr(eq + 1)));
        bool on = v == "true" || v == "1" || v == "on";
        if (sec == "mods") order.push_back({k, on});
        else if (sec == "cheats") { cheat_on[lower(k)] = on; cheat_order.push_back({k, on}); }
    }
    std::vector<string> found;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_mods_dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (fd.cFileName[0] == L'.' || fd.cFileName[0] == L'_') continue;
            found.push_back(U(fd.cFileName));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(found.begin(), found.end(), [](const string& a, const string& b) { return lower(a) < lower(b); });
    g_mods.clear();
    for (auto& o : order) {
        auto it = std::find_if(found.begin(), found.end(), [&](const string& f) { return lower(f) == lower(o.first); });
        if (it == found.end()) continue;
        Mod m; m.id = *it; m.enabled = o.second; g_mods.push_back(m);
        found.erase(it);
    }
    /* new ones: on, but the bundled examples start off (as in mod_loader.cpp; the zip has no mods.toml) */
    for (auto& f : found) { Mod m; m.id = f; m.enabled = lower(f).rfind("example_", 0) != 0; g_mods.push_back(m); }
    std::set<string> known;
    for (auto& m : g_mods) {
        scan_mod(m);
        for (auto& c : m.cheats) {
            string key = lower(m.id + "/" + c.name);
            known.insert(key);
            auto it = cheat_on.find(key);
            if (it != cheat_on.end()) c.on = it->second;
        }
    }
    g_orphan_cheats.clear();
    for (auto& c : cheat_order) if (!known.count(lower(c.first))) g_orphan_cheats.push_back(c);
}

static bool save_config()
{
    if (!is_dir(g_mods_dir)) return false;
    FILE* f = _wfopen((g_mods_dir + L"\\mods.toml").c_str(), L"wb");
    if (!f) return false;
    fprintf(f, "# MotorStorm PCific Rift mods. Written by the game; edit freely while it is closed.\n"
               "# Mods load top to bottom: when two replace the same file, the lower one wins.\n"
               "# F10 in game toggles mods and cheats.\n\n[mods]\n");
    for (auto& m : g_mods) fprintf(f, "\"%s\" = %s\n", m.id.c_str(), m.enabled ? "true" : "false");
    fprintf(f, "\n[cheats]\n");
    for (auto& m : g_mods)
        for (auto& c : m.cheats) fprintf(f, "\"%s/%s\" = %s\n", m.id.c_str(), c.name.c_str(), c.on ? "true" : "false");
    for (auto& c : g_orphan_cheats) fprintf(f, "\"%s\" = %s\n", c.first.c_str(), c.second ? "true" : "false");
    fclose(f);
    return true;
}

/* For each enabled mod: which enabled mods it overrides and which override it. */
static void conflicts(std::vector<std::set<int>>& beats, std::vector<std::set<int>>& beaten)
{
    beats.assign(g_mods.size(), {}); beaten.assign(g_mods.size(), {});
    std::map<string, int> owner;
    for (int i = 0; i < (int)g_mods.size(); i++) {
        if (!g_mods[i].enabled) continue;
        for (auto& f : g_mods[i].files) {
            auto it = owner.find(f);
            if (it != owner.end() && it->second != i) { beats[i].insert(it->second); beaten[it->second].insert(i); }
            owner[f] = i;
        }
    }
}

static bool needs_build(const Mod& m)
{
    if (m.build_script.empty()) return false;
    return !m.built || mtime(m.dir + L"\\" + m.build_script) > m.built;
}

static wstring status_text(int i, const std::vector<std::set<int>>& beats, const std::vector<std::set<int>>& beaten)
{
    const Mod& m = g_mods[i];
    std::vector<wstring> p;
    if (!m.files.empty()) p.push_back(std::to_wstring(m.files.size()) + (m.files.size() == 1 ? L" file" : L" files"));
    if (m.ntex) p.push_back(std::to_wstring(m.ntex) + L" textures");
    if (m.lua) p.push_back(L"Lua");
    if (m.ndll) p.push_back(L"plugin");
    if (!m.cheats.empty()) p.push_back(std::to_wstring(m.cheats.size()) + (m.cheats.size() == 1 ? L" cheat" : L" cheats"));
    if (!m.build_script.empty()) {
        if (!m.built) p.push_back(L"NOT BUILT");
        else if (needs_build(m)) p.push_back(L"build script changed, rebuild");
        else {
            FILETIME ft, lt; SYSTEMTIME st; ULARGE_INTEGER u; u.QuadPart = m.built;
            ft.dwLowDateTime = u.LowPart; ft.dwHighDateTime = u.HighPart;
            FileTimeToLocalFileTime(&ft, &lt); FileTimeToSystemTime(&lt, &st);
            wchar_t b[64]; swprintf(b, 64, L"built %04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
            p.push_back(b);
        }
    }
    for (int j : beaten[i]) p.push_back(L"overridden by " + W(g_mods[j].id));
    for (int j : beats[i]) p.push_back(L"overrides " + W(g_mods[j].id));
    wstring s;
    for (auto& x : p) s += (s.empty() ? L"" : L" \x00B7 ") + x;
    return s.empty() ? L"(empty)" : s;
}

/* ---------------------------------------------------------------- settings */
static wstring ini() { return g_root + L"\\launcher.ini"; }
static wstring ini_get(const wchar_t* k, const wchar_t* def)
{
    wchar_t b[256]; GetPrivateProfileStringW(L"launcher", k, def, b, 256, ini().c_str()); return b;
}
static void ini_set(const wchar_t* k, const wstring& v) { WritePrivateProfileStringW(L"launcher", k, v.c_str(), ini().c_str()); }

/* ---------------------------------------------------------------- UI */
enum {
    ID_MODS = 100, ID_UP, ID_DOWN, ID_BUILD, ID_BUILD_ALL, ID_FOLDER, ID_DESC, ID_LOG,
    ID_CHEATS, ID_CHEAT_DESC, ID_MONITOR, ID_FPS, ID_VOLUME, ID_VOLUME_TXT, ID_PLAY, ID_STATUS, ID_DISCORD, ID_RES, ID_FXC, ID_LOGO, ID_FULLSCREEN, ID_VSYNC, ID_BUILD_GAME, ID_DISC, ID_LAST_LOG, ID_NAME, ID_WHEEL, ID_GFX, ID_LANG, ID_KEYS, ID_TAB0, ID_TAB1, ID_TAB2, ID_TAB3, ID_UPDATE, ID_UPDCHK,
    TIMER_WATCH = 1,
    WM_APP_LOG = WM_APP + 1, WM_APP_TASK_DONE, WM_APP_LAUNCH_DONE, WM_APP_GAME_BUILT, WM_APP_UPDATE, WM_APP_ASK_VS,
};
/* Resolution choices (launcher.ini res_scale; RSX_RES_SCALE takes halves). */
static const wchar_t* const kResVal[] = { L"1", L"1.5", L"2", L"2.5", L"3", L"4" };
static int res_index(const wstring& v)
{
    const double d = _wtof(v.c_str());
    int best = 0;
    for (int i = 1; i < (int)(sizeof kResVal / sizeof kResVal[0]); i++)
        if (std::abs(_wtof(kResVal[i]) - d) < std::abs(_wtof(kResVal[best]) - d)) best = i;
    return best;
}
static HWND g_wnd, g_mods_lv, g_cheats_lv, g_desc, g_cheat_desc, g_log, g_monitor, g_fps, g_volume, g_volume_txt, g_play, g_status, g_res, g_fxc, g_logo, g_fullscreen, g_vsync, g_build_game, g_disc, g_last_log, g_name, g_lang, g_update, g_updchk;
static HWND g_btn[5];
static void load_settings(); static void wheel_env();
static bool backup_save(const wchar_t* why);   /* saves.inc */
static void saves_refresh();
static void trophies_refresh();
enum { PAGE_GAME, PAGE_MODS, PAGE_SAVES, PAGE_TROPHIES, N_PAGES };   /* the launcher's tabs */
static int g_page_build = -1, g_page = PAGE_GAME;
static bool name_ok(const wstring& s);
static HFONT g_font, g_bold, g_big;
/* Pacific Rift look: volcanic night background, ash text, lava orange accents. */
static const COLORREF C_BG = RGB(26, 17, 20), C_TEXT = RGB(238, 226, 214), C_DIM = RGB(170, 150, 140),
                      C_LAVA = RGB(255, 122, 26), C_LAVA_HOT = RGB(255, 168, 60), C_FIELD = RGB(40, 28, 30);
static HBRUSH g_bg_brush, g_field_brush;
static double g_scale = 1;
static bool g_filling = false;            /* ignore list notifications while refilling */
static bool g_game_running = false, g_launching = false, g_busy = false;
static std::vector<wstring> g_monitor_dev;

/* The VSync list: 0 off, 1 the chosen screen's own rate, 2 half of it, 3 a third, 4 60 (the numbers in
 * launcher.ini and D3D12_VSYNC). Listed high to low, only what makes sense there, as rsx_host_vsync_choice
 * (rsx_d3d12_backend.c) does it. */
static int vsync_sel()
{
    const LRESULT i = SendMessageW(g_vsync, CB_GETCURSEL, 0, 0);
    return i == CB_ERR ? 1 : (int)SendMessageW(g_vsync, CB_GETITEMDATA, i, 0);
}
static wstring vsync_text()
{
    wchar_t t[32] = L""; const LRESULT i = SendMessageW(g_vsync, CB_GETCURSEL, 0, 0);
    if (i != CB_ERR) SendMessageW(g_vsync, CB_GETLBTEXT, i, (LPARAM)t);
    return t;
}
static void fill_vsync(int want)
{
    const LRESULT mi = SendMessageW(g_monitor, CB_GETCURSEL, 0, 0);
    DEVMODEW dm = {}; dm.dmSize = sizeof dm;
    int hz = 60;
    if (EnumDisplaySettingsW(mi >= 0 && mi < (LRESULT)g_monitor_dev.size() ? g_monitor_dev[mi].c_str() : nullptr, ENUM_REGISTRY_SETTINGS, &dm) &&
        dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000 && dm.dmDisplayFrequency != 59) hz = (int)dm.dmDisplayFrequency;
    SendMessageW(g_vsync, CB_RESETCONTENT, 0, 0);
    auto add = [&](int mode, const wstring& t) {
        const LRESULT i = SendMessageW(g_vsync, CB_ADDSTRING, 0, (LPARAM)t.c_str());
        SendMessageW(g_vsync, CB_SETITEMDATA, i, mode);
        if (mode == want || mode == 1) SendMessageW(g_vsync, CB_SETCURSEL, i, 0);
    };
    add(1, L"On (" + std::to_wstring(hz) + L" Hz)");
    auto part = [&](int n) { const int r = hz / n; if (r >= 40 && (r < 59 || r > 61)) add(n, std::to_wstring(r) + L" Hz"); };
    for (const int n : {2, 3}) if (hz / n > 60) part(n);
    if (hz > 61) add(4, L"60 Hz");
    for (const int n : {2, 3}) if (hz / n <= 60) part(n);
    add(0, L"Off");
}
static std::vector<std::pair<int, int>> g_cheat_rows;    /* list row -> (mod, cheat) */

static int S(int v) { return (int)(v * g_scale + 0.5); }
static const int BAN = 104;
static const int WID = 640;                /* client width (unscaled px) */
static const int H = 584;                 /* client height below the banner (unscaled px) */

/* launcher.ini language: tools/play60.ps1 and installer/linux/launch.sh pass it
   to the game as PS3_LANG. Automatic is the system language, which under
   Proton in Steam's Game Mode is English whatever the Deck is set to. */
struct LangRow { const wchar_t* code; const wchar_t* label; };
static const LangRow kLang[] = {
    { L"auto", L"Automatic (system language)" }, { L"en", L"English (US)" }, { L"en-gb", L"English (UK)" },
    { L"fr", L"Français" }, { L"de", L"Deutsch" }, { L"es", L"Español" }, { L"it", L"Italiano" },
    { L"nl", L"Nederlands" }, { L"pt", L"Português" }, { L"sv", L"Svenska" }, { L"no", L"Norsk" },
    { L"da", L"Dansk" }, { L"fi", L"Suomi" }, { L"ru", L"Русский" },
};
static int g_top = 0;                     /* y offset ctl() adds while laying out */
static HBITMAP g_banner;
static const wchar_t* DISCORD_URL = L"https://discord.com/invite/YwAx7DrrFY";

static void log_text(const wstring& s)
{
    int n = GetWindowTextLengthW(g_log);
    if (n > 200000) { SendMessageW(g_log, EM_SETSEL, 0, 100000); SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)L""); n = GetWindowTextLengthW(g_log); }
    SendMessageW(g_log, EM_SETSEL, n, n);
    SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)s.c_str());
    SendMessageW(g_log, EM_SCROLLCARET, 0, 0);
}
static void post_log(const wstring& s) { if (g_wnd) PostMessageW(g_wnd, WM_APP_LOG, 0, (LPARAM)new wstring(s)); }
static void set_status(const wstring& s) { SetWindowTextW(g_status, s.c_str()); }
/* 60 fps is not steady yet (README): people report the camera stutter as a bug. */
static const wchar_t FPS60_WARN[] =
    L"60+ FPS is experimental: the camera can stutter and the frame rate dips. Pick 30 for a steady game.";

static int selected(HWND lv) { return (int)SendMessageW(lv, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED); }

static void fill_cheats()
{
    g_filling = true;
    ListView_DeleteAllItems(g_cheats_lv);
    g_cheat_rows.clear();
    for (int i = 0; i < (int)g_mods.size(); i++)
        for (int c = 0; c < (int)g_mods[i].cheats.size(); c++) {
            const Cheat& ch = g_mods[i].cheats[c];
            int row = (int)g_cheat_rows.size();
            wstring name = W(ch.name), mod = W(g_mods[i].title.empty() ? g_mods[i].id : g_mods[i].title);
            if (!g_mods[i].enabled) mod += L" (mod off)";
            LVITEMW it = {}; it.mask = LVIF_TEXT; it.iItem = row; it.pszText = &name[0];
            ListView_InsertItem(g_cheats_lv, &it);
            ListView_SetItemText(g_cheats_lv, row, 1, &mod[0]);
            ListView_SetCheckState(g_cheats_lv, row, ch.on);
            g_cheat_rows.push_back({i, c});
        }
    SetWindowTextW(g_cheat_desc, g_cheat_rows.empty()
        ? L"No cheats yet. A mod gets cheats from a patches.txt file; see mods/_sdk/patches.example.txt."
        : L"Ticked cheats are on when the game starts. F10 in game turns them on and off while you play.");
    g_filling = false;
}

static void fill_mods(int select)
{
    g_filling = true;
    std::vector<std::set<int>> beats, beaten;
    conflicts(beats, beaten);
    ListView_DeleteAllItems(g_mods_lv);
    for (int i = 0; i < (int)g_mods.size(); i++) {
        const Mod& m = g_mods[i];
        wstring name = W(m.title.empty() ? m.id : m.title), ver = W(m.version), st = status_text(i, beats, beaten);
        LVITEMW it = {}; it.mask = LVIF_TEXT; it.iItem = i; it.pszText = &name[0];
        ListView_InsertItem(g_mods_lv, &it);
        ListView_SetItemText(g_mods_lv, i, 1, &ver[0]);
        ListView_SetItemText(g_mods_lv, i, 2, &st[0]);
        ListView_SetCheckState(g_mods_lv, i, m.enabled);
    }
    if (select >= 0 && select < (int)g_mods.size()) {
        ListView_SetItemState(g_mods_lv, select, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g_mods_lv, select, FALSE);
    }
    g_filling = false;
    fill_cheats();
}

static void update_desc()
{
    int i = selected(g_mods_lv);
    if (i < 0 || i >= (int)g_mods.size()) { SetWindowTextW(g_desc, L"Select a mod to see what it does. Mods lower in the list win when two replace the same file."); return; }
    const Mod& m = g_mods[i];
    wstring s = W(m.desc.empty() ? "(no description)" : m.desc);
    s += L"\r\nFolder: mods\\" + W(m.id);
    if (!m.author.empty()) s += L"   Author: " + W(m.author);
    if (!m.build_script.empty()) s += L"   Build step: " + m.build_script;
    SetWindowTextW(g_desc, s.c_str());
}

static void update_buttons()
{
    bool idle = !g_busy && !g_launching && !g_game_running;
    int i = selected(g_mods_lv);
    EnableWindow(g_btn[0], idle && i > 0);
    EnableWindow(g_btn[1], idle && i >= 0 && i + 1 < (int)g_mods.size());
    EnableWindow(g_btn[2], idle && i >= 0 && !g_mods[i].build_script.empty());
    bool any = false;
    for (auto& m : g_mods) any |= m.enabled && needs_build(m);
    EnableWindow(g_btn[3], idle && any);
    /* Lists stay enabled (a disabled list view turns light grey); LVN_ITEMCHANGING blocks ticks while busy. */
    for (HWND lv : {g_mods_lv, g_cheats_lv}) {
        ListView_SetTextColor(lv, idle ? C_TEXT : C_DIM);
        InvalidateRect(lv, nullptr, TRUE);
    }
    EnableWindow(g_play, idle);
    EnableWindow(g_build_game, idle);
    EnableWindow(g_disc, idle);
    SetWindowTextW(g_play, g_game_running ? L"Running" : g_launching ? L"Starting..." : L"Play");
    if (g_page == PAGE_SAVES) saves_refresh();
}

static void save_or_warn()
{
    if (!save_config()) set_status(L"Could not write mods\\mods.toml");
}

/* ---------------------------------------------------------------- processes */
/* Windows PowerShell by full path. CreateProcess finds a bare powershell.exe only through PATH,
 * and some PCs have WindowsPowerShell\v1.0 missing from it (GitHub #18: "Could not start"). */
static wstring powershell_exe()
{
    wchar_t sys[MAX_PATH];
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n && n < MAX_PATH) {
        const wstring p = wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return L"\"" + p + L"\"";
    }
    return L"powershell.exe";
}

/* ---------------------------------------------------------------- Linux (Proton/Wine) */
/* A path as one quoted argument. A backslash at its end (a mounted disc, "G:\\") would escape the closing
 * quote, so those are doubled. */
static wstring quoted(const wstring& p)
{
    size_t n = 0; while (n < p.size() && p[p.size() - 1 - n] == L'\\') n++;
    return L"\"" + p + wstring(n, L'\\') + L"\"";
}

/* On Linux the launcher runs under Proton, which cannot start Linux programs for it (CreateProcess
 * on a Linux binary reports success and runs nothing). installer/linux/launch.sh --launcher runs a
 * small helper next to it instead: the launcher drops a request file in launcher_ipc\, the helper
 * runs it (build_game.sh, a mod's build script, the game, xdg-open) and writes the output and the
 * exit code back, which the launcher shows in its log as it does on Windows. */
static bool g_wine = false;

/* Z:\home\me\x -> /home/me/x (Wine maps the Linux root to Z:; another drive letter, an SD card say, is
 * asked of Wine itself). */
static wstring unix_path(const wstring& p)
{
    if (p.size() >= 3 && towupper(p[0]) != L'Z' && p[1] == L':') {
        typedef char* (CDECL *fn_t)(const wchar_t*);
        const fn_t fn = (fn_t)(void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name");
        char* const u = fn ? fn(p.c_str()) : nullptr;
        if (!u) return L"";
        const wstring r = W(u); HeapFree(GetProcessHeap(), 0, u);
        return r;
    }
    if (p.size() < 3 || towupper(p[0]) != L'Z' || p[1] != L':') return L"";
    wstring u = p.substr(2);
    for (auto& c : u) if (c == L'\\') c = L'/';
    return u.empty() ? L"/" : u;
}

static bool write_utf8(const wstring& path, const string& text)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0; const BOOL ok = WriteFile(f, text.data(), (DWORD)text.size(), &n, nullptr);
    CloseHandle(f);
    return ok && n == text.size();
}

/* What to run instead when no helper answers: the launcher was started some other way (umu-run or
 * Proton on MotorStormLauncher.exe directly, a Lutris or Heroic entry...), and Proton cannot start
 * the Linux build for it (GitHub #23: an update's Build game failed with "Nothing answered"). */
static wstring no_helper_text()
{
    wstring sh = unix_path(g_root);
    sh = sh.empty() ? wstring(L"MotorStormPR.sh") : L"\"" + sh + (sh.back() == L'/' ? L"" : L"/") + L"MotorStormPR.sh\"";
    return L"This launcher was started without its Linux helper, so Build game, Play and mod builds cannot run from it.\r\n"
           L"   Start the launcher with:   " + sh + L" --launcher\r\n"
           L"   (the MotorStorm PCific Rift Launcher menu entry does), or build from a terminal with:   " + sh + L" --rebuild\r\n"
           L"   After an update, the build needs your disc as set up last time and takes 30 to 90 minutes.\r\n";
}

/* Run verb (build | mod | play | open) with arg through the helper; its output goes to the log
 * unless quiet. Returns the exit code, or -1 when no helper answers within wait_ms. */
static DWORD run_unix(const wstring& verb, const wstring& arg, bool quiet = false, ULONGLONG wait_ms = 10000)
{
    const wstring dir = g_root + L"\\launcher_ipc";
    CreateDirectoryW(dir.c_str(), nullptr);
    static LONG seq;
    const wstring id = std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(InterlockedIncrement(&seq));
    const wstring req = dir + L"\\req-" + id + L".txt", out = dir + L"\\out-" + id + L".txt", done = dir + L"\\done-" + id + L".txt";
    if (!write_utf8(req + L".tmp", U(verb) + "\t" + U(arg) + "\n") || !MoveFileExW((req + L".tmp").c_str(), req.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        post_log(L"Could not write a request to " + dir + L"\r\n");
        return (DWORD)-1;
    }
    const ULONGLONG t0 = GetTickCount64();
    ULONGLONG pos = 0; string pending;
    for (;;) {
        const bool finished = is_file(done);
        HANDLE f = CreateFileW(out.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER li; li.QuadPart = (LONGLONG)pos; SetFilePointerEx(f, li, nullptr, FILE_BEGIN);
            char buf[4096]; DWORD n;
            while (ReadFile(f, buf, sizeof buf, &n, nullptr) && n) { pending.append(buf, n); pos += n; }
            CloseHandle(f);
            const size_t e = pending.rfind('\n');
            if (e != string::npos && !quiet) {
                wstring w;
                for (wchar_t ch : W(pending.substr(0, e + 1))) { if (ch == L'\r') continue; if (ch == L'\n') w += L'\r'; w += ch; }
                post_log(w);
            }
            if (e != string::npos) pending.erase(0, e + 1);
        }
        if (finished) break;
        /* The helper takes a request within a second; still there after 10 s means no helper. */
        if (GetTickCount64() - t0 > wait_ms && is_file(req)) {
            DeleteFileW(req.c_str());
            if (!quiet) post_log(no_helper_text());
            return (DWORD)-1;
        }
        Sleep(200);
    }
    if (!pending.empty() && !quiet) post_log(W(pending) + L"\r\n");
    DWORD code = 1;
    { auto l = read_lines(done); if (!l.empty()) code = (DWORD)atoi(trim(l[0]).c_str()); }
    DeleteFileW(out.c_str()); DeleteFileW(done.c_str());
    return code;
}

/* Open a folder, file or web page: Windows' shell, or xdg-open on Linux. */
static void open_path(HWND h, const wstring& target)
{
    if (!g_wine) { ShellExecuteW(h, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return; }
    const wstring u = target.compare(0, 8, L"https://") == 0 ? target : unix_path(target);
    if (u.empty()) return;
    CloseHandle(CreateThread(nullptr, 0, [](LPVOID a) -> DWORD {
        wstring* t = (wstring*)a; run_unix(L"open", *t, true); delete t; return 0; }, new wstring(u), 0, nullptr));
}

/* Run cmd in dir with no window, sending its output to the log. Returns the exit code. */
static DWORD run_logged(const wstring& cmd, const wstring& dir)
{
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return (DWORD)-1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si = {sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul; si.hStdOutput = wr; si.hStdError = wr;
    PROCESS_INFORMATION pi = {};
    wstring c = cmd;
    BOOL ok = CreateProcessW(nullptr, &c[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi);
    CloseHandle(wr); CloseHandle(nul);
    if (!ok) {
        const DWORD err = GetLastError();
        CloseHandle(rd);
        post_log(L"Could not start: " + cmd + L"\r\n   Windows error " + std::to_wstring(err) + L"\r\n");
        return (DWORD)-1;
    }
    string pending; char buf[4096]; DWORD n;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) {
        pending.append(buf, n);
        size_t e = pending.rfind('\n');
        if (e == string::npos) continue;
        string done = pending.substr(0, e + 1); pending.erase(0, e + 1);
        wstring w;
        for (wchar_t ch : W(done)) { if (ch == L'\r') continue; if (ch == L'\n') w += L'\r'; w += ch; }
        post_log(w);
    }
    if (!pending.empty()) post_log(W(pending) + L"\r\n");
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return code;
}

static wstring find_python()
{
    wchar_t p[MAX_PATH];
    if (SearchPathW(nullptr, L"python.exe", nullptr, MAX_PATH, p, nullptr)) {
        wstring s = p;     /* the Store's python.exe alias opens the Store instead of running */
        if (s.find(L"\\WindowsApps\\") == wstring::npos) return L"\"" + s + L"\"";
    }
    if (SearchPathW(nullptr, L"py.exe", nullptr, MAX_PATH, p, nullptr)) return L"\"" + wstring(p) + L"\" -3";
    /* The Python that build_game.ps1 downloads, for players without one of their own. */
    if (is_file(g_root + L"\\tools\\python\\python.exe")) return L"\"" + g_root + L"\\tools\\python\\python.exe\"";
    return L"";
}

struct BuildJob { std::vector<std::pair<wstring, wstring>> steps; bool then_play; };   /* (label, script path) */
static DWORD WINAPI build_thread(LPVOID arg)
{
    BuildJob* job = (BuildJob*)arg;
    wstring py = g_wine ? L"python3" : find_python();
    bool ok = !py.empty();
    if (!ok) post_log(L"Python 3 was not found on PATH. Install it from python.org to build mods.\r\n");
    for (auto& s : job->steps) {
        if (!ok) break;
        post_log(L"\r\n== Building " + s.first + L"\r\n");
        DWORD code = g_wine ? run_unix(L"mod", unix_path(s.second)) : run_logged(py + L" -u \"" + s.second + L"\"", g_root);
        if (code != 0) { post_log(L"== " + s.first + L" failed (exit code " + std::to_wstring((int)code) + L")\r\n"); ok = false; }
        else post_log(L"== " + s.first + L" done\r\n");
    }
    PostMessageW(g_wnd, WM_APP_TASK_DONE, ok, job->then_play);
    delete job;
    return 0;
}

static void start_builds(const std::vector<int>& mods, bool then_play)
{
    BuildJob* job = new BuildJob{{}, then_play};
    /* A build script that reads another mod's output names that mod (example_collision_check reads
     * example_tall_palms' .rpk): build the named ones first, whatever the load order. */
    std::vector<int> order(mods), done;
    std::map<int, string> text;
    for (int i : order) {
        string t; for (auto& l : read_lines(g_mods[i].dir + L"\\" + g_mods[i].build_script)) t += l + "\n";
        text[i] = t;
    }
    while (!order.empty()) {
        size_t pick = 0;
        for (size_t k = 0; k < order.size(); k++) {
            bool waits = false;
            for (int j : order) if (j != order[k] && text[order[k]].find(g_mods[j].id) != string::npos) waits = true;
            if (!waits) { pick = k; break; }
        }
        done.push_back(order[pick]); order.erase(order.begin() + pick);
    }
    for (int i : done) job->steps.push_back({W(g_mods[i].id), g_mods[i].dir + L"\\" + g_mods[i].build_script});
    g_busy = true; update_buttons();
    set_status(L"Building...");
    CloseHandle(CreateThread(nullptr, 0, build_thread, job, 0, nullptr));
}

static bool game_running()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e = {sizeof e};
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &e); ok && !found; ok = Process32NextW(snap, &e))
        found = !_wcsicmp(e.szExeFile, L"MotorStormPR.exe");
    CloseHandle(snap);
    return found;
}

/* Newest .c/.cpp/.h under the game's source folders, to spot an old build\MotorStormPR.exe. */
static void newest_source(const wstring& dir, ULONGLONG& newest)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wstring n = fd.cFileName;
        if (n == L"." || n == L".." || !_wcsicmp(n.c_str(), L"build") || !_wcsicmp(n.c_str(), L".git") || !_wcsicmp(n.c_str(), L"launcher")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { newest_source(dir + L"\\" + n, newest); continue; }
        size_t d = n.rfind(L'.');
        wstring ext = d == wstring::npos ? L"" : n.substr(d);
        if (!_wcsicmp(ext.c_str(), L".c") || !_wcsicmp(ext.c_str(), L".cpp") || !_wcsicmp(ext.c_str(), L".h"))
            newest = std::max(newest, ft64(fd.ftLastWriteTime));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static bool game_build_stale()
{
    ULONGLONG exe = mtime(g_root + L"\\build\\MotorStormPR.exe"), src = 0;
    if (!exe) return false;
    for (const wchar_t* d : {L"\\src", L"\\ps3recomp\\libs", L"\\recompiled"}) newest_source(g_root + d, src);
    return src > exe;
}
static const wchar_t* STALE_MSG = L"build\\MotorStormPR.exe is older than the source code: press Build game to update it.";

/* analysis\play60\<newest timestamp>, or "" if there are no runs. */
static wstring last_run_dir()
{
    wstring base = g_root + L"\\analysis\\play60", best;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    do if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.' && wstring(fd.cFileName) > best) best = fd.cFileName;
    while (FindNextFileW(h, &fd));
    FindClose(h);
    return best.empty() ? L"" : base + L"\\" + best;
}
static wstring file_text(const wstring& path)
{
    wstring out;
    for (auto& l : read_lines(path)) out += W(l) + L"\r\n";
    return out;
}

/* ---- The game disc: the player's .iso or disc folder. build_game.ps1 / build_game.sh check it, copy an
 * .iso's data into game\disc and write the place to disc.txt. */
/* The disc folder or .iso in disc.txt as a path this program can open, or "". */
static wstring disc_txt()
{
    auto l = read_lines(g_root + L"\\disc.txt");
    if (l.empty()) return L"";
    string s = l[0];
    if (s.compare(0, 3, "\xEF\xBB\xBF") == 0) s.erase(0, 3);
    s = trim(s);
    if (s.empty()) return L"";
    wstring d = W(s);
    if (g_wine && d[0] == L'/') { for (auto& c : d) if (c == L'/') c = L'\\'; d = L"Z:" + d; }
    return d;
}
static bool is_iso(const wstring& p) { return p.size() > 4 && !_wcsicmp(p.c_str() + p.size() - 4, L".iso"); }
/* Is the game's data where the build and the game look for it? */
static bool disc_known()
{
    static const wchar_t* const EB = L"\\PS3_GAME\\USRDIR\\EBOOT.BIN";
    if (is_file(g_root + L"\\game\\disc" + EB)) return true;
    const wstring d = disc_txt();
    if (d.empty()) return false;
    if (is_iso(d)) return is_file(d);
    if (is_file(d + EB) || is_file(d + L"\\USRDIR\\EBOOT.BIN")) return true;     /* the folder, or its PS3_GAME */
    return is_file(d) && is_file(d.substr(0, d.find_last_of(L'\\')) + EB);          /* PS3_DISC.SFB */
}
static bool pick_disc(wstring& out)
{
    static wchar_t file[4096]; file[0] = 0;
    wchar_t home[512] = L""; GetEnvironmentVariableW(L"MSPR_HOME", home, 512);      /* Linux: launch.sh's; Windows: its own choice */
    OPENFILENAMEW o = {sizeof o}; o.hwndOwner = g_wnd;
    o.lpstrFilter = L"MotorStorm disc (*.iso, PS3_DISC.SFB)\0*.iso;PS3_DISC.SFB\0All files\0*.*\0";
    o.lpstrFile = file; o.nMaxFile = 4096; if (home[0]) o.lpstrInitialDir = home;
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    o.lpstrTitle = L"Your MotorStorm disc: the decrypted .iso, or PS3_DISC.SFB in the disc folder";
    if (!GetOpenFileNameW(&o)) return false;
    out = file;
    return true;
}

/* arg: the disc just picked (a new wstring), or null to build with the one from before. With a disc the
 * script checks and keeps it, then builds only when this version is not built yet. */
static DWORD WINAPI game_build_thread(LPVOID arg);
/* build_game.ps1 with these arguments. Exit code 3: Microsoft's C++ tools are missing (nothing done yet), so
 * ask, and run it again with their install. */
static DWORD run_build_script(const wstring& args)
{
    const wstring cmd = powershell_exe() + L" -NoProfile -ExecutionPolicy Bypass -File \"" + g_root + L"\\installer\\windows\\build_game.ps1\"" + args;
    DWORD code = run_logged(cmd + L" -AskVs", g_root);
    if (code == 3) {
        if (SendMessageW(g_wnd, WM_APP_ASK_VS, 0, 0)) code = run_logged(cmd + L" -InstallVs", g_root);
        else post_log(L"   Not built: the build needs Microsoft's C++ tools. Press Build game to be asked again.\r\n");
    }
    return code;
}
static DWORD WINAPI game_build_thread(LPVOID arg)
{
    DWORD code;
    wstring disc;
    if (arg) { disc = *(wstring*)arg; delete (wstring*)arg; }
    if (!disc.empty()) {
        post_log(L"\r\n== Your disc: " + disc + L"\r\n");
        if (g_wine) {
            const wstring u = unix_path(disc);
            if (u.empty()) { post_log(L"   That place has no Linux path. Pick the disc through drive Z:, which is your whole PC.\r\n"); code = 1; }
            else code = run_unix(L"disc", u);
        } else
            code = run_build_script(L" -IfNeeded -NewDisc -Disc " + quoted(disc));
        post_log(code == 0 ? wstring(L"== Done\r\n") : L"== That did not work (exit code " + std::to_wstring((int)code) + L")\r\n");
        PostMessageW(g_wnd, WM_APP_GAME_BUILT, code == 0, 1);
        return 0;
    }
    if (g_wine) {
        /* build_game.sh decides itself between a full first build and an update. */
        post_log(L"\r\n== Building the game (installer/linux/build_game.sh). The first build needs your disc and takes 30 to 90 minutes.\r\n");
        code = run_unix(L"build", L"");
        post_log(code == 0 ? wstring(L"== Game build done\r\n") : L"== Game build failed (exit code " + std::to_wstring((int)code) + L")\r\n");
        PostMessageW(g_wnd, WM_APP_GAME_BUILT, code == 0, 0);
        return 0;
    }
    /* build\build-version.txt is written by build_game.ps1 after a finished build. When it is
       missing or names another version (an update copied over an older install), the quick
       build.cmd path is not enough: the lifted code and the build folder need the full script,
       which also re-dates files a zip left in the future (ninja: "still dirty after 100 tries"). */
    auto first_line = [](const wstring& p) { auto l = read_lines(p); return l.empty() ? std::string() : trim(l[0]); };
    const std::string built = first_line(g_root + L"\\build\\build-version.txt");
    const std::string want = first_line(g_root + L"\\version.txt");
    if (!want.empty() && is_file(g_root + L"\\build\\build.ninja") && built != want) {
        post_log(L"\r\n== This build folder is from another version: running the full build (installer\\windows\\build_game.ps1).\r\n"
                 L"   It uses the disc you picked before and takes 30 to 90 minutes.\r\n");
        code = run_build_script(L"");
        if (code != 0 && code != 3) post_log(L"   The logs are in installer\\work. Rebuild game in the Start menu also runs this build.\r\n");
    } else if (!is_file(g_root + L"\\build\\build.ninja")) {
        /* Never configured (Setup's build was skipped or failed): build.cmd only updates an existing
           build, so run the full first build, the same script as Rebuild game in the Start menu. */
        post_log(L"\r\n== The game was never built here: running the full first build (installer\\windows\\build_game.ps1).\r\n"
                 L"   It uses the disc you picked before and takes 30 to 90 minutes.\r\n");
        code = run_build_script(L"");
        if (code != 0 && code != 3) post_log(L"   The logs are in installer\\work. Rebuild game in the Start menu also runs this build.\r\n");
    } else {
        post_log(L"\r\n== Building the game (build\\MotorStormPR.exe). This can take a long time.\r\n");
        code = run_logged(L"cmd.exe /c \"\"" + g_root + L"\\tools\\build.cmd\" 4 MotorStormPR\"", g_root);
    }
    post_log(code == 0 ? wstring(L"== Game build done\r\n") : L"== Game build failed (exit code " + std::to_wstring((int)code) + L")\r\n");
    PostMessageW(g_wnd, WM_APP_GAME_BUILT, code == 0, 0);
    return 0;
}
/* What a first build on Linux downloads needs the player's word (install.sh and setup.py ask it too). */
static wstring sdk_note()
{
    if (!g_wine || GetFileAttributesW((g_root + L"\\tools\\xwin\\sdk\\include").c_str()) != INVALID_FILE_ATTRIBUTES) return L"";
    return L"\n\nThe build downloads Microsoft's Windows SDK and C runtime. Continuing accepts Microsoft's license for them:\n"
           L"https://go.microsoft.com/fwlink/?LinkId=2086102";
}
static void set_disc(const wstring& disc)
{
    g_busy = true; update_buttons();
    set_status(is_file(g_root + L"\\build\\MotorStormPR.exe") ? L"Checking your disc..." : L"Checking your disc, then building the game...");
    CloseHandle(CreateThread(nullptr, 0, game_build_thread, new wstring(disc), 0, nullptr));
}
/* Game disc...: pick the disc, or another place for it. */
static void choose_disc()
{
    if (game_running()) { set_status(L"Close the game before changing its disc."); return; }
    wstring d;
    if (!pick_disc(d)) return;
    if (!is_file(g_root + L"\\build\\MotorStormPR.exe") &&
        MessageBoxW(g_wnd, (L"The game is not built yet, so it is built from this disc next. That takes 30 to 90 minutes." + sdk_note() + L"\n\nStart now?").c_str(),
                    L"PCific Rift Recomp", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    set_disc(d);
}
static void build_game()
{
    if (game_running()) { set_status(L"Close the game before building it."); return; }
    if (!disc_known()) {
        const wstring was = disc_txt();
        const wstring text = (was.empty() ? wstring(L"The game is built from your own MotorStorm Pacific Rift disc (the European one, BCES00129).")
                                          : L"Your disc is no longer at:\n    " + was) +
                             L"\n\nPick it next: the decrypted .iso, or PS3_DISC.SFB in your disc folder." + sdk_note();
        wstring d;
        if (MessageBoxW(g_wnd, text.c_str(), L"PCific Rift Recomp", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK || !pick_disc(d)) {
            set_status(L"Not built: the build needs your disc.");
            return;
        }
        set_disc(d);
        return;
    }
    g_busy = true; update_buttons();
    set_status(L"Building the game...");
    CloseHandle(CreateThread(nullptr, 0, game_build_thread, nullptr, 0, nullptr));
}

static DWORD WINAPI launch_thread(LPVOID arg)
{
    wstring* cmd = (wstring*)arg;
    /* Linux: launch.sh reads the same launcher.ini that play() just wrote. */
    SetEnvironmentVariableW(L"MS_UPDATE_CHECK", L"0");   /* the launcher has looked already */
    DWORD code = g_wine ? run_unix(L"play", L"") : run_logged(*cmd, g_root);
    delete cmd;
    PostMessageW(g_wnd, WM_APP_LAUNCH_DONE, code, 0);
    return 0;
}

/* Keeps one setting of the Game tab as soon as the player changes it: before, only Play saved
 * them, so closing the launcher lost them. A running game follows the volume (settings_menu.cpp). */
static void save_choice(int id)
{
    const auto sel = [](HWND c) { return (int)SendMessageW(c, CB_GETCURSEL, 0, 0); };
    const auto box = [](HWND c) { return SendMessageW(c, BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0"; };
    const int i = id == ID_MONITOR ? sel(g_monitor) : id == ID_RES ? sel(g_res) : id == ID_LANG ? sel(g_lang) : 0;
    if (i < 0) return;
    switch (id) {
    case ID_VOLUME: ini_set(L"volume", std::to_wstring((int)SendMessageW(g_volume, TBM_GETPOS, 0, 0))); break;
    case ID_FPS: ini_set(L"fps", sel(g_fps) == 1 ? L"30" : L"60"); break;
    case ID_MONITOR: if (i < (int)g_monitor_dev.size()) ini_set(L"display", g_monitor_dev[i].substr(g_monitor_dev[i].rfind(L'\\') + 1)); break;
    case ID_RES: if (i < (int)(sizeof kResVal / sizeof kResVal[0])) ini_set(L"res_scale", kResVal[i]); break;
    case ID_LANG: ini_set(L"language", i > 0 && i < (int)(sizeof kLang / sizeof kLang[0]) ? kLang[i].code : L"auto"); break;
    case ID_FXC: ini_set(L"fxc_o3", box(g_fxc)); break;
    case ID_LOGO: ini_set(L"recomp_logo", box(g_logo)); break;
    case ID_FULLSCREEN: ini_set(L"fullscreen", box(g_fullscreen)); break;
    case ID_VSYNC: ini_set(L"vsync", std::to_wstring(vsync_sel())); break;
    }
}

static void play()
{
    std::vector<int> unbuilt;
    wstring names;
    for (int i = 0; i < (int)g_mods.size(); i++)
        if (g_mods[i].enabled && needs_build(g_mods[i])) { unbuilt.push_back(i); names += L"\n    " + W(g_mods[i].id); }
    if (!unbuilt.empty()) {
        int r = MessageBoxW(g_wnd, (L"These mods are on but need building first:" + names + L"\n\nBuild them now and then start the game?").c_str(),
                            L"PCific Rift Recomp", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL) return;
        if (r == IDYES) { start_builds(unbuilt, true); return; }
    }
    if (game_running()) { set_status(L"The game is already running."); return; }
    if (!is_file(g_root + L"\\build\\MotorStormPR.exe")) { set_status(L"build\\MotorStormPR.exe is missing: press Build game first."); return; }
    if (!disc_known()) {
        const wstring was = disc_txt();
        if (MessageBoxW(g_wnd, ((was.empty() ? wstring(L"The game has no disc set.") : L"Your disc is no longer at:\n    " + was) +
                                L"\n\nPick it now: the decrypted .iso, or PS3_DISC.SFB in your disc folder?").c_str(),
                        L"PCific Rift Recomp", MB_OKCANCEL | MB_ICONWARNING) == IDOK) { wstring d; if (pick_disc(d)) set_disc(d); }
        return;
    }
    if (game_build_stale()) {
        int r = MessageBoxW(g_wnd, L"build\\MotorStormPR.exe is older than the source code.\n\nBuild the game now? (No starts the old build.)",
                            L"PCific Rift Recomp", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL) return;
        if (r == IDYES) { build_game(); return; }
    }
    wchar_t nb[64] = L""; GetWindowTextW(g_name, nb, 64);
    wstring name = nb;
    if (!name_ok(name)) {
        MessageBoxW(g_wnd, L"The player name needs 3 to 16 letters, digits, - or _, and must start with a letter.\n\nLeave it empty to use your Windows user name.",
                    L"PCific Rift Recomp", MB_OK | MB_ICONWARNING);
        SetFocus(g_name); return;
    }
    ini_set(L"name", name);
    save_or_warn();
    int mi = (int)SendMessageW(g_monitor, CB_GETCURSEL, 0, 0);
    wstring dev = mi >= 0 && mi < (int)g_monitor_dev.size() ? g_monitor_dev[mi] : L"";
    wstring display = dev.substr(dev.rfind(L'\\') + 1);          /* \\.\DISPLAY3 -> DISPLAY3 */
    int fps = SendMessageW(g_fps, CB_GETCURSEL, 0, 0) == 1 ? 30 : 60;
    int vol = (int)SendMessageW(g_volume, TBM_GETPOS, 0, 0);
    int res = (int)SendMessageW(g_res, CB_GETCURSEL, 0, 0);
    if (res < 0 || res >= (int)(sizeof kResVal / sizeof kResVal[0])) res = 0;
    int o3 = SendMessageW(g_fxc, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
    ini_set(L"res_scale", kResVal[res]); ini_set(L"fxc_o3", std::to_wstring(o3));
    int logo = SendMessageW(g_logo, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
    ini_set(L"recomp_logo", std::to_wstring(logo));
    int fs = SendMessageW(g_fullscreen, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
    ini_set(L"fullscreen", std::to_wstring(fs));
    const int vs = vsync_sel();
    ini_set(L"vsync", std::to_wstring(vs));
    ini_set(L"display", display); ini_set(L"fps", std::to_wstring(fps)); ini_set(L"volume", std::to_wstring(vol));
    { const int li = (int)SendMessageW(g_lang, CB_GETCURSEL, 0, 0);
      ini_set(L"language", li > 0 && li < (int)(sizeof kLang / sizeof kLang[0]) ? kLang[li].code : L"auto"); }
    wheel_env();
    wstring cmd = powershell_exe() + L" -NoProfile -ExecutionPolicy Bypass -File \"" + g_root + L"\\tools\\play60.ps1\" -Volume " +
                  std::to_wstring(vol) + L" -Fps " + std::to_wstring(fps) +
                  L" -ResScale " + kResVal[res] + L" -FxcO3 " + std::to_wstring(o3) + L" -RecompLogo " + std::to_wstring(logo) + L" -Fullscreen " + std::to_wstring(fs) + L" -VSync " + std::to_wstring(vs);
    if (!display.empty()) cmd += L" -Display " + display;
    post_log(L"\r\n== Starting the game on " + display + L", " + std::to_wstring(fps) + (fps == 60 ? L"+" : L"") + L" FPS, VSync " + vsync_text() + L", volume " + std::to_wstring(vol) + L"%, resolution " +
             kResVal[res] + L"x" + (o3 ? L", faster shaders" : L"") + (fs ? L", fullscreen" : L"") + L"\r\n");
    if (fps == 60) post_log(wstring(L"   ") + FPS60_WARN + L"\r\n");
    if (!backup_save(L"before Play")) post_log(L"   Could not back up the save (save-backups folder).\r\n");
    g_launching = true; update_buttons();
    set_status(L"Starting the game...");
    CloseHandle(CreateThread(nullptr, 0, launch_thread, new wstring(cmd), 0, nullptr));
}

static int tr_import_from(const wstring& where);   /* trophies.inc */
#include "saves.inc"
#include "trophies.inc"

/* ---------------------------------------------------------------- window */
static BOOL CALLBACK monitor_proc(HMONITOR h, HDC, LPRECT, LPARAM)
{
    MONITORINFOEXW mi = {}; mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(h, &mi)) return TRUE;
    wstring dev = mi.szDevice, name = dev.substr(dev.rfind(L'\\') + 1);
    wstring num = name; num.erase(0, num.find_first_of(L"0123456789") == wstring::npos ? 0 : num.find_first_of(L"0123456789"));
    wchar_t b[128];
    swprintf(b, 128, L"Screen %s  -  %d x %d%s", num.c_str(), (int)(mi.rcMonitor.right - mi.rcMonitor.left),
             (int)(mi.rcMonitor.bottom - mi.rcMonitor.top), (mi.dwFlags & MONITORINFOF_PRIMARY) ? L"  (main)" : L"");
    g_monitor_dev.push_back(dev);
    SendMessageW(g_monitor, CB_ADDSTRING, 0, (LPARAM)b);
    return TRUE;
}

static void fill_monitors()
{
    SendMessageW(g_monitor, CB_RESETCONTENT, 0, 0);
    g_monitor_dev.clear();
    EnumDisplayMonitors(nullptr, nullptr, monitor_proc, 0);
    wstring want = ini_get(L"display", L"");
    int sel = -1, primary = 0;
    for (int i = 0; i < (int)g_monitor_dev.size(); i++) {
        MONITORINFOEXW mi = {}; mi.cbSize = sizeof mi;
        wstring d = g_monitor_dev[i];
        if (!_wcsicmp(d.substr(d.rfind(L'\\') + 1).c_str(), want.c_str())) sel = i;
        POINT o = {0, 0};
        HMONITOR hm = MonitorFromPoint(o, MONITOR_DEFAULTTOPRIMARY);
        if (GetMonitorInfoW(hm, &mi) && d == mi.szDevice) primary = i;
    }
    SendMessageW(g_monitor, CB_SETCURSEL, sel >= 0 ? sel : primary, 0);
}

/* Pages: the controls made while g_page_build is 0-2 belong to that page and are shown only
 * while it is open; the banner, tabs, log and Play bar (g_page_build -1) are always shown. */
static std::vector<HWND> g_page_ctl[N_PAGES];
static HWND g_tab[N_PAGES];
static std::set<HWND> g_dim;              /* hint text, drawn dim */
static std::set<HWND> g_title;            /* group titles drawn as labels (Wine) */

static HWND ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, DWORD ex = 0)
{
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | style | (g_page_build < 0 || g_page_build == g_page ? WS_VISIBLE : 0),
                             S(x), S(y + g_top), S(w), S(h), g_wnd, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    if (!wcscmp(cls, L"BUTTON") && ((style & 0xF) == BS_GROUPBOX || (style & 0xF) == BS_AUTOCHECKBOX)) SetWindowTheme(c, L"", L"");
    if (g_page_build >= 0) g_page_ctl[g_page_build].push_back(c);
    return c;
}
static HWND group(const wchar_t* t, int x, int y, int w, int h)
{
    /* Wine draws a group box's title black whatever WM_CTLCOLORSTATIC says: a label over the frame there. */
    HWND g = ctl(L"BUTTON", g_wine ? L"" : t, BS_GROUPBOX | (g_wine ? WS_CLIPSIBLINGS : 0), x, y, w, h, 0);
    SendMessageW(g, WM_SETFONT, (WPARAM)g_bold, TRUE);
    if (g_wine) {
        HDC dc = GetDC(g_wnd); HGDIOBJ of = SelectObject(dc, g_bold); SIZE sz = {};
        GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz); SelectObject(dc, of); ReleaseDC(g_wnd, dc);
        HWND l = ctl(L"STATIC", t, SS_CENTER | SS_NOPREFIX, x + 8, y - 1, 10, 10, 0);
        g_title.insert(l);
        SendMessageW(l, WM_SETFONT, (WPARAM)g_bold, TRUE);
        SetWindowPos(l, HWND_TOP, 0, 0, sz.cx + S(4), sz.cy, SWP_NOMOVE | SWP_NOACTIVATE);
    }
    return g;
}
static HWND hint(const wchar_t* t, int x, int y, int w, int h = 20)
{
    HWND c = ctl(L"STATIC", t, SS_LEFT | SS_NOPREFIX, x, y, w, h, 0);
    g_dim.insert(c);
    return c;
}

static void column(HWND lv, int i, const wchar_t* t, int w)
{
    LVCOLUMNW c = {}; c.mask = LVCF_TEXT | LVCF_WIDTH; c.pszText = (LPWSTR)t; c.cx = S(w);
    ListView_InsertColumn(lv, i, &c);
}

static void show_page(int p)
{
    g_page = p;
    for (int i = 0; i < N_PAGES; i++)
        for (HWND c : g_page_ctl[i]) ShowWindow(c, i == p ? SW_SHOW : SW_HIDE);
    for (HWND t : g_tab) InvalidateRect(t, nullptr, TRUE);
    if (p == PAGE_SAVES) saves_refresh();
    if (p == PAGE_TROPHIES) trophies_refresh();
    ini_set(L"launcher_page", std::to_wstring(p));
}

/* A newer release (src/update_check.h), asked for on a thread of its own at start and when
 * the box is ticked. RecompLauncher updates the game itself, so not there. */
static wstring env(const wchar_t* n);
static void update_start()
{
    if (ini_get(L"update_check", L"1") == L"0" || env(L"RECOMPLAUNCHER") == L"1") return;
    CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        const string v = update_newer(update_have((g_root + L"\\version.txt").c_str()));
        if (!v.empty()) PostMessageW(g_wnd, WM_APP_UPDATE, 0, (LPARAM)new wstring(W(v)));
        return 0; }, nullptr, 0, nullptr));
}

static void create_controls()
{
    HWND g;
    g_top = 0;
    g = ctl(L"BUTTON", L"Join our Discord", BS_PUSHBUTTON | WS_TABSTOP, 480, 34, 140, 34, ID_DISCORD);
    SendMessageW(g, WM_SETFONT, (WPARAM)g_bold, TRUE);
    /* A newer release is out: shown once GitHub has answered (update_start). */
    g_update = ctl(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 480, 70, 140, 26, ID_UPDATE);
    SendMessageW(g_update, WM_SETFONT, (WPARAM)g_bold, TRUE);
    ShowWindow(g_update, SW_HIDE);
    g_top = BAN;
    g_page = std::clamp(_wtoi(ini_get(L"launcher_page", L"0").c_str()), 0, N_PAGES - 1);
    const wchar_t* tabs[N_PAGES] = {L"Game", L"Mods and cheats", L"Saves", L"Trophies"};
    for (int i = 0; i < N_PAGES; i++) {
        g_tab[i] = ctl(L"BUTTON", tabs[i], BS_OWNERDRAW | WS_TABSTOP, 10 + i * 155, 4, 151, 32, ID_TAB0 + i);
        SendMessageW(g_tab[i], WM_SETFONT, (WPARAM)g_bold, TRUE);
    }

    /* ---- Game */
    g_page_build = PAGE_GAME;
    group(L"Display", 10, 44, 620, 128);
    ctl(L"STATIC", L"Screen", SS_LEFT, 22, 70, 64, 20, 0);
    g_monitor = ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 92, 66, 250, 200, ID_MONITOR);
    g_fullscreen = ctl(L"BUTTON", L"Fullscreen", BS_AUTOCHECKBOX | WS_TABSTOP, 362, 68, 100, 22, ID_FULLSCREEN);
    ctl(L"STATIC", L"VSync", SS_LEFT, 466, 70, 40, 20, 0);
    g_vsync = ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 508, 66, 110, 160, ID_VSYNC);
    ctl(L"STATIC", L"Resolution", SS_LEFT, 22, 104, 64, 20, 0);
    g_res = ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 92, 100, 250, 120, ID_RES);
    for (const wchar_t* t : {L"1x  1280 x 720 (native 720p)", L"1.5x  1920 x 1080 (1080p)", L"2x  2560 x 1440 (1440p)",
                             L"2.5x  3200 x 1800 (1800p)", L"3x  3840 x 2160 (4K)", L"4x  5120 x 2880 (5K)"})
        SendMessageW(g_res, CB_ADDSTRING, 0, (LPARAM)t);
    ctl(L"STATIC", L"Frame rate", SS_LEFT, 362, 104, 64, 20, 0);
    g_fps = ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 430, 100, 188, 100, ID_FPS);
    SendMessageW(g_fps, CB_ADDSTRING, 0, (LPARAM)L"60+ (experimental)");
    SendMessageW(g_fps, CB_ADDSTRING, 0, (LPARAM)L"30 (stable)");
    ctl(L"BUTTON", L"Graphics...", BS_PUSHBUTTON | WS_TABSTOP, 22, 134, 110, 28, ID_GFX);
    hint(L"Shadows, effects, detail and camera.", 142, 140, 400);

    group(L"Sound and language", 10, 178, 620, 96);
    g_volume_txt = ctl(L"STATIC", L"", SS_LEFT, 22, 204, 84, 20, ID_VOLUME_TXT);
    g_volume = ctl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, 104, 199, 238, 28, ID_VOLUME);
    SendMessageW(g_volume, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    SendMessageW(g_volume, TBM_SETPAGESIZE, 0, 10);
    ctl(L"STATIC", L"Language", SS_LEFT, 362, 204, 64, 20, 0);
    g_lang = ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 430, 200, 188, 300, ID_LANG);
    for (const LangRow& l : kLang) SendMessageW(g_lang, CB_ADDSTRING, 0, (LPARAM)l.label);
    hint(L"Menus, subtitles and voices. Your disc has to include the language.", 362, 232, 256, 36);

    group(L"Player and controls", 10, 280, 620, 64);
    ctl(L"STATIC", L"Player name", SS_LEFT, 22, 306, 72, 20, 0);
    g_name = ctl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP | WS_BORDER, 100, 302, 160, 26, ID_NAME);
    SendMessageW(g_name, EM_SETLIMITTEXT, 16, 0);
    SendMessageW(g_name, EM_SETCUEBANNER, TRUE, (LPARAM)L"your user name");
    ctl(L"BUTTON", L"Controls...", BS_PUSHBUTTON | WS_TABSTOP, 362, 301, 100, 28, ID_KEYS);
    ctl(L"BUTTON", L"Wheel...", BS_PUSHBUTTON | WS_TABSTOP, 470, 301, 90, 28, ID_WHEEL);

    group(L"Advanced", 10, 350, 620, 66);
    g_fxc = ctl(L"BUTTON", L"Faster shaders", BS_AUTOCHECKBOX | WS_TABSTOP, 22, 376, 104, 22, ID_FXC);
    g_logo = ctl(L"BUTTON", L"PCific logo", BS_AUTOCHECKBOX | WS_TABSTOP, 128, 376, 88, 22, ID_LOGO);
    g_updchk = ctl(L"BUTTON", L"Check for updates", BS_AUTOCHECKBOX | WS_TABSTOP, 218, 376, 128, 22, ID_UPDCHK);
    g_disc = ctl(L"BUTTON", L"Game disc...", BS_PUSHBUTTON | WS_TABSTOP, 350, 373, 86, 28, ID_DISC);
    g_build_game = ctl(L"BUTTON", L"Build game", BS_PUSHBUTTON | WS_TABSTOP, 442, 373, 82, 28, ID_BUILD_GAME);
    g_last_log = ctl(L"BUTTON", L"Open last log", BS_PUSHBUTTON | WS_TABSTOP, 530, 373, 88, 28, ID_LAST_LOG);

    /* ---- Mods and cheats */
    g_page_build = PAGE_MODS;
    group(L"Mods", 10, 44, 620, 234);
    g_mods_lv = ctl(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP | WS_BORDER, 22, 66, 480, 160, ID_MODS);
    ListView_SetExtendedListViewStyle(g_mods_lv, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    column(g_mods_lv, 0, L"Mod", 180); column(g_mods_lv, 1, L"Version", 54); column(g_mods_lv, 2, L"Status", 220);
    const wchar_t* names[5] = {L"Move up", L"Move down", L"Build", L"Build all needed", L"Open mods folder"};
    const int by[5] = {66, 98, 136, 168, 236};
    for (int i = 0; i < 5; i++) g_btn[i] = ctl(L"BUTTON", names[i], BS_PUSHBUTTON | WS_TABSTOP, 512, by[i], 106, 28, ID_UP + i);
    g_desc = ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 22, 232, 480, 38, ID_DESC);
    g_dim.insert(g_desc);

    group(L"Cheats", 10, 284, 620, 132);
    g_cheats_lv = ctl(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP | WS_BORDER, 22, 306, 596, 80, ID_CHEATS);
    ListView_SetExtendedListViewStyle(g_cheats_lv, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    column(g_cheats_lv, 0, L"Cheat", 260); column(g_cheats_lv, 1, L"From mod", 300);
    g_cheat_desc = ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 22, 392, 596, 20, ID_CHEAT_DESC);
    g_dim.insert(g_cheat_desc);

    /* ---- Saves */
    g_page_build = PAGE_SAVES;
    group(L"Your save", 10, 44, 620, 136);
    g_sv_info = ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 22, 68, 596, 20, 0);
    const wchar_t* sv[5] = {L"Export...", L"Import .zip...", L"Import folder...", L"Delete save", L"Open save folder"};
    const int sx[5] = {22, 116, 222, 336, 498}, sw[5] = {88, 100, 108, 90, 120};
    for (int i = 0; i < 5; i++) g_sv_btn[i] = ctl(L"BUTTON", sv[i], BS_PUSHBUTTON | WS_TABSTOP, sx[i], 96, sw[i], 28, ID_SV_EXPORT + i);
    hint(L"Import folder also takes an RPCS3 save. Saves copied off a PS3 are encrypted and can't be used.", 22, 134, 596, 36);

    group(L"Backups", 10, 186, 620, 230);
    g_sv_lv = ctl(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP | WS_BORDER, 22, 208, 480, 154, ID_SV_LIST);
    ListView_SetExtendedListViewStyle(g_sv_lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    column(g_sv_lv, 0, L"Saved", 130); column(g_sv_lv, 1, L"Made", 220); column(g_sv_lv, 2, L"Size", 100);
    g_sv_btn[5] = ctl(L"BUTTON", L"Restore", BS_PUSHBUTTON | WS_TABSTOP, 512, 208, 106, 28, ID_SV_RESTORE);
    g_sv_btn[6] = ctl(L"BUTTON", L"Open folder", BS_PUSHBUTTON | WS_TABSTOP, 512, 244, 106, 28, ID_SV_OPEN_BK);
    hint(L"Made before each Play when the save changed, and before every import, delete and restore. The newest 10 of each are kept.",
         22, 370, 596, 40);

    /* ---- Trophies */
    g_page_build = PAGE_TROPHIES;
    group(L"Trophies", 10, 44, 620, 372);
    g_tr_info = ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 22, 66, 596, 20, 0);
    g_tr_lv = ctl(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP | WS_BORDER, 22, 90, 596, 238, ID_TR_LIST);
    ListView_SetExtendedListViewStyle(g_tr_lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    column(g_tr_lv, 0, L"Trophy", 300); column(g_tr_lv, 1, L"Grade", 80); column(g_tr_lv, 2, L"Earned or progress", 190);
    g_tr_desc = ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 22, 334, 596, 36, 0);
    g_tr_btn[0] = ctl(L"BUTTON", L"Import RPCS3 trophies...", BS_PUSHBUTTON | WS_TABSTOP, 22, 378, 180, 28, ID_TR_IMPORT);
    g_tr_btn[1] = ctl(L"BUTTON", L"Open trophy folder", BS_PUSHBUTTON | WS_TABSTOP, 210, 378, 140, 28, ID_TR_OPEN);
    hint(L"Adds the trophies you earned in RPCS3. Yours are kept.", 362, 376, 256, 36);

    /* ---- shared: log and Play bar */
    g_page_build = -1;
    group(L"Log", 10, 422, 620, 108);
    g_log = ctl(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_BORDER, 22, 442, 596, 80, ID_LOG);
    SendMessageW(g_log, EM_SETLIMITTEXT, 0, 0);
    g_status = ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 14, 550, 472, 22, ID_STATUS);
    g_play = ctl(L"BUTTON", L"Play", BS_OWNERDRAW | WS_TABSTOP, 500, 540, 130, 38, ID_PLAY);
    SendMessageW(g_play, WM_SETFONT, (WPARAM)g_big, TRUE);
    for (HWND lv : {g_mods_lv, g_cheats_lv, g_sv_lv, g_tr_lv}) {
        ListView_SetBkColor(lv, C_FIELD); ListView_SetTextBkColor(lv, C_FIELD); ListView_SetTextColor(lv, C_TEXT);
    }

    fill_monitors();
    load_settings();
}

/* Also after the game closes: its settings page writes the same file. */
static void load_settings()
{
    SendMessageW(g_fps, CB_SETCURSEL, ini_get(L"fps", L"60") == L"30" ? 1 : 0, 0);
    { const wstring lc = ini_get(L"language", L"auto"); int li = 0;
      for (int i = 0; i < (int)(sizeof kLang / sizeof kLang[0]); i++) if (!_wcsicmp(lc.c_str(), kLang[i].code)) li = i;
      SendMessageW(g_lang, CB_SETCURSEL, li, 0); }
    if (ini_get(L"fps", L"60") != L"30") post_log(wstring(FPS60_WARN) + L"\r\n");
    int vol = _wtoi(ini_get(L"volume", L"100").c_str());
    SendMessageW(g_volume, TBM_SETPOS, TRUE, std::clamp(vol, 0, 100));
    SendMessageW(g_res, CB_SETCURSEL, res_index(ini_get(L"res_scale", L"1")), 0);
    SendMessageW(g_fxc, BM_SETCHECK, ini_get(L"fxc_o3", L"1") == L"0" ? BST_UNCHECKED : BST_CHECKED, 0);
    SendMessageW(g_logo, BM_SETCHECK, ini_get(L"recomp_logo", L"1") == L"0" ? BST_UNCHECKED : BST_CHECKED, 0);
    SendMessageW(g_updchk, BM_SETCHECK, ini_get(L"update_check", L"1") == L"0" ? BST_UNCHECKED : BST_CHECKED, 0);
    SendMessageW(g_fullscreen, BM_SETCHECK, ini_get(L"fullscreen", L"0") == L"1" ? BST_CHECKED : BST_UNCHECKED, 0);
    fill_vsync(_wtoi(ini_get(L"vsync", L"1").c_str()));
    SetWindowTextW(g_name, ini_get(L"name", L"").c_str());
}

/* An online ID: 3-16 letters, digits, - or _, starting with a letter. Empty = the Windows user name. */
static bool name_ok(const wstring& s)
{
    if (s.empty()) return true;
    if (s.size() < 3 || s.size() > 16 || !iswalpha(s[0]) || s[0] > 127) return false;
    for (wchar_t c : s) if (c > 127 || (!iswalnum(c) && c != L'-' && c != L'_')) return false;
    return true;
}

static void update_volume_text()
{
    wchar_t b[32]; swprintf(b, 32, L"Volume %d%%", (int)SendMessageW(g_volume, TBM_GETPOS, 0, 0));
    SetWindowTextW(g_volume_txt, b);
}

static void reload(int select)
{
    load_config();
    fill_mods(select);
    update_desc();
    update_buttons();
}

static void move_mod(int d)
{
    int i = selected(g_mods_lv), j = i + d;
    if (i < 0 || j < 0 || j >= (int)g_mods.size()) return;
    std::swap(g_mods[i], g_mods[j]);
    save_or_warn();
    fill_mods(j);
    update_desc(); update_buttons();
    SetFocus(g_mods_lv);
}

/* ---------------------------------------------------------------- wheel (experimental) */
/* Settings in launcher.ini, handed to the game as MS_WHEEL* environment variables
   (ps3recomp/libs/input/pad_wheel_win.inc reads them). */
enum { ID_W_ON = 400, ID_W_DEG, ID_W_RANGE, ID_W_DZ, ID_W_CURVE, ID_W_FF, ID_W_LOG, ID_W_OK, ID_W_CANCEL, ID_W_SHOWLOG };
static HWND g_wheel_wnd, g_w_on, g_w_deg, g_w_range, g_w_dz, g_w_curve, g_w_ff, g_w_log;
static wstring wheel_log_path() { return g_root + L"\\wheel_log.txt"; }

static void wheel_env()
{
    const bool on = ini_get(L"wheel", L"0") == L"1";
    auto set = [on](const wchar_t* n, const wstring& v) { SetEnvironmentVariableW(n, on && !v.empty() ? v.c_str() : nullptr); };
    set(L"MS_WHEEL", L"1");
    set(L"MS_WHEEL_DEGREES", ini_get(L"wheel_degrees", L"360"));
    set(L"MS_WHEEL_RANGE", ini_get(L"wheel_range", L"900"));
    set(L"MS_WHEEL_DEADZONE", ini_get(L"wheel_deadzone", L"2"));
    set(L"MS_WHEEL_PEDAL_CURVE", ini_get(L"wheel_pedal_curve", L"1.0"));
    set(L"MS_WHEEL_FF", ini_get(L"wheel_ff", L"60"));
    set(L"MS_WHEEL_LOG", ini_get(L"wheel_log", L"1") == L"1" ? wheel_log_path() : L"");
    /* Advanced, launcher.ini only (see the tester note). */
    set(L"MS_WHEEL_AXES", ini_get(L"wheel_axes", L""));
    set(L"MS_WHEEL_BUTTONS", ini_get(L"wheel_buttons", L""));
    set(L"MS_WHEEL_DEVICE", ini_get(L"wheel_device", L""));
    set(L"MS_WHEEL_STEER_SIGN", ini_get(L"wheel_steer_sign", L""));
    set(L"MS_WHEEL_CLUTCH", ini_get(L"wheel_clutch", L""));
    set(L"MS_WHEEL_PADAXES", ini_get(L"wheel_padaxes", L""));
    if (on) post_log(L"   Steering wheel on (experimental)" +
                     (ini_get(L"wheel_log", L"1") == L"1" ? L", log: " + wheel_log_path() : wstring()) + L"\r\n");
}

static HWND wctl(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), parent,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    if (!wcscmp(cls, L"BUTTON") && (style & 0xF) == BS_AUTOCHECKBOX) SetWindowTheme(c, L"", L"");
    return c;
}

static double wheel_num(HWND e, double lo, double hi, double def)
{
    wchar_t b[32]; GetWindowTextW(e, b, 32);
    wchar_t* end = nullptr; double v = wcstod(b, &end);
    if (end == b) v = def;
    return std::clamp(v, lo, hi);
}

static void wheel_close(bool save)
{
    if (save) {
        auto num = [](double v, int dec) { wchar_t b[32]; swprintf(b, 32, dec ? L"%.2f" : L"%.0f", v); return wstring(b); };
        ini_set(L"wheel", SendMessageW(g_w_on, BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0");
        ini_set(L"wheel_degrees", num(wheel_num(g_w_deg, 90, 1080, 360), 0));
        ini_set(L"wheel_range", num(wheel_num(g_w_range, 90, 2520, 900), 0));
        ini_set(L"wheel_deadzone", num(wheel_num(g_w_dz, 0, 30, 2), 0));
        ini_set(L"wheel_pedal_curve", num(wheel_num(g_w_curve, 0.5, 3.0, 1.0), 1));
        ini_set(L"wheel_ff", num(wheel_num(g_w_ff, 0, 100, 60), 0));
        ini_set(L"wheel_log", SendMessageW(g_w_log, BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0");
        set_status(ini_get(L"wheel", L"0") == L"1" ? L"Steering wheel on: it applies from the next Play." : L"Steering wheel off.");
    }
    EnableWindow(g_wnd, TRUE);
    SetForegroundWindow(g_wnd);
    DestroyWindow(g_wheel_wnd);
    g_wheel_wnd = nullptr;
}

static LRESULT CALLBACK wheel_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_W_OK: wheel_close(true); return 0;
        case ID_W_CANCEL: wheel_close(false); return 0;
        case ID_W_SHOWLOG:
            if (GetFileAttributesW(wheel_log_path().c_str()) == INVALID_FILE_ATTRIBUTES)
                MessageBoxW(h, L"No wheel log yet. It is written while the game runs with the wheel on.", L"Steering wheel", MB_OK);
            else if (g_wine) open_path(h, wheel_log_path());
            else ShellExecuteW(h, L"open", L"explorer.exe", (L"/select,\"" + wheel_log_path() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
            return 0;
        }
        break;
    case WM_CLOSE: wheel_close(false); return 0;
    case WM_CTLCOLOREDIT: SetTextColor((HDC)wp, C_TEXT); SetBkColor((HDC)wp, C_FIELD); return (LRESULT)g_field_brush;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, GetDlgCtrlID((HWND)lp) == 0 && (GetWindowLongW((HWND)lp, GWL_STYLE) & SS_NOPREFIX) ? C_DIM : C_TEXT);
        SetBkColor(dc, C_BG); SetBkMode(dc, TRANSPARENT);
        return (LRESULT)g_bg_brush;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void wheel_settings()
{
    if (g_wheel_wnd) { SetForegroundWindow(g_wheel_wnd); return; }
    static bool reg;
    if (!reg) {
        WNDCLASSEXW wc = {sizeof wc};
        wc.lpfnWndProc = wheel_proc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground = g_bg_brush;
        wc.lpszClassName = L"PCificWheelSettings";
        RegisterClassExW(&wc); reg = true;
    }
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT r = {0, 0, S(440), S(372)};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    RECT o; GetWindowRect(g_wnd, &o);
    const int w = r.right - r.left, hh = r.bottom - r.top;
    g_wheel_wnd = CreateWindowExW(0, L"PCificWheelSettings", L"Steering wheel (experimental)", style,
                                  o.left + (o.right - o.left - w) / 2, o.top + (o.bottom - o.top - hh) / 2, w, hh,
                                  g_wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND p = g_wheel_wnd;
    wctl(p, L"STATIC", L"For DirectInput wheels (Logitech, Thrustmaster, Fanatec, Moza, ...). Steering and pedals "
                       L"go straight to the car; wheel buttons work as pad buttons. Experimental: please send the log.",
         SS_LEFT | SS_NOPREFIX, 16, 12, 408, 50, 0);
    g_w_on = wctl(p, L"BUTTON", L"Use a steering wheel", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 70, 300, 22, ID_W_ON);
    struct { const wchar_t* label; const wchar_t* key; const wchar_t* def; HWND* e; int id; const wchar_t* hint; } rows[] = {
        {L"Rotation (degrees)", L"wheel_degrees", L"360", &g_w_deg, ID_W_DEG, L"lock to lock for full steering"},
        {L"Wheel driver range", L"wheel_range", L"900", &g_w_range, ID_W_RANGE, L"degrees set in G HUB / the driver"},
        {L"Centre deadzone (%)", L"wheel_deadzone", L"2", &g_w_dz, ID_W_DZ, L"0 to 30"},
        {L"Pedal curve", L"wheel_pedal_curve", L"1.0", &g_w_curve, ID_W_CURVE, L"1 linear, 2 softer start"},
        {L"Force feedback (%)", L"wheel_ff", L"60", &g_w_ff, ID_W_FF, L"0 turns it off"},
    };
    int y = 104;
    for (auto& row : rows) {
        wctl(p, L"STATIC", row.label, SS_LEFT, 16, y + 3, 140, 20, 0);
        *row.e = wctl(p, L"EDIT", ini_get(row.key, row.def).c_str(), ES_AUTOHSCROLL | WS_TABSTOP | WS_BORDER, 160, y, 70, 24, row.id);
        wctl(p, L"STATIC", row.hint, SS_LEFT | SS_NOPREFIX, 240, y + 3, 190, 20, 0);
        y += 34;
    }
    g_w_log = wctl(p, L"BUTTON", L"Write a wheel log (wheel_log.txt in the game folder)", BS_AUTOCHECKBOX | WS_TABSTOP, 16, y + 2, 330, 22, ID_W_LOG);
    wctl(p, L"BUTTON", L"Show log", BS_PUSHBUTTON | WS_TABSTOP, 350, y, 74, 26, ID_W_SHOWLOG);
    y += 34;
    wctl(p, L"STATIC", L"Axis and button mapping: wheel_axes and wheel_buttons in launcher.ini.", SS_LEFT | SS_NOPREFIX, 16, y, 408, 20, 0);
    wctl(p, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, 260, 330, 78, 28, ID_W_OK);
    wctl(p, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 346, 330, 78, 28, ID_W_CANCEL);
    SendMessageW(g_w_on, BM_SETCHECK, ini_get(L"wheel", L"0") == L"1" ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_w_log, BM_SETCHECK, ini_get(L"wheel_log", L"1") == L"1" ? BST_CHECKED : BST_UNCHECKED, 0);
    EnableWindow(g_wnd, FALSE);
    ShowWindow(p, SW_SHOW);
}

/* ---------------------------------------------------------------- keyboard controls */
/* launcher.ini [keys] (src/keybinds.h): the game reads them at boot, and the
   PCific settings page in the game edits the same keys. Click a key, then
   press the new one. A thread keyboard hook takes that press (and its release)
   before any control sees it, so Space, Enter, Tab and Esc can be bound too. */
enum { ID_K_OK = 600, ID_K_CANCEL, ID_K_DEFAULTS, ID_K_REMOVE, ID_K_FIRST };
static HWND g_keys_wnd, g_k_btn[CELLPAD_KB_COUNT][2], g_k_status, g_k_remove;
static int g_k_bind[CELLPAD_KB_COUNT][2];
static int g_k_cap = -1;                     /* the slot waiting for a key: action * 2 + slot */
static int g_k_cap_vk;                       /* the key taken, swallowed until it is released */
static HHOOK g_k_hook;
enum { WM_APP_KEY = WM_APP + 50 };

static wstring widen(const char* s) { wstring w; while (s && *s) w += (wchar_t)(unsigned char)*s++; return w; }

static wstring key_label(int vk)
{
    char b[16]; const char* n = vk ? kb_display(vk, b, sizeof b) : nullptr;
    return n ? kb_wide(n) : L"-";
}

static void keys_status(const wstring& s) { SetWindowTextW(g_k_status, s.c_str()); }

static void keys_refresh()
{
    for (int a = 0; a < CELLPAD_KB_COUNT; a++)
        for (int j = 0; j < 2; j++)
            SetWindowTextW(g_k_btn[a][j], g_k_cap == a * 2 + j ? L"press a key..." : key_label(g_k_bind[a][j]).c_str());
    EnableWindow(g_k_remove, g_k_cap >= 0);
}

static void keys_unhook()
{
    if (g_k_hook) { UnhookWindowsHookEx(g_k_hook); g_k_hook = nullptr; }
    g_k_cap_vk = 0;
}

static LRESULT CALLBACK keys_hook(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && g_keys_wnd) {
        const bool up = (lp & 0x80000000) != 0;
        const int vk = kb_generic((int)wp);
        if (g_k_cap_vk) {                    /* the bound key: swallow until it is up */
            if (up && vk == g_k_cap_vk) keys_unhook();
            return 1;
        }
        if (!up && g_k_cap >= 0) { g_k_cap_vk = vk; PostMessageW(g_keys_wnd, WM_APP_KEY, (WPARAM)vk, 0); return 1; }
    }
    return CallNextHookEx(g_k_hook, code, wp, lp);
}

static void keys_capture(int slot)
{
    if (g_k_cap == slot) {                   /* the same key again: cancel */
        g_k_cap = -1; keys_unhook(); keys_refresh(); keys_status(L"Not changed.");
        return;
    }
    g_k_cap = slot;
    keys_unhook();
    g_k_hook = SetWindowsHookExW(WH_KEYBOARD, keys_hook, nullptr, GetCurrentThreadId());
    keys_refresh();
    keys_status(L"Press the new key. Click it again to cancel, or Remove to leave it empty.");
}

static void keys_take(int vk)
{
    if (g_k_cap < 0) return;
    const int a = g_k_cap / 2, j = g_k_cap % 2;
    char b[16];
    if (kb_reserved(vk)) keys_status(L"F10 opens the mod menu in the game, so it can't be used.");
    else if (!kb_name(vk, b, sizeof b)) keys_status(L"That key can't be used.");
    else {
        int was;
        kb_assign(g_k_bind, a, j, vk, &was);
        keys_status(was >= 0 ? key_label(vk) + L" was on " + widen(kKbActions[was].label) + L": removed there." : L"");
    }
    g_k_cap = -1;
    keys_refresh();
}

static void keys_close(bool save)
{
    keys_unhook(); g_k_cap = -1;
    if (save) {
        for (int a = 0; a < CELLPAD_KB_COUNT; a++) {
            char v[64]; kb_format_pair(g_k_bind[a], v, sizeof v);
            WritePrivateProfileStringW(L"keys", widen(kKbActions[a].ini).c_str(), widen(v).c_str(), ini().c_str());
        }
        set_status(L"Keyboard controls saved: they apply from the next Play.");
    }
    EnableWindow(g_wnd, TRUE);
    SetForegroundWindow(g_wnd);
    DestroyWindow(g_keys_wnd);
    g_keys_wnd = nullptr;
}

static LRESULT CALLBACK keys_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_KEY: keys_take((int)wp); return 0;
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == ID_K_OK) { keys_close(true); return 0; }
        if (id == ID_K_CANCEL) { keys_close(false); return 0; }
        if (id == ID_K_DEFAULTS) {
            g_k_cap = -1; keys_unhook();
            for (int a = 0; a < CELLPAD_KB_COUNT; a++) { g_k_bind[a][0] = kKbActions[a].def[0]; g_k_bind[a][1] = kKbActions[a].def[1]; }
            keys_refresh(); keys_status(L"All keys are back to the defaults. OK saves them.");
            return 0;
        }
        if (id == ID_K_REMOVE && g_k_cap >= 0) {
            int was; kb_assign(g_k_bind, g_k_cap / 2, g_k_cap % 2, 0, &was);
            g_k_cap = -1; keys_unhook(); keys_refresh(); keys_status(L"");
            return 0;
        }
        if (id >= ID_K_FIRST && id < ID_K_FIRST + CELLPAD_KB_COUNT * 2) { keys_capture(id - ID_K_FIRST); return 0; }
        break;
    }
    case WM_CLOSE: keys_close(false); return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, (GetWindowLongW((HWND)lp, GWL_STYLE) & SS_NOPREFIX) ? C_DIM : C_TEXT);
        SetBkColor(dc, C_BG); SetBkMode(dc, TRANSPARENT);
        return (LRESULT)g_bg_brush;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void keys_settings()
{
    if (g_keys_wnd) { SetForegroundWindow(g_keys_wnd); return; }
    static bool reg;
    if (!reg) {
        WNDCLASSEXW wc = {sizeof wc};
        wc.lpfnWndProc = keys_proc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground = g_bg_brush;
        wc.lpszClassName = L"PCificKeySettings";
        RegisterClassExW(&wc); reg = true;
    }
    for (int a = 0; a < CELLPAD_KB_COUNT; a++) {
        g_k_bind[a][0] = kKbActions[a].def[0]; g_k_bind[a][1] = kKbActions[a].def[1];
        wchar_t v[64];
        GetPrivateProfileStringW(L"keys", widen(kKbActions[a].ini).c_str(), L"", v, 64, ini().c_str());
        char n[64]; int i = 0;
        for (; v[i] && i < 63; i++) n[i] = v[i] < 128 ? (char)v[i] : '?';
        n[i] = 0;
        if (n[0]) kb_parse_pair(n, g_k_bind[a]);
    }
    g_k_cap = -1;
    const int half = (CELLPAD_KB_COUNT + 1) / 2, rh = 30, top = 52, colw = 380;
    const int W = 16 + 2 * colw, H = top + half * rh + 92;
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT r = {0, 0, S(W), S(H)};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    RECT o; GetWindowRect(g_wnd, &o);
    const int w = r.right - r.left, hh = r.bottom - r.top;
    g_keys_wnd = CreateWindowExW(0, L"PCificKeySettings", L"Keyboard controls", style,
                                 o.left + (o.right - o.left - w) / 2, o.top + (o.bottom - o.top - hh) / 2, w, hh,
                                 g_wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND p = g_keys_wnd;
    wctl(p, L"STATIC", L"Click a key, then press the new one. Each action can have two keys. For accelerate, brake and "
                       L"pause the first key also moves through menus (Up, Down, Back). Controllers have their own page.",
         SS_LEFT | SS_NOPREFIX, 16, 10, W - 32, 38, 0);
    for (int a = 0; a < CELLPAD_KB_COUNT; a++) {
        const int x = 16 + (a / half) * colw, y = top + (a % half) * rh;
        wctl(p, L"STATIC", widen(kKbActions[a].label).c_str(), SS_LEFT, x, y + 5, 190, 20, 0);
        for (int j = 0; j < 2; j++)
            g_k_btn[a][j] = wctl(p, L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, x + 196 + j * 84, y, 78, 26, ID_K_FIRST + a * 2 + j);
    }
    const int yb = top + half * rh + 8;
    g_k_status = wctl(p, L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 16, yb, W - 32, 20, 0);
    g_k_remove = wctl(p, L"BUTTON", L"Remove", BS_PUSHBUTTON | WS_TABSTOP, 16, yb + 34, 78, 28, ID_K_REMOVE);
    wctl(p, L"BUTTON", L"Defaults", BS_PUSHBUTTON | WS_TABSTOP, 100, yb + 34, 78, 28, ID_K_DEFAULTS);
    wctl(p, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, W - 16 - 162, yb + 34, 78, 28, ID_K_OK);
    wctl(p, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, W - 16 - 78, yb + 34, 78, 28, ID_K_CANCEL);
    keys_refresh();
    EnableWindow(g_wnd, FALSE);
    ShowWindow(p, SW_SHOW);
}

/* ------------------------------------------------- controller buttons (#22) */
/* launcher.ini [pad]: which physical button does each game button (keybinds.h).
   One list per action; picking a button another action has swaps the two. */
enum { ID_P_OK = 700, ID_P_CANCEL, ID_P_DEFAULTS, ID_P_FIRST };
static HWND g_pad_wnd, g_p_status, g_p_which, g_p_cb[CELLPAD_PB_COUNT];
static int g_p_bind[CELLPAD_PB_COUNT];
static int g_p_kind = -2;                       /* kPbName row of the pad shown; -1 none found */

/* The controller that is plugged in: 1 PlayStation, 2 Nintendo, 0 Xbox (or
   any XInput pad), -1 none. Raw input lists HID pads by vendor, which is how
   the game tells them apart too (ps3recomp pad_host_win.inc); Steam's virtual
   pad (Valve) is skipped, the real one behind it counts. */
static int pad_detect()
{
    int kind = -1;
    UINT n = 0;
    if (GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST)) == 0 && n) {
        std::vector<RAWINPUTDEVICELIST> list(n);
        n = GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST));
        for (UINT i = 0; i < n && n != (UINT)-1; i++) {
            if (list[i].dwType != RIM_TYPEHID) continue;
            RID_DEVICE_INFO di = {}; di.cbSize = sizeof di; UINT sz = sizeof di;
            if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &di, &sz) == (UINT)-1) continue;
            const RID_DEVICE_INFO_HID& h = di.hid;
            if (h.usUsagePage != 1 || (h.usUsage != 4 && h.usUsage != 5)) continue;   /* joystick, gamepad */
            if (h.dwVendorId == 0x054C) return 1;
            if (h.dwVendorId == 0x057E) return 2;
            if (h.dwVendorId != 0x28DE) kind = 0;
        }
    }
    typedef DWORD (WINAPI *XGetState)(DWORD, void*);
    static XGetState xget = [] {
        HMODULE m = LoadLibraryW(L"xinput1_4.dll");
        if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
        return m ? (XGetState)GetProcAddress(m, "XInputGetState") : (XGetState)nullptr;
    }();
    if (xget) for (DWORD u = 0; u < 4; u++) { BYTE st[16]; if (xget(u, st) == 0) return 0; }
    return kind;
}

/* Names in the lists for the pad found (both, "A / Cross", when none is). */
static void pad_names(int kind)
{
    if (kind == g_p_kind) return;
    g_p_kind = kind;
    static const wchar_t* const which[3] = { L"Xbox controller", L"PlayStation controller", L"Nintendo controller" };
    SetWindowTextW(g_p_which, kind >= 0 ? (std::wstring(L"Buttons named for the ") + which[kind] + L" that is plugged in.").c_str()
                                        : L"No controller found: names are Xbox / PlayStation. Plug one in to see its own.");
    for (int r = 0; r < CELLPAD_PB_COUNT; r++) {
        SendMessageW(g_p_cb[r], CB_RESETCONTENT, 0, 0);
        for (int k = 0; k < CELLPAD_PB_COUNT; k++) {
            char nb[48];
            if (kind >= 0) snprintf(nb, sizeof nb, "%s", kPbName[kind][k]); else pb_both_name(k, nb, sizeof nb);
            SendMessageW(g_p_cb[r], CB_ADDSTRING, 0, (LPARAM)widen(nb).c_str());
        }
    }
}
static void pad_btn_name(int phys, char* b, size_t n)
{
    if (g_p_kind >= 0) snprintf(b, n, "%s", kPbName[g_p_kind][phys & 15]); else pb_both_name(phys, b, n);
}

static void pad_refresh()
{
    for (int r = 0; r < CELLPAD_PB_COUNT; r++) SendMessageW(g_p_cb[r], CB_SETCURSEL, g_p_bind[kPbActions[r].bit], 0);
}
static void pad_close(bool save)
{
    if (save) {
        for (const PbAction& a : kPbActions)
            WritePrivateProfileStringW(L"pad", widen(a.ini).c_str(), widen(kPbIni[g_p_bind[a.bit]]).c_str(), ini().c_str());
        set_status(L"Controller buttons saved: they apply from the next Play.");
    }
    KillTimer(g_pad_wnd, 1);
    EnableWindow(g_wnd, TRUE);
    SetForegroundWindow(g_wnd);
    DestroyWindow(g_pad_wnd);
    g_pad_wnd = nullptr;
}
static LRESULT CALLBACK pad_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == ID_P_OK) { pad_close(true); return 0; }
        if (id == ID_P_CANCEL) { pad_close(false); return 0; }
        if (id == ID_P_DEFAULTS) { pb_defaults(g_p_bind); pad_refresh(); SetWindowTextW(g_p_status, L"All buttons are back to the defaults. OK saves them."); return 0; }
        if (id >= ID_P_FIRST && id < ID_P_FIRST + CELLPAD_PB_COUNT && HIWORD(wp) == CBN_SELCHANGE) {
            const int r = id - ID_P_FIRST, phys = (int)SendMessageW((HWND)lp, CB_GETCURSEL, 0, 0);
            if (phys < 0) return 0;
            const int other = pb_assign(g_p_bind, kPbActions[r].bit, phys);
            pad_refresh();
            char b[48]; pad_btn_name(phys, b, sizeof b);
            SetWindowTextW(g_p_status, other >= 0 ? (widen(b) + L" was on " + widen(kPbActions[pb_row(other)].label) + L": swapped.").c_str() : L"");
            return 0;
        }
        break;
    }
    case WM_TIMER: {                           /* a pad plugged in or out: rename */
        bool open = false;
        for (HWND cb : g_p_cb) open |= SendMessageW(cb, CB_GETDROPPEDSTATE, 0, 0) != 0;
        const int k = pad_detect();
        if (!open && k != g_p_kind) { pad_names(k); pad_refresh(); }
        return 0;
    }
    case WM_CLOSE: pad_close(false); return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, (GetWindowLongW((HWND)lp, GWL_STYLE) & SS_NOPREFIX) ? C_DIM : C_TEXT);
        SetBkColor(dc, C_BG); SetBkMode(dc, TRANSPARENT);
        return (LRESULT)g_bg_brush;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static void pad_settings()
{
    if (g_pad_wnd) { SetForegroundWindow(g_pad_wnd); return; }
    static bool reg;
    if (!reg) {
        WNDCLASSEXW wc = {sizeof wc};
        wc.lpfnWndProc = pad_proc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground = g_bg_brush;
        wc.lpszClassName = L"PCificPadSettings";
        RegisterClassExW(&wc); reg = true;
    }
    pb_defaults(g_p_bind);
    int b[CELLPAD_PB_COUNT]; pb_defaults(b);
    for (const PbAction& a : kPbActions) {
        wchar_t v[32];
        GetPrivateProfileStringW(L"pad", widen(a.ini).c_str(), L"", v, 32, ini().c_str());
        char n[32]; int i = 0;
        for (; v[i] && i < 31; i++) n[i] = v[i] < 128 ? (char)v[i] : '?';
        n[i] = 0;
        const int phys = n[0] ? pb_parse(n) : -1;
        if (phys >= 0) b[a.bit] = phys;
    }
    if (pb_valid(b)) memcpy(g_p_bind, b, sizeof b);
    const int half = CELLPAD_PB_COUNT / 2, rh = 30, top = 52, colw = 380;
    const int W = 16 + 2 * colw, H = top + half * rh + 92;
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT r = {0, 0, S(W), S(H)};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    RECT o; GetWindowRect(g_wnd, &o);
    const int w = r.right - r.left, hh = r.bottom - r.top;
    g_pad_wnd = CreateWindowExW(0, L"PCificPadSettings", L"Controller buttons", style,
                                o.left + (o.right - o.left - w) / 2, o.top + (o.bottom - o.top - hh) / 2, w, hh,
                                g_wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND p = g_pad_wnd;
    wctl(p, L"STATIC", L"Pick a button for each action; picking one that is in use swaps the two. Sticks stay as they are.",
         SS_LEFT | SS_NOPREFIX, 16, 6, W - 32, 20, 0);
    g_p_which = wctl(p, L"STATIC", L"", SS_LEFT, 16, 26, W - 32, 20, 0);
    for (int a = 0; a < CELLPAD_PB_COUNT; a++) {
        const int x = 16 + (a / half) * colw, y = top + (a % half) * rh;
        wctl(p, L"STATIC", widen(kPbActions[a].label).c_str(), SS_LEFT, x, y + 5, 190, 20, 0);
        g_p_cb[a] = wctl(p, WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, x + 196, y, 162, 400, ID_P_FIRST + a);
    }
    g_p_kind = -2;
    pad_names(pad_detect());
    SetTimer(p, 1, 1000, nullptr);
    const int yb = top + half * rh + 8;
    g_p_status = wctl(p, L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 16, yb, W - 32, 20, 0);
    wctl(p, L"BUTTON", L"Defaults", BS_PUSHBUTTON | WS_TABSTOP, 16, yb + 34, 78, 28, ID_P_DEFAULTS);
    wctl(p, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, W - 16 - 162, yb + 34, 78, 28, ID_P_OK);
    wctl(p, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, W - 16 - 78, yb + 34, 78, 28, ID_P_CANCEL);
    pad_refresh();
    EnableWindow(g_wnd, FALSE);
    ShowWindow(p, SW_SHOW);
}

/* Controls...: a small menu, keyboard or controller, and which player the
   keyboard is beside controllers (launcher.ini kb_player, read by the game). */
static void controls_menu(HWND btn)
{
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"Keyboard keys...");
    AppendMenuW(m, MF_STRING, 2, L"Controller buttons...");
    HMENU kp = CreatePopupMenu();
    const int cur = std::clamp(_wtoi(ini_get(L"kb_player", L"0").c_str()), 0, 4);
    static const wchar_t* const kpn[5] = { L"Auto (after the controllers)", L"Player 1", L"Player 2", L"Player 3", L"Player 4" };
    for (int i = 0; i < 5; i++) AppendMenuW(kp, MF_STRING | (i == cur ? MF_CHECKED : 0), 10 + i, kpn[i]);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)kp, L"Keyboard player");
    RECT r; GetWindowRect(btn, &r);
    const int pick = TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY, r.left, r.bottom, 0, g_wnd, nullptr);
    DestroyMenu(m);
    if (pick == 1) keys_settings();
    else if (pick == 2) pad_settings();
    else if (pick >= 10 && pick <= 14) {
        ini_set(L"kb_player", std::to_wstring(pick - 10));
        set_status(pick == 10 ? L"Keyboard player: auto." : (L"Keyboard player: player " + std::to_wstring(pick - 10) + L".").c_str());
    }
}

/* ---------------------------------------------------------------- graphics */
/* launcher.ini gfx_*: the game's mod loader edits its quality file
   (scripts/viewportquality.xml) with them at boot (src/mods/mod_loader.cpp).
   The PCific settings page in the game shows the same settings. */
enum { ID_G_OK = 500, ID_G_CANCEL, ID_G_DEFAULTS, ID_G_FIRST };
struct GfxRow { const wchar_t* label; const wchar_t* key; int def; int nopt; const wchar_t* opts[4]; const wchar_t* hint; };
static const GfxRow kGfx[] = {
    { L"Shadows", L"gfx_shadows", 2, 4, { L"Low", L"Medium", L"High", L"Ultra" }, L"Lower runs faster on a Steam Deck. Ultra is sharper." },
    { L"Effects", L"gfx_effects", 2, 3, { L"Low", L"Medium", L"High" }, L"Smoke, dust, mud spray and rain." },
    { L"Detail distance", L"gfx_detail", 2, 4, { L"Low", L"Medium", L"High", L"Ultra" }, L"Ultra needs a fast CPU." },
    { L"Motion blur", L"gfx_motion_blur", 1, 2, { L"Off", L"On" }, L"Blur at high speed." },
    { L"Debris", L"gfx_debris", 1, 2, { L"Off", L"On" }, L"Flying wreckage from crashes." },
    /* Camera (mod loader cam_*): the game's own chase camera tuning, edited when Off. */
    { L"Camera shake", L"cam_shake", 1, 2, { L"Off", L"On" }, L"Shakes at speed and when boosting." },
    { L"Camera zoom", L"cam_zoom", 1, 2, { L"Off", L"On" }, L"Off holds the wide boost view." },
};
static const int N_GFX = (int)(sizeof kGfx / sizeof kGfx[0]);
static HWND g_gfx_wnd, g_gfx_cb[N_GFX];

static void gfx_close(bool save)
{
    if (save) {
        for (int i = 0; i < N_GFX; i++)
            ini_set(kGfx[i].key, std::to_wstring(std::max(0, (int)SendMessageW(g_gfx_cb[i], CB_GETCURSEL, 0, 0))));
        set_status(L"Graphics saved: they apply from the next Play.");
    }
    EnableWindow(g_wnd, TRUE);
    SetForegroundWindow(g_wnd);
    DestroyWindow(g_gfx_wnd);
    g_gfx_wnd = nullptr;
}

static LRESULT CALLBACK gfx_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_G_OK: gfx_close(true); return 0;
        case ID_G_CANCEL: gfx_close(false); return 0;
        case ID_G_DEFAULTS:
            for (int i = 0; i < N_GFX; i++) SendMessageW(g_gfx_cb[i], CB_SETCURSEL, kGfx[i].def, 0);
            return 0;
        }
        break;
    case WM_CLOSE: gfx_close(false); return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, GetDlgCtrlID((HWND)lp) == 0 && (GetWindowLongW((HWND)lp, GWL_STYLE) & SS_NOPREFIX) ? C_DIM : C_TEXT);
        SetBkColor(dc, C_BG); SetBkMode(dc, TRANSPARENT);
        return (LRESULT)g_bg_brush;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void gfx_settings()
{
    if (g_gfx_wnd) { SetForegroundWindow(g_gfx_wnd); return; }
    static bool reg;
    if (!reg) {
        WNDCLASSEXW wc = {sizeof wc};
        wc.lpfnWndProc = gfx_proc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground = g_bg_brush;
        wc.lpszClassName = L"PCificGraphicsSettings";
        RegisterClassExW(&wc); reg = true;
    }
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const int ch = 64 + N_GFX * 36 + 56;
    RECT r = {0, 0, S(440), S(ch)};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    RECT o; GetWindowRect(g_wnd, &o);
    const int w = r.right - r.left, hh = r.bottom - r.top;
    g_gfx_wnd = CreateWindowExW(0, L"PCificGraphicsSettings", L"Graphics", style,
                                o.left + (o.right - o.left - w) / 2, o.top + (o.bottom - o.top - hh) / 2, w, hh,
                                g_wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND p = g_gfx_wnd;
    wctl(p, L"STATIC", L"High is the game as it was made; lower helps a slow PC or a Steam Deck. "
                       L"From the next Play. Also in the game: Options, Settings.",
         SS_LEFT | SS_NOPREFIX, 16, 12, 408, 44, 0);
    int y = 64;
    for (int i = 0; i < N_GFX; i++) {
        const GfxRow& g = kGfx[i];
        wctl(p, L"STATIC", g.label, SS_LEFT, 16, y + 4, 110, 20, 0);
        g_gfx_cb[i] = wctl(p, WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 128, y, 96, 200, ID_G_FIRST + i);
        for (int k = 0; k < g.nopt; k++) SendMessageW(g_gfx_cb[i], CB_ADDSTRING, 0, (LPARAM)g.opts[k]);
        const int v = std::clamp(_wtoi(ini_get(g.key, std::to_wstring(g.def).c_str()).c_str()), 0, g.nopt - 1);
        SendMessageW(g_gfx_cb[i], CB_SETCURSEL, v, 0);
        /* A hint too long for one line gets two, centred on the row. */
        HWND hint = wctl(p, L"STATIC", g.hint, SS_LEFT | SS_NOPREFIX, 234, y + 4, 196, 20, 0);
        HDC dc = GetDC(hint);
        HGDIOBJ of = SelectObject(dc, (HGDIOBJ)SendMessageW(hint, WM_GETFONT, 0, 0));
        RECT tr = {0, 0, S(196), 0};
        DrawTextW(dc, g.hint, -1, &tr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, of);
        ReleaseDC(hint, dc);
        if (tr.bottom > S(20)) SetWindowPos(hint, nullptr, S(234), S(y + 12) - tr.bottom / 2, S(196), tr.bottom, SWP_NOZORDER);
        y += 36;
    }
    y += 12;
    wctl(p, L"BUTTON", L"Defaults", BS_PUSHBUTTON | WS_TABSTOP, 16, y, 78, 28, ID_G_DEFAULTS);
    wctl(p, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, 260, y, 78, 28, ID_G_OK);
    wctl(p, L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 346, y, 78, 28, ID_G_CANCEL);
    EnableWindow(g_wnd, FALSE);
    ShowWindow(p, SW_SHOW);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        g_wnd = h;
        create_controls();
        reload(-1);
        show_page(g_page);
        update_volume_text();
        g_game_running = game_running();
        update_buttons();
        set_status(g_game_running ? L"The game is running. Mods and cheats unlock when it closes."
                                  : !is_file(g_root + L"\\build\\MotorStormPR.exe")
                                        ? (disc_known() ? L"Not built yet: press Build game." : L"Not built yet: press Build game. It asks for your disc (.iso or folder).")
                                  : game_build_stale() ? STALE_MSG : L"Ready to play.");
        SetTimer(h, TIMER_WATCH, 1000, nullptr);
        return 0;
    case WM_TIMER: {
        bool r = game_running();
        if (r != g_game_running) {
            g_game_running = r;
            if (r) { g_launching = false; set_status(L"The game is running. F10 in game toggles mods and cheats."); }
            else { set_status(L"The game closed."); reload(selected(g_mods_lv)); if (g_page == PAGE_SAVES) saves_refresh(); if (g_page == PAGE_TROPHIES) trophies_refresh(); }
            update_buttons();
        }
        return 0;
    }
    case WM_HSCROLL:
        if ((HWND)lp == g_volume) { update_volume_text(); save_choice(ID_VOLUME); }
        return 0;
    case WM_NOTIFY: {
        NMHDR* n = (NMHDR*)lp;
        if (n->code == LVN_ITEMCHANGING && !g_filling && (g_busy || g_launching || g_game_running) &&
            (n->hwndFrom == g_mods_lv || n->hwndFrom == g_cheats_lv)) {
            NMLISTVIEW* v = (NMLISTVIEW*)lp;
            if ((v->uChanged & LVIF_STATE) && ((v->uNewState ^ v->uOldState) & LVIS_STATEIMAGEMASK)) return TRUE;
        }
        if (n->code == LVN_ITEMCHANGED && !g_filling && n->hwndFrom == g_tr_lv) {
            trophies_select(selected(g_tr_lv));
            return 0;
        }
        if (n->code == LVN_ITEMCHANGED && !g_filling && n->hwndFrom == g_sv_lv) {
            EnableWindow(g_sv_btn[5], !g_game_running && !g_launching && !g_busy && selected(g_sv_lv) >= 0);
            return 0;
        }
        if (n->code == LVN_ITEMCHANGED && !g_filling) {
            NMLISTVIEW* v = (NMLISTVIEW*)lp;
            bool check_changed = (v->uChanged & LVIF_STATE) && ((v->uNewState ^ v->uOldState) & LVIS_STATEIMAGEMASK) && v->uOldState & LVIS_STATEIMAGEMASK;
            if (n->hwndFrom == g_mods_lv) {
                if (check_changed && v->iItem < (int)g_mods.size()) {
                    g_mods[v->iItem].enabled = ListView_GetCheckState(g_mods_lv, v->iItem) != 0;
                    save_or_warn();
                    int sel = selected(g_mods_lv);
                    PostMessageW(h, WM_COMMAND, MAKEWPARAM(0xFFFF, 0), sel);   /* refill after the notification */
                }
                if ((v->uChanged & LVIF_STATE) && ((v->uNewState ^ v->uOldState) & LVIS_SELECTED)) { update_desc(); update_buttons(); }
            } else if (n->hwndFrom == g_cheats_lv) {
                if (check_changed && v->iItem < (int)g_cheat_rows.size()) {
                    auto rc = g_cheat_rows[v->iItem];
                    g_mods[rc.first].cheats[rc.second].on = ListView_GetCheckState(g_cheats_lv, v->iItem) != 0;
                    save_or_warn();
                }
                if ((v->uChanged & LVIF_STATE) && (v->uNewState & LVIS_SELECTED) && v->iItem < (int)g_cheat_rows.size()) {
                    auto rc = g_cheat_rows[v->iItem];
                    const string& d = g_mods[rc.first].cheats[rc.second].desc;
                    SetWindowTextW(g_cheat_desc, W(d.empty() ? "(no description)" : d).c_str());
                }
            }
        }
        return 0;
    }
    case WM_COMMAND:
        if (saves_command(LOWORD(wp))) return 0;
        if (trophies_command(LOWORD(wp))) return 0;
        switch (LOWORD(wp)) {
        case ID_TAB0: case ID_TAB1: case ID_TAB2: case ID_TAB3: show_page(LOWORD(wp) - ID_TAB0); break;
        case 0xFFFF: fill_mods((int)lp); update_desc(); update_buttons(); break;
        case ID_UP: move_mod(-1); break;
        case ID_DOWN: move_mod(+1); break;
        case ID_BUILD: { int i = selected(g_mods_lv); if (i >= 0 && !g_mods[i].build_script.empty()) start_builds({i}, false); break; }
        case ID_BUILD_ALL: {
            std::vector<int> v;
            for (int i = 0; i < (int)g_mods.size(); i++) if (g_mods[i].enabled && needs_build(g_mods[i])) v.push_back(i);
            if (!v.empty()) start_builds(v, false);
            break;
        }
        case ID_FOLDER: open_path(h, g_mods_dir); break;
        case ID_MONITOR: case ID_RES: case ID_LANG:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                save_choice(LOWORD(wp));
                if (LOWORD(wp) == ID_MONITOR) fill_vsync(_wtoi(ini_get(L"vsync", L"1").c_str()));   /* its own rates */
            }
            break;
        case ID_VSYNC: if (HIWORD(wp) == CBN_SELCHANGE) save_choice(ID_VSYNC); break;
        case ID_FXC: case ID_LOGO: case ID_FULLSCREEN: save_choice(LOWORD(wp)); break;
        case ID_FPS:
            if (HIWORD(wp) == CBN_SELCHANGE)
            {
                save_choice(ID_FPS);
                const bool f60 = SendMessageW(g_fps, CB_GETCURSEL, 0, 0) != 1;
                set_status(f60 ? L"60+ FPS is experimental." : L"30 FPS: steady.");
                if (f60) post_log(wstring(L"\r\n") + FPS60_WARN + L"\r\n");
            }
            break;
        case ID_PLAY: play(); break;
        case ID_BUILD_GAME: build_game(); break;
        case ID_DISC: choose_disc(); break;
        case ID_WHEEL: wheel_settings(); break;
        case ID_KEYS: controls_menu((HWND)lp); break;
        case ID_GFX: gfx_settings(); break;
        case ID_LAST_LOG: {
            wstring d = last_run_dir();
            if (d.empty()) set_status(L"No game logs yet: they appear in analysis\\play60\\ after Play.");
            else open_path(h, d);
            break;
        }
        case ID_DISCORD: open_path(h, DISCORD_URL); break;
        case ID_UPDATE: open_path(h, UPDATE_PAGE); break;
        case ID_UPDCHK: {
            const bool on = SendMessageW(g_updchk, BM_GETCHECK, 0, 0) == BST_CHECKED;
            ini_set(L"update_check", on ? L"1" : L"0");
            if (on) update_start(); else ShowWindow(g_update, SW_HIDE);
            break;
        }
        }
        return 0;
    case WM_APP_LOG: { wstring* s = (wstring*)lp; log_text(*s); delete s; return 0; }
    case WM_APP_UPDATE: {
        wstring* v = (wstring*)lp;
        if (SendMessageW(g_updchk, BM_GETCHECK, 0, 0) == BST_CHECKED) {
            if (!IsWindowVisible(g_update)) post_log(L"Version " + *v + L" is out: " UPDATE_PAGE L"\r\n");
            SetWindowTextW(g_update, (L"Get version " + *v).c_str());
            ShowWindow(g_update, SW_SHOW);
        }
        delete v;
        return 0;
    }
    case WM_APP_TASK_DONE:
        g_busy = false;
        reload(selected(g_mods_lv));
        set_status(wp ? L"Build finished." : L"Build failed: see the log above.");
        if (wp && lp) play();
        return 0;
    case WM_APP_LAUNCH_DONE:
        g_launching = false;
        load_settings();
        update_volume_text();
        if (wp != 0 && !g_game_running) {
            wstring d = last_run_dir(), err = d.empty() ? L"" : file_text(d + L"\\startup-error.txt");
            if (!err.empty()) log_text(L"== Startup error:\r\n" + err);
            log_text(L"== The game did not start (exit code " + std::to_wstring((int)wp) + L"). Press Open last log for the full logs.\r\n");
            set_status(L"The game did not start: see the log above.");
        }
        update_buttons();
        return 0;
    case WM_APP_ASK_VS:
        return MessageBoxW(h, L"Building the game needs Microsoft's C++ tools (Visual Studio Build Tools 2022), and they are not installed.\n\n"
                              L"Download and install them now? They are free. It downloads about 4 GB, needs 10 GB on your Windows drive, "
                              L"and Windows asks for administrator permission.\n\nYes accepts Microsoft's license for them:\n"
                              L"https://visualstudio.microsoft.com/license-terms/",
                           L"PCific Rift Recomp", MB_YESNO | MB_ICONQUESTION) == IDYES;
    case WM_APP_GAME_BUILT:
        g_busy = false;
        set_status(!wp ? (lp ? L"That did not work: see the log above." : L"Game build failed: see the log above.") : game_build_stale() ? STALE_MSG : lp ? L"The game disc is set. Ready to play." : L"Game build finished.");
        update_buttons();
        return 0;
    case WM_GETMINMAXINFO: {
        RECT r = {0, 0, S(WID), S(H + BAN)};
        AdjustWindowRectEx(&r, GetWindowLongW(h, GWL_STYLE), FALSE, 0);
        ((MINMAXINFO*)lp)->ptMinTrackSize = {r.right - r.left, r.bottom - r.top};
        ((MINMAXINFO*)lp)->ptMaxTrackSize = {r.right - r.left, r.bottom - r.top};
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        if (g_banner) {
            BITMAP bm; GetObjectW(g_banner, sizeof bm, &bm);
            HDC mem = CreateCompatibleDC(dc); HGDIOBJ old = SelectObject(mem, g_banner);
            SetStretchBltMode(dc, HALFTONE); SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchBlt(dc, S(10), S(4), S(WID - 20), S(96), mem, 0, 0, bm.bmWidth * (WID - 20) / 760, bm.bmHeight, SRCCOPY);   /* its left part: the logo */
            SelectObject(mem, old); DeleteDC(mem);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT:
        if ((HWND)lp == g_name) { SetTextColor((HDC)wp, C_TEXT); SetBkColor((HDC)wp, C_FIELD); return (LRESULT)g_field_brush; }
        break;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HWND c = (HWND)lp; HDC dc = (HDC)wp;
        if (c == g_log) { SetTextColor(dc, C_TEXT); SetBkColor(dc, C_FIELD); return (LRESULT)g_field_brush; }
        bool group = msg == WM_CTLCOLORSTATIC && ((GetWindowLongW(c, GWL_STYLE) & 0xF) == BS_GROUPBOX || g_title.count(c));
        SetTextColor(dc, group ? C_LAVA : g_dim.count(c) ? C_DIM : C_TEXT);
        SetBkColor(dc, C_BG); SetBkMode(dc, group ? OPAQUE : TRANSPARENT);
        return (LRESULT)g_bg_brush;
    }
    case WM_DRAWITEM: {
        DRAWITEMSTRUCT* d = (DRAWITEMSTRUCT*)lp;
        for (int i = 0; i < N_PAGES; i++) if (d->hwndItem == g_tab[i]) {
            /* A tab: the open one on the field colour with a lava bar under it. */
            RECT r = d->rcItem;
            const bool on = i == g_page;
            HBRUSH bg = CreateSolidBrush(on ? C_FIELD : C_BG); FillRect(d->hDC, &r, bg); DeleteObject(bg);
            RECT bar = {r.left, r.bottom - S(3), r.right, r.bottom};
            HBRUSH lava = CreateSolidBrush(on ? C_LAVA : RGB(70, 52, 50)); FillRect(d->hDC, &bar, lava); DeleteObject(lava);
            wchar_t t[64]; GetWindowTextW(d->hwndItem, t, 64);
            SetBkMode(d->hDC, TRANSPARENT);
            SetTextColor(d->hDC, on ? C_LAVA_HOT : (d->itemState & ODS_SELECTED) ? C_TEXT : C_DIM);
            DrawTextW(d->hDC, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (d->itemState & ODS_FOCUS) { InflateRect(&r, -4, -4); DrawFocusRect(d->hDC, &r); }
            return TRUE;
        }
        if (d->hwndItem != g_play && d->hwndItem != g_update) break;
        bool off = d->itemState & ODS_DISABLED, down = d->itemState & ODS_SELECTED;
        RECT r = d->rcItem;
        /* Lava gradient: hot top, deep orange bottom. */
        TRIVERTEX v[2] = {{r.left, r.top, 0, 0, 0, 0}, {r.right, r.bottom, 0, 0, 0, 0}};
        COLORREF a = off ? RGB(80, 64, 60) : down ? C_LAVA : C_LAVA_HOT, b = off ? RGB(60, 46, 44) : down ? RGB(200, 70, 10) : C_LAVA;
        v[0].Red = GetRValue(a) << 8; v[0].Green = GetGValue(a) << 8; v[0].Blue = GetBValue(a) << 8;
        v[1].Red = GetRValue(b) << 8; v[1].Green = GetGValue(b) << 8; v[1].Blue = GetBValue(b) << 8;
        GRADIENT_RECT gr = {0, 1};
        GradientFill(d->hDC, v, 2, &gr, 1, GRADIENT_FILL_RECT_V);
        wchar_t t[64]; GetWindowTextW(d->hwndItem, t, 64);
        SetBkMode(d->hDC, TRANSPARENT);
        SetTextColor(d->hDC, off ? C_DIM : RGB(30, 12, 8));
        DrawTextW(d->hDC, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (d->itemState & ODS_FOCUS) { InflateRect(&r, -4, -4); DrawFocusRect(d->hDC, &r); }
        return TRUE;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* The project root holds tools\play60.ps1: next to the exe or a folder above it (build\). */
static wstring find_root()
{
    wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
    wstring d = p;
    for (int i = 0; i < 4; i++) {
        d = d.substr(0, d.find_last_of(L'\\'));
        if (is_file(d + L"\\tools\\play60.ps1")) return d;
        if (d.find(L'\\') == wstring::npos) break;
    }
    return L"";
}

/* ---------------------------------------------------------------- RecompLauncher */
/* Run cmd with this process's own standard handles (the pipes RecompLauncher reads) and no window. */
static DWORD run_inherited(const wstring& cmd)
{
    STARTUPINFOW si = {sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi = {};
    wstring c = cmd;
    if (!CreateProcessW(nullptr, &c[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi)) return 2;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return code;
}

static wstring env(const wchar_t* n)
{
    wchar_t b[512]; DWORD k = GetEnvironmentVariableW(n, b, 512);
    return k && k < 512 ? b : L"";
}

/* --prepare: RecompLauncher's setup step. Builds the game (installer\windows\build_game.ps1) with no
 * window, printing "progress" lines; when this release is already built it says so and stops.
 *   --disc=<.iso, disc folder or PS3_DISC.SFB>   left out when rebuilding from what was kept
 *   --eboot=<EBOOT.elf>  --install-vs  --background */
static int cli_prepare(int argc, wchar_t** argv)
{
    wstring cmd = powershell_exe() + L" -NoProfile -ExecutionPolicy Bypass -File \"" + g_root +
                  L"\\installer\\windows\\build_game.ps1\" -Machine -IfNeeded";
    for (int i = 1; i < argc; i++) {
        wstring a = argv[i];
        if (!a.compare(0, 7, L"--disc=") && a.size() > 7) cmd += L" -Disc " + quoted(a.substr(7));
        else if (!a.compare(0, 8, L"--eboot=") && a.size() > 8) cmd += L" -Eboot " + quoted(a.substr(8));
        else if (a == L"--install-vs") cmd += L" -InstallVs";
        else if (a == L"--background") cmd += L" -Background";
    }
    return (int)run_inherited(cmd);
}

/* Play straight away with launcher.ini's settings (RecompLauncher's Play, or --play), waiting for the
 * game to close so the launcher knows when to back up the save. */
static int cli_play()
{
    if (!is_file(g_root + L"\\build\\MotorStormPR.exe")) return 3;   /* recomplauncher.json exit_codes */
    if (game_running()) return 4;
    /* A disc folder is played from where it is (an .iso's data is copied into game\disc): moved or
     * deleted, say so rather than failing inside play60.ps1. */
    if (!is_file(g_root + L"\\game\\disc\\PS3_GAME\\USRDIR\\EBOOT.BIN")) {
        string line;
        if (FILE* f = _wfopen((g_root + L"\\disc.txt").c_str(), L"rb")) {
            char b[1024] = {}; if (fgets(b, sizeof b, f)) line = b; fclose(f);
        }
        if (line.size() >= 3 && (unsigned char)line[0] == 0xEF) line.erase(0, 3);   /* UTF-8 BOM */
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const wstring d = W(line);
        const bool iso = d.size() > 4 && !_wcsicmp(d.c_str() + d.size() - 4, L".iso");
        if (!d.empty() && !iso && !is_file(d + L"\\PS3_GAME\\USRDIR\\EBOOT.BIN")) return 5;   /* exit_codes */
    }
    wheel_env();
    backup_save(L"before Play");
    const int fps = ini_get(L"fps", L"60") == L"30" ? 30 : 60;
    const int vol = std::clamp(_wtoi(ini_get(L"volume", L"100").c_str()), 0, 100);
    const wchar_t* const res = kResVal[res_index(ini_get(L"res_scale", L"1"))];
    const int o3 = ini_get(L"fxc_o3", L"1") == L"0" ? 0 : 1;
    const int logo = ini_get(L"recomp_logo", L"1") == L"0" ? 0 : 1;
    /* Big Picture mode is played from the couch: full screen. */
    const int fs = ini_get(L"fullscreen", L"0") == L"1" || env(L"RECOMPLAUNCHER_MODE") == L"bigpicture" ? 1 : 0;
    const wstring display = ini_get(L"display", L"");
    /* Split screen on several monitors, the last answer to the in-game question
     * (src/settings_menu.cpp): the game starts at a higher resolution for the bigger
     * views (ps3recomp/libs/video/rsx_multiscreen.inc). */
    SetEnvironmentVariableW(L"MS_MULTISCREEN", ini_get(L"multiscreen", L"0") == L"1" ? L"1" : nullptr);
    wstring cmd = powershell_exe() + L" -NoProfile -ExecutionPolicy Bypass -File \"" + g_root + L"\\tools\\play60.ps1\" -Volume " +
                  std::to_wstring(vol) + L" -Fps " + std::to_wstring(fps) + L" -ResScale " + res +
                  L" -FxcO3 " + std::to_wstring(o3) + L" -RecompLogo " + std::to_wstring(logo) + L" -Fullscreen " + std::to_wstring(fs) +
                  L" -VSync " + std::to_wstring(std::clamp(_wtoi(ini_get(L"vsync", L"1").c_str()), 0, 4));
    if (!display.empty()) cmd += L" -Display " + display;
    return (int)run_inherited(cmd);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
    g_root = find_root();
    g_wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool prepare = false, play_now = false, window = false;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--prepare")) prepare = true;
        else if (!wcscmp(argv[i], L"--play")) play_now = true;
        else if (!wcscmp(argv[i], L"--window")) window = true;
    }
    if (g_root.empty()) {
        if (prepare || play_now) return 2;
        MessageBoxW(nullptr, L"Put MotorStormLauncher.exe in the MotorStorm PCific Rift folder (next to play.bat).", L"PCific Rift Recomp", MB_ICONERROR);
        return 1;
    }
    g_mods_dir = g_root + L"\\mods";
    SetEnvironmentVariableW(L"PYTHONIOENCODING", L"utf-8");
    SetEnvironmentVariableW(L"PYTHONUTF8", L"1");
    if (prepare) return cli_prepare(argc, argv);
    /* Started by RecompLauncher: its game page has the settings, so Play goes straight to the game.
     * --window opens this window instead (the launcher's "Mods and cheats window" setting). */
    if (play_now || (env(L"RECOMPLAUNCHER") == L"1" && !window)) return cli_play();

    OleInitialize(nullptr);   /* the Import folder picker (SHBrowseForFolder, new dialog style) */
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    g_scale = GetDpiForSystem() / 96.0;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    /* Fit the screen: at high scaling (a 4K screen at 300% is 1280x720 logical) the layout was
     * taller than the work area and the Play button fell off the bottom (issue #5). Shrink the
     * layout and the fonts together until the window fits. */
    double fit = 1;
    RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    {
        RECT f = {0, 0, 100, 100}; AdjustWindowRectEx(&f, style, FALSE, 0);
        const double fw = (f.right - f.left) - 100, fh = (f.bottom - f.top) - 100;
        const double sw = ((wa.right - wa.left) - fw) / (double)WID, sh = ((wa.bottom - wa.top) - fh) / (double)(H + BAN);
        const double s = sw < sh ? sw : sh;
        if (s > 0.3 && s < g_scale) { fit = s / g_scale; g_scale = s; }
    }
    NONCLIENTMETRICSW ncm = {sizeof ncm};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    ncm.lfMessageFont.lfHeight = (LONG)(ncm.lfMessageFont.lfHeight * fit);
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW b = ncm.lfMessageFont; b.lfWeight = FW_SEMIBOLD;
    g_bold = CreateFontIndirectW(&b);
    LOGFONTW big = b; big.lfWeight = FW_BOLD; big.lfHeight = big.lfHeight * 3 / 2;
    g_big = CreateFontIndirectW(&big);
    g_bg_brush = CreateSolidBrush(C_BG); g_field_brush = CreateSolidBrush(C_FIELD);

    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_bg_brush;
    wc.lpszClassName = L"MotorStormLauncher";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!wc.hIconSm) wc.hIconSm = wc.hIcon;
    g_banner = (HBITMAP)LoadImageW(inst, MAKEINTRESOURCEW(2), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    RegisterClassExW(&wc);

    RECT r = {0, 0, S(WID), S(H + BAN)};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    int wx = CW_USEDEFAULT, wy = CW_USEDEFAULT;   /* shrunk to fit: centre it, or the default spot can still clip it */
    if (fit < 1) { wx = wa.left + ((wa.right - wa.left) - (r.right - r.left)) / 2; wy = wa.top + ((wa.bottom - wa.top) - (r.bottom - r.top)) / 2; }
    /* The version in the title (version.txt, written by the installer), so a player can tell which one they have. */
    wstring title = L"PCific Rift Recomp";
    { auto v = read_lines(g_root + L"\\version.txt"); if (!v.empty() && !trim(v[0]).empty()) title += L"  " + W(trim(v[0])) + L" beta"; }
    HWND h = CreateWindowExW(0, wc.lpszClassName, title.c_str(), style, wx, wy,
                             r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    ShowWindow(h, show);
    update_start();
    /* Linux: say at once when the helper is missing, rather than after a Build game press times out.
     * Any helper answers a request, an unknown verb included (exit code 2). */
    if (g_wine)
        CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            if (run_unix(L"ping", L"", true, 3000) == (DWORD)-1) {
                post_log(no_helper_text());
                set_status(L"Started without the Linux helper: see the log for how to start the launcher.");
            }
            return 0; }, nullptr, 0, nullptr));
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        if (IsDialogMessageW(h, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
