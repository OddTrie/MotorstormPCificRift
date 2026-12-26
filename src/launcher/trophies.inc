/* The Trophies page: every trophy with its icon, grade and the day it was earned,
 * and an import of the trophies earned in RPCS3.
 *
 * Names, details and icons come from the player's own disc: its TROPHY.TRP, read
 * from game\disc or from the copy the game keeps in gamedata\trophies once it has
 * run (the ISO case). What is earned is gamedata\trophies\NPWR00214.json, written
 * by the game (ps3recomp/libs/network/sceNpTrophy.c):
 *   { "trophies": [ { "id": N, "timestamp": T }, ... ] }   T: Unix seconds
 *
 * RPCS3 keeps what is earned in dev_hdd0\home\<user>\trophy\NPWR00214_00\TROPUSR.DAT. */
#include <wincodec.h>
#include <time.h>
#include "../trophy_rules.h"
#pragma comment(lib, "windowscodecs.lib")

static const char* kTrophyComm = "NPWR00214";

struct TrophyRow { int id = 0; wstring name, detail; int grade = 4; bool hidden = false; int pid = -1; uint32_t png_off = 0, png_size = 0; };
static std::vector<TrophyRow> g_tr;         /* the set, in id order */
static string g_trp;                        /* TROPHY.TRP's bytes */
static std::map<int, uint64_t> g_tr_got;    /* earned: id -> Unix seconds */

static uint32_t tr_be32(const string& s, size_t p) { return p + 4 > s.size() ? 0 : (uint32_t)(uint8_t)s[p] << 24 | (uint32_t)(uint8_t)s[p + 1] << 16 | (uint32_t)(uint8_t)s[p + 2] << 8 | (uint8_t)s[p + 3]; }
static uint64_t tr_be64(const string& s, size_t p) { return (uint64_t)tr_be32(s, p) << 32 | tr_be32(s, p + 4); }

static wstring tr_dir() { return g_root + L"\\gamedata\\trophies"; }
static wstring tr_json() { return tr_dir() + L"\\" + W(kTrophyComm) + L".json"; }

/* A file inside TROPHY.TRP. */
static bool trp_entry(const string& t, const char* name, uint32_t& off, uint32_t& size)
{
    if (t.size() < 0x40 || tr_be32(t, 0) != 0xDCA24D00u) return false;
    const uint32_t n = tr_be32(t, 0x10), es = tr_be32(t, 0x14);
    for (uint32_t i = 0; i < n && es >= 64; i++) {
        const size_t e = 0x40 + (size_t)i * es;
        if (e + 64 > t.size()) break;
        if (_strnicmp(t.c_str() + e, name, 32) != 0) continue;
        const uint64_t o = tr_be64(t, e + 32), z = tr_be64(t, e + 40);
        if (o + z > t.size()) return false;
        off = (uint32_t)o; size = (uint32_t)z;
        return true;
    }
    return false;
}

static string xml_text(const string& s)
{
    string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '&') { o += s[i]; continue; }
        static const struct { const char* e; char c; } k[] = { {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''} };
        bool hit = false;
        for (auto& x : k) if (!s.compare(i, strlen(x.e), x.e)) { o += x.c; i += strlen(x.e) - 1; hit = true; break; }
        if (!hit) o += '&';
    }
    return o;
}
static string xml_tag(const string& s, size_t from, size_t to, const char* tag)
{
    const string a = string("<") + tag + ">", b = string("</") + tag + ">";
    const size_t p = s.find(a, from);
    if (p == string::npos || p >= to) return "";
    const size_t q = s.find(b, p);
    return q == string::npos || q > to ? "" : xml_text(s.substr(p + a.size(), q - p - a.size()));
}
static string xml_attr(const string& s, size_t from, size_t to, const char* attr)
{
    const string a = string(" ") + attr + "=\"";
    const size_t p = s.find(a, from);
    if (p == string::npos || p >= to) return "";
    const size_t q = s.find('"', p + a.size());
    return q == string::npos || q > to ? "" : s.substr(p + a.size(), q - p - a.size());
}

