/* mod_loader.cpp -- mods for MotorStorm PCific Rift.
 *
 * Layout (mods/ beside the exe, or one folder up, or MODS_DIR):
 *
 *   mods/mods.toml               which mods are on, and their load order
 *   mods/<name>/mod.toml         optional: name, version, author, description
 *   mods/<name>/files/...        replaces game files; paths are relative to
 *                                PS3_GAME/USRDIR (gui/mainmenu.gui, ...)
 *   mods/<name>/textures/*.rpl   texture replacements (same format as textures/)
 *   mods/<name>/shaders/fp_ovr_XXXXXXXX.hlsl   fragment program replacements
 *   mods/<name>/patches.txt      memory patches and cheats
 *   mods/<name>/*.dll            native plugins (see msmod.h)
 *   mods/<name>/main.lua         Lua 5.4 script (global `ms` API, on_frame, on_shutdown)
 *
 * File replacement works two ways. A replaced file that lives inside a .psarc
 * archive is served by a virtual copy of the archive: the table of contents is
 * rebuilt in memory with the modded entries pointing at freshly compressed
 * blocks appended after the original data, which is read in place. A path the
 * game opens loose is redirected to the mod's copy directly.
 *
 * F10 (or hold Select / View + press Start on a controller) opens the mod menu. MODS=0 turns the whole
 * loader off.
 */
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "../ui_font.h"
#include "../../ps3recomp/libs/input/cellPad_ui.h"   /* MS_SPLIT_EXTRAS */
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "msmod.h"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

extern "C" {
extern uint8_t* vm_base;
typedef struct ppu_fs_vfile_hooks {
    void*  (*open)(const char* host_path, uint64_t* size);
    size_t (*read)(void* h, uint64_t off, void* dst, size_t n);
    void   (*close)(void* h);
    int    (*stat)(const char* host_path, uint64_t* size);
} ppu_fs_vfile_hooks;
extern ppu_fs_vfile_hooks ppu_fs_vhooks;
extern int (*ps3_vfs_redirect_hook)(char* path, size_t cap);
extern volatile int cellPad_host_keyboard_suppressed;
/* cellPad.c: port 0's digital buttons on each poll (DIGITAL1 | DIGITAL2 << 8),
 * nonzero = the game sees a neutral pad; the PCific settings page sets it first. */
extern int (*volatile cellPad_host_menu_input)(unsigned buttons);
/* Nonzero: cellPad keeps Select from the game while it is held (the menu's chord). */
extern volatile int cellPad_host_select_chord;
/* What is on screen (cellPad_ui.h: 0 driving, 1 menu, 2 paused, 3 host page). */
extern int (*volatile cellPad_host_ui_state)(void);
/* Last device the player touched: 0 keyboard, 1 Xbox, 2 PlayStation, 3 Nintendo, 4 generic. */
int cellPad_host_glyph_kind(void);
/* drive_test.cpp: the local player's Competitor object, 0 before a race. */
uint32_t ms_player_competitor(void);
extern int (*rsx_mods_texture_dir)(int i, char* out, size_t n);
extern int (*rsx_mods_shader_path)(uint32_t fp_addr, char* out, size_t n);
extern int rsx_mods_have_shaders;
/* zlib inflate from stb_image (built into the runtime by cellPngDec.c); used
 * to read a psarc's manifest when a mod adds new files. */
int stbi_zlib_decode_buffer(char* obuffer, int olen, const char* ibuffer, int ilen);
}

#define MLOG(...) do { fprintf(stderr, "[mods] " __VA_ARGS__); fputc('\n', stderr); } while (0)

/* ------------------------------------------------------------------------
 * Model
 * ----------------------------------------------------------------------*/
struct PatchWrite { uint32_t addr; std::vector<uint8_t> bytes; std::vector<uint8_t> orig; };

struct Cheat {
    std::string name, desc;
    bool frame = false;      /* rewrite every frame (else once) */
    bool on = false;
    bool applied = false;    /* once-mode: written since last turned on */
    std::vector<PatchWrite> w;
};

struct Mod {
    std::string id, dir, title, version, author, desc;
    bool enabled = true;          /* current (menu) state */
    bool booted = false;          /* state the files/textures/plugins were loaded with */
    int nfiles = 0, ntex = 0, nshader = 0;
    std::vector<Cheat> cheats;
    std::vector<HMODULE> dlls;
    std::vector<msmod_frame_fn> frame_fns;
    std::vector<msmod_shutdown_fn> shutdown_fns;
    msmod_api api{};
    lua_State* L = nullptr;       /* main.lua, if any */
    bool lua_frame = false;       /* script defines on_frame and hasn't errored */
    bool lua_tried = false;       /* load_script ran (scripts start when the mod is first enabled) */
    int wind_down = 0;            /* frames of on_frame left after the menu disabled the mod */
};

static bool g_active = false;
static std::string g_dir;                       /* mods folder */
static std::vector<Mod> g_mods;
static std::map<std::string, std::string> g_files;  /* lower rel path -> host path */
static std::mutex g_lock;                       /* cheats, enabled flags */
static volatile LONG g_frame = 0;
static volatile int g_menu_open = 0;
static thread_local int t_cur_mod = -1;

/* ------------------------------------------------------------------------
 * Small helpers
 * ----------------------------------------------------------------------*/
static std::string lower(std::string s)
{
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static std::string norm_path(const char* p)
{
    std::string s = lower(p);
    for (auto& c : s) if (c == '\\') c = '/';
    std::string o; o.reserve(s.size());
    for (char c : s) { if (c == '/' && !o.empty() && o.back() == '/') continue; o += c; }
    return o;
}
static bool is_dir(const std::string& p)
{
    DWORD a = GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool is_file(const std::string& p)
{
    DWORD a = GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::string trim(const std::string& s)
{
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
static std::string unquote(std::string s)
{
    s = trim(s);
    if (s.size() >= 2 && (s[0] == '"' || s[0] == '\'') && s.back() == s[0]) s = s.substr(1, s.size() - 2);
    return s;
}
static bool read_file(const std::string& p, std::vector<uint8_t>& out)
{
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return false; }
    out.resize((size_t)n);
    bool ok = n == 0 || fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}
static std::vector<std::string> read_lines(const std::string& p)
{
    std::vector<std::string> v; std::vector<uint8_t> b;
    if (!read_file(p, b)) return v;
    std::string cur;
    for (uint8_t c : b) { if (c == '\n') { v.push_back(cur); cur.clear(); } else if (c != '\r') cur += (char)c; }
    if (!cur.empty()) v.push_back(cur);
    return v;
}
static std::string strip_comment(const std::string& s)
{
    bool q = false;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '"') q = !q;
        if (!q && (s[i] == '#' || s[i] == ';')) return s.substr(0, i);
    }
    return s;
}

/* ------------------------------------------------------------------------
 * Guest memory
 * ----------------------------------------------------------------------*/
static int guest_valid(uint32_t a, uint32_t n)
{
    if (!vm_base || n == 0) return 0;
    uint8_t* p = vm_base + a;
    uint8_t* end = p + n;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
        const DWORD w = PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;
        if (!(mbi.Protect & w) || (mbi.Protect & PAGE_GUARD)) return 0;
        p = (uint8_t*)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}
static int g_read(uint32_t a, void* d, uint32_t n)
{
    if (!guest_valid(a, n)) { memset(d, 0, n); return 0; }
    memcpy(d, vm_base + a, n); return 1;
}
static int g_write(uint32_t a, const void* s, uint32_t n)
{
    if (!guest_valid(a, n)) return 0;
    memcpy(vm_base + a, s, n); return 1;
}
static uint8_t  api_r8(uint32_t a)  { uint8_t v; g_read(a, &v, 1); return v; }
static uint16_t api_r16(uint32_t a) { uint8_t b[2]; g_read(a, b, 2); return (uint16_t)(b[0] << 8 | b[1]); }
static uint32_t api_r32(uint32_t a) { uint8_t b[4]; g_read(a, b, 4); return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]; }
static float    api_rf(uint32_t a)  { uint32_t u = api_r32(a); float f; memcpy(&f, &u, 4); return f; }
static int api_w8(uint32_t a, uint8_t v)   { return g_write(a, &v, 1); }
static int api_w16(uint32_t a, uint16_t v) { uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v }; return g_write(a, b, 2); }
static int api_w32(uint32_t a, uint32_t v) { uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; return g_write(a, b, 4); }
static int api_wf(uint32_t a, float f)     { uint32_t u; memcpy(&u, &f, 4); return api_w32(a, u); }

/* ------------------------------------------------------------------------
 * Cheats
 * ----------------------------------------------------------------------*/
static void cheat_write(Cheat& c)
{
    bool all = true;
    for (auto& w : c.w) {
        const uint32_t n = (uint32_t)w.bytes.size();
        if (!guest_valid(w.addr, n)) { all = false; continue; }
        if (!c.frame && w.orig.empty()) w.orig.assign(vm_base + w.addr, vm_base + w.addr + n);
        memcpy(vm_base + w.addr, w.bytes.data(), n);
    }
    if (all) c.applied = true;
}
static void cheat_restore(Cheat& c)
{
    for (auto& w : c.w) {
        if (!w.orig.empty() && guest_valid(w.addr, (uint32_t)w.orig.size()))
            memcpy(vm_base + w.addr, w.orig.data(), w.orig.size());
        w.orig.clear();
    }
    c.applied = false;
}
static void cheat_set_locked(Mod& m, Cheat& c, bool on)
{
    if (c.on == on) return;
    c.on = on;
    if (!m.enabled) return;
    if (on) cheat_write(c); else cheat_restore(c);
    MLOG("%s/%s %s", m.id.c_str(), c.name.c_str(), on ? "on" : "off");
}

static bool parse_u32(const std::string& s, uint32_t& v)
{
    char* e = nullptr; v = (uint32_t)strtoul(s.c_str(), &e, 0);
    return e && e != s.c_str() && *e == 0;
}

/* patches.txt:
 *   [Cheat name]            starts a cheat; lines before the first one form
 *                           an always-on group named after the mod
 *   mode = once | frame     once (default): write when turned on, put the old
 *                           bytes back when turned off. frame: write every frame
 *   default = on | off
 *   desc = text
 *   be32 <addr> <value>   be16 <addr> <value>   u8 <addr> <value>
 *   f32 <addr> <float>    bytes <addr> <hex bytes> */
static void load_patches(Mod& m)
{
    const std::string path = m.dir + "\\patches.txt";
    auto lines = read_lines(path);
    if (lines.empty()) return;
    Cheat* cur = nullptr;
    int ln = 0;
    for (auto raw : lines) {
        ln++;
        std::string s = trim(strip_comment(raw));
        if (s.empty()) continue;
        if (s[0] == '[' && s.back() == ']') {
            m.cheats.emplace_back();
            cur = &m.cheats.back();
            cur->name = trim(s.substr(1, s.size() - 2));
            continue;
        }
        if (!cur) {
            m.cheats.emplace_back();
            cur = &m.cheats.back();
            cur->name = m.title.empty() ? m.id : m.title;
            cur->on = true;
        }
        size_t eq = s.find('=');
        if (eq != std::string::npos) {
            std::string k = lower(trim(s.substr(0, eq))), v = unquote(s.substr(eq + 1));
            if (k == "mode") cur->frame = lower(v) == "frame";
            else if (k == "default") cur->on = lower(v) == "on" || lower(v) == "true" || v == "1";
            else if (k == "desc" || k == "description")   /* free text: a ';' or '#' in it is not a comment */
                cur->desc = unquote(raw.substr(raw.find('=') + 1));
            else MLOG("%s:%d: unknown key '%s'", path.c_str(), ln, k.c_str());
            continue;
        }
        char op[16] = {0}, a[32] = {0};
        int used = 0;
        if (sscanf(s.c_str(), "%15s %31s %n", op, a, &used) < 2) { MLOG("%s:%d: can't read '%s'", path.c_str(), ln, s.c_str()); continue; }
        std::string o = lower(op), rest = trim(s.substr((size_t)used));
        PatchWrite w;
        if (!parse_u32(a, w.addr)) { MLOG("%s:%d: bad address '%s'", path.c_str(), ln, a); continue; }
        uint32_t v = 0;
        if (o == "be32" || o == "u32") {
            if (!parse_u32(rest, v)) { MLOG("%s:%d: bad value", path.c_str(), ln); continue; }
            w.bytes = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
        } else if (o == "be16" || o == "u16") {
            if (!parse_u32(rest, v)) { MLOG("%s:%d: bad value", path.c_str(), ln); continue; }
            w.bytes = { (uint8_t)(v >> 8), (uint8_t)v };
        } else if (o == "u8" || o == "byte") {
            if (!parse_u32(rest, v)) { MLOG("%s:%d: bad value", path.c_str(), ln); continue; }
            w.bytes = { (uint8_t)v };
        } else if (o == "f32" || o == "float") {
            float f = strtof(rest.c_str(), nullptr); memcpy(&v, &f, 4);
            w.bytes = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
        } else if (o == "bytes") {
            std::string hx; for (char c : rest) if (isxdigit((unsigned char)c)) hx += c;
            if (hx.empty() || hx.size() % 2) { MLOG("%s:%d: bad hex", path.c_str(), ln); continue; }
            for (size_t i = 0; i < hx.size(); i += 2) w.bytes.push_back((uint8_t)strtoul(hx.substr(i, 2).c_str(), nullptr, 16));
        } else { MLOG("%s:%d: unknown op '%s'", path.c_str(), ln, op); continue; }
        cur->w.push_back(std::move(w));
    }
}

/* ------------------------------------------------------------------------
 * mods.toml
 * ----------------------------------------------------------------------*/
static void save_config_locked()
{
    if (!is_dir(g_dir)) return;   /* no mods folder: nothing to remember */
    std::string p = g_dir + "\\mods.toml";
    FILE* f = fopen(p.c_str(), "wb");
    if (!f) { MLOG("can't write %s", p.c_str()); return; }
    fprintf(f, "# MotorStorm PCific Rift mods. Written by the game; edit freely while it is closed.\n"
               "# Mods load top to bottom: when two replace the same file, the lower one wins.\n"
               "# F10 in game toggles mods and cheats.\n\n[mods]\n");
    for (auto& m : g_mods) fprintf(f, "\"%s\" = %s\n", m.id.c_str(), m.enabled ? "true" : "false");
    fprintf(f, "\n[cheats]\n");
    for (auto& m : g_mods)
        for (auto& c : m.cheats) fprintf(f, "\"%s/%s\" = %s\n", m.id.c_str(), c.name.c_str(), c.on ? "true" : "false");
    fclose(f);
}

