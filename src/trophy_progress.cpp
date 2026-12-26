/* Trophy progress in the game: the rules from the player's ms2.psarc
 * (data/trophiesandrewards/Trophies.trophy) against the stats in their save.
 * The rules are copied to <trophies>/NPWR00214.rules.xml, where the launcher reads
 * them too. See trophy_rules.h. */
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "trophy_rules.h"

extern "C" {
int cellfs_translate_path(const char* ps3_path, char* host_buf, size_t buf_size);
int stbi_zlib_decode_buffer(char* obuffer, int olen, const char* ibuffer, int ilen);
int sceNpTrophy_host_count(void);
const char* sceNpTrophy_host_storage(void);
}

#define PLOG(...) do { fprintf(stderr, "[trophy] " __VA_ARGS__); fputc('\n', stderr); } while (0)

static std::mutex g_lock;
static trophy_rules::Rules g_rules;
static trophy_rules::Stats g_stats;
static std::string g_save;                  /* the save file read last */
static FILETIME g_save_time;

static std::string read_file(const std::string& p)
{
    std::string s;
    if (FILE* f = fopen(p.c_str(), "rb")) {
        char b[65536]; size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
        fclose(f);
    }
    return s;
}

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be40(const uint8_t* p) { return (uint64_t)p[0] << 32 | be32(p + 1); }

/* One file from a .psarc, found by name in its manifest (entry 0). */
static bool psarc_file(const char* host, const char* want, std::string& out)
{
    HANDLE fh = CreateFileA(host, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    auto read_at = [&](uint64_t off, void* p, size_t n) {
        OVERLAPPED o = {}; o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0; return ReadFile(fh, p, (DWORD)n, &got, &o) && got == n; };
    bool ok = false;
    uint8_t h[32];
    if (read_at(0, h, 32) && !memcmp(h, "PSAR", 4)) {
        const uint32_t toclen = be32(h + 12), esz = be32(h + 16), n = be32(h + 20), bs = be32(h + 24);
        const uint32_t bw = bs <= 0x10000 ? 2 : bs <= 0x1000000 ? 3 : 4;
        if (esz == 30 && n > 1 && toclen >= 32 + (uint64_t)n * esz && toclen <= (64u << 20)) {
            std::vector<uint8_t> toc(toclen);
            if (read_at(0, toc.data(), toclen)) {
                const uint32_t tab = 32 + n * esz, nblocks = (toclen - tab) / bw;
                auto entry = [&](uint32_t e, std::string& o) {
                    const uint8_t* p = &toc[32 + (size_t)e * esz];
                    uint32_t blk = be32(p + 16);
                    const uint64_t size = be40(p + 20);
                    uint64_t off = be40(p + 25);
                    if (size >= (64u << 20)) return false;
                    o.assign((size_t)size, 0);
                    std::vector<uint8_t> raw;
                    for (uint64_t got = 0; got < size; blk++) {
                        if (blk >= nblocks) return false;
                        uint32_t z = 0; for (uint32_t k = 0; k < bw; k++) z = z << 8 | toc[tab + blk * bw + k];
                        const size_t w = (size_t)std::min<uint64_t>(bs, size - got);
                        raw.resize(z ? z : bs);
                        if (!read_at(off, raw.data(), raw.size())) return false;
                        off += raw.size();
                        int r = -1;
                        if (z && z != w) r = stbi_zlib_decode_buffer(&o[(size_t)got], (int)w, (const char*)raw.data(), (int)raw.size());
                        if (r != (int)w) { if (raw.size() < w) return false; memcpy(&o[(size_t)got], raw.data(), w); }
                        got += w;
                    }
                    return true;
                };
                std::string man;
                if (entry(0, man)) {
                    uint32_t i = 1; size_t a = 0;
                    const std::string key = trophy_rules::lower(want);
                    for (size_t k = 0; k <= man.size() && i < n; k++) {
                        if (k < man.size() && man[k] != '\n') continue;
                        std::string nm = man.substr(a, k - a); a = k + 1;
                        while (!nm.empty() && (nm.back() == '\r' || nm.back() == ' ')) nm.pop_back();
                        while (!nm.empty() && (nm[0] == '/' || nm[0] == '\\')) nm.erase(0, 1);
                        if (trophy_rules::lower(nm) == key) { ok = entry(i, out); break; }
                        i++;
                    }
                }
            }
        }
    }
    CloseHandle(fh);
    return ok;
}

static DWORD WINAPI load_rules(LPVOID)
{
    for (int i = 0; i < 1200 && sceNpTrophy_host_count() <= 0; i++) Sleep(500);
    const int count = sceNpTrophy_host_count();
    if (count <= 0) return 0;
    const std::string copy = std::string(sceNpTrophy_host_storage()) + "/NPWR00214.rules.xml";
    std::string x, from = "saved copy";
    char host[1024];
    if (cellfs_translate_path("/dev_bdvd/PS3_GAME/USRDIR/ms2.psarc", host, sizeof host) == 0 &&
        psarc_file(host, "data/trophiesandrewards/Trophies.trophy", x)) {
        from = "disc";
        if (read_file(copy) != x)
            if (FILE* f = fopen(copy.c_str(), "wb")) { fwrite(x.data(), 1, x.size(), f); fclose(f); }
    } else x = read_file(copy);
    trophy_rules::Rules r = trophy_rules::parse_rules(x);
    if ((int)r.size() != count) {
        PLOG("progress: %d rule sets for %d trophies (%s): no progress shown", (int)r.size(), count, from.c_str());
        return 0;
    }
    std::lock_guard<std::mutex> lk(g_lock);
    g_rules.swap(r);
    PLOG("progress: rules for %d trophies (%s)", count, from.c_str());
    return 0;
}

extern "C" void trophy_progress_start(void)
{
    CloseHandle(CreateThread(nullptr, 0, load_rules, nullptr, 0, nullptr));
}

/* The newest AUTOSAVE.DAT in the game's save folder: cellSaveData keeps the saves in
 * <gamedata>/dev_hdd0/home/00000001/savedata, next to <gamedata>/trophies. */
static std::string find_save(FILETIME* when)
{
    std::string root = sceNpTrophy_host_storage();
    const size_t cut = root.find_last_of("/\\");
    root = (cut == std::string::npos ? std::string(".") : root.substr(0, cut)) + "/dev_hdd0/home/00000001/savedata";
    std::string best; FILETIME bt = {};
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((root + "/*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return "";
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
        const std::string p = root + "/" + fd.cFileName + "/AUTOSAVE.DAT";
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &a) && CompareFileTime(&a.ftLastWriteTime, &bt) > 0) {
            best = p; bt = a.ftLastWriteTime;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    *when = bt;
    return best;
}

/* Progress toward trophy `id` from the save as last written (the game saves after a race). */
bool trophy_progress_get(int id, int earned_others, int total, double* frac, std::string* text)
{
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_rules.empty()) return false;
    FILETIME t;
    const std::string p = find_save(&t);
    if (!p.empty() && (p != g_save || CompareFileTime(&t, &g_save_time) != 0)) {
        g_stats = trophy_rules::parse_save(read_file(p));
        g_save = p; g_save_time = t;
    }
    return trophy_rules::progress(g_rules, g_stats, id, earned_others, total, *frac, *text);
}
#else
extern "C" void trophy_progress_start(void) {}
#endif