/* The game's language as a PS3 language number, from launcher.ini (as the game gets it). */
static int tr_language()
{
    static const struct { const wchar_t* code; int id; } k[] = {
        {L"ja", 0}, {L"en", 1}, {L"fr", 2}, {L"es", 3}, {L"de", 4}, {L"it", 5}, {L"nl", 6}, {L"pt", 7}, {L"ru", 8},
        {L"ko", 9}, {L"fi", 12}, {L"sv", 13}, {L"da", 14}, {L"no", 15}, {L"pl", 16}, {L"pt-br", 17}, {L"en-gb", 18}, {L"tr", 19} };
    wstring c = ini_get(L"language", L"auto");
    if (c == L"auto") {
        wchar_t loc[LOCALE_NAME_MAX_LENGTH] = L"";
        GetUserDefaultLocaleName(loc, LOCALE_NAME_MAX_LENGTH);
        c = loc;
        for (wchar_t& ch : c) ch = towlower(ch);
        if (c != L"en-gb" && c != L"pt-br") c = c.substr(0, c.find(L'-'));
    }
    for (auto& x : k) if (c == x.code) return x.id;
    return 1;
}

/* Reads the trophy set: the disc's TROPHY.TRP, else the game's copy of it. */
static void tr_load_set()
{
    g_tr.clear(); g_trp.clear();
    for (const wstring& p : { g_root + L"\\game\\disc\\PS3_GAME\\TROPDIR\\" + W(kTrophyComm) + L"_00\\TROPHY.TRP",
                              tr_dir() + L"\\" + W(kTrophyComm) + L".trp" }) {
        g_trp = read_all(p);
        if (g_trp.size() >= 0x40 && tr_be32(g_trp, 0) == 0xDCA24D00u) break;
        g_trp.clear();
    }
    if (g_trp.empty()) return;
    uint32_t off = 0, size = 0;
    char lang[20]; snprintf(lang, sizeof lang, "TROP_%02d.SFM", tr_language());
    if (!trp_entry(g_trp, lang, off, size) && !trp_entry(g_trp, "TROP.SFM", off, size)) { g_trp.clear(); return; }
    const string x = g_trp.substr(off, size);
    for (size_t p = x.find("<trophy "); p != string::npos; p = x.find("<trophy ", p + 1)) {
        const size_t e = x.find("</trophy>", p);
        if (e == string::npos) break;
        const size_t he = x.find('>', p);
        TrophyRow r;
        r.id = atoi(xml_attr(x, p, he, "id").c_str());
        const string tt = xml_attr(x, p, he, "ttype");
        r.grade = tt == "P" ? 1 : tt == "G" ? 2 : tt == "S" ? 3 : 4;
        r.hidden = xml_attr(x, p, he, "hidden") == "yes";
        r.pid = atoi(xml_attr(x, p, he, "pid").c_str());
        r.name = W(xml_tag(x, p, e, "name"));
        r.detail = W(xml_tag(x, p, e, "detail"));
        char png[20]; snprintf(png, sizeof png, "TROP%03d.PNG", r.id);
        trp_entry(g_trp, png, r.png_off, r.png_size);
        g_tr.push_back(r);
    }
    std::sort(g_tr.begin(), g_tr.end(), [](const TrophyRow& a, const TrophyRow& b) { return a.id < b.id; });
}

static void tr_load_got()
{
    g_tr_got.clear();
    const string s = read_all(tr_json());
    for (size_t p = s.find("\"id\":"); p != string::npos; p = s.find("\"id\":", p + 1)) {
        const int id = atoi(s.c_str() + p + 5);
        const size_t t = s.find("\"timestamp\":", p);
        g_tr_got[id] = t == string::npos ? 0 : _strtoui64(s.c_str() + t + 12, nullptr, 10);
    }
}