static void index_files(Mod& m, const std::string& root, const std::string& rel)
{
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((root + (rel.empty() ? "" : "\\" + rel) + "\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::string n = fd.cFileName;
        if (n == "." || n == "..") continue;
        std::string r = rel.empty() ? n : rel + "\\" + n;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { index_files(m, root, r); continue; }
        g_files[norm_path(r.c_str())] = root + "\\" + r;
        m.nfiles++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
static int count_glob(const std::string& pat)
{
    WIN32_FIND_DATAA fd; int n = 0;
    HANDLE h = FindFirstFileA(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do n++; while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

static std::string find_mods_dir()
{
    const char* e = getenv("MODS_DIR");
    if (e && *e) return e;
    char exe[MAX_PATH]; DWORD k = GetModuleFileNameA(NULL, exe, MAX_PATH);
    std::string d = (k && k < MAX_PATH) ? std::string(exe) : std::string(".\\x");
    d = d.substr(0, d.find_last_of("\\/"));
    if (is_dir(d + "\\mods")) return d + "\\mods";
    std::string up = d.substr(0, d.find_last_of("\\/"));
    if (is_dir(up + "\\mods")) return up + "\\mods";
    if (is_dir("mods")) { char cwd[MAX_PATH]; GetCurrentDirectoryA(MAX_PATH, cwd); return std::string(cwd) + "\\mods"; }
    return d + "\\mods";
}

/* ------------------------------------------------------------------------
 * MD5 (psarc names are hashed as MD5 of the upper-case path)
 * ----------------------------------------------------------------------*/
static void md5(const uint8_t* msg, size_t len, uint8_t out[16])
{
    static uint32_t K[64]; static bool kinit = false;
    if (!kinit) { for (int i = 0; i < 64; i++) K[i] = (uint32_t)(fabs(sin(i + 1.0)) * 4294967296.0); kinit = true; }
    static const uint8_t S[64] = { 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                                   4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21 };
    uint32_t h[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u };
    std::vector<uint8_t> m(msg, msg + len);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    const uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) m.push_back((uint8_t)(bits >> (8 * i)));
    for (size_t o = 0; o < m.size(); o += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; i++) w[i] = m[o + i * 4] | m[o + i * 4 + 1] << 8 | m[o + i * 4 + 2] << 16 | (uint32_t)m[o + i * 4 + 3] << 24;
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            uint32_t f; int g;
            if (i < 16)      { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
            else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) & 15; }
            else             { f = c ^ (b | ~d);       g = (7 * i) & 15; }
            const uint32_t t = d; d = c; c = b;
            const uint32_t x = a + f + K[i] + w[g];
            b = b + ((x << S[i]) | (x >> (32 - S[i])));
            a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = (uint8_t)(h[i] >> (8 * j));
}

/* ------------------------------------------------------------------------
 * zlib: LZ77 + fixed Huffman (or stored), one stream per psarc block
 * ----------------------------------------------------------------------*/
struct BitW {
    std::vector<uint8_t>& o; uint32_t acc = 0; int n = 0;
    explicit BitW(std::vector<uint8_t>& v) : o(v) {}
    void put(uint32_t v, int k) { acc |= v << n; n += k; while (n >= 8) { o.push_back((uint8_t)acc); acc >>= 8; n -= 8; } }
    void align() { if (n) { o.push_back((uint8_t)acc); acc = 0; n = 0; } }
};
static uint32_t rev(uint32_t c, int len) { uint32_t r = 0; for (int i = 0; i < len; i++) { r = (r << 1) | (c & 1); c >>= 1; } return r; }
static void put_sym(BitW& bw, int s)
{
    uint32_t code; int len;
    if (s < 144)      { code = 0x30 + s;          len = 8; }
    else if (s < 256) { code = 0x190 + (s - 144); len = 9; }
    else if (s < 280) { code = (uint32_t)(s - 256); len = 7; }
    else              { code = 0xC0 + (s - 280);  len = 8; }
    bw.put(rev(code, len), len);
}
static const uint16_t kLBase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t  kLExt[29]  = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t kDBase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const uint8_t  kDExt[30]  = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

static void deflate_fixed(const uint8_t* in, size_t n, std::vector<uint8_t>& out)
{
    BitW bw(out);
    bw.put(1, 1); bw.put(1, 2);                     /* final block, fixed Huffman */
    std::vector<int> head(1 << 15, -1), prev(n ? n : 1, -1);
    auto hash = [&](size_t p) { return ((in[p] << 10) ^ (in[p + 1] << 5) ^ in[p + 2]) & 0x7FFF; };
    auto ins = [&](size_t p) { if (p + 2 < n) { int h = hash(p); prev[p] = head[h]; head[h] = (int)p; } };
    size_t i = 0;
    while (i < n) {
        int bl = 0, bd = 0;
        if (i + 2 < n) {
            const int maxl = (int)std::min<size_t>(258, n - i);
            int p = head[hash(i)], chain = 64;
            while (p >= 0 && i - (size_t)p <= 32768 && chain--) {
                if (in[p + bl] == in[i + bl] || bl == 0) {
                    int l = 0; while (l < maxl && in[p + l] == in[i + l]) l++;
                    if (l > bl) { bl = l; bd = (int)(i - p); if (l == maxl) break; }
                }
                p = prev[p];
            }
        }
        if (bl >= 3) {
            int li = 28; if (bl != 258) { li = 27; while (kLBase[li] > bl) li--; }
            put_sym(bw, 257 + li); bw.put((uint32_t)(bl - kLBase[li]), kLExt[li]);
            int di = 29; while (kDBase[di] > bd) di--;
            bw.put(rev((uint32_t)di, 5), 5); bw.put((uint32_t)(bd - kDBase[di]), kDExt[di]);
            for (int k = 0; k < bl; k++) ins(i + k);
            i += (size_t)bl;
        } else {
            put_sym(bw, in[i]); ins(i); i++;
        }
    }
    put_sym(bw, 256);
    bw.align();
}
static void put_adler(std::vector<uint8_t>& o, const uint8_t* d, size_t n)
{
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) { a = (a + d[i]) % 65521; b = (b + a) % 65521; }
    const uint32_t v = b << 16 | a;
    o.push_back((uint8_t)(v >> 24)); o.push_back((uint8_t)(v >> 16)); o.push_back((uint8_t)(v >> 8)); o.push_back((uint8_t)v);
}
/* One psarc block. Returns the stored size for the block table (0 = a full
 * raw block of block_size bytes). */
static uint32_t encode_block(const uint8_t* d, size_t n, uint32_t bs, std::vector<uint8_t>& blob)
{
    std::vector<uint8_t> z = { 0x78, 0x5E };
    deflate_fixed(d, n, z);
    put_adler(z, d, n);
    if (z.size() < n) { blob.insert(blob.end(), z.begin(), z.end()); return (uint32_t)z.size(); }
    if (n == bs) { blob.insert(blob.end(), d, d + n); return 0; }
    if (n + 11 <= 0xFFFF) {                          /* short and incompressible: zlib "stored" */
        const size_t at = blob.size();
        blob.push_back(0x78); blob.push_back(0x01); blob.push_back(0x01);
        blob.push_back((uint8_t)n); blob.push_back((uint8_t)(n >> 8));
        blob.push_back((uint8_t)~n); blob.push_back((uint8_t)(~n >> 8));
        blob.insert(blob.end(), d, d + n);
        put_adler(blob, d, n);
        return (uint32_t)(blob.size() - at);
    }
    MLOG("warning: %zu-byte tail block stored raw", n);
    blob.insert(blob.end(), d, d + n);
    return (uint32_t)n;
}

/* ------------------------------------------------------------------------
 * Virtual psarc
 * ----------------------------------------------------------------------*/
struct VPsarc {
    HANDLE fh = INVALID_HANDLE_VALUE;
    uint64_t orig_size = 0, old_toc = 0, new_toc = 0, vsize = 0;
    std::vector<uint8_t> toc;    /* rebuilt header + entries + block table */
    std::vector<uint8_t> blob;   /* modded blocks, after the original data */
};
static std::mutex g_vp_lock;
static std::map<std::string, VPsarc*> g_vp;   /* null: looked at, nothing to change */

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t be40(const uint8_t* p) { return (uint64_t)p[0] << 32 | (uint64_t)be32(p + 1); }
static void put_be(uint8_t* p, uint64_t v, int n) { for (int i = n - 1; i >= 0; i--) { p[i] = (uint8_t)v; v >>= 8; } }

static bool read_at(HANDLE fh, uint64_t off, void* dst, size_t n)
{
    uint8_t* d = (uint8_t*)dst;
    while (n) {
        OVERLAPPED ov{}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD want = (DWORD)std::min<size_t>(n, 1u << 30), got = 0;
        if (!ReadFile(fh, d, want, &got, &ov) || got == 0) return false;
        d += got; off += got; n -= got;
    }
    return true;
}

/* ------------------------------------------------------------------------
 * Graphics settings (PCific settings page / launcher, launcher.ini gfx_*).
 * The game reads its quality settings from scripts/viewportquality.xml in
 * ms2.psarc: per viewport count, motion blur, particles, shadows, screen
 * rush, debris and each object group's LOD bias and cull distances. A
 * setting other than its default edits that file's attributes (the player's
 * own copy, or a mod's replacement) as the virtual archive is built. With
 * every setting at its default nothing is changed.
 * ----------------------------------------------------------------------*/
struct Gfx { int shadows = 2, effects = 2, detail = 2, blur = 1, debris = 1; };
static Gfx g_gfx;
static bool g_gfx_on = false;
/* Split screen on several monitors (MS_MULTISCREEN): each player's view fills a
 * monitor, so it gets the one-view model detail (gfx_patch). */
static bool g_gfx_ms = false;
static const char kGfxFile[] = "scripts/viewportquality.xml";

static void gfx_load()
{
    char ini[MAX_PATH];
    if (!GetFullPathNameA("launcher.ini", sizeof ini, ini, nullptr)) ini[0] = 0;
    auto get = [&](const char* key, const char* env, int def, int lo, int hi) {
        const char* e = getenv(env);
        const int v = e && *e ? atoi(e) : ini[0] ? (int)GetPrivateProfileIntA("launcher", key, def, ini) : def;
        return std::clamp(v, lo, hi);
    };
    g_gfx.shadows = get("gfx_shadows", "MS_GFX_SHADOWS", 2, 0, 3);
    g_gfx.effects = get("gfx_effects", "MS_GFX_EFFECTS", 2, 0, 2);
    g_gfx.detail  = get("gfx_detail", "MS_GFX_DETAIL", 2, 0, 3);
    g_gfx.blur    = get("gfx_motion_blur", "MS_GFX_MOTION_BLUR", 1, 0, 1);
    g_gfx.debris  = get("gfx_debris", "MS_GFX_DEBRIS", 1, 0, 1);
    const Gfx d;
    g_gfx_on = g_gfx.shadows != d.shadows || g_gfx.effects != d.effects || g_gfx.detail != d.detail ||
               g_gfx.blur != d.blur || g_gfx.debris != d.debris;
    { const char* m = getenv("MS_MULTISCREEN"); g_gfx_ms = MS_SPLIT_EXTRAS && m && *m && strcmp(m, "0") != 0; }
    if (g_gfx_ms) { g_gfx_on = true; MLOG("graphics: split screen on several monitors, one-view model detail for every view"); }
    MLOG("graphics: shadows %d, effects %d, detail %d, motion blur %d, debris %d%s", g_gfx.shadows, g_gfx.effects,
         g_gfx.detail, g_gfx.blur, g_gfx.debris, g_gfx_on ? "" : " (defaults, game file unchanged)");
}

/* Edits the attributes of each tag in place; everything else is copied as it is. */
static std::vector<uint8_t> gfx_patch(const std::vector<uint8_t>& in)
{
    std::string s(in.begin(), in.end()), out, group;
    out.reserve(s.size() + 256);
    int edits = 0, nvp = 0;
    /* The one-view model detail, per group (g_gfx_ms). */
    static const char* const kLod[] = { "lodBias", "minimumLod", "cullThreshold", "shadowCullThreshold" };
    std::map<std::string, std::vector<std::string>> one;
    if (g_gfx_ms) {
        const size_t a = s.find("<ViewportConfig numViewports=\"1\"");
        const size_t z = a == std::string::npos ? a : s.find("</ViewportConfig>", a);
        std::string g;
        for (size_t p = a; p != std::string::npos && p < z; ) {
            const size_t lt = s.find('<', p + 1); if (lt == std::string::npos || lt >= z) break;
            const size_t gt = s.find('>', lt); if (gt == std::string::npos) break;
            const std::string t = s.substr(lt, gt + 1 - lt);
            auto attr = [&](const char* k) { const std::string q = std::string(k) + "=\"";
                size_t b = t.find(" " + q); if (b == std::string::npos) b = t.find("\t" + q);
                if (b == std::string::npos) return std::string("\x01");
                b += q.size() + 1; return t.substr(b, t.find('"', b) - b); };
            if (!t.compare(0, 7, "<Group ")) g = attr("name");
            else if (!t.compare(0, 14, "<GroupSettings")) { auto& v = one[g]; for (const char* k : kLod) v.push_back(attr(k)); }
            p = gt;
        }
    }
    size_t i = 0;
    while (i < s.size()) {
        const size_t lt = s.find('<', i);
        if (lt == std::string::npos) { out.append(s, i, std::string::npos); break; }
        const size_t gt = s.find('>', lt);
        if (gt == std::string::npos) { out.append(s, i, std::string::npos); break; }
        out.append(s, i, lt - i);
        std::string tag = s.substr(lt, gt + 1 - lt);
        i = gt + 1;
        size_t ne = 1; while (ne < tag.size() && !isspace((unsigned char)tag[ne]) && tag[ne] != '>' && tag[ne] != '/') ne++;
        const std::string name = tag.substr(1, ne - 1);
        auto find_attr = [&](const char* a, size_t& vb, size_t& ve) {
            const std::string k = std::string(" ") + a + "=\"";
            size_t p = tag.find(k);
            if (p == std::string::npos) { std::string k2 = k; k2[0] = '\t'; p = tag.find(k2); }
            if (p == std::string::npos) return false;
            vb = p + k.size(); ve = tag.find('"', vb);
            return ve != std::string::npos;
        };
        auto num = [&](const char* a, double& v) {
            size_t b, e; if (!find_attr(a, b, e)) return false;
            v = atof(tag.substr(b, e - b).c_str()); return true;
        };
        auto set = [&](const char* a, const std::string& v) {
            size_t b, e; if (!find_attr(a, b, e)) return;
            tag.replace(b, e - b, v); edits++;
        };
        auto setf = [&](const char* a, double v) { char t[32]; snprintf(t, sizeof t, "%.6f", v); set(a, t); };
        auto scale = [&](const char* a, double f) { double v; if (num(a, v)) setf(a, v * f); };
        if (name == "ViewportConfig" || name == "GlobalConfig") { double n; nvp = num("numViewports", n) ? (int)n : 0; }
        /* Split screen on several monitors: no dynamic resolution. Each view shrank to 70%
         * of its quarter whenever a frame ran long (blurry, and the split detection lost it).
         * Minimum scale 1 rather than variableScaling="false": the file must keep its length
         * (two bytes longer hung the boot on an SPU wait). */
        if (name == "ViewportScaling" && g_gfx_ms && nvp > 1) setf("variableScalingMin", 1.0);
        if (name == "GroupSettings" && g_gfx_ms && nvp > 1 && one.count(group)) {
            const auto& v = one[group];
            for (size_t k = 0; k < v.size(); k++) if (v[k] != "\x01") set(kLod[k], v[k]);
        }
        if (name == "Group") {
            size_t b, e; group = find_attr("name", b, e) ? tag.substr(b, e - b) : "";
        } else if (name == "General") {
            if (!g_gfx.blur) set("enableMotionBlur", "false");
        } else if (name == "Shadows" && g_gfx.shadows > 2) {
            /* Ultra: twice the shadow map resolution (1024x2048 -> 2048x4096 in a
             * one-player race), sharper edges; splits and fade distance stay.
             * The game scales the cascade viewports and the shadow texture but
             * keeps the 1024x2048 surface clip, so the renderer grows that depth
             * surface to the sampled size (rsx_d3d12_backend.c ds_big_note,
             * GitHub #15). Only exactly 2x is handled there. MS_GFX_SHADOW_SCALE
             * (test) overrides the factor. */
            double f = 2.0;
            if (const char* e = getenv("MS_GFX_SHADOW_SCALE"); e && *e) f = atof(e);
            scale("shadowMapScale", f);
        } else if (name == "Shadows" && g_gfx.shadows < 2) {
            const bool low = g_gfx.shadows == 0;
            double n;
            if (num("numShadowSplits", n)) set("numShadowSplits", std::to_string(std::min((int)n, low ? 1 : 2)));
            scale("shadowMapScale", low ? 0.5 : 0.75);
            scale("shadowFadeDistModifier", low ? 0.5 : 0.8);
        } else if (name == "Particles" && g_gfx.effects < 2) {
            const bool low = g_gfx.effects == 0;
            scale("LodScaleMin", 0.75);
            scale("LodScaleMax", low ? 0.4 : 0.6);
            scale("EmissionRateMin", low ? 0.5 : 0.75);
            scale("EmissionRateMax", low ? 0.5 : 0.75);
        } else if (name == "ScreenRush" && g_gfx.effects < 2) {
            scale("ParticleLimitScalar", g_gfx.effects == 0 ? 0.3 : 0.6);
            if (g_gfx.effects == 0) set("Rain2Enabled", "false");
        } else if (name == "Debris") {
            if (!g_gfx.debris) set("Enabled", "false");
        } else if (name == "GroupSettings" && g_gfx.detail != 2 && group != "player") {
            /* lodBias: higher picks simpler models sooner. cullThreshold: objects
             * smaller on screen than this are not drawn. */
            static const double kBias[4] = { 1.5, 0.75, 0, -0.5 }, kCull[4] = { 2.0, 1.5, 1, 0.75 };
            double b;
            if (num("lodBias", b)) setf("lodBias", b + kBias[g_gfx.detail]);
            scale("cullThreshold", kCull[g_gfx.detail]);
            scale("shadowCullThreshold", kCull[g_gfx.detail]);
        }
        out += tag;
    }
    MLOG("%s: %d graphics setting(s) changed", kGfxFile, edits);
    return std::vector<uint8_t>(out.begin(), out.end());
}

/* ------------------------------------------------------------------------
 * Camera settings (launcher.ini cam_shake / cam_zoom, #12). The chase camera
 * reads its tuning from data/camera_config_files/: each vehicle's
 * <name>_cams.txt and chase_cameras/<name>_chase_cam_standard.txt.
 *  - Camera shake off: CHASE_SHAKE_SLOW/FAST_AMOUNT become 0 (the camera's own
 *    shake, which grows with speed, so it is strongest when boosting), and so
 *    does VIBRATION in <name>_cams.txt: a second one, which turns the view back
 *    and forth every 1/60 s (speed-scaled, x5 when boosting).
 *  - Camera zoom off: the view holds its widest, the width the game zooms out
 *    to when boosting, instead of swinging with acceleration and boost. The
 *    acceleration terms (FOV_ZOOM_ACCEL/DECEL/ACCEL_BOOST_FACTOR) make almost
 *    all of the change and become 0; the speed term is made to saturate at any
 *    speed (SPEED_MINIMUM -100, SPEED_FACTOR and SPEED_BOOST_FACTOR 100), and
 *    the game clamps the zoom to its maximum. Measured (Kanaloa, pulsed boost):
 *    projection y 1.1805 from ~3 s after the start on, through every boost;
 *    after a camera cut (wreck) it eases back out the same way. With all the
 *    factors 0 instead it held the narrow standing-start view (y 1.87).
 *    The zoom is a dolly zoom: CLOSE_IN_ZOOM_FACTOR moves the camera toward
 *    the car as it rises, so with the zoom held at 1 the camera sat pulled in
 *    (distance 3.2 vs 5.2); it becomes 0 too (distance 5.4).
 * On (the default) leaves the files alone.
 * ----------------------------------------------------------------------*/
static int g_cam_shake = 1, g_cam_zoom = 1;
static bool g_cam_on = false;

static void cam_load()
{
    char ini[MAX_PATH];
    if (!GetFullPathNameA("launcher.ini", sizeof ini, ini, nullptr)) ini[0] = 0;
    auto get = [&](const char* key, const char* env) {
        const char* e = getenv(env);
        const int v = e && *e ? atoi(e) : ini[0] ? (int)GetPrivateProfileIntA("launcher", key, 1, ini) : 1;
        return v ? 1 : 0;
    };
    g_cam_shake = get("cam_shake", "MS_CAM_SHAKE");
    g_cam_zoom  = get("cam_zoom", "MS_CAM_ZOOM");
    g_cam_on = !g_cam_shake || !g_cam_zoom;
    MLOG("camera: shake %s, zoom %s%s", g_cam_shake ? "on" : "off", g_cam_zoom ? "on" : "off",
         g_cam_on ? "" : " (game files unchanged)");
}

static bool cam_file(const std::string& rel)   /* rel: norm_path form */
{
    static const char dir[] = "data/camera_config_files/";
    return rel.size() > sizeof dir && !rel.compare(0, sizeof dir - 1, dir) && !rel.compare(rel.size() - 4, 4, ".txt");
}

/* Sets the values of the keys the settings turn off; every other byte is kept. */
static std::vector<uint8_t> cam_patch(const std::vector<uint8_t>& in, int* edits)
{
    struct Key { const char* name; const char* value; bool zoom; };
    static const Key kKeys[] = {
        { "CHASE_SHAKE_SLOW_AMOUNT", "  0.0 0.0 0.0", false }, { "CHASE_SHAKE_FAST_AMOUNT", "  0.0 0.0 0.0", false },
        { "VIBRATION", " 0.0 0.0 0.0 0.0 0.0", false },
        { "FOV_ZOOM_SPEED_MINIMUM", " -100.0", true }, { "FOV_ZOOM_SPEED_FACTOR", " 100.0", true },
        { "FOV_ZOOM_SPEED_BOOST_FACTOR", " 100.0", true },
        { "FOV_ZOOM_ACCEL_FACTOR", " 0.0", true }, { "FOV_ZOOM_DECEL_FACTOR", " 0.0", true },
        { "FOV_ZOOM_ACCEL_BOOST_FACTOR", " 0.0", true },
        { "CLOSE_IN_ZOOM_FACTOR", " 0.0", true },
    };
    std::string s(in.begin(), in.end()), out;
    out.reserve(s.size() + 64);
    size_t i = 0;
    while (i < s.size()) {
        size_t e = s.find('\n', i);
        e = e == std::string::npos ? s.size() : e + 1;
        std::string line = s.substr(i, e - i);
        i = e;
        size_t b = line.find_first_not_of(" \t");
        for (const Key& k : kKeys) {
            if ((k.zoom ? g_cam_zoom : g_cam_shake) || b == std::string::npos) continue;
            const size_t L = strlen(k.name);
            if (line.compare(b, L, k.name) || (b + L < line.size() && line[b + L] != ' ' && line[b + L] != '\t')) continue;
            size_t end = line.find_last_not_of("\r\n");
            std::string tail = end == std::string::npos ? "" : line.substr(end + 1);
            line = line.substr(0, b + L) + k.value + tail;
            (*edits)++;
            break;
        }
        out += line;
    }
    return std::vector<uint8_t>(out.begin(), out.end());
}

/* Entry e of an open archive, uncompressed. */
static bool read_entry(HANDLE fh, const std::vector<uint8_t>& toc, uint32_t esz, uint32_t tab, uint32_t bw,
                       uint32_t bs, uint32_t nblocks, uint32_t e, std::vector<uint8_t>& out)
{
    const uint8_t* p = &toc[32 + (size_t)e * esz];
    uint32_t blk = be32(p + 16);
    const uint64_t size = be40(p + 20);
    uint64_t off = be40(p + 25);
    if (size >= (64u << 20)) return false;
    out.assign((size_t)size, 0);
    std::vector<uint8_t> raw;
    for (uint64_t got = 0; got < size; blk++) {
        if (blk >= nblocks) return false;
        uint32_t z = 0; for (uint32_t k = 0; k < bw; k++) z = z << 8 | toc[tab + blk * bw + k];
        const size_t want = (size_t)std::min<uint64_t>(bs, size - got);
        raw.resize(z ? z : bs);
        if (!read_at(fh, off, raw.data(), raw.size())) return false;
        off += raw.size();
        int r = -1;
        if (z && z != want)
            r = stbi_zlib_decode_buffer((char*)&out[(size_t)got], (int)want, (const char*)raw.data(), (int)raw.size());
        if (r == (int)want) {}
        else if (raw.size() >= want) memcpy(&out[(size_t)got], raw.data(), want);
        else return false;
        got += want;
    }
    return true;
}

static VPsarc* vp_build(const char* host)
{
    HANDLE fh = CreateFileA(host, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER fsz; GetFileSizeEx(fh, &fsz);
    uint8_t h[32];
    if (!read_at(fh, 0, h, 32) || memcmp(h, "PSAR", 4)) { CloseHandle(fh); return nullptr; }
    const uint32_t toclen = be32(h + 12), esz = be32(h + 16), n = be32(h + 20), bs = be32(h + 24);
    const uint32_t bw = bs <= 0x10000 ? 2 : bs <= 0x1000000 ? 3 : 4;
    if (esz != 30 || toclen < 32 + (uint64_t)n * esz || toclen > (64u << 20)) {
        MLOG("%s: unsupported psarc layout (entry %u bytes)", host, esz); CloseHandle(fh); return nullptr;
    }
    std::vector<uint8_t> toc(toclen);
    if (!read_at(fh, 0, toc.data(), toclen)) { CloseHandle(fh); return nullptr; }
    const uint32_t tab = 32 + n * esz, nblocks = (toclen - tab) / bw;

    /* A path can appear more than once (ms2.psarc lists worlds/track_XBeach.rpk
     * twice, differing only in case, so both share one hash). Replace every copy:
     * the game may read whichever its lookup finds first. */
    std::map<std::string, std::vector<uint32_t>> byhash;
    for (uint32_t i = 1; i < n; i++) byhash[std::string((const char*)&toc[32 + i * esz], 16)].push_back(i);

    struct Hit { std::vector<uint32_t> entries; std::string host, rel; std::vector<uint8_t> data; bool have = false; };
    std::vector<Hit> hits; std::set<uint32_t> seen;
    std::vector<std::pair<std::string, std::string>> misses;   /* rel, host: not in this archive */
    for (auto& kv : g_files) {
        std::string up = "/" + kv.first;
        for (auto& c : up) c = (char)toupper((unsigned char)c);
        uint8_t dg[16];
        md5((const uint8_t*)up.data(), up.size(), dg);
        auto it = byhash.find(std::string((const char*)dg, 16));
        if (it == byhash.end()) { md5((const uint8_t*)up.data() + 1, up.size() - 1, dg); it = byhash.find(std::string((const char*)dg, 16)); }
        if (it == byhash.end()) { misses.push_back(kv); continue; }
        Hit ht{ {}, kv.second, kv.first };
        for (uint32_t e : it->second) if (seen.insert(e).second) ht.entries.push_back(e);
        if (!ht.entries.empty()) hits.push_back(std::move(ht));
    }
    if (g_gfx_on && !g_files.count(kGfxFile)) {    /* graphics settings: the archive's own copy, edited */
        std::string up = std::string("/") + kGfxFile;
        for (auto& c : up) c = (char)toupper((unsigned char)c);
        uint8_t dg[16];
        md5((const uint8_t*)up.data(), up.size(), dg);
        auto it = byhash.find(std::string((const char*)dg, 16));
        if (it != byhash.end()) {
            Hit ht{ {}, "(graphics settings)", kGfxFile };
            std::vector<uint8_t> d;
            if (read_entry(fh, toc, esz, tab, bw, bs, nblocks, it->second[0], d)) {
                ht.data = gfx_patch(d); ht.have = true;
                for (uint32_t e : it->second) if (seen.insert(e).second) ht.entries.push_back(e);
                if (!ht.entries.empty()) hits.push_back(std::move(ht));
            } else MLOG("%s: can't read %s; graphics settings not applied", host, kGfxFile);
        }
    }
    if (g_cam_on) {    /* camera settings: the archive's own camera files, edited */
        std::vector<uint8_t> man;
        int files = 0, edits = 0;
        if (n > 0 && read_entry(fh, toc, esz, tab, bw, bs, nblocks, 0, man)) {
            size_t a = 0;
            for (size_t i = 0; i <= man.size(); i++) {
                if (i < man.size() && man[i] != '\n') continue;
                std::string nm((const char*)man.data() + a, i - a); a = i + 1;
                while (!nm.empty() && (nm.back() == '\r' || nm.back() == ' ')) nm.pop_back();
                while (!nm.empty() && (nm[0] == '/' || nm[0] == '\\')) nm.erase(0, 1);
                const std::string rel = norm_path(nm.c_str());
                if (!cam_file(rel) || g_files.count(rel)) continue;   /* a mod's copy is edited below */
                std::string up = "/" + nm;
                for (auto& c : up) c = (char)toupper((unsigned char)c);
                uint8_t dg[16];
                md5((const uint8_t*)up.data(), up.size(), dg);
                auto it = byhash.find(std::string((const char*)dg, 16));
                if (it == byhash.end()) { md5((const uint8_t*)up.data() + 1, up.size() - 1, dg); it = byhash.find(std::string((const char*)dg, 16)); }
                if (it == byhash.end()) continue;
                std::vector<uint8_t> d;
                if (!read_entry(fh, toc, esz, tab, bw, bs, nblocks, it->second[0], d)) continue;
                int k = 0;
                std::vector<uint8_t> p = cam_patch(d, &k);
                if (!k) continue;
                Hit ht{ {}, "(camera settings)", rel };
                ht.data = std::move(p); ht.have = true;
                for (uint32_t e : it->second) if (seen.insert(e).second) ht.entries.push_back(e);
                if (!ht.entries.empty()) { hits.push_back(std::move(ht)); files++; edits += k; }
            }
            MLOG("%s: camera settings: %d file(s), %d value(s) changed", host, files, edits);
        } else MLOG("%s: can't read the manifest; camera settings not applied", host);
    }

    /* New files. A mod file no entry matches is added to the archive when the
     * archive already has its top-level folder (worlds/, data/, audio/ ...):
     * it gets a new entry at the end and its name is appended to the manifest
     * (entry 0), which the game's FIOS uses for lookups and directory listings
     * (data/events/tickets/*.ticket is enumerated that way). */
    std::vector<std::pair<std::string, std::string>> adds;
    std::vector<uint8_t> manifest;
    if (!misses.empty() && n > 0) {
        const uint8_t* e0 = &toc[32];
        uint32_t blk = be32(e0 + 16);
        const uint64_t msize = be40(e0 + 20);
        uint64_t moff = be40(e0 + 25);
        bool ok = msize < (64u << 20);
        if (ok) manifest.resize((size_t)msize);
        std::vector<uint8_t> raw;
        for (uint64_t got = 0; ok && got < msize; blk++) {
            if (blk >= nblocks) { ok = false; break; }
            uint32_t z = 0; for (uint32_t k = 0; k < bw; k++) z = z << 8 | toc[tab + blk * bw + k];
            const size_t want = (size_t)std::min<uint64_t>(bs, msize - got);
            raw.resize(z ? z : bs);
            if (!read_at(fh, moff, raw.data(), raw.size())) { ok = false; break; }
            moff += raw.size();
            int r = -1;
            if (z && z != want)
                r = stbi_zlib_decode_buffer((char*)&manifest[(size_t)got], (int)want, (const char*)raw.data(), (int)raw.size());
            if (r == (int)want) {}
            else if (raw.size() >= want) memcpy(&manifest[(size_t)got], raw.data(), want);   /* stored block */
            else { ok = false; break; }
            got += want;
        }
        if (!ok) { MLOG("%s: can't read the manifest; new files not added", host); manifest.clear(); }
        else {
            std::set<std::string> tops;
            size_t s = 0;
            for (size_t i = 0; i <= manifest.size(); i++) {
                if (i < manifest.size() && manifest[i] != '\n') continue;
                std::string nm((const char*)&manifest[s], i - s); s = i + 1;
                while (!nm.empty() && (nm[0] == '/' || nm[0] == '\\')) nm.erase(0, 1);
                const size_t sl = nm.find('/');
                if (sl != std::string::npos) tops.insert(norm_path(nm.substr(0, sl).c_str()));
            }
            for (auto& m : misses) {
                const size_t sl = m.first.find('/');
                if (sl != std::string::npos && tops.count(m.first.substr(0, sl))) adds.push_back(m);
            }
        }
    }
    if (hits.empty() && adds.empty()) { CloseHandle(fh); return nullptr; }

    VPsarc* v = new VPsarc;
    v->fh = fh; v->orig_size = (uint64_t)fsz.QuadPart; v->old_toc = toclen;
    std::vector<uint32_t> nb;           /* new block-table entries */
    struct Ent { uint32_t entry, block; uint64_t usize, off; };
    std::vector<Ent> ents;
    auto put_data = [&](const std::vector<uint8_t>& d, const std::vector<uint32_t>& entries) {
        const uint32_t block = nblocks + (uint32_t)nb.size();
        const uint64_t off = v->blob.size();
        for (size_t o = 0; o < d.size(); o += bs)
            nb.push_back(encode_block(d.data() + o, std::min<size_t>(bs, d.size() - o), bs, v->blob));
        for (uint32_t en : entries) ents.push_back({ en, block, d.size(), off });
    };
    for (auto& ht : hits) {
        std::vector<uint8_t> d;
        if (ht.have) d = std::move(ht.data);
        else if (!read_file(ht.host, d)) { MLOG("can't read %s", ht.host.c_str()); continue; }
        else if (g_gfx_on && ht.rel == kGfxFile) d = gfx_patch(d);   /* a mod's copy */
        else if (g_cam_on && cam_file(ht.rel)) { int k = 0; d = cam_patch(d, &k); }   /* a mod's copy */
        put_data(d, ht.entries);
        if (ht.host != "(camera settings)")   /* one summary line for those, above */
        MLOG("%s <- %s (%zu bytes%s)", ht.rel.c_str(), ht.host.c_str(), d.size(),
             ht.entries.size() > 1 ? ", all copies" : "");
    }
    std::vector<std::string> added;     /* names of the new entries n, n+1, ... */
    for (auto& a : adds) {
        std::vector<uint8_t> d;
        if (!read_file(a.second, d)) { MLOG("can't read %s", a.second.c_str()); continue; }
        put_data(d, { n + (uint32_t)added.size() });
        added.push_back(a.first);
        MLOG("%s <- %s (%zu bytes, new file)", a.first.c_str(), a.second.c_str(), d.size());
    }
    if (!added.empty()) {
        for (auto& nm : added) { manifest.push_back('\n'); manifest.push_back('/'); manifest.insert(manifest.end(), nm.begin(), nm.end()); }
        put_data(manifest, { 0 });
    }
    const uint32_t n2 = n + (uint32_t)added.size();
    const uint64_t ins = (uint64_t)added.size() * esz;          /* new entries push the block table down */
    const uint64_t delta = ins + (uint64_t)nb.size() * bw;
    v->new_toc = toclen + delta;
    v->toc.assign((size_t)v->new_toc, 0);
    memcpy(v->toc.data(), toc.data(), tab);
    memcpy(&v->toc[(size_t)(tab + ins)], &toc[tab], toclen - tab);
    put_be(&v->toc[12], v->new_toc, 4);
    put_be(&v->toc[20], n2, 4);
    for (uint32_t i = 0; i < n; i++) {               /* original data moves down by delta */
        uint8_t* e = &v->toc[32 + i * esz];
        put_be(e + 25, be40(e + 25) + delta, 5);
    }
    for (size_t k = 0; k < added.size(); k++) {      /* hash: MD5 of "/PATH" in upper case */
        std::string up = "/" + added[k];
        for (auto& c : up) c = (char)toupper((unsigned char)c);
        md5((const uint8_t*)up.data(), up.size(), &v->toc[32 + (n + k) * esz]);
    }
    for (auto& e : ents) {
        uint8_t* p = &v->toc[32 + e.entry * esz];
        put_be(p + 16, e.block, 4);
        put_be(p + 20, e.usize, 5);
        put_be(p + 25, v->orig_size + delta + e.off, 5);
    }
    for (size_t i = 0; i < nb.size(); i++) put_be(&v->toc[(size_t)(toclen + ins + i * bw)], nb[i], (int)bw);
    v->vsize = v->orig_size + delta + v->blob.size();
    MLOG("%s: %zu file(s) replaced, %zu added, +%zu blocks, +%zu KB", host, ents.size() - added.size() - (added.empty() ? 0 : 1),
         added.size(), nb.size(), v->blob.size() >> 10);
    return v;
}

static VPsarc* vp_get(const char* host)
{
    if (!g_active || (g_files.empty() && !g_gfx_on && !g_cam_on) || !host) return nullptr;
    const size_t L = strlen(host);
    if (L < 6 || _stricmp(host + L - 6, ".psarc")) return nullptr;
    std::string key = norm_path(host);
    std::lock_guard<std::mutex> lk(g_vp_lock);
    auto it = g_vp.find(key);
    if (it != g_vp.end()) return it->second;
    VPsarc* v = vp_build(host);
    g_vp[key] = v;
    return v;
}

static void* vh_open(const char* host, uint64_t* size)
{
    VPsarc* v = vp_get(host);
    if (v) *size = v->vsize;
    return v;
}
static size_t vh_read(void* h, uint64_t off, void* dst, size_t n)
{
    VPsarc* v = (VPsarc*)h;
    uint8_t* d = (uint8_t*)dst;
    size_t done = 0;
    const uint64_t data_end = v->orig_size + (v->new_toc - v->old_toc);
    while (done < n && off < v->vsize) {
        size_t k;
        if (off < v->new_toc) {
            k = (size_t)std::min<uint64_t>(n - done, v->new_toc - off);
            memcpy(d + done, &v->toc[(size_t)off], k);
        } else if (off < data_end) {
            k = (size_t)std::min<uint64_t>(n - done, data_end - off);
            if (!read_at(v->fh, off - (v->new_toc - v->old_toc), d + done, k)) break;
        } else {
            k = (size_t)std::min<uint64_t>(n - done, v->vsize - off);
            memcpy(d + done, &v->blob[(size_t)(off - data_end)], k);
        }
        done += k; off += k;
    }
    return done;
}
static void vh_close(void*) {}   /* archives stay built for the whole run */
static int vh_stat(const char* host, uint64_t* size)
{
    VPsarc* v = vp_get(host);
    if (!v) return 0;
    *size = v->vsize;
    return 1;
}

/* Loose files: <anything>/USRDIR/<rel> -> mods/<mod>/files/<rel>. */
static int redirect_hook(char* path, size_t cap)
{
    if (!g_active || g_files.empty()) return 0;
    std::string s = norm_path(path);
    size_t p = s.find("/usrdir/");
    if (p == std::string::npos) return 0;
    std::string rel = s.substr(p + 8);
    while (rel.compare(0, 2, "./") == 0) rel = rel.substr(2);
    auto it = g_files.find(rel);
    if (it == g_files.end() || it->second.size() + 1 > cap) return 0;
    static std::mutex lk; static std::set<std::string> logged;
    { std::lock_guard<std::mutex> g(lk); if (logged.insert(rel).second) MLOG("loose %s -> %s", rel.c_str(), it->second.c_str()); }
    memcpy(path, it->second.c_str(), it->second.size() + 1);
    return 1;
}

/* Renderer: extra texture folders and shader replacements, enabled mods only. */
static int tex_dir_hook(int i, char* out, size_t n)
{
    int k = 0;
    for (auto& m : g_mods) {
        if (!m.booted || !m.ntex) continue;
        if (k++ == i) { snprintf(out, n, "%s\\textures", m.dir.c_str()); return 1; }
    }
    return 0;
}
static int shader_hook(uint32_t fp, char* out, size_t n)
{
    for (auto it = g_mods.rbegin(); it != g_mods.rend(); ++it) {
        if (!it->booted || !it->nshader) continue;
        char p[MAX_PATH * 2];
        snprintf(p, sizeof p, "%s\\shaders\\fp_ovr_%08X.hlsl", it->dir.c_str(), fp);
        if (is_file(p)) { snprintf(out, n, "%s", p); return 1; }
        snprintf(p, sizeof p, "%s\\shaders\\fp_ovr_%08x.hlsl", it->dir.c_str(), fp);
        if (is_file(p)) { snprintf(out, n, "%s", p); return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Plugins
 * ----------------------------------------------------------------------*/
static void api_log(const char* fmt, ...)
{
    char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    const int m = t_cur_mod;
    fprintf(stderr, "[mod:%s] %s\n", m >= 0 && m < (int)g_mods.size() ? g_mods[m].id.c_str() : "?", b);
}
static unsigned api_frame() { return (unsigned)g_frame; }
static bool game_focused()
{
    HWND fg = GetForegroundWindow(); DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return fg && pid == GetCurrentProcessId();
}
static int api_key(int vk) { return !g_menu_open && game_focused() && (GetAsyncKeyState(vk) & 0x8000) ? 1 : 0; }
static int api_cheat_get(const char* name)
{
    const int mi = t_cur_mod; if (mi < 0 || !name) return -1;
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto& c : g_mods[mi].cheats) if (!_stricmp(c.name.c_str(), name)) return c.on && g_mods[mi].enabled ? 1 : 0;
    return -1;
}
/* A short notice at the top of the screen when a script flips a cheat (its
 * hotkeys), so the player sees what the key did. Drawn by toast_tick. */
static std::mutex g_toast_lock;
static char g_toast_text[96];
static unsigned g_toast_gen;
static void toast(const char* text)
{
    std::lock_guard<std::mutex> lk(g_toast_lock);
    snprintf(g_toast_text, sizeof g_toast_text, "%s", text);
    g_toast_gen++;
}
static int api_cheat_set(const char* name, int on)
{
    const int mi = t_cur_mod; if (mi < 0 || !name) return -1;
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto& c : g_mods[mi].cheats)
        if (!_stricmp(c.name.c_str(), name)) {
            if (c.on != (on != 0) && g_mods[mi].enabled) {
                cheat_set_locked(g_mods[mi], c, on != 0);
                save_config_locked();
                char t[96]; snprintf(t, sizeof t, "%s: %s", c.name.c_str(), on ? "ON" : "OFF");
                toast(t);
            }
            return 1;
        }
    return -1;
}

/* Whether enabling or disabling this mod only takes effect on restart: it has
 * replacement files, textures, shaders or DLL plugins. Scripts and cheats
 * start and stop right away. */
static bool needs_restart(const Mod& m)
{
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((m.dir + "\\*.dll").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) { FindClose(h); return true; }
    return is_dir(m.dir + "\\files") || is_dir(m.dir + "\\textures") || is_dir(m.dir + "\\shaders");
}

/* Online play is mod-free. The lobby (ms_lobby.cpp) asks ms_mods_any_on before the
 * game may connect, and while the game is online nothing can be switched on. A mod
 * that was switched off but still has its files loaded counts until a restart. */
extern "C" int ms_online_active(void);
extern "C" int ms_mods_any_on(void)
{
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto& m : g_mods) if (m.enabled || (m.booted && needs_restart(m))) return 1;
    return 0;
}
extern "C" void ms_mods_online_refused(void) { toast("Online: turn mods off (F10)"); }

static void load_plugins(int mi)
{
    Mod& m = g_mods[mi];
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((m.dir + "\\*.dll").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    m.api.version = MSMOD_API_VERSION; m.api.vm_base = vm_base;
    m.api.mod_dir = m.dir.c_str(); m.api.mod_name = m.id.c_str();
    m.api.log = api_log; m.api.guest_valid = guest_valid;
    m.api.read8 = api_r8; m.api.read16 = api_r16; m.api.read32 = api_r32; m.api.readf = api_rf;
    m.api.write8 = api_w8; m.api.write16 = api_w16; m.api.write32 = api_w32; m.api.writef = api_wf;
    m.api.read_bytes = g_read; m.api.write_bytes = g_write;
    m.api.frame_count = api_frame; m.api.key_down = api_key;
    m.api.cheat_get = api_cheat_get; m.api.cheat_set = api_cheat_set;
    do {
        std::string p = m.dir + "\\" + fd.cFileName;
        HMODULE dll = LoadLibraryExA(p.c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) { MLOG("%s: LoadLibrary failed (%lu)", p.c_str(), GetLastError()); continue; }
        auto init = (msmod_init_fn)GetProcAddress(dll, "msmod_init");
        if (!init) { MLOG("%s: no msmod_init export, not a plugin", p.c_str()); FreeLibrary(dll); continue; }
        t_cur_mod = mi;
        int rc = init(&m.api);
        t_cur_mod = -1;
        if (rc != 0) { MLOG("%s: msmod_init returned %d, unloaded", p.c_str(), rc); FreeLibrary(dll); continue; }
        m.dlls.push_back(dll);
        if (auto f = (msmod_frame_fn)GetProcAddress(dll, "msmod_frame")) m.frame_fns.push_back(f);
        if (auto f = (msmod_shutdown_fn)GetProcAddress(dll, "msmod_shutdown")) m.shutdown_fns.push_back(f);
        MLOG("plugin %s loaded", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
/* ------------------------------------------------------------------------
 * Lua scripts: mods/<name>/main.lua, one Lua state per mod. The script gets
 * a global table `ms` (same calls as the plugin API) and may define global
 * on_frame(frame) and on_shutdown().
 * ----------------------------------------------------------------------*/
static std::mutex g_lua_lock;
static int mod_of(lua_State* L) { return (int)lua_tointeger(L, lua_upvalueindex(1)); }
static uint32_t l_addr(lua_State* L, int i) { return (uint32_t)(lua_Unsigned)luaL_checkinteger(L, i); }

static int l_log(lua_State* L)
{
    const int n = lua_gettop(L);       // before buffinit: in 5.4 it pushes a placeholder
    luaL_Buffer b; luaL_buffinit(L, &b);
    for (int i = 1; i <= n; i++) { if (i > 1) luaL_addchar(&b, ' '); luaL_tolstring(L, i, NULL); luaL_addvalue(&b); }
    luaL_pushresult(&b);
    t_cur_mod = mod_of(L);
    api_log("%s", lua_tostring(L, -1));
    return 0;
}
static int l_valid(lua_State* L) { lua_pushboolean(L, guest_valid(l_addr(L, 1), (uint32_t)luaL_optinteger(L, 2, 1))); return 1; }
static int l_r8(lua_State* L)  { lua_pushinteger(L, api_r8(l_addr(L, 1))); return 1; }
static int l_r16(lua_State* L) { lua_pushinteger(L, api_r16(l_addr(L, 1))); return 1; }
static int l_r32(lua_State* L) { lua_pushinteger(L, api_r32(l_addr(L, 1))); return 1; }
static int l_rf(lua_State* L)  { lua_pushnumber(L, api_rf(l_addr(L, 1))); return 1; }
static int l_w8(lua_State* L)  { lua_pushboolean(L, api_w8(l_addr(L, 1), (uint8_t)luaL_checkinteger(L, 2))); return 1; }
static int l_w16(lua_State* L) { lua_pushboolean(L, api_w16(l_addr(L, 1), (uint16_t)luaL_checkinteger(L, 2))); return 1; }
static int l_w32(lua_State* L) { lua_pushboolean(L, api_w32(l_addr(L, 1), (uint32_t)(lua_Unsigned)luaL_checkinteger(L, 2))); return 1; }
static int l_wf(lua_State* L)  { lua_pushboolean(L, api_wf(l_addr(L, 1), (float)luaL_checknumber(L, 2))); return 1; }
static int l_rbytes(lua_State* L)
{
    const uint32_t a = l_addr(L, 1); const lua_Integer n = luaL_checkinteger(L, 2);
    luaL_argcheck(L, n >= 0 && n <= (1 << 20), 2, "0..1048576 bytes");
    std::vector<char> buf((size_t)n);
    if (n && !g_read(a, buf.data(), (uint32_t)n)) { lua_pushnil(L); return 1; }
    lua_pushlstring(L, buf.data(), (size_t)n); return 1;
}
static int l_wbytes(lua_State* L)
{
    size_t n; const char* s = luaL_checklstring(L, 2, &n);
    lua_pushboolean(L, g_write(l_addr(L, 1), s, (uint32_t)n)); return 1;
}
static int l_frame(lua_State* L) { lua_pushinteger(L, api_frame()); return 1; }
/* time(): seconds since an arbitrary start, high resolution. */
static int l_time(lua_State* L)
{
    static LARGE_INTEGER f, t0; if (!f.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); }
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    lua_pushnumber(L, (double)(t.QuadPart - t0.QuadPart) / (double)f.QuadPart); return 1;
}
/* alloc(size): zeroed guest memory for a mod's own data, 16-byte aligned, never
 * freed (call it once and keep the address). It comes from a 2 MB arena at
 * 0x0FA00000, between the GCM scratch structs (0x0F800000, a few KB) and the
 * main thread's stack (0x0FE00000-0x0FF00000), which the game never uses.
 * nil when the arena is full. */
static int l_alloc(lua_State* L)
{
    static std::mutex m; static uint32_t next = 0x0FA00000u;
    const uint32_t end = 0x0FC00000u;
    const lua_Integer n = luaL_checkinteger(L, 1);
    luaL_argcheck(L, n > 0 && n <= 0x100000, 1, "1..1048576 bytes");
    std::lock_guard<std::mutex> lk(m);
    const uint32_t a = next, sz = ((uint32_t)n + 15u) & ~15u;
    if (!vm_base || sz > end - a || !VirtualAlloc(vm_base + a, sz, MEM_COMMIT, PAGE_READWRITE)) { lua_pushnil(L); return 1; }
    next = a + sz;
    lua_pushinteger(L, a); return 1;
}
/* player_competitor(): the local player's Competitor object (guest address), or nil. */
static int l_player_comp(lua_State* L) { const uint32_t c = ms_player_competitor(); if (c) lua_pushinteger(L, c); else lua_pushnil(L); return 1; }
/* key(0x78) or key("F9") / key("A") / key("SPACE") etc. */
static int l_key(lua_State* L)
{
    int vk = 0;
    if (lua_type(L, 1) == LUA_TNUMBER) vk = (int)lua_tointeger(L, 1);
    else {
        std::string k = luaL_checkstring(L, 1);
        for (auto& c : k) c = (char)toupper((unsigned char)c);
        static const std::pair<const char*, int> named[] = {
            {"SPACE", VK_SPACE}, {"ENTER", VK_RETURN}, {"ESC", VK_ESCAPE}, {"TAB", VK_TAB},
            {"SHIFT", VK_SHIFT}, {"CTRL", VK_CONTROL}, {"ALT", VK_MENU}, {"BACKSPACE", VK_BACK},
            {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT},
            {"HOME", VK_HOME}, {"END", VK_END}, {"PGUP", VK_PRIOR}, {"PGDN", VK_NEXT},
            {"INSERT", VK_INSERT}, {"DELETE", VK_DELETE} };
        if (k.size() == 1 && isalnum((unsigned char)k[0])) vk = k[0];
        else if (k.size() >= 2 && k[0] == 'F' && isdigit((unsigned char)k[1])) { int n = atoi(k.c_str() + 1); if (n >= 1 && n <= 24) vk = VK_F1 + n - 1; }
        else for (auto& p : named) if (k == p.first) vk = p.second;
        if (!vk) return luaL_argerror(L, 1, "unknown key name");
    }
    lua_pushboolean(L, api_key(vk)); return 1;
}
static int l_cheat(lua_State* L)
{
    t_cur_mod = mod_of(L);
    const int r = api_cheat_get(luaL_checkstring(L, 1));
    if (r < 0) lua_pushnil(L); else lua_pushboolean(L, r);
    return 1;
}
static int l_set_cheat(lua_State* L)
{
    t_cur_mod = mod_of(L);
    lua_pushboolean(L, api_cheat_set(luaL_checkstring(L, 1), lua_toboolean(L, 2)) > 0);
    return 1;
}

/* On-screen gauge: ms.gauge(value [, max [, unit]]) shows a dial in the
 * top-left corner of the game window; call it every frame while it should
 * show. ms.gauge(nil), or no call for 0.3 s, hides it. Drawn by the menu
 * thread (hud_tick) and composited by the renderer, only while driving. */
static std::mutex g_hud_lock;
static float g_hud_val, g_hud_max = 240.0f;
static char g_hud_unit[16] = "km/h";
static ULONGLONG g_hud_at;
static int l_gauge(lua_State* L)
{
    std::lock_guard<std::mutex> lk(g_hud_lock);
    if (lua_isnoneornil(L, 1)) { g_hud_at = 0; return 0; }
    const float v = (float)luaL_checknumber(L, 1), mx = (float)luaL_optnumber(L, 2, 240);
    g_hud_val = v == v ? v : 0.0f;
    g_hud_max = mx > 0 ? mx : 240.0f;
    snprintf(g_hud_unit, sizeof g_hud_unit, "%s", luaL_optstring(L, 3, "km/h"));
    g_hud_at = GetTickCount64();
    return 0;
}

/* Runs global fn by name; on error logs it and returns false. */
static bool lua_call_global(Mod& m, int mi, const char* fn, int nargs_int, lua_Integer arg)
{
    lua_State* L = m.L;
    if (lua_getglobal(L, fn) != LUA_TFUNCTION) { lua_pop(L, 1); return true; }
    if (nargs_int) lua_pushinteger(L, arg);
    t_cur_mod = mi;
    const bool ok = lua_pcall(L, nargs_int, 0, 0) == LUA_OK;
    if (!ok) { api_log("Lua error in %s: %s", fn, lua_tostring(L, -1)); lua_pop(L, 1); }
    return ok;
}

static void load_script(int mi)
{
    Mod& m = g_mods[mi];
    const std::string main = m.dir + "\\main.lua";
    if (!is_file(main)) return;
    lua_State* L = luaL_newstate();
    if (!L) { MLOG("%s: out of memory for Lua", m.id.c_str()); return; }
    /* No io/os/debug: scripts reach the game through `ms` only. */
    static const luaL_Reg libs[] = {
        {LUA_GNAME, luaopen_base}, {LUA_LOADLIBNAME, luaopen_package}, {LUA_COLIBNAME, luaopen_coroutine},
        {LUA_TABLIBNAME, luaopen_table}, {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math}, {LUA_UTF8LIBNAME, luaopen_utf8} };
    for (auto& l : libs) { luaL_requiref(L, l.name, l.func, 1); lua_pop(L, 1); }
    /* require() looks in the mod folder only and never loads DLLs. */
    lua_getglobal(L, "package");
    lua_pushstring(L, (m.dir + "\\?.lua;" + m.dir + "\\?\\init.lua").c_str()); lua_setfield(L, -2, "path");
    lua_pushstring(L, ""); lua_setfield(L, -2, "cpath");
    lua_pop(L, 1);
    lua_pushnil(L); lua_setglobal(L, "dofile");
    lua_pushnil(L); lua_setglobal(L, "loadfile");

    static const luaL_Reg fns[] = {
        {"log", l_log}, {"valid", l_valid},
        {"read8", l_r8}, {"read16", l_r16}, {"read32", l_r32}, {"readf", l_rf},
        {"write8", l_w8}, {"write16", l_w16}, {"write32", l_w32}, {"writef", l_wf},
        {"read_bytes", l_rbytes}, {"write_bytes", l_wbytes},
        {"frame", l_frame}, {"key", l_key}, {"cheat", l_cheat}, {"set_cheat", l_set_cheat}, {"gauge", l_gauge}, {"player_competitor", l_player_comp}, {"time", l_time}, {"alloc", l_alloc},
        {NULL, NULL} };
    lua_newtable(L);
    lua_pushinteger(L, mi);
    luaL_setfuncs(L, fns, 1);
    lua_pushstring(L, m.id.c_str());  lua_setfield(L, -2, "mod_name");
    lua_pushstring(L, m.dir.c_str()); lua_setfield(L, -2, "mod_dir");
    lua_setglobal(L, "ms");
    lua_pushinteger(L, mi); lua_pushcclosure(L, l_log, 1); lua_setglobal(L, "print");

    t_cur_mod = mi;
    if (luaL_loadfile(L, main.c_str()) != LUA_OK || lua_pcall(L, 0, 0, 0) != LUA_OK) {
        api_log("Lua error loading main.lua: %s", lua_tostring(L, -1));
        lua_close(L);
        t_cur_mod = -1;
        return;
    }
    t_cur_mod = -1;
    m.L = L;
    lua_getglobal(L, "on_frame"); m.lua_frame = lua_isfunction(L, -1); lua_pop(L, 1);
    MLOG("script %s\\main.lua loaded", m.id.c_str());
}

static void plugins_shutdown()
{
    for (int i = 0; i < (int)g_mods.size(); i++) {
        t_cur_mod = i;
        for (auto f : g_mods[i].shutdown_fns) f();
        if (Mod& m = g_mods[i]; m.L) {
            std::lock_guard<std::mutex> lk(g_lua_lock);   /* the frame thread may still be running */
            m.lua_frame = false;
            lua_call_global(m, i, "on_shutdown", 0, 0);
            lua_close(m.L);
            m.L = nullptr;
        }
    }
    t_cur_mod = -1;
}

/* ------------------------------------------------------------------------
 * Menu (F10 on the keyboard, hold Select + press Start on a controller): drawn by the renderer
 * over the game's frame. While it is open the game sees neither the keys nor the pad. The
 * hints in the footer follow the device used last: keyboard keys, or the
 * buttons of the controller in hand (Xbox, PlayStation, Nintendo).
 * ----------------------------------------------------------------------*/
struct Row { int mod, cheat; };
/* The menu and the gauge are drawn by the renderer over the finished frame
 * (rsx_host_layers in rsx_d3d12_backend.c), so they show in windowed and
 * fullscreen alike and in game captures. The menu thread paints them into
 * premultiplied BGRA buffers; the render thread copies them out under
 * g_layer_lock (taken in layers_cb, given back in layers_release). */
extern "C" {
typedef struct rsx_host_layer { int x, y, dw, dh; int w, h; const unsigned char* bgra; unsigned gen; } rsx_host_layer;
extern int  (*volatile rsx_host_layers)(unsigned bw, unsigned bh, rsx_host_layer* out, int max);
extern void (*volatile rsx_host_layers_release)(void);
}
struct Layer { std::vector<uint32_t> px; int w = 0, h = 0, x = 0, y = 0; unsigned gen = 0; bool on = false; };
static std::mutex g_layer_lock;
static Layer g_l_hud, g_l_menu, g_l_toast;        /* slots 0, 1 and 2, always in that order */
static volatile LONG g_bb_w = 1280, g_bb_h = 720;  /* backbuffer size, from the render thread */
static int layers_cb(unsigned bw, unsigned bh, rsx_host_layer* out, int max)
{
    g_layer_lock.lock();
    InterlockedExchange(&g_bb_w, (LONG)bw); InterlockedExchange(&g_bb_h, (LONG)bh);
    int n = 0;
    for (Layer* l : { &g_l_hud, &g_l_menu, &g_l_toast }) {
        if (n >= max) break;
        rsx_host_layer& o = out[n++];
        const bool vis = l->on && l->w > 0 && !l->px.empty();
        o.x = l->x; o.y = l->y; o.w = l->w; o.h = l->h;
        o.dw = vis ? l->w : 0; o.dh = vis ? l->h : 0;   /* hidden: keep the slot, draw nothing */
        o.bgra = l->px.empty() ? NULL : (const unsigned char*)l->px.data(); o.gen = l->gen;
    }
    return n;
}
static void layers_release() { g_layer_lock.unlock(); }
/* Copies d (premultiplied BGRA, w x h, top row first) into layer l at x, y. */
static void layer_set(Layer& l, const uint32_t* d, int w, int h, int x, int y)
{
    std::lock_guard<std::mutex> lk(g_layer_lock);
    l.px.assign(d, d + (size_t)w * h); l.w = w; l.h = h; l.x = x; l.y = y; l.gen++; l.on = true;
}
static void layer_hide(Layer& l) { std::lock_guard<std::mutex> lk(g_layer_lock); l.on = false; }

static int g_sel = 0, g_scroll = 0;
static const int kRowH = 26, kTop = 52, kFoot = 62, kW = 680, kGlyph = 18;
static volatile LONG g_menu_kb = 1;      /* footer shows keyboard keys */

static std::vector<Row> menu_rows()
{
    std::vector<Row> r;
    for (int i = 0; i < (int)g_mods.size(); i++) {
        r.push_back({ i, -1 });
        for (int c = 0; c < (int)g_mods[i].cheats.size(); c++) r.push_back({ i, c });
    }
    return r;
}

/* ---- button glyphs ---- */
enum { GL_UP, GL_DOWN, GL_ENTER, GL_F10, GL_DPAD, GL_SOUTH, GL_EAST };
enum { GK_KBM = 0, GK_XBOX = 1, GK_PS = 2, GK_SWITCH = 3, GK_GENERIC = 4 };
static int menu_glyph_kind()
{
    if (g_menu_kb) return GK_KBM;
    const int k = cellPad_host_glyph_kind();
    return k <= 0 || k > GK_GENERIC ? GK_XBOX : k;
}
static const wchar_t* glyph_cap_label(int g)
{
    return g == GL_UP ? L"\x2191" : g == GL_DOWN ? L"\x2193" : g == GL_ENTER ? L"Enter" : g == GL_F10 ? L"F10" : NULL;
}
/* Draws glyph g with its left edge at x, centred on yc; returns its width.
 * Painted at 4x and scaled down with HALFTONE, which smooths the edges. */
static int draw_glyph(HDC dc, int x, int yc, int g, int kind, COLORREF bg)
{
    const int Q = 4, H = kGlyph;
    static HFONT cap1 = CreateFontA(-11, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name());
    static HFONT cap4 = CreateFontA(-11 * Q, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name());
    static HFONT let4 = CreateFontA(-12 * Q, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name());
    const wchar_t* cap = glyph_cap_label(g);
    int W = H;
    if (cap) {
        SIZE sz; HGDIOBJ o = SelectObject(dc, cap1);
        GetTextExtentPoint32W(dc, cap, (int)wcslen(cap), &sz); SelectObject(dc, o);
        W = std::max(H, (int)sz.cx + 10);
    }
    HDC md = CreateCompatibleDC(dc);
    HBITMAP bm = CreateCompatibleBitmap(dc, W * Q, H * Q);
    HGDIOBJ ob = SelectObject(md, bm);
    RECT all = { 0, 0, W * Q, H * Q };
    HBRUSH bgb = CreateSolidBrush(bg); FillRect(md, &all, bgb); DeleteObject(bgb);
    SetBkMode(md, TRANSPARENT);
    auto pen = [&](COLORREF c, int w) { LOGBRUSH lb = { BS_SOLID, c, 0 };
        return ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, w, &lb, 0, NULL); };
    auto letter = [&](const wchar_t* t, COLORREF c) {
        SelectObject(md, let4); SetTextColor(md, c);
        DrawTextW(md, t, -1, &all, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX); };
    const int S = H * Q;
    if (cap) {                                   /* keyboard key */
        HPEN p = pen(RGB(150, 156, 172), 5); HBRUSH b = CreateSolidBrush(RGB(44, 48, 62));
        HGDIOBJ op = SelectObject(md, p), obr = SelectObject(md, b);
        RoundRect(md, 3, 3, W * Q - 3, S - 3, 6 * Q, 6 * Q);
        SelectObject(md, op); SelectObject(md, obr); DeleteObject(p); DeleteObject(b);
        SelectObject(md, cap4); SetTextColor(md, RGB(236, 238, 244));
        RECT tr = all; tr.bottom -= Q;           /* a hair above centre looks centred */
        DrawTextW(md, cap, -1, &tr, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    } else if (g == GL_DPAD) {                   /* d-pad, up and down lit */
        const int t = S * 30 / 100, m = S * 8 / 100;
        RECT hb = { m, (S - t) / 2, S - m, (S + t) / 2 }, vb = { (S - t) / 2, m, (S + t) / 2, S - m };
        HBRUSH dim = CreateSolidBrush(RGB(92, 98, 114)), lit = CreateSolidBrush(RGB(230, 232, 238));
        FillRect(md, &hb, dim); FillRect(md, &vb, lit);
        DeleteObject(dim); DeleteObject(lit);
    } else {                                     /* face button */
        HBRUSH b = CreateSolidBrush(RGB(40, 44, 58)); HGDIOBJ obr = SelectObject(md, b), op = SelectObject(md, GetStockObject(NULL_PEN));
        Ellipse(md, 0, 0, S, S);
        SelectObject(md, obr); SelectObject(md, op); DeleteObject(b);
        const bool south = g == GL_SOUTH;
        if (kind == GK_XBOX) letter(south ? L"A" : L"B", south ? RGB(110, 200, 80) : RGB(238, 84, 72));
        else if (kind == GK_SWITCH) letter(south ? L"B" : L"A", RGB(226, 228, 234));   /* Nintendo: B bottom, A right */
        else {                                   /* PlayStation shapes; plain white on other pads */
            const COLORREF c = kind == GK_PS ? (south ? RGB(130, 178, 246) : RGB(246, 98, 98)) : RGB(226, 228, 234);
            HPEN p = pen(c, S * 10 / 100); HGDIOBJ op2 = SelectObject(md, p), ob2 = SelectObject(md, GetStockObject(NULL_BRUSH));
            if (south) {
                const int a = S * 31 / 100, z = S - a;
                MoveToEx(md, a, a, NULL); LineTo(md, z, z); MoveToEx(md, z, a, NULL); LineTo(md, a, z);
            } else {
                const int a = S * 28 / 100;
                Ellipse(md, a, a, S - a, S - a);
            }
            SelectObject(md, op2); SelectObject(md, ob2); DeleteObject(p);
        }
    }
    SetStretchBltMode(dc, HALFTONE); SetBrushOrgEx(dc, 0, 0, NULL);
    StretchBlt(dc, x, yc - H / 2, W, H, md, 0, 0, W * Q, H * Q, SRCCOPY);
    SelectObject(md, ob); DeleteObject(bm); DeleteDC(md);
    return W;
}

static void menu_paint(HDC dc, int w, int h)
{
    static HFONT big = CreateFontA(-20, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, ui_font_name());
    static HFONT fnt = CreateFontA(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, ui_font_name());
    static HFONT sml = CreateFontA(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, ui_font_name());
    const COLORREF bgc = RGB(16, 18, 24);
    RECT rc = { 0, 0, w, h };
    HBRUSH bg = CreateSolidBrush(bgc); FillRect(dc, &rc, bg); DeleteObject(bg);
    RECT bar = { 0, 0, w, 4 }; HBRUSH ac = CreateSolidBrush(RGB(255, 132, 36)); FillRect(dc, &bar, ac);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, big); SetTextColor(dc, RGB(255, 255, 255));
    TextOutA(dc, 18, 14, "Mods", 4);
    SelectObject(dc, sml); SetTextColor(dc, RGB(140, 146, 160));
    char sub[512];
    snprintf(sub, sizeof sub, "%d installed  \xB7  %s", (int)g_mods.size(), g_dir.c_str());
    RECT sr = { 80, 20, w - 16, 40 }; DrawTextA(dc, sub, -1, &sr, DT_SINGLELINE | DT_END_ELLIPSIS | DT_LEFT);

    std::lock_guard<std::mutex> lk(g_lock);
    auto rows = menu_rows();
    const int vis = (h - kTop - kFoot) / kRowH;
    if (rows.empty()) {
        SelectObject(dc, fnt); SetTextColor(dc, RGB(200, 204, 214));
        RECT r = { 18, kTop + 6, w - 18, kTop + 80 };
        DrawTextA(dc, "No mods installed. Put a mod folder in the mods folder and restart the game.",
                  -1, &r, DT_WORDBREAK);
    }
    for (int k = 0; k < vis && g_scroll + k < (int)rows.size(); k++) {
        const Row rw = rows[g_scroll + k];
        const Mod& m = g_mods[rw.mod];
        const int y = kTop + k * kRowH;
        if (g_scroll + k == g_sel) {
            RECT hl = { 8, y, w - 8, y + kRowH - 2 };
            HBRUSH b = CreateSolidBrush(RGB(44, 50, 66)); FillRect(dc, &hl, b); DeleteObject(b);
            RECT edge = { 8, y, 11, y + kRowH - 2 }; FillRect(dc, &edge, ac);
        }
        const bool on = rw.cheat < 0 ? m.enabled : m.cheats[rw.cheat].on;
        const bool live = rw.cheat < 0 || m.enabled;
        const int x = rw.cheat < 0 ? 20 : 48;
        RECT box = { x, y + 6, x + 13, y + 19 };
        HBRUSH bb = CreateSolidBrush(on ? (live ? RGB(255, 132, 36) : RGB(110, 90, 70)) : RGB(60, 64, 76));
        FillRect(dc, &box, bb); DeleteObject(bb);
        SelectObject(dc, fnt);
        SetTextColor(dc, live ? RGB(232, 234, 240) : RGB(110, 114, 126));
        std::string label = rw.cheat < 0 ? (m.title.empty() ? m.id : m.title) : m.cheats[rw.cheat].name;
        if (rw.cheat < 0 && !m.version.empty()) label += "  " + m.version;
        RECT tr = { x + 22, y + 2, w - 250, y + kRowH };
        DrawTextA(dc, label.c_str(), -1, &tr, DT_SINGLELINE | DT_END_ELLIPSIS);
        std::string info;
        if (rw.cheat < 0) {
            if (m.enabled != m.booted && needs_restart(m)) info = "restart to apply";
            else {
                char b[128]; b[0] = 0;
                auto add = [&](int n, const char* one, const char* many) {
                    if (!n) return; char t[48]; snprintf(t, sizeof t, "%s%d %s", b[0] ? ", " : "", n, n == 1 ? one : many); strncat(b, t, sizeof b - strlen(b) - 1); };
                add(m.nfiles, "file", "files"); add(m.ntex, "texture", "textures");
                add(m.nshader, "shader", "shaders"); add((int)m.dlls.size(), "plugin", "plugins");
                add(m.L ? 1 : 0, "script", "scripts");
                info = b;
            }
        } else info = m.cheats[rw.cheat].frame ? "every frame" : "";
        SelectObject(dc, sml);
        SetTextColor(dc, m.enabled != m.booted && rw.cheat < 0 ? RGB(255, 200, 90) : RGB(130, 136, 150));
        RECT ir = { w - 245, y + 5, w - 18, y + kRowH };
        DrawTextA(dc, info.c_str(), -1, &ir, DT_SINGLELINE | DT_RIGHT | DT_END_ELLIPSIS);
    }
    /* footer: description of the selected row, then the buttons */
    SelectObject(dc, sml); SetTextColor(dc, RGB(170, 176, 190));
    std::string desc;
    if (g_sel < (int)rows.size()) {
        const Row rw = rows[g_sel]; const Mod& m = g_mods[rw.mod];
        if (rw.cheat < 0) { desc = m.desc; if (!m.author.empty()) desc += (desc.empty() ? "by " : "  \xB7  by ") + m.author; }
        else desc = m.cheats[rw.cheat].desc;
    }
    RECT dr = { 18, h - kFoot + 4, w - 18, h - 30 };
    DrawTextA(dc, desc.c_str(), -1, &dr, DT_SINGLELINE | DT_END_ELLIPSIS);
    const int kind = menu_glyph_kind(), fy = h - 16;
    int fx = 18;
    auto hint = [&](std::initializer_list<int> gs, const char* label) {
        for (int g : gs) fx += draw_glyph(dc, fx, fy, g, kind, bgc) + 3;
        fx += 4;
        SelectObject(dc, sml); SetTextColor(dc, RGB(196, 200, 212));
        SIZE sz; GetTextExtentPoint32A(dc, label, (int)strlen(label), &sz);
        RECT r = { fx, fy - 10, fx + sz.cx + 2, fy + 10 };
        DrawTextA(dc, label, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        fx += sz.cx + 20;
    };
    if (kind == GK_KBM) { hint({ GL_UP, GL_DOWN }, "select"); hint({ GL_ENTER }, "toggle"); hint({ GL_F10 }, "close"); }
    else                { hint({ GL_DPAD }, "select"); hint({ GL_SOUTH }, "toggle"); hint({ GL_EAST }, "close"); }
    SelectObject(dc, sml); SetTextColor(dc, RGB(120, 126, 140));
    RECT kr = { fx, fy - 10, w - 18, fy + 10 };
    DrawTextA(dc, "Cheats apply now; mods on restart", -1, &kr, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_END_ELLIPSIS);
    DeleteObject(ac);
}
/* Paints the menu at the backbuffer's scale (1x at 1080 lines) and hands it
 * to the renderer: centred, a third of the way down, 93% opaque. */
static void menu_render()
{
    int n; { std::lock_guard<std::mutex> lk(g_lock); n = (int)menu_rows().size(); }
    const int lh = kTop + std::max(3, std::min(n, 18)) * kRowH + kFoot;
    const int bw = (int)g_bb_w, bh = (int)g_bb_h;
    const float s = std::max(0.67f, std::min(4.0f, bh / 1080.0f));
    const int w = (int)(kW * s + 0.5f), h = (int)(lh * s + 0.5f);
    static HDC dc; static HBITMAP bm; static uint32_t* px; static int cw, ch;
    if (!dc) dc = CreateCompatibleDC(NULL);
    if (w != cw || h != ch) {
        if (bm) { DeleteObject(bm); bm = NULL; px = NULL; }
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = NULL;
        bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!bm) { static int said; if (said++ < 3) MLOG("menu surface failed (%dx%d)", w, h); cw = ch = 0; return; }
        SelectObject(dc, bm); px = (uint32_t*)bits; cw = w; ch = h;
    }
    RECT all = { 0, 0, w, h }; FillRect(dc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
    /* Scaled by the mapping mode, not a world transform: under GM_ADVANCED
     * GDI text loses its hinted spacing (words ran together). */
    SetMapMode(dc, MM_ANISOTROPIC);
    SetWindowExtEx(dc, kW, lh, NULL); SetViewportExtEx(dc, w, h, NULL);
    menu_paint(dc, kW, lh);
    SetMapMode(dc, MM_TEXT);
    GdiFlush();
    const uint32_t a = 238;
    for (size_t i = 0, e = (size_t)w * h; i < e; i++) {
        const uint32_t p = px[i];
        px[i] = (a << 24) | ((((p >> 16) & 255) * a / 255) << 16) | ((((p >> 8) & 255) * a / 255) << 8) | ((p & 255) * a / 255);
    }
    layer_set(g_l_menu, px, w, h, std::max((int)(16 * s), (bw - w) / 2), std::max((int)(16 * s), (bh - h) / 3));
}
static void menu_toggle_row()
{
    std::lock_guard<std::mutex> lk(g_lock);
    auto rows = menu_rows();
    if (g_sel >= (int)rows.size()) return;
    const Row rw = rows[g_sel];
    Mod& m = g_mods[rw.mod];
    const bool turning_on = rw.cheat < 0 ? !m.enabled : !m.cheats[rw.cheat].on;
    if (turning_on && ms_online_active()) { toast("No mods in online play"); return; }
    if (rw.cheat < 0) {
        m.enabled = !m.enabled;
        for (auto& c : m.cheats) {
            if (!c.on) continue;
            if (m.enabled) cheat_write(c); else cheat_restore(c);
        }
        if (!m.enabled) m.wind_down = 30;   /* a few more on_frame calls, with its cheats reading off */
        MLOG("%s %s (%s)", m.id.c_str(), m.enabled ? "enabled" : "disabled",
             needs_restart(m) ? "files, textures and plugins change on restart" : "applies now");
    } else {
        if (!m.enabled) return;
        Cheat& c = m.cheats[rw.cheat];
        cheat_set_locked(m, c, !c.on);
    }
    save_config_locked();
}

/* ---- controller: cellPad hands port 0's buttons here on every poll ---- */
enum { PC_UP = 1, PC_DOWN = 2, PC_TOGGLE = 4, PC_CLOSE = 8, PC_OPEN = 16, PC_PGUP = 32, PC_PGDN = 64 };
static volatile LONG g_pad_cmd = 0;               /* PC_* for the menu thread */
static int (*g_menu_input_next)(unsigned) = NULL; /* the PCific settings page */
static int pad_menu_input(unsigned btn)
{
    enum { B_SELECT = 0x01, B_START = 0x08, B_UP = 0x10, B_DOWN = 0x40, B_L1 = 0x400, B_R1 = 0x800,
           B_CIRCLE = 0x2000, B_CROSS = 0x4000 };
    static unsigned prev, rep_at;
    static bool deaf;   /* until Select, Start and Circle (which open and close it) are up; a held throttle does not count */
    static bool was_open; static unsigned held;   /* buttons down when the menu opened (a held throttle) */
    if (g_menu_open && !was_open) held = btn;
    was_open = g_menu_open;
    held &= btn;                                  /* count again once released */
    unsigned edge = btn & ~prev & ~held;
    prev = btn;
    /* Steam's desktop layout opens its keyboard on L3 + R3, so: hold Select
     * (View), press Start. cellPad keeps the held Select from the game. */
    const bool combo = (btn & B_SELECT) && (edge & B_START);
    if (g_menu_open) {
        const unsigned now = GetTickCount();
        const unsigned dirs = btn & (B_UP | B_DOWN);
        if (edge & dirs) rep_at = now + 400;
        else if (dirs && (int)(now - rep_at) >= 0) { edge |= dirs; rep_at = now + 110; }
        LONG c = 0;
        if (edge & B_UP) c |= PC_UP;
        if (edge & B_DOWN) c |= PC_DOWN;
        if (edge & B_L1) c |= PC_PGUP;
        if (edge & B_R1) c |= PC_PGDN;
        if (edge & B_CROSS) c |= PC_TOGGLE;
        if ((edge & B_CIRCLE) || combo) c |= PC_CLOSE;
        if (edge) InterlockedExchange(&g_menu_kb, 0);
        if (c) InterlockedOr(&g_pad_cmd, c);
        deaf = true;
        return 1;
    }
    if (deaf) { if (!(btn & (B_SELECT | B_START | B_CIRCLE))) deaf = false; else return 1; }
    const int r = g_menu_input_next ? g_menu_input_next(btn) : 0;
    if (r) return r;
    if (combo) { InterlockedOr(&g_pad_cmd, PC_OPEN); deaf = true; return 1; }
    return 0;
}

/* ---- on-screen gauge (ms.gauge) ---- */
static HDC g_hud_dc, g_txt_dc;
static HBITMAP g_hud_bmp, g_txt_bmp;
static uint32_t *g_hud_px, *g_txt_px;
static int g_hud_d;
static HFONT g_f_num, g_f_lab, g_f_unit;

static bool hud_surface(int d)
{
    if (d == g_hud_d) return g_hud_px && g_txt_px;
    auto mk = [&](HDC& dc, HBITMAP& bm, uint32_t*& px) {
        if (bm) { DeleteObject(bm); bm = NULL; px = NULL; }
        if (!dc) dc = CreateCompatibleDC(NULL);
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = d; bi.bmiHeader.biHeight = -d; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = NULL;
        bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        px = (uint32_t*)bits;
        if (bm) SelectObject(dc, bm);
    };
    mk(g_hud_dc, g_hud_bmp, g_hud_px);
    mk(g_txt_dc, g_txt_bmp, g_txt_px);
    for (HFONT* f : { &g_f_num, &g_f_lab, &g_f_unit }) if (*f) { DeleteObject(*f); *f = NULL; }
    auto font = [&](int px, int wt) { return CreateFontA(-px, 0, 0, 0, wt, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name()); };
    g_f_num = font(std::max(10, d * 23 / 100), FW_BOLD);
    g_f_lab = font(std::max(7, d * 66 / 1000), FW_SEMIBOLD);
    g_f_unit = font(std::max(7, d * 72 / 1000), FW_SEMIBOLD);
    g_hud_d = d;
    return g_hud_px && g_txt_px;
}

/* A round dial: dark disc, 270-degree scale with 12 ticks and numbers on
 * every other inner one (40, 80 ... 200 for the default max of 240), the filled part of the arc
 * and the needle at `shown`, and the value in digits under the hub. Shapes
 * are distance fields (smooth edges); text comes from GDI through a mask, one
 * colour channel per text kind. Output is premultiplied BGRA. */
static void hud_render(int d, float shown, float value, float mx, const char* unit)
{
    const float c = d * 0.5f, R = c - 1.5f, PI = 3.14159265f;
    const float ra = R * 0.84f, at = R * 0.085f;        /* arc radius, thickness */
    const float arc_len = 1.5f * PI * ra;               /* 270 degrees */
    const float f1 = std::max(0.0f, std::min(1.0f, shown / mx));
    float step = mx / 12.0f;                            /* a tick each 1/12 of the scale */
    auto ang = [&](float f) { return (225.0f - 270.0f * f) * PI / 180.0f; };

    /* text mask: R = scale numbers, G = value, B = unit */
    memset(g_txt_px, 0, (size_t)d * d * 4);
    SetBkMode(g_txt_dc, TRANSPARENT);
    SelectObject(g_txt_dc, g_f_lab); SetTextColor(g_txt_dc, RGB(255, 0, 0));
    for (int i = 2; i <= 10; i += 2) {                  /* not at the ends, where the value goes */
        const float a = ang(i / 12.0f), rl = R * 0.50f;
        const int x = (int)(c + cosf(a) * rl), y = (int)(c - sinf(a) * rl);
        char t[16]; snprintf(t, sizeof t, "%d", (int)(step * i + 0.5f));
        RECT r = { x - d / 8, y - d / 16, x + d / 8, y + d / 16 };
        DrawTextA(g_txt_dc, t, -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    }
    { char t[16]; snprintf(t, sizeof t, "%d", (int)(value + 0.5f));
      SelectObject(g_txt_dc, g_f_num); SetTextColor(g_txt_dc, RGB(0, 255, 0));
      RECT r = { 0, (int)(c + R * 0.24f), d, (int)(c + R * 0.66f) };
      DrawTextA(g_txt_dc, t, -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX); }
    { SelectObject(g_txt_dc, g_f_unit); SetTextColor(g_txt_dc, RGB(0, 0, 255));
      RECT r = { 0, (int)(c + R * 0.62f), d, (int)(c + R * 0.86f) };
      DrawTextA(g_txt_dc, unit, -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX); }
    GdiFlush();

    const float na = ang(f1), nx = cosf(na), ny = sinf(na);
    float tx[13], ty[13];
    for (int i = 0; i <= 12; i++) { const float a = ang(i / 12.0f); tx[i] = cosf(a); ty[i] = sinf(a); }
    auto cl = [](float v) { return v < 0 ? 0.0f : v > 1 ? 1.0f : v; };
    for (int y = 0; y < d; y++) for (int x = 0; x < d; x++) {
        const float px = x + 0.5f - c, py = c - (y + 0.5f), r = sqrtf(px * px + py * py);
        float A = 0, Rr = 0, Gg = 0, Bb = 0;           /* premultiplied, 0..1 */
        auto over = [&](float cr, float cg, float cb, float a) {
            if (a <= 0) return;
            Rr = cr * a + Rr * (1 - a); Gg = cg * a + Gg * (1 - a); Bb = cb * a + Bb * (1 - a); A = a + A * (1 - a); };
        const float disc = cl(R - r + 0.5f);
        if (disc <= 0) { g_hud_px[y * d + x] = 0; continue; }
        over(12 / 255.f, 14 / 255.f, 20 / 255.f, 0.68f * disc);
        over(1, 1, 1, 0.10f * cl(1.2f - fabsf(r - (R - 0.8f))));
        const float radial = cl(at * 0.5f - fabsf(r - ra) + 0.5f);
        if (radial > 0) {
            float phi = atan2f(py, px) * 180.0f / PI;
            if (phi < -135.0f) phi += 360.0f;
            float fp = (225.0f - phi) / 270.0f;
            if (fp > 7.0f / 6.0f) fp -= 4.0f / 3.0f;
            over(60 / 255.f, 66 / 255.f, 84 / 255.f, 0.95f * radial * cl(0.5f - std::max(-fp, fp - 1.0f) * arc_len));
            if (f1 > 0) {
                const float hot = cl((fp - 0.75f) / 0.25f);        /* orange, red towards the top end */
                over(1.0f, (132 - 80 * hot) / 255.f, (36 + 4 * hot) / 255.f,
                     radial * cl(0.5f - std::max(-fp, fp - f1) * arc_len));
            }
        }
        if (r > R * 0.62f && r < R * 0.76f)
            for (int i = 0; i <= 12; i++) {
                const float t = px * tx[i] + py * ty[i];               /* along the tick direction */
                const float l0 = R * ((i & 1) ? 0.68f : 0.64f), l1 = R * 0.74f;
                const float tt = std::max(l0, std::min(l1, t));
                const float dx = px - tx[i] * tt, dy = py - ty[i] * tt;
                const float cov = cl(((i & 1) ? 0.7f : 1.1f) - sqrtf(dx * dx + dy * dy) + 0.5f);
                over(1, 1, 1, 0.8f * cov);
            }
        const uint32_t tm = g_txt_px[y * d + x];
        over(178 / 255.f, 184 / 255.f, 198 / 255.f, ((tm >> 16) & 255) / 255.0f);
        {   /* needle: from just behind the hub to 0.8 R, tapering */
            const float t = px * nx + py * ny, tc = std::max(-R * 0.12f, std::min(R * 0.80f, t));
            const float dx = px - nx * tc, dy = py - ny * tc;
            const float k = (tc + R * 0.12f) / (R * 0.92f);
            const float hw = R * (0.042f - 0.030f * k);
            over(1.0f, 0.96f, 0.92f, cl(hw - sqrtf(dx * dx + dy * dy) + 0.5f));
        }
        over(1.0f, 132 / 255.f, 36 / 255.f, cl(R * 0.075f - r + 0.5f));
        over(16 / 255.f, 18 / 255.f, 24 / 255.f, cl(R * 0.03f - r + 0.5f));
        over(1, 1, 1, ((tm >> 8) & 255) / 255.0f);
        over(150 / 255.f, 156 / 255.f, 172 / 255.f, (tm & 255) / 255.0f);
        auto q = [](float v) { return (uint32_t)(v * 255.0f + 0.5f); };
        g_hud_px[y * d + x] = q(A) << 24 | q(Rr) << 16 | q(Gg) << 8 | q(Bb);
    }
}

static void hud_tick()
{
    static bool shown_now;
    static float shown = 0;
    static int last_v = -1, last_d;
    float v, mx; char unit[16]; ULONGLONG at;
    { std::lock_guard<std::mutex> lk(g_hud_lock); v = g_hud_val; mx = g_hud_max; at = g_hud_at; memcpy(unit, g_hud_unit, sizeof unit); }
    const ULONGLONG now = GetTickCount64();
    const int why = !at || now - at >= 300 ? 1 : cellPad_host_ui_state && cellPad_host_ui_state() != 0 ? 2 : 0;
    { static int last_why = -1, said; if (why != last_why && at && said < 40) { said++;
          static const char* const wn[] = { "shown", "no value", "not driving" };
          MLOG("gauge: %s", wn[why]); }
      last_why = why; }
    if (why) {
        if (shown_now) { layer_hide(g_l_hud); shown_now = false; }
        last_v = -1;
        return;
    }
    /* sized to the backbuffer: 168 px at 720 lines, 26 px from the corner */
    const float s = std::max(0.6f, std::min(4.0f, (int)g_bb_h / 720.0f));
    const int d = ((int)(168 * s)) & ~1;
    if (last_v < 0) shown = v;
    shown += (v - shown) * 0.45f;
    const int key = (int)(shown * 4) ^ ((int)(v + 0.5f) << 16);
    if (key == last_v && d == last_d && shown_now) return;
    if (!hud_surface(d)) return;
    hud_render(d, shown, v, mx, unit);
    GdiFlush();
    layer_set(g_l_hud, g_hud_px, d, d, (int)(26 * s), (int)(26 * s));
    shown_now = true;
    last_v = key; last_d = d;
}

/* The cheat notice: top centre, 1.8 s, hidden while the menu is open. */
static void toast_tick()
{
    static unsigned shown_gen; static ULONGLONG until; static bool on;
    char text[96]; unsigned gen;
    { std::lock_guard<std::mutex> lk(g_toast_lock); gen = g_toast_gen; memcpy(text, g_toast_text, sizeof text); }
    const ULONGLONG now = GetTickCount64();
    if (gen != shown_gen && !g_menu_open) {
        shown_gen = gen;
        const float s = std::max(0.67f, std::min(4.0f, (int)g_bb_h / 1080.0f));
        const int w = (int)(420 * s) & ~1, h = (int)(52 * s) & ~1;
        static HDC dc; static HBITMAP bm; static uint32_t* px; static int cw, ch; static HFONT f; static int fh;
        if (!dc) dc = CreateCompatibleDC(NULL);
        if (w != cw || h != ch) {
            if (bm) { DeleteObject(bm); bm = NULL; px = NULL; }
            BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
            void* bits = NULL;
            bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
            if (!bm) { cw = ch = 0; return; }
            SelectObject(dc, bm); px = (uint32_t*)bits; cw = w; ch = h;
        }
        if (!f || fh != h) { if (f) DeleteObject(f); fh = h;
            f = CreateFontA(-(int)(24 * s), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, ui_font_name()); }
        RECT all = { 0, 0, w, h }; FillRect(dc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SelectObject(dc, f); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
        DrawTextA(dc, text, -1, &all, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        GdiFlush();
        /* white text over a 75% dark panel, premultiplied */
        for (size_t i = 0, e = (size_t)w * h; i < e; i++) {
            const uint32_t t = px[i] & 255;                  /* text coverage (grey AA) */
            const uint32_t a = 191 + (255 - 191) * t / 255;
            const uint32_t bg = 18 * (255 - t) / 255 * 191 / 255, c = t + bg;
            px[i] = a << 24 | c << 16 | c << 8 | c;
        }
        layer_set(g_l_toast, px, w, h, ((int)g_bb_w - w) / 2, (int)(40 * s));
        until = now + 1800; on = true;
    }
    if (on && (now >= until || g_menu_open)) { layer_hide(g_l_toast); on = false; }
}

static DWORD WINAPI menu_thread(LPVOID)
{
    rsx_host_layers_release = layers_release;
    rsx_host_layers = layers_cb;
    { const char* e = getenv("MODS_MENU_PAD");   /* 0: no Select + Start, the pad never reaches the menu */
      if (!(e && e[0] == '0')) { g_menu_input_next = cellPad_host_menu_input; cellPad_host_menu_input = pad_menu_input;
                                 cellPad_host_select_chord = 1; } }
    const int keys[] = { VK_F10, VK_ESCAPE, VK_UP, VK_DOWN, VK_RETURN, VK_SPACE, VK_PRIOR, VK_NEXT };
    bool was[sizeof keys / sizeof keys[0]] = {};
    bool release_wait = false;
    int painted_kind = -1;
    for (;;) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        const bool focus = game_focused();
        bool down[sizeof keys / sizeof keys[0]];
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) down[i] = focus && (GetAsyncKeyState(keys[i]) & 0x8000);
        /* Debug: MODS_MENU_KEYS="100:F10,102:DOWN,104.5:ENTER,108:F10" presses
         * menu keys at those seconds after the menu thread starts (unattended
         * captures, where injected keystrokes may not reach the game). */
        { static int ns = -1; static double at[32]; static int vk[32]; static int si = 0;
          static ULONGLONG t0 = GetTickCount64();
          if (ns < 0) { ns = 0; const char* e = getenv("MODS_MENU_KEYS");
              while (e && *e && ns < 32) { double s = atof(e); const char* c = strchr(e, ':'); if (!c) break; c++;
                  const char* end = strchr(c, ','); std::string k(c, end ? (size_t)(end - c) : strlen(c));
                  int v = k == "F10" ? VK_F10 : k == "ESC" ? VK_ESCAPE : k == "UP" ? VK_UP : k == "DOWN" ? VK_DOWN :
                          k == "ENTER" ? VK_RETURN : k == "SPACE" ? VK_SPACE : 0;
                  if (v) { at[ns] = s; vk[ns] = v; ns++; }
                  e = end ? end + 1 : NULL; } }
          if (si < ns && (GetTickCount64() - t0) / 1000.0 >= at[si]) {
              for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) if (keys[i] == vk[si]) down[i] = !was[i];
              MLOG("scripted menu key 0x%02X", vk[si]); si++; } }
        auto press = [&](int vk) { for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) if (keys[i] == vk) return down[i] && !was[i]; return false; };
        const LONG pc = InterlockedExchange(&g_pad_cmd, 0);
        bool kb_any = false;
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) kb_any |= down[i] && !was[i];
        const bool kb_toggle = press(VK_F10) || (g_menu_open && press(VK_ESCAPE));
        const bool pad_toggle = g_menu_open ? (pc & PC_CLOSE) != 0 : (pc & PC_OPEN) != 0;
        if (kb_toggle || pad_toggle) {
            g_menu_open = !g_menu_open;
            if (g_menu_open) {
                InterlockedExchange(&g_menu_kb, kb_toggle ? 1 : 0);
                cellPad_host_keyboard_suppressed = 1;
                menu_render();
                painted_kind = menu_glyph_kind();
                MLOG("menu opened (%s)", kb_toggle ? "keyboard" : "controller");
            } else {
                layer_hide(g_l_menu);
                release_wait = true;      /* keep the game deaf until the closing key is up */
            }
        } else if (g_menu_open) {
            if (kb_any) InterlockedExchange(&g_menu_kb, 1);
            int n; { std::lock_guard<std::mutex> lk(g_lock); n = (int)menu_rows().size(); }
            const int vis = std::max<int>(3, std::min<int>(n, 18));
            int old = g_sel;
            if ((press(VK_UP) || (pc & PC_UP)) && g_sel > 0) g_sel--;
            if ((press(VK_DOWN) || (pc & PC_DOWN)) && g_sel + 1 < n) g_sel++;
            if (press(VK_PRIOR) || (pc & PC_PGUP)) g_sel = std::max(0, g_sel - vis);
            if (press(VK_NEXT) || (pc & PC_PGDN)) g_sel = std::max(0, std::min(n - 1, g_sel + vis));
            if (g_sel < g_scroll) g_scroll = g_sel;
            if (g_sel >= g_scroll + vis) g_scroll = g_sel - vis + 1;
            bool dirty = old != g_sel;
            if (press(VK_RETURN) || press(VK_SPACE) || (pc & PC_TOGGLE)) { menu_toggle_row(); dirty = true; }
            const int kind = menu_glyph_kind();
            if (kind != painted_kind) { painted_kind = kind; dirty = true; }
            static LONG drawn_bh;
            if (drawn_bh != g_bb_h) { drawn_bh = g_bb_h; dirty = true; }
            if (dirty) menu_render();
        }
        if (release_wait) {
            bool any = false;
            for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) any |= (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
            if (!any) { release_wait = false; cellPad_host_keyboard_suppressed = 0; }
        }
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) was[i] = down[i];
        hud_tick();
        toast_tick();
        Sleep(g_menu_open ? 15 : 30);
    }
}

/* ------------------------------------------------------------------------
 * Entry points (main.cpp)
 * ----------------------------------------------------------------------*/
extern "C" void mods_init(void)
{
    { const char* e = getenv("MODS"); if (e && e[0] == '0') { MLOG("off (MODS=0)"); return; } }
    g_dir = find_mods_dir();
    g_active = true;
    gfx_load();
    cam_load();

    /* mods.toml: order and enabled state, then cheat state */
    std::vector<std::pair<std::string, bool>> order;
    std::map<std::string, bool> cheat_on;
    {
        std::string sec;
        for (auto raw : read_lines(g_dir + "\\mods.toml")) {
            std::string s = trim(strip_comment(raw));
            if (s.empty()) continue;
            if (s[0] == '[') { sec = lower(trim(s.substr(1, s.find(']') - 1))); continue; }
            size_t eq = s.rfind('=');
            if (eq == std::string::npos) continue;
            std::string k = unquote(s.substr(0, eq)), v = lower(trim(s.substr(eq + 1)));
            const bool on = v == "true" || v == "1" || v == "on";
            if (sec == "mods") order.push_back({ k, on });
            else if (sec == "cheats") cheat_on[lower(k)] = on;
        }
    }
    std::vector<std::string> found;
    {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((g_dir + "\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (fd.cFileName[0] == '.' || fd.cFileName[0] == '_') continue;
                found.push_back(fd.cFileName);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        std::sort(found.begin(), found.end(), [](const std::string& a, const std::string& b) { return lower(a) < lower(b); });
    }
    for (auto& o : order) {
        auto it = std::find_if(found.begin(), found.end(), [&](const std::string& f) { return !_stricmp(f.c_str(), o.first.c_str()); });
        if (it == found.end()) { MLOG("mods.toml lists '%s' but mods\\%s is missing", o.first.c_str(), o.first.c_str()); continue; }
        Mod m; m.id = *it; m.enabled = o.second; g_mods.push_back(m);
        found.erase(it);
    }
    /* new ones: on, but the bundled examples start off (the zip has no mods.toml) */
    for (auto& f : found) { Mod m; m.id = f; m.enabled = lower(f).rfind("example_", 0) != 0; g_mods.push_back(m); MLOG("new mod '%s', %s", f.c_str(), m.enabled ? "enabled" : "off (example)"); }

    for (int i = 0; i < (int)g_mods.size(); i++) {
        Mod& m = g_mods[i];
        m.dir = g_dir + "\\" + m.id;
        m.booted = m.enabled;
        for (auto raw : read_lines(m.dir + "\\mod.toml")) {
            std::string s = trim(strip_comment(raw)); size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = lower(trim(s.substr(0, eq))), v = unquote(s.substr(eq + 1));
            if (k == "name") m.title = v; else if (k == "version") m.version = v;
            else if (k == "author") m.author = v; else if (k == "description") m.desc = v;
        }
        load_patches(m);
        for (auto& c : m.cheats) {
            auto it = cheat_on.find(lower(m.id + "/" + c.name));
            if (it != cheat_on.end()) c.on = it->second;
        }
        if (!m.enabled) { MLOG("%s: disabled", m.id.c_str()); continue; }
        if (is_dir(m.dir + "\\files")) index_files(m, m.dir + "\\files", "");
        m.ntex = count_glob(m.dir + "\\textures\\*.rpl");
        m.nshader = count_glob(m.dir + "\\shaders\\fp_ovr_*.hlsl");
        MLOG("%s: %d file(s), %d texture(s), %d shader(s), %d cheat(s)", m.id.c_str(), m.nfiles, m.ntex, m.nshader, (int)m.cheats.size());
    }
    MLOG("%d mod(s) in %s, %d replaced file(s)", (int)g_mods.size(), g_dir.c_str(), (int)g_files.size());

    /* The game's FIOS layer caches each psarc's TOC and blocks in
     * /dev_hdd1/cache/<id>/fios and trusts that cache over the archive. A
     * modded archive has a different TOC and moves the original data, so the
     * stock cache would hand the game wrong offsets (it hung at boot). Each set
     * of replaced files gets its own /dev_hdd1, rebuilt when the set changes. */
    if (!g_files.empty() || g_gfx_on || g_cam_on) {
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](const void* p, size_t n) { for (size_t i = 0; i < n; i++) { h ^= ((const uint8_t*)p)[i]; h *= 1099511628211ull; } };
        for (auto& kv : g_files) {
            WIN32_FILE_ATTRIBUTE_DATA a{};
            GetFileAttributesExA(kv.second.c_str(), GetFileExInfoStandard, &a);
            mix(kv.first.data(), kv.first.size() + 1);
            mix(&a.nFileSizeLow, 4); mix(&a.nFileSizeHigh, 4); mix(&a.ftLastWriteTime, 8);
        }
        /* Bump the tag whenever gfx_patch writes different bytes: the FIOS cache keeps the old
         * TOC otherwise (stale offsets: boot hang or "fios read archive error"). */
        if (g_gfx_on) { static const char tag[] = "gfx2"; mix(tag, sizeof tag); mix(&g_gfx, sizeof g_gfx); mix(&g_gfx_ms, sizeof g_gfx_ms); }
        if (g_cam_on) { static const char tag[] = "cam4"; mix(tag, sizeof tag); mix(&g_cam_shake, sizeof g_cam_shake); mix(&g_cam_zoom, sizeof g_cam_zoom); }
        char stamp[32]; snprintf(stamp, sizeof stamp, "%016llx", (unsigned long long)h);
        const std::string root = g_dir + "\\_cache\\hdd1";
        std::string old;
        { auto l = read_lines(root + "\\mods.stamp"); if (!l.empty()) old = trim(l[0]); }
        std::error_code ec;
        if (old != stamp) {
            std::filesystem::remove_all(root, ec);
            std::filesystem::create_directories(root, ec);
            if (FILE* f = fopen((root + "\\mods.stamp").c_str(), "wb")) { fprintf(f, "%s\n", stamp); fclose(f); }
            MLOG("new FIOS cache for this mod set (%s)", stamp);
        }
        if (is_dir(root)) _putenv_s("PS3_HDD1_ROOT", root.c_str());
        else MLOG("can't create %s; modded archives may read stale cache", root.c_str());
    }

    ppu_fs_vhooks.open = vh_open; ppu_fs_vhooks.read = vh_read;
    ppu_fs_vhooks.close = vh_close; ppu_fs_vhooks.stat = vh_stat;
    ps3_vfs_redirect_hook = redirect_hook;
    rsx_mods_texture_dir = tex_dir_hook;
    rsx_mods_shader_path = shader_hook;
    for (auto& m : g_mods) if (m.booted) rsx_mods_have_shaders += m.nshader;

    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (auto& m : g_mods) if (m.enabled) for (auto& c : m.cheats) if (c.on) cheat_write(c);
        save_config_locked();
    }
    for (int i = 0; i < (int)g_mods.size(); i++) if (g_mods[i].booted) { load_plugins(i); g_mods[i].lua_tried = true; load_script(i); }
    atexit(plugins_shutdown);

    { const char* e = getenv("MODS_MENU"); if (!(e && e[0] == '0')) CreateThread(NULL, 0, menu_thread, NULL, 0, NULL); }
}

/* Once per presented frame, on the presenting thread. */
extern "C" void mods_on_frame(void)
{
    if (!g_active) return;
    const unsigned f = (unsigned)InterlockedIncrement(&g_frame);
    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (auto& m : g_mods) {
            if (!m.enabled) continue;
            for (auto& c : m.cheats) if (c.on && (c.frame || !c.applied)) cheat_write(c);
        }
    }
    for (int i = 0; i < (int)g_mods.size(); i++) {
        Mod& m = g_mods[i];
        t_cur_mod = i;
        for (auto fn : m.frame_fns) fn(f);
        /* A mod turned on in the menu starts its script now, not on restart. */
        if (m.enabled && !m.lua_tried) {
            std::lock_guard<std::mutex> lk(g_lua_lock);
            m.lua_tried = true;
            load_script(i);
        }
        if (m.enabled) m.wind_down = 0;
        else if (m.wind_down > 0) m.wind_down--;
        if (m.lua_frame && (m.enabled || m.wind_down > 0)) {
            std::lock_guard<std::mutex> lk(g_lua_lock);
            if (m.L && m.lua_frame && !lua_call_global(m, i, "on_frame", 1, f)) {
                m.lua_frame = false;
                MLOG("%s: on_frame stopped after an error", m.id.c_str());
            }
        }
    }
    t_cur_mod = -1;
}