static bool tr_save_got()
{
    make_dirs(tr_dir());
    string s = "{\n  \"trophies\": [";
    bool first = true;
    for (auto& g : g_tr_got) {
        char b[96]; snprintf(b, sizeof b, "%s\n    { \"id\": %d, \"timestamp\": %llu }", first ? "" : ",", g.first, (unsigned long long)g.second);
        s += b; first = false;
    }
    s += "\n  ]\n}\n";
    FILE* f = _wfopen(tr_json().c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
    return fclose(f) == 0 && ok;
}

/* An icon from the TRP as a 32-bit DIB of size x size (locked: grey and dim). */
static HBITMAP tr_icon(uint32_t off, uint32_t len, int size, bool locked, COLORREF field)
{
    if (!len) return nullptr;
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return nullptr;
    std::vector<uint32_t> px((size_t)size * size);
    bool ok = false;
    IWICStream* st = nullptr; IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr;
    IWICBitmapScaler* sc = nullptr; IWICFormatConverter* cv = nullptr;
    if (SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)g_trp.data() + off, len)) &&
        SUCCEEDED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(f->CreateBitmapScaler(&sc)) &&
        SUCCEEDED(sc->Initialize(fr, size, size, WICBitmapInterpolationModeFant)) && SUCCEEDED(f->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(sc, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(cv->CopyPixels(nullptr, size * 4, size * size * 4, (BYTE*)px.data())))
        ok = true;
    if (cv) cv->Release(); if (sc) sc->Release(); if (fr) fr->Release(); if (dec) dec->Release(); if (st) st->Release();
    f->Release();
    if (!ok) return nullptr;
    /* over the list's own colour, so it needs no mask */
    const uint32_t br = GetRValue(field), bgc = GetGValue(field), bb = GetBValue(field);
    for (uint32_t& c : px) {
        const uint32_t a = c >> 24, ia = 255 - a;
        uint32_t r = (c >> 16 & 255) + br * ia / 255, g = (c >> 8 & 255) + bgc * ia / 255, b = (c & 255) + bb * ia / 255;
        if (locked) { const uint32_t l = (r * 3 + g * 6 + b) / 10; r = (l + 2 * br) / 3; g = (l + 2 * bgc) / 3; b = (l + 2 * bb) / 3; }
        c = std::min(255u, b) | std::min(255u, g) << 8 | std::min(255u, r) << 16;
    }
    BITMAPINFO bi = {}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = size; bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP h = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (h) memcpy(bits, px.data(), px.size() * 4);
    return h;
}

/* ---- RPCS3: TROPUSR.DAT (big-endian). Header 0x30: magic 818F54AD, ?, table count, ?, 32 reserved.
 * Tables 0x20 each: type, entry size, ?, entry count, offset u64, reserved u64. The entry size leaves out
 * the entry's own 0x10 header: type 6 says 0x60 and takes 0x70 (RPCS3 Loader/TROPUSR.cpp).
 * Type 6 entries: type, size, entry id, ?, trophy id, unlocked (1), ?, ?, timestamp1 u64, timestamp2 u64. */
static uint64_t tr_unix_from_rpcs3(uint64_t t, uint64_t fallback)
{
    const uint64_t rtc_unix_epoch = 62135596800000000ull;     /* CellRtcTick (µs since year 1) of 1970-01-01 */
    if (t > rtc_unix_epoch && t < rtc_unix_epoch + 4102444800000000ull) return (t - rtc_unix_epoch) / 1000000;
    if (t > 946684800000000ull && t < 4102444800000000ull) return t / 1000000;          /* Unix µs */
    if (t > 946684800ull && t < 4102444800ull) return t;                               /* Unix s */
    return fallback;
}

static int tr_read_tropusr(const wstring& file, std::map<int, uint64_t>& out)
{
    const string s = read_all(file);
    if (s.size() < 0x30 || tr_be32(s, 0) != 0x818F54ADu) return -1;
    uint64_t when = (uint64_t)time(nullptr);
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a)) {
        const uint64_t ft = (uint64_t)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
        if (ft > 116444736000000000ull) when = (ft - 116444736000000000ull) / 10000000;
    }
    const uint32_t tables = tr_be32(s, 8);
    int n = 0;
    for (uint32_t i = 0; i < tables && i < 16; i++) {
        const size_t h = 0x30 + (size_t)i * 0x20;
        if (h + 0x20 > s.size()) break;
        if (tr_be32(s, h) != 6) continue;
        const uint32_t esz = tr_be32(s, h + 4), cnt = tr_be32(s, h + 12);
        const uint64_t off = tr_be64(s, h + 16);
        if (esz < 0x20 || esz > 0x1000) continue;
        const size_t step = (size_t)esz + 0x10;
        for (uint32_t k = 0; k < cnt && k < 1024; k++) {
            const size_t e = (size_t)off + (size_t)k * step;
            if (e + 0x30 > s.size()) break;
            if (tr_be32(s, e) != 6) return -1;              /* not laid out as expected */
            if (tr_be32(s, e + 20) != 1) continue;          /* not earned */
            const int id = (int)tr_be32(s, e + 16);
            out[id] = tr_unix_from_rpcs3(tr_be64(s, e + 32), when);
            n++;
        }
    }
    return n;
}

/* RPCS3's TROPUSR.DAT for this game at, below or above `d`: the trophy folder itself, an
 * RPCS3 folder, dev_hdd0, or the save folder (savedata\<save> is next to trophy\). */
static wstring tr_find_tropusr(wstring d)
{
    const wstring tail = L"\\" + W(kTrophyComm) + L"_00\\TROPUSR.DAT";
    if (is_file(d)) return d;
    if (is_file(d + L"\\TROPUSR.DAT")) return d + L"\\TROPUSR.DAT";
    for (int up = 0; up < 4 && !d.empty(); up++) {
        if (is_file(d + L"\\trophy" + tail)) return d + L"\\trophy" + tail;
        for (const wstring& root : { d, d + L"\\dev_hdd0", d + L"\\config\\dev_hdd0" })
            if (is_dir(root + L"\\home"))
                for (const wstring& u : dir_list(root + L"\\home", true))
                    if (is_file(root + L"\\home\\" + u + L"\\trophy" + tail)) return root + L"\\home\\" + u + L"\\trophy" + tail;
        const size_t s = d.find_last_of(L'\\');
        if (s == wstring::npos || s < 3) break;
        d = d.substr(0, s);
    }
    return L"";
}

/* Adds RPCS3's trophies to ours (keeping the earlier date of any in both). Returns how many
 * were new, or -1 when no TROPUSR.DAT was found, -2 when it could not be read. */
static int tr_import_from(const wstring& where)
{
    const wstring f = tr_find_tropusr(where);
    if (f.empty()) return -1;
    std::map<int, uint64_t> in;
    if (tr_read_tropusr(f, in) < 0) return -2;
    tr_load_set();
    tr_load_got();
    int added = 0;
    for (auto& t : in) {
        if (!g_tr.empty() && (t.first < 0 || t.first >= (int)g_tr.size())) continue;
        auto it = g_tr_got.find(t.first);
        if (it == g_tr_got.end()) { g_tr_got[t.first] = t.second; added++; }
        else if (t.second && (it->second == 0 || t.second < it->second)) it->second = t.second;
    }
    /* the platinum, when everything under it is now earned (the game gives it on the next unlock otherwise) */
    for (const TrophyRow& p : g_tr) {
        if (p.grade != 1 || g_tr_got.count(p.id)) continue;
        bool all = true; uint64_t last = 0;
        for (const TrophyRow& r : g_tr) if (r.id != p.id && r.pid == p.id) {
            auto it = g_tr_got.find(r.id);
            if (it == g_tr_got.end()) { all = false; break; }
            last = std::max(last, it->second);
        }
        if (all) { g_tr_got[p.id] = last; added++; }
    }
    if (added && !tr_save_got()) return -2;
    return added;
}

/* ---- the page */
enum { ID_TR_LIST = 840, ID_TR_IMPORT, ID_TR_OPEN };
static HWND g_tr_info, g_tr_lv, g_tr_desc, g_tr_btn[2];
static HIMAGELIST g_tr_il;

static void trophies_select(int row)
{
    if (!g_tr_desc) return;
    if (row < 0 || row >= (int)g_tr.size()) { SetWindowTextW(g_tr_desc, L""); return; }
    const TrophyRow& r = g_tr[row];
    SetWindowTextW(g_tr_desc, r.hidden && !g_tr_got.count(r.id) ? L"Hidden trophy: keep playing to find out." : r.detail.c_str());
}

static void trophies_refresh()
{
    if (!g_tr_lv) return;
    static const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   /* WIC, for the icons */
    (void)com;
    tr_load_set();
    tr_load_got();
    const bool idle = !g_game_running && !g_launching && !g_busy;
    EnableWindow(g_tr_btn[0], idle);
    g_filling = true;
    ListView_DeleteAllItems(g_tr_lv);
    const int isz = S(32);
    if (g_tr_il) ImageList_Destroy(g_tr_il);
    g_tr_il = ImageList_Create(isz, isz, ILC_COLOR32, (int)g_tr.size(), 4);
    ListView_SetImageList(g_tr_lv, g_tr_il, LVSIL_SMALL);
    if (g_tr.empty()) {
        SetWindowTextW(g_tr_info, g_tr_got.empty() ? L"The trophy list is read from your game disc. Play once and it shows here."
                                                   : (std::to_wstring(g_tr_got.size()) + L" trophies earned. Play once to see their names.").c_str());
        g_filling = false;
        trophies_select(-1);
        return;
    }
    int got[5] = {0}, all[5] = {0};
    /* progress: the game's rules (copied from the disc when it runs) against the save */
    trophy_rules::Rules rules = trophy_rules::parse_rules(read_all(tr_dir() + L"\\" + W(kTrophyComm) + L".rules.xml"));
    if (rules.size() != g_tr.size()) rules.clear();
    const trophy_rules::Stats stats = trophy_rules::parse_save(read_all(save_dir() + L"\\AUTOSAVE.DAT"));
    int earned_n = 0;
    for (const TrophyRow& r : g_tr) earned_n += g_tr_got.count(r.id) ? 1 : 0;
    static const wchar_t* kGrade[5] = {L"", L"Platinum", L"Gold", L"Silver", L"Bronze"};
    for (int i = 0; i < (int)g_tr.size(); i++) {
        const TrophyRow& r = g_tr[i];
        auto it = g_tr_got.find(r.id);
        const bool earned = it != g_tr_got.end();
        all[r.grade]++; all[0]++; if (earned) { got[r.grade]++; got[0]++; }
        HBITMAP bm = tr_icon(r.png_off, r.png_size, isz, !earned, ListView_GetBkColor(g_tr_lv));
        const int img = bm ? ImageList_Add(g_tr_il, bm, nullptr) : -1;
        if (bm) DeleteObject(bm);
        wstring name = r.hidden && !earned ? L"Hidden trophy" : r.name;
        LVITEMW li = {}; li.mask = LVIF_TEXT | LVIF_IMAGE; li.iItem = i; li.pszText = &name[0]; li.iImage = img;
        ListView_InsertItem(g_tr_lv, &li);
        ListView_SetItemText(g_tr_lv, i, 1, (LPWSTR)kGrade[r.grade]);
        wstring when = L"";
        if (earned) {
            if (it->second) {
                const time_t t = (time_t)it->second; struct tm lt; localtime_s(&lt, &t);
                wchar_t b[32]; wcsftime(b, 32, L"%Y-%m-%d", &lt); when = b;
            } else when = L"Earned";
        }
        else if (!rules.empty()) {                    /* not yet: how far along, from the save */
            double f = 0; std::string t;
            if (trophy_rules::progress(rules, stats, r.id, earned_n - 0, (int)g_tr.size(), f, t))
                when = W(t) + L"  (" + std::to_wstring((int)(f * 100)) + L"%)";
        }
        ListView_SetItemText(g_tr_lv, i, 2, (LPWSTR)when.c_str());
    }
    wchar_t b[200];
    bool mods_on = false;
    for (const auto& m : g_mods) mods_on |= m.enabled;
    if (mods_on) { SetWindowTextW(g_tr_info, L"Mods are on: no trophies are earned until every mod is off (Mods and cheats tab)."); g_filling = false; trophies_select(selected(g_tr_lv)); return; }
    swprintf(b, 200, L"%d of %d earned (%d%%)    Platinum %d/%d   Gold %d/%d   Silver %d/%d   Bronze %d/%d",
             got[0], all[0], all[0] ? got[0] * 100 / all[0] : 0, got[1], all[1], got[2], all[2], got[3], all[3], got[4], all[4]);
    SetWindowTextW(g_tr_info, b);
    g_filling = false;
    trophies_select(selected(g_tr_lv));
}

static void trophies_import()
{
    if (g_game_running || g_launching || g_busy) return;
    wchar_t p[MAX_PATH] = L"";
    /* MS_TROPHY_IMPORT=<folder>: that one, without asking (testing). */
    if (!GetEnvironmentVariableW(L"MS_TROPHY_IMPORT", p, MAX_PATH)) {
    BROWSEINFOW bi = {}; bi.hwndOwner = g_wnd;
    bi.lpszTitle = L"Pick your RPCS3 folder (the one with rpcs3.exe), or the trophy folder NPWR00214_00 inside it.";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
    if (!id) return;
    const bool ok = SHGetPathFromIDListW(id, p) != 0;
    CoTaskMemFree(id);
    if (!ok) return;
    }
    const int n = tr_import_from(p);
    if (n == -1) MessageBoxW(g_wnd, L"No MotorStorm: Pacific Rift trophies found there.\n\nRPCS3 keeps them in dev_hdd0\\home\\00000001\\trophy\\NPWR00214_00.",
                             L"Import RPCS3 trophies", MB_OK | MB_ICONWARNING);
    else if (n == -2) set_status(L"Could not read or save the trophies: nothing was changed.");
    else set_status(n == 0 ? L"Nothing new: you already have every trophy RPCS3 has." :
                    (L"Imported " + std::to_wstring(n) + (n == 1 ? L" trophy" : L" trophies") + L" from RPCS3.").c_str());
    trophies_refresh();
}

static bool trophies_command(int id)
{
    switch (id) {
    case ID_TR_IMPORT: trophies_import(); return true;
    case ID_TR_OPEN: make_dirs(tr_dir()); open_path(g_wnd, tr_dir()); return true;
    }
    return false;
}
