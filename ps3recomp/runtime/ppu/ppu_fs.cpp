/*
 * ps3recomp - cellFs VFS (sys_fs HLE)
 *
 * Backs the game's file I/O with the real host filesystem so it can load its
 * data/config/assets. Guest PS3 paths (/dev_bdvd/..., /app_home/..., /dev_hdd0,
 * etc.) are translated to a host root (the game directory that contains
 * PS3_GAME), set by the boot harness from the EBOOT path (or $PS3_VFS_ROOT).
 *
 * Only the calls the boot actually imports are implemented:
 *   cellFsOpen/Close/Read/Write/Lseek/Stat/Fstat/Opendir/Readdir/Closedir/
 *   Mkdir/Rmdir/Unlink/Fsync.
 *
 * Context-aware HLE: guest pointers (path, buffers, out params) are read/written
 * through vm_base in big-endian.
 */
#define PPU_NO_INLINE_STORES   /* declares its own out-of-line vm_write32/64 below */
#include "ppu_recomp.h"      /* ppu_context */
#include "../../libs/filesystem/edat.h"
#include "ps3emu/nid.h"      /* ps3_compute_nid */
#include "ps3emu/guest_call.h" /* ps3_invoke_guest: AIO completion is a guest OPD */
#include "sdata_decrypt.h"   /* SDATA/EDAT (NPD) decryption for cellFsSdataOpen */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <mutex>
#include <chrono>
#include <thread>
#include <memory>
#include <vector>
#include <filesystem>
#include <string>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <condition_variable>
#include <atomic>
#include <sys/stat.h>
#include "../platform/win32_dirent.h"   /* <dirent.h>, or a Win32 stand-in */

/* Guest-resolving host backtrace (ppu_loader.cpp). Must be declared at file scope:
 * `extern "C"` inside a function body is ill-formed in C++. */
extern "C" void ydkj_host_bt(const char* tag);
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>          /* open/close on MinGW */
#else
#include <unistd.h>
#endif
#ifndef O_BINARY
#define O_BINARY 0       /* POSIX has no text/binary distinction */
#endif

/* 64-bit file offsets and sizes. Windows is LLP64: `long` is 32 bits, so
 * fseek(long)/ftell and `struct stat` (st_size is a 32-bit _off_t on MinGW, and
 * stat() is stat64i32) cannot express a file past 2 GiB. Disc archives are
 * routinely bigger: Lseek truncated the offset, Fstat's size came from ftell's
 * overflow result and Stat's from the 32-bit wrapper, and what those return
 * differs between CRTs: MinGW-w64's own stat() wrapper (msvcrt builds) fails
 * with EOVERFLOW, UCRT's _stat64i32 (llvm-mingw) returns the size truncated, so
 * the same title took different paths depending on the toolchain. POSIX LP64
 * is unaffected. */
#ifdef _WIN32
#  define FS_SEEK64(f, o, w) _fseeki64((f), (int64_t)(o), (w))
#  define FS_TELL64(f)       ((int64_t)_ftelli64(f))
typedef struct _stat64 fs_stat64_t;
/* _stat64 rejects a trailing slash (MinGW's stat wrapper stripped it). */
static int FS_STAT64(const char* p, fs_stat64_t* s)
{
    char t[1100]; size_t n = strlen(p);
    if (n >= sizeof t) return _stat64(p, s);
    memcpy(t, p, n + 1);
    while (n > 1 && (t[n - 1] == '/' || t[n - 1] == '\\') && t[n - 2] != ':') t[--n] = 0;
    return _stat64(t, s);
}
#else
#  define FS_SEEK64(f, o, w) fseeko((f), (off_t)(o), (w))
#  define FS_TELL64(f)       ((int64_t)ftello(f))
#  define FS_STAT64(p, s)    stat((p), (s))
typedef struct stat fs_stat64_t;
#endif

extern "C" uint8_t* vm_base;
extern "C" void ppu_guest_caller(char* out, size_t n);
extern "C" uint32_t ppu_vm_size;
extern "C" void     ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
extern "C" void     vm_write32(uint64_t a, uint32_t v);
extern "C" void     vm_write64(uint64_t a, uint64_t v);
#include "../platform/win32_backtrace.h"   /* RtlCaptureStackBackTrace / GetModuleHandleA on POSIX */
#include "ps3emu/log_first.h"

/* Host root that the PS3 mount points map into (dir containing PS3_GAME). */
extern "C" const char* ppu_vfs_root = ".";

/* CELL_FS return / mode / flag constants. */
#define CELL_OK              0
#define CELL_FS_ENOENT       (-2147418106)   /* 0x80010006 -- was -2147418090, which is 0x80010016 = CELL_ENOTCONN, not ENOENT */
#define CELL_FS_EISDIR       (-2147418094)   /* 0x80010012 */
#define CELL_FS_EIO          (-2147418111)
#define CELL_FS_ENOSYS       (-2147418109)   /* 0x80010003 */
#define CELL_FS_S_IFDIR      0x4000u
#define CELL_FS_S_IFREG      0x8000u
#define CELL_FS_O_RDONLY     0
#define CELL_FS_O_WRONLY     1
#define CELL_FS_O_RDWR       2
/* Open flags: the PS3 SDK values (octal), byte for byte the set
 * libs/filesystem/cellFs.h declares. The hex guesses that used to be here
 * (O_CREAT 0x0200, O_TRUNC 0x0400, O_APPEND 0x0100) put the right numbers on
 * the wrong names -- 0x200 and 0x400 are TRUNC and APPEND, not CREAT and
 * TRUNC -- so a title opening a file with O_RDWR|O_CREAT (flags 0x42 =
 * 000002 | 000100) hit an unnamed bit and got a plain read-only open; the file
 * was never created. */
#define CELL_FS_O_CREAT      0x0040   /* 000100 */
#define CELL_FS_O_TRUNC      0x0200   /* 001000 */
#define CELL_FS_O_APPEND     0x0400   /* 002000 */
#define CELL_FS_O_EXCL       0x0080   /* 000200 */
#define CELL_FS_SEEK_SET     0
#define CELL_FS_SEEK_CUR     1
#define CELL_FS_SEEK_END     2
#define CELL_FS_TYPE_DIR     1
#define CELL_FS_TYPE_REG     2

/* ---- guest memory string helpers ---- */
static void guest_strcpy(char* dst, uint32_t gaddr, size_t cap)
{
    size_t i = 0;
    for (; i < cap - 1; i++) {
        if (ppu_vm_size && gaddr + i >= ppu_vm_size) break;
        char c = (char)vm_base[gaddr + i];
        if (!c) break;
        dst[i] = c;
    }
    dst[i] = 0;
}

/* Defined in runtime/syscalls/sys_fs.c -- shared by all three path
 * translators. (extern "C" is ill-formed at block scope.) */
extern "C" void ps3_vfs_ps3game_fallback(char* path, size_t cap);

/* Translate a guest path to a host path under ppu_vfs_root. Known PS3 mount
 * prefixes are stripped; the rest is appended to the root. */
static void host_path(char* out, size_t cap, const char* guest)
{
    /* PS3_FSPATHLOG=<substr>: log every cellFs path containing <substr> ("*" = all). */
    { static const char* s_pl = (const char*)1; if (s_pl == (const char*)1) s_pl = getenv("PS3_FSPATHLOG");
      if (s_pl && *s_pl && guest && (s_pl[0] == '*' || strstr(guest, s_pl)))
          fprintf(stderr, "[fspath] %s\n", guest); }
    const char* rel = guest;
    /* /dev_hdd0 overlays the installed game-update dir (a disc title patched to
     * e.g. v1.30 runs the update's EBOOT and reads its patchN.farc from
     * /dev_hdd0/game/<title>/), mirroring the PS3/RPCS3 layout: base data on
     * /dev_bdvd (disc), update data on /dev_hdd0. Set PS3_HDD0_ROOT to the host
     * dir that /dev_hdd0 maps into (the one containing game/<title>/). */
    static const char* hdd0_root = nullptr; static int hdd0_init = 0;
    if (!hdd0_init) { hdd0_root = getenv("PS3_HDD0_ROOT"); hdd0_init = 1; }
    if (hdd0_root && strncmp(guest, "/dev_hdd0/", 10) == 0) {
        snprintf(out, cap, "%s/%s", hdd0_root, guest + 10);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    /* /dev_hdd1 is the CACHE partition (cellSysCacheMount mounts it), and it
     * must be WRITABLE and separate from the disc mount: without its own root
     * the mount table below resolves /dev_hdd1 to <ppu_vfs_root>/cache/..., i.e.
     * into the read-only disc tree, so a title's first cache open fails and it
     * never creates its media threads. PS3_HDD1_ROOT selects the host dir, the
     * same convention as PS3_HDD0_ROOT. */
    static const char* hdd1_root = nullptr; static int hdd1_init = 0;
    if (!hdd1_init) { hdd1_root = getenv("PS3_HDD1_ROOT"); hdd1_init = 1; }
    if (hdd1_root && *hdd1_root && strncmp(guest, "/dev_hdd1/", 10) == 0) {
        snprintf(out, cap, "%s/%s", hdd1_root, guest + 10);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    /* /dev_flash is FIRMWARE, not game data — mapping it into the game root (the
     * old behaviour) makes every firmware lookup miss. YDKJ's FMOD asks for
     * /dev_flash/sys/external/flashMP3.pic and, on a miss, prints "mp3 failed to
     * load MP3 codec (are you using the correct flash?)" and then crashes.
     * Serve it from a real dev_flash tree instead ($PS3_DEV_FLASH, else RPCS3's). */
    if (strncmp(guest, "/dev_flash/", 11) == 0) {
        const char* fw = getenv("PS3_DEV_FLASH");
        if (!fw || !*fw) fw = "D:/recomp/tools/rpcs3/dev_flash";
        snprintf(out, cap, "%s/%s", fw, guest + 11);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    static const char* mounts[] = {
        "/dev_bdvd/", "/app_home/", "/dev_hdd0/", "/dev_hdd1/",
        "/dev_flash/", "/host_root/", "/dev_usb000/", "/dev_usb/"
    };
    for (size_t i = 0; i < sizeof(mounts)/sizeof(mounts[0]); i++) {
        size_t n = strlen(mounts[i]);
        if (strncmp(guest, mounts[i], n) == 0) { rel = guest + n; break; }
        /* Every mount above ends in '/', so a BARE device root never matched
         * its own mount: "/dev_bdvd" is not a prefix-match for "/dev_bdvd/".
         * It fell through to the strip-leading-slash case and resolved to
         * <root>/dev_bdvd, which does not exist -- so a title that opendirs or
         * stats the device to check the medium is present reads it as "no
         * disc". YDKJ does exactly that, 27 times a boot, and consequently
         * loaded none of its Scaleform UI or FMOD banks: no logos, no legal
         * screen, just a clear colour.
         *
         * libs/filesystem/cellFs.c already carries this fix (Tokyo Jungle hit
         * the same wall and retried forever); ppu_fs is the other half of the
         * split filesystem and never got it. Map the bare root to the mount
         * directory itself. */
        if (n > 1 && strncmp(guest, mounts[i], n - 1) == 0 && guest[n - 1] == '\0') {
            rel = guest + n - 1;   /* points at the NUL -> <root>/ */
            break;
        }
    }
    if (rel == guest && guest[0] == '/') rel = guest + 1;   /* strip leading '/' */
    snprintf(out, cap, "%s/%s", ppu_vfs_root, rel);
    for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
    ps3_vfs_ps3game_fallback(out, cap);
}

/* ---- fd / dir handle tables ---- */
#define FS_MAX 256
static FILE* g_files[FS_MAX];
static uint8_t g_fd_usm[FS_MAX];
static char    g_fd_path[FS_MAX][192];   /* guest path per fd (diagnostics) */   /* 1 if this fd is an open .usm movie (read tracker) */
static DIR*  g_dirs[FS_MAX];
/* Last transfer direction on each fd's stream: 0 none, 1 read, 2 write.
 *
 * C allows a read after a write on one stream only once it has been flushed or
 * repositioned, and a write after a read only once it has been repositioned;
 * otherwise the result is undefined. cellFs has no such rule, so a title may
 * write and then read on one fd with nothing in between. FIOS does exactly
 * that with its HDD cache: it writes a 512-byte header into a new cache.idx
 * and reads on. On the MSVC CRT that read returned 3584 bytes of stale buffer
 * and the header never reached the file (size still 0), so the index never
 * validated and FIOS rebuilt it for good -- ICO stayed on a black screen.
 * Every read and write now seeks to the tracked position first, which also
 * satisfies that rule. */
#ifdef _WIN32
#  define HOST_FSEEK64(f,off) _fseeki64((f), (__int64)(off), SEEK_SET)
#  define HOST_FTELL64(f)     _ftelli64(f)
#  define HOST_LOCKFILE(f)    _lock_file(f)
#  define HOST_UNLOCKFILE(f)  _unlock_file(f)
#else
#  define HOST_FSEEK64(f,off) fseeko((f), (off_t)(off), SEEK_SET)
#  define HOST_FTELL64(f)     ftello(f)
#  define HOST_LOCKFILE(f)    flockfile(f)
#  define HOST_UNLOCKFILE(f)  funlockfile(f)
#endif
static uint8_t g_fd_dir[FS_MAX];
/* Each fd's position, kept here rather than read back from the stream.
 * Under Wine (Steam Deck) the stdio position of FIOS's cache.dat drifted
 * between two plain reads with no seek in between (+0x784 across writes on
 * cache.idx), so the game read the wrong compressed block, inflate failed and
 * the title hung on the autosave notice. Every read and write now seeks to
 * this position first, under the stream lock, and advances it itself. */
static int64_t g_fpos[FS_MAX];
static char  g_dir_path[FS_MAX][1024];   /* host path per open dir (for readdir stat) */

/* Guest threads open, read and close concurrently (FIOS media threads, audio
 * streamers). Allocation and release take this lock, so two opens can no longer
 * claim the same slot, and every handler reads its slot once (fd_file/fd_dir)
 * rather than re-reading a pointer another thread's close may have cleared. */
static std::mutex g_fd_lock;
static int fd_alloc_file(FILE* f)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i]) {
            g_fd_dir[i] = 0;
            g_fpos[i] = FS_TELL64(f);
            if (g_fpos[i] < 0) g_fpos[i] = 0;
            __atomic_store_n(&g_files[i], f, __ATOMIC_RELEASE);
            return i;
        }
    return -1;
}
static int fd_alloc_dir(DIR* d)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i]) { __atomic_store_n(&g_dirs[i], d, __ATOMIC_RELEASE); return i; }
    return -1;
}
static FILE* fd_file(int fd)
{
    return fd >= 0 && fd < FS_MAX ? __atomic_load_n(&g_files[fd], __ATOMIC_ACQUIRE) : nullptr;
}

/* ---- slow-drive diagnostics (GitHub #23: game data and install on a NAS) ----
 * PS3_FS_LATENCY=<ms>[,<MB/s>]: dev knob, every read and write waits <ms> plus its
 * size at <MB/s> while it holds the file, as a network share does.
 * PS3_FS_STATS=1: every 5 s, reads and writes per device (disc, hdd1 cache = FIOS,
 * other), time spent in them and the longest wait for another thread on the file. */
static std::vector<std::string> g_bc_paths;
static int fs_cat(int fd)
{
    if (fd <= -2) {   /* a read-ahead worker: -2 - file id */
        const size_t fid = (size_t)(-2 - fd);
        if (fid < g_bc_paths.size()) return strstr(g_bc_paths[fid].c_str(), "hdd1") ? 1 : 0;
        return 2;
    }
    if (fd < 0 || fd >= FS_MAX) return 2;
    return strncmp(g_fd_path[fd], "/dev_bdvd", 9) == 0 ? 0
         : strncmp(g_fd_path[fd], "/dev_hdd1", 9) == 0 ? 1 : 2;
}
static double fs_now_ms(void)
{
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}
static void fs_sim_latency(int fd, size_t n)
{
    (void)fd;
    static double ms = -1, mbs = 0;
    if (ms < 0) { const char* e = getenv("PS3_FS_LATENCY"); ms = 0;
        if (e) { ms = atof(e); const char* c = strchr(e, ','); mbs = c ? atof(c + 1) : 0; } }
    if (ms <= 0 && mbs <= 0) return;
    const double t = ms + (mbs > 0 ? (double)n / (mbs * 1048576.0) * 1000.0 : 0);
    std::this_thread::sleep_for(std::chrono::microseconds((long long)(t * 1000.0)));
}
static uint32_t g_fd_fid[FS_MAX];
static uint64_t g_bc_hits, g_bc_miss, g_bc_ahead_used;
/* kind: 0 read, 1 aio read, 2 write, 3 cache block fill (bytes from the drive) */
static void fs_stat_io(int fd, int kind, size_t n, double wait_ms, double total_ms)
{
    static int on = -1; if (on < 0) on = getenv("PS3_FS_STATS") ? 1 : 0;
    if (!on) return;
    static std::mutex m; std::lock_guard<std::mutex> g(m);
    static double t0 = 0, busy[3], tmax[3], wmax[3]; static unsigned cnt[3][4]; static uint64_t bytes[3];
    const double now = fs_now_ms(); if (t0 == 0) t0 = now;
    const int c = fs_cat(fd);
    cnt[c][kind]++; busy[c] += total_ms;
    if (kind >= 2) bytes[c] += n;   /* drive traffic: writes and block fills (plain reads may be cache hits) */
    else if (!(fd >= 0 && fd < FS_MAX && g_fd_fid[fd])) bytes[c] += n;
    if (wait_ms > wmax[c]) wmax[c] = wait_ms;
    if (total_ms > tmax[c]) tmax[c] = total_ms;
    if (now - t0 >= 5000) {
        static const char* nm[3] = { "disc", "hdd1", "other" };
        fprintf(stderr, "[fs-stats] %.1f s:", (now - t0) / 1000.0);
        for (int k = 0; k < 3; k++) if (cnt[k][0] + cnt[k][1] + cnt[k][2] + cnt[k][3])
            fprintf(stderr, " %s r%u a%u w%u fill%u %.1f MB busy %.0f ms max %.1f wait %.1f;", nm[k],
                    cnt[k][0], cnt[k][1], cnt[k][2], cnt[k][3], bytes[k] / 1048576.0, busy[k], tmax[k], wmax[k]);
        fprintf(stderr, " cache hits %llu misses %llu ahead used %llu\n", (unsigned long long)g_bc_hits, (unsigned long long)g_bc_miss, (unsigned long long)g_bc_ahead_used);
        memset(cnt, 0, sizeof cnt); memset(bytes, 0, sizeof bytes);
        memset(busy, 0, sizeof busy); memset(tmax, 0, sizeof tmax); memset(wmax, 0, sizeof wmax); t0 = now;
    }
}
/* ---- block cache for the disc and the FIOS cache (GitHub #23) ----
 * FIOS reads its cache file (/dev_hdd1/.../cache.dat) in ~20 KB pieces: about 5000
 * reads a second while a race loads and 500 a second while driving. On a local
 * drive each is a few microseconds; with the game data and the install on a NAS each
 * is a network round trip, and the race's streamed sound starved whenever the car
 * moved into new track (sound fine when standing still).
 * Reads of /dev_bdvd and /dev_hdd1 now go through a shared cache of 256 KB blocks:
 * a miss reads the whole block in one request, the neighbouring small reads are then
 * memory copies. Writes go to the file as before and drop the blocks they touch; a
 * read that raced a write is not kept (per-file generation). Reads of 1 MB or more
 * bypass it. PS3_FS_CACHE_MB=<n> sets the size (default 256), 0 turns it off. */
static const uint64_t BC_BLOCK  = 256 * 1024;
static const uint64_t BC_BYPASS = 1024 * 1024;
/* A block's bytes, not zeroed: a read fills them (std::vector cleared 256 KB before each one). */
struct bc_buf {
    std::unique_ptr<uint8_t[]> p;
    explicit bc_buf(size_t n) : p(new uint8_t[n]) {}
    uint8_t* data() { return p.get(); }
};
struct bc_ent {
    std::shared_ptr<bc_buf> data;
    uint32_t len;
    std::list<uint64_t>::iterator lru;
    bool ahead;                                         /* read ahead, not used yet */
};
static std::mutex g_bc_lock;
static std::unordered_map<uint64_t, bc_ent> g_bc_map;
static std::list<uint64_t> g_bc_lru;                    /* front = most recent */
static std::unordered_map<std::string, uint32_t> g_bc_ids;
static std::vector<uint32_t> g_bc_gen;                  /* per file id */
/* g_bc_paths (per file id: host path) is declared with fs_cat. */
/* Read-ahead: a miss on block b queues the next blocks, and the first use of a
 * read-ahead block queues the one after the window, so a streaming reader stays
 * ahead. Workers read with their own handles, so their requests overlap each other
 * and the game's (a NAS answers several at once). g_bc_busy: blocks being read; a
 * reader that needs one waits for it instead of reading it again.
 * PS3_FS_READAHEAD=<blocks> (default 8 = 2 MB, 0 off). */
static std::unordered_set<uint64_t> g_bc_busy;
static std::condition_variable g_bc_done;
static std::condition_variable g_bc_work;
struct bc_job { uint64_t key; uint32_t gen; };
static std::deque<bc_job> g_bc_queue;
static uint64_t bc_max_blocks(void)
{
    static int64_t n = -1;
    if (n < 0) { const char* e = getenv("PS3_FS_CACHE_MB"); const int64_t mb = e ? atoll(e) : 256;
                 n = mb > 0 ? (mb * 1024 * 1024) / (int64_t)BC_BLOCK : 0; }
    return (uint64_t)n;
}
static inline uint64_t bc_key(uint32_t fid, uint64_t blk) { return ((uint64_t)fid << 40) | blk; }
/* Drop the file's blocks in [off, off+n), or all of them when n == 0. Caller holds g_bc_lock. */
static void bc_drop_locked(uint32_t fid, uint64_t off, uint64_t n)
{
    if (fid < g_bc_gen.size()) g_bc_gen[fid]++;
    if (n == 0) {
        for (auto it = g_bc_map.begin(); it != g_bc_map.end(); )
            if ((uint32_t)(it->first >> 40) == fid) { g_bc_lru.erase(it->second.lru); it = g_bc_map.erase(it); }
            else ++it;
        return;
    }
    for (uint64_t b = off / BC_BLOCK; b <= (off + n - 1) / BC_BLOCK; b++) {
        auto it = g_bc_map.find(bc_key(fid, b));
        if (it != g_bc_map.end()) { g_bc_lru.erase(it->second.lru); g_bc_map.erase(it); }
    }
}
/* Called from cellFsOpen with the host path: give the fd its file id (disc and hdd1
 * only), and forget what a writing open may change. */
static void bc_open(int fd, const char* gpath, const char* hpath, int writes)
{
    g_fd_fid[fd] = 0;
    if (!bc_max_blocks()) return;
    if (strncmp(gpath, "/dev_bdvd", 9) != 0 && strncmp(gpath, "/dev_hdd1", 9) != 0) return;
    std::lock_guard<std::mutex> g(g_bc_lock);
    auto it = g_bc_ids.find(hpath);
    uint32_t fid;
    if (it == g_bc_ids.end()) {
        if (g_bc_gen.empty()) g_bc_gen.push_back(0);    /* id 0 = none */
        if (g_bc_paths.empty()) g_bc_paths.push_back("");
        fid = (uint32_t)g_bc_gen.size(); g_bc_gen.push_back(0); g_bc_paths.push_back(hpath);
        g_bc_ids.emplace(hpath, fid);
    } else fid = it->second;
    if (writes) bc_drop_locked(fid, 0, 0);
    g_fd_fid[fd] = fid;
}
static void bc_wrote(int fd, uint64_t off, uint64_t n)
{
    const uint32_t fid = (fd >= 0 && fd < FS_MAX) ? g_fd_fid[fd] : 0;
    if (!fid || !n) return;
    std::lock_guard<std::mutex> g(g_bc_lock);
    bc_drop_locked(fid, off, n);
}
static int bc_ahead_blocks(void)
{
    static int n = -1;
    if (n < 0) { const char* e = getenv("PS3_FS_READAHEAD"); n = e ? atoi(e) : 8; if (n < 0) n = 0; if (n > 64) n = 64; }
    return n;
}
/* Insert a block read from the drive. Caller holds g_bc_lock. */
static void bc_insert_locked(uint64_t key, std::shared_ptr<bc_buf> d, uint32_t len, bool ahead)
{
    if (g_bc_map.find(key) != g_bc_map.end()) return;
    g_bc_lru.push_front(key);
    g_bc_map[key] = bc_ent{ std::move(d), len, g_bc_lru.begin(), ahead };
    while (g_bc_map.size() > bc_max_blocks()) { g_bc_map.erase(g_bc_lru.back()); g_bc_lru.pop_back(); }
}
static void bc_worker(void)
{
    std::unordered_map<uint32_t, FILE*> handles;        /* this worker's own, by file id */
    for (;;) {
        bc_job job; std::string path;
        {
            std::unique_lock<std::mutex> g(g_bc_lock);
            g_bc_work.wait(g, [] { return !g_bc_queue.empty(); });
            job = g_bc_queue.front(); g_bc_queue.pop_front();
            const uint32_t fid = (uint32_t)(job.key >> 40);
            if (g_bc_gen[fid] != job.gen) { g_bc_busy.erase(job.key); g_bc_done.notify_all(); continue; }
            if (!handles.count(fid)) path = g_bc_paths[fid];
        }
        const uint32_t fid = (uint32_t)(job.key >> 40);
        const uint64_t blk = job.key & ((1ull << 40) - 1);
        FILE*& h = handles[fid];
        if (!h && !path.empty()) h = fopen(path.c_str(), "rb");
        auto d = std::make_shared<bc_buf>((size_t)BC_BLOCK);
        uint32_t len = 0;
        if (h) {
            const double t0 = fs_now_ms();
            if (FS_SEEK64(h, (int64_t)(blk * BC_BLOCK), SEEK_SET) == 0) {
                fs_sim_latency(-1, (size_t)BC_BLOCK);
                len = (uint32_t)fread(d->data(), 1, (size_t)BC_BLOCK, h);
            }
            clearerr(h);
            fs_stat_io(-2 - (int)fid, 3, len, 0, fs_now_ms() - t0);
        }
        std::lock_guard<std::mutex> g(g_bc_lock);
        if (len && g_bc_gen[fid] == job.gen) bc_insert_locked(job.key, d, len, true);
        g_bc_busy.erase(job.key);
        g_bc_done.notify_all();
    }
}
/* Queue blocks [from, to) of a file for read-ahead. Caller holds g_bc_lock. */
static void bc_ahead_locked(uint32_t fid, uint64_t from, uint64_t to)
{
    static bool started = false;
    if (!started) {
        started = true;
        for (int i = 0; i < 4; i++) std::thread(bc_worker).detach();
    }
    for (uint64_t b = from; b < to; b++) {
        const uint64_t key = bc_key(fid, b);
        if (g_bc_map.count(key) || g_bc_busy.count(key)) continue;
        g_bc_busy.insert(key);
        g_bc_queue.push_back(bc_job{ key, g_bc_gen[fid] });
    }
    g_bc_work.notify_all();
}
/* Read n bytes at off through the cache. Returns the bytes read (short at end of file). */
static size_t bc_read(int fd, FILE* f, uint64_t off, uint8_t* dst, uint64_t n)
{
    const uint32_t fid = g_fd_fid[fd];
    const int ahead = bc_ahead_blocks();
    size_t done = 0;
    while (done < n) {
        const uint64_t pos = off + done, blk = pos / BC_BLOCK, in = pos % BC_BLOCK;
        const uint64_t key = bc_key(fid, blk);
        std::shared_ptr<bc_buf> d;
        uint32_t len = 0, g0 = 0;
        {
            std::unique_lock<std::mutex> g(g_bc_lock);
            for (;;) {
                auto it = g_bc_map.find(key);
                if (it != g_bc_map.end()) {
                    d = it->second.data; len = it->second.len;
                    g_bc_lru.splice(g_bc_lru.begin(), g_bc_lru, it->second.lru);
                    g_bc_hits++;
                    if (it->second.ahead) {                 /* keep the window ahead of the reader */
                        it->second.ahead = false; g_bc_ahead_used++;
                        if (ahead) bc_ahead_locked(fid, blk + ahead, blk + ahead + 1);
                    }
                    break;
                }
                if (!g_bc_busy.count(key)) {
                    g0 = g_bc_gen[fid]; g_bc_miss++;
                    g_bc_busy.insert(key);
                    break;
                }
                g_bc_done.wait(g);                          /* a worker is reading it */
            }
        }
        if (!d) {
            d = std::make_shared<bc_buf>((size_t)BC_BLOCK);
            {
                std::lock_guard<std::mutex> g(g_bc_lock);  /* ask for what follows while this one loads */
                if (ahead) bc_ahead_locked(fid, blk + 1, blk + 1 + ahead);
            }
            const double t0 = fs_now_ms();
            HOST_LOCKFILE(f);
            const double t1 = fs_now_ms();
            if (FS_SEEK64(f, (int64_t)(blk * BC_BLOCK), SEEK_SET) == 0) {
                fs_sim_latency(fd, (size_t)BC_BLOCK);
                len = (uint32_t)fread(d->data(), 1, (size_t)BC_BLOCK, f);
            }
            HOST_UNLOCKFILE(f);
            fs_stat_io(fd, 3, len, t1 - t0, fs_now_ms() - t0);
            std::lock_guard<std::mutex> g(g_bc_lock);
            if (g_bc_gen[fid] == g0) bc_insert_locked(key, d, len, false);
            g_bc_busy.erase(key);
            g_bc_done.notify_all();
        }
        if (in >= len) break;
        const size_t c = (size_t)std::min<uint64_t>(n - done, len - in);
        memcpy(dst + done, d->data() + in, c);
        done += c;
        if (len < BC_BLOCK && in + c >= len) break;     /* end of file */
    }
    return done;
}
static inline int bc_use(int fd, uint64_t n)
{
    return fd >= 0 && fd < FS_MAX && g_fd_fid[fd] && n < BC_BYPASS;
}

/* ---- virtual files (mod loader) ----
 * A host module (src/mods) may serve a read-only open from memory or a
 * rebuilt image instead of the file on disk: ms2.psarc with mod files spliced
 * in. The real FILE* stays open to hold the fd slot; reads, seeks, fstat and
 * AIO on that fd go to the hooks with the fd's own position. read() must be
 * positional and thread-safe. Unset hooks (the default) change nothing. */
extern "C" {
typedef struct ppu_fs_vfile_hooks {
    void*    (*open)(const char* host_path, uint64_t* size);
    size_t   (*read)(void* h, uint64_t off, void* dst, size_t n);
    void     (*close)(void* h);
    int      (*stat)(const char* host_path, uint64_t* size);   /* 1 = virtual size given */
} ppu_fs_vfile_hooks;
ppu_fs_vfile_hooks ppu_fs_vhooks = { 0, 0, 0, 0 };
}
static void*      g_vf[FS_MAX];
static uint64_t   g_vsize[FS_MAX];
static uint64_t   g_vpos[FS_MAX];
static std::mutex g_vlock[FS_MAX];
static inline void* fd_vfile(int fd)
{
    return fd >= 0 && fd < FS_MAX ? __atomic_load_n(&g_vf[fd], __ATOMIC_ACQUIRE) : nullptr;
}
/* Read n bytes at the fd's position (or at *abs when given), advancing the
 * position only for positional reads. */
static size_t vf_read(int fd, void* dst, uint64_t n, const uint64_t* abs)
{
    void* h = fd_vfile(fd);
    if (!h) return 0;
    uint64_t off;
    if (abs) off = *abs;
    else { std::lock_guard<std::mutex> g(g_vlock[fd]); off = g_vpos[fd];
           uint64_t end = off + n; if (end > g_vsize[fd]) end = g_vsize[fd] > off ? g_vsize[fd] : off;
           g_vpos[fd] = end; }
    if (off >= g_vsize[fd]) return 0;
    if (n > g_vsize[fd] - off) n = g_vsize[fd] - off;
    return ppu_fs_vhooks.read(h, off, dst, (size_t)n);
}

static DIR* fd_dir(int fd)
{
    return fd >= 0 && fd < FS_MAX ? __atomic_load_n(&g_dirs[fd], __ATOMIC_ACQUIRE) : nullptr;
}

/* ---- handlers ---- */
/* The game's disk cache is two files: cache.idx lists the blocks, cache.dat holds them. With an
 * index but no data at all (cache.dat deleted, or empty) FIOS opens both again for ever, on a
 * blue screen. So before the first open of the index: no data, no index, and FIOS starts an
 * empty cache as on a first run. A cache.dat that is only cut short it repairs by itself. */
static void fios_check_index(const char* idx)
{
    static volatile long s_done;
    if (__atomic_exchange_n(&s_done, 1, __ATOMIC_SEQ_CST)) return;
    const std::string dir(idx, strlen(idx) - 9);   /* without "cache.idx" */
    std::error_code ec;
    const auto n = std::filesystem::file_size(dir + "cache.dat", ec);
    if (ec ? ec != std::errc::no_such_file_or_directory : n != 0) return;
    if (!std::filesystem::exists(idx, ec)) return;
    const bool gone = remove(idx) == 0;
    remove((dir + "prefetched.txt").c_str());
    fprintf(stderr, "[fs] cache.dat is missing or empty: %s\n",
            gone ? "the disk cache starts over" : "could not remove cache.idx, delete it by hand");
}

static void cellFsOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t flags  = (uint32_t)ctx->gpr[4];
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];
    host_path(hpath, sizeof hpath, gpath);

    /* NPDRM: see the note in sys_fs.c -- an EDAT is decrypted once into a cache
     * file and that is opened in its place. */
    { char dec_path[1200];
      const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
      if (use != hpath) snprintf(hpath, sizeof hpath, "%s", use); }

    { const size_t n = strlen(gpath);
      if (n > 15 && !strncmp(gpath, "/dev_hdd1/", 10) && !strcmp(gpath + n - 15, "/fios/cache.idx")) fios_check_index(hpath); }

    /* fopen() mode strings can't express the PS3/POSIX open semantics (e.g.
     * O_WRONLY without create+truncate, or O_CREAT without O_TRUNC), so build
     * real open() flags from the access mode (low 2 bits) + the modifiers, then
     * wrap the fd in a FILE* with fdopen() (which neither creates nor truncates
     * -- that was already decided by open()). */
    int acc = flags & 0x3;
    int oflags = (acc == CELL_FS_O_RDWR)   ? O_RDWR
               : (acc == CELL_FS_O_WRONLY) ? O_WRONLY : O_RDONLY;
    if (flags & CELL_FS_O_CREAT)  oflags |= O_CREAT;
    if (flags & CELL_FS_O_TRUNC)  oflags |= O_TRUNC;
    if (flags & CELL_FS_O_APPEND) oflags |= O_APPEND;

    /* A bare device root ("/dev_bdvd") resolves to a DIRECTORY, and open() on a
     * directory fails on Windows. Real cellFsOpen answers EISDIR there, and a
     * title reads that as "the medium is mounted" -- YDKJ probes the disc this
     * way before loading its Scaleform UI and FMOD banks, so the ENOENT it got
     * instead read as "no disc" and it drew nothing but a clear colour.
     * S_IFMT/S_IFDIR rather than S_ISDIR: MSVC's CRT does not define the macro. */
    {
        struct stat _dst;
        if (stat(hpath, &_dst) == 0 && (_dst.st_mode & S_IFMT) == S_IFDIR) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EISDIR;
            return;
        }
    }
    int hfd = open(hpath, oflags | O_BINARY, 0666);
    if (hfd < 0) {
        fprintf(stderr, "[fs] open FAIL '%s' -> '%s' (flags=0x%X)\n", gpath, hpath, flags);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    const char* fmode = (acc == CELL_FS_O_RDWR)
                        ? ((flags & CELL_FS_O_APPEND) ? "ab+" : "rb+")
                        : (acc == CELL_FS_O_WRONLY)
                          ? ((flags & CELL_FS_O_APPEND) ? "ab" : "wb")
                          : "rb";
    FILE* f = fdopen(hfd, fmode);
    if (!f) {
        close(hfd);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
    }
    int fd = fd_alloc_file(f);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    if (!(flags & CELL_FS_O_APPEND))   /* appends land at the end, not at the tracked position */
        bc_open(fd, gpath, hpath, acc != CELL_FS_O_RDONLY || (flags & CELL_FS_O_TRUNC));
    else g_fd_fid[fd] = 0;
    if (acc == CELL_FS_O_RDONLY && ppu_fs_vhooks.open) {
        uint64_t vsz = 0;
        if (void* vh = ppu_fs_vhooks.open(hpath, &vsz)) {
            g_vsize[fd] = vsz; g_vpos[fd] = 0;
            __atomic_store_n(&g_vf[fd], vh, __ATOMIC_RELEASE);
            fprintf(stderr, "[fs] '%s' -> fd %d is virtual (mods), %llu bytes\n",
                    gpath, fd, (unsigned long long)vsz);
        }
    }
    g_fd_usm[fd] = (strstr(gpath, ".usm") != nullptr) ? 1 : 0;
    /* FS_CALLER=1: name the guest function that opened each file. A title whose
     * streaming layer opens a file and never reads it (You Don't Know Jack's
     * movies) is diagnosed from the opener: its sibling read path is the one
     * that is not running. */
    if (fd >= 0 && fd < FS_MAX) { strncpy(g_fd_path[fd], gpath, sizeof g_fd_path[fd]-1); g_fd_path[fd][sizeof g_fd_path[fd]-1]=0; }
    { char who[64] = "?";
      if (getenv("FS_CALLER")) { ppu_guest_caller(who, sizeof who);
          fprintf(stderr, "[fs] open '%s' -> fd %d  (opened by %s)\n", gpath, fd, who);
          /* FS_STACK=<substr>: every open funnels through one guest wrapper, so
           * one caller level says nothing about WHICH subsystem wanted the file.
           * Dump the guest call chain for the opens that matter. */
          { const char* want = getenv("FS_STACK");
            if (want && *want && strstr(gpath, want)) ydkj_host_bt("fs-open");
          } }
      else fprintf(stderr, "[fs] open '%s' -> fd %d\n", gpath, fd); }
    if (getenv("PS3_FSLOG_BT") && strstr(gpath, ".usm")) {
        /* Resolve to GUEST functions (raw host RVAs are useless here): this tells us
         * which criMv/criFs function opened the movie, so the reader-attach path
         * (stream+0x10, never wired => movie opened but never read) can be found. */
        fprintf(stderr,"[USMBT] open '%s' -> fd %d\n", gpath, fd); fflush(stderr);
        ydkj_host_bt("usm-open");
    }
    ctx->gpr[3] = CELL_OK;
}

/* cellFsSdataOpen(path, flags, fd*, arg*, size): opens a PS3 SDATA/EDAT
 * encrypted-data file and returns an fd whose reads yield the DECRYPTED
 * plaintext. LBP 1.30 stores its SPU job code modules inside patch.sdat (an
 * FSHb container, zlib-compressed C0DEC0DE modules) and opens it via this call;
 * leaving it faked (default CELL_OK, no handle) meant the container was never
 * read -> zero job modules loaded -> every SPU physics job dispatched into an
 * empty code buffer -> the loading freeze.
 *
 * Our run env's PS3_HDD0_ROOT (RPCS3 dev_hdd0) already holds patch.sdat in
 * DECRYPTED form (magic "FSHb", not "NPD"), so we just open it read-only --
 * no EDAT decryption needed. (A title supplying a still-encrypted NPD .sdat
 * would need the SDATA block cipher; not required here.) The license `arg`
 * (gpr[6]) and its size (gpr[7]) are ignored. */
static void cellFsSdataOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];
    host_path(hpath, sizeof hpath, gpath);

    /* Same NPDRM step cellFsOpen does: an encrypted container is decrypted once
     * into a cache file and that is opened in its place. This used to be a
     * second, weaker decryptor local to this function (sdata_decrypt below),
     * which handled the self-keyed SDATA form only and refused every real EDAT
     * -- so a title whose data file was EDAT rather than SDATA got "success
     * without a handle" here while the very same file opened fine through
     * cellFsOpen. One decryptor, reached from both doors. */
    { char dec_path[1200];
      const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
      if (use != hpath) snprintf(hpath, sizeof hpath, "%s", use); }

    int hfd = open(hpath, O_RDONLY | O_BINARY, 0666);
    if (hfd < 0) {
        fprintf(stderr, "[fs] SdataOpen FAIL '%s' -> '%s'\n", gpath, hpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    FILE* f = fdopen(hfd, "rb");
    if (!f) { close(hfd); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    /* If the file IS still NPD-encrypted, we can't serve it plaintext here --
     * warn loudly rather than hand back ciphertext the title will choke on.
     * Use portable fread/fseek (POSIX read()/ssize_t aren't available under the
     * exe's compiler). */
    unsigned char magic[4] = {0};
    size_t got = fread(magic, 1, 4, f);
    fseek(f, 0, SEEK_SET);
    if (got == 4 && magic[0]=='N' && magic[1]=='P' && magic[2]=='D') {
        /* NPD-encrypted SDATA: decrypt it in full and serve the plaintext from
         * an anonymous tmpfile so the title's reads see the real container. */
        fseek(f, 0, SEEK_END); long enc_sz = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t* enc = (enc_sz > 0) ? (uint8_t*)malloc((size_t)enc_sz) : nullptr;
        size_t rd = enc ? fread(enc, 1, (size_t)enc_sz, f) : 0;
        fclose(f);
        size_t dec_sz = 0;
        uint8_t* dec = (enc && rd == (size_t)enc_sz) ? sdata_decrypt(enc, rd, &dec_sz) : nullptr;
        free(enc);
        if (!dec) {
            fprintf(stderr, "[fs] SdataOpen '%s' NPD decrypt FAILED (unsupported "
                    "EDAT/needs license); returning success without a handle\n", gpath);
            ctx->gpr[3] = CELL_OK; return;   /* don't feed the title ciphertext */
        }
        char dmagic[4] = {0};
        if (dec_sz >= 4) memcpy(dmagic, dec, 4);
        FILE* tf = tmpfile();
        if (!tf || fwrite(dec, 1, dec_sz, tf) != dec_sz) {
            if (tf) fclose(tf); free(dec);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
        }
        free(dec);
        rewind(tf);
        int fd = fd_alloc_file(tf);
        if (fd < 0) { fclose(tf); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
        fprintf(stderr, "[fs] SdataOpen '%s' -> fd %d (NPD decrypted, 0x%zX bytes, magic '%c%c%c%c')\n",
                gpath, fd, dec_sz,
                dmagic[0]?dmagic[0]:'?', dmagic[1]?dmagic[1]:'?',
                dmagic[2]?dmagic[2]:'?', dmagic[3]?dmagic[3]:'?');
        ctx->gpr[3] = CELL_OK;
        return;
    }
    int fd = fd_alloc_file(f);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    fprintf(stderr, "[fs] SdataOpen '%s' -> fd %d (magic %c%c%c%c)\n", gpath, fd,
            magic[0]?magic[0]:'?', magic[1]?magic[1]:'?', magic[2]?magic[2]:'?', magic[3]?magic[3]:'?');
    ctx->gpr[3] = CELL_OK;
}

static void cellFsClose(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] close fd=%d  (by %s)\n", fd, w); }
    FILE* f = nullptr;
    void* vh = nullptr;
    if (fd >= 0 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        f = g_files[fd];
        vh = g_vf[fd]; __atomic_store_n(&g_vf[fd], (void*)nullptr, __ATOMIC_RELEASE);
        g_fd_fid[fd] = 0;
        if (f) {
            if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] CLOSE usm fd=%d\n", fd);
            __atomic_store_n(&g_files[fd], (FILE*)nullptr, __ATOMIC_RELEASE);
            g_fd_usm[fd] = 0; g_fd_dir[fd] = 0;
        }
    }
    if (vh && ppu_fs_vhooks.close) ppu_fs_vhooks.close(vh);
    if (f) fclose(f);
    ctx->gpr[3] = CELL_OK;
}

/* Pre-fault a guest range so the kernel can write into it.
 *
 * The flat VM is MEM_RESERVEd and each page is committed on FIRST ACCESS by a
 * vectored exception handler. That covers CPU access from lifted code, but
 * fread/fwrite move data through the kernel, and a kernel write to a reserved
 * page does not raise a user-mode exception -- the I/O just fails, returning 0
 * with ferror set. Twisted Metal hit this on every read whose destination the
 * guest had not touched yet: read 1 of a file succeeded, read 2 into a fresh
 * page came back n=0 eof=0 err=1, and the title logged its own
 * "Short read ... Possible reasons include disc eject" and gave up.
 *
 * Touch each page read-then-write so the fault happens here, in user mode,
 * where the handler can commit it. Read-then-write rather than a plain store so
 * nothing already in the buffer is disturbed. */
static inline void fs_prefault(uint32_t buf, uint64_t len)
{
    if (!vm_base || !len) return;
    volatile uint8_t* p = (volatile uint8_t*)(vm_base + buf);
    for (uint64_t o = 0; o < len; o += 0x1000) p[o] = p[o];
    p[len - 1] = p[len - 1];
}

/* The game's prefetch into its disk cache (func_003C2270, FIOS op type 17). At every start it
 * asks for 1,812 whole files in one go, without waiting, to fill /dev_hdd1's cache.dat. FIOS
 * does not look whether they are there already: it reads all 1.9 GB back, unpacks it on the
 * SPUs and drops it, which on a slow CPU runs far into the first race. So once every file has
 * gone through without an error, a marker is written beside cache.dat, and with a marker that
 * fits the cache the request is dropped. A prefetch is only a hint: a block that is missing
 * after all is read from the archive when it is needed. The marker goes when the cache does.
 * FIOS_PREFETCH=1 always prefetches, =0 never. */
static volatile long s_pf_asked, s_pf_done, s_pf_failed;
static double s_pf_last;
static bool pf_paths(char* marker, char* dat, size_t cap)
{
    for (int fd = 0; fd < FS_MAX; fd++) {
        const size_t n = strlen(g_fd_path[fd]);
        if (n < 15 || n > 200 || strcmp(g_fd_path[fd] + n - 15, "/fios/cache.dat") || strncmp(g_fd_path[fd], "/dev_hdd1/", 10)) continue;
        char g[256];
        host_path(dat, cap, g_fd_path[fd]);
        snprintf(g, sizeof g, "%.*s/prefetched.txt", (int)(n - 10), g_fd_path[fd]);
        host_path(marker, cap, g);
        return true;
    }
    return false;
}
static long long pf_size(const char* path)
{
    std::error_code ec; const auto n = std::filesystem::file_size(path, ec);
    return ec ? -1 : (long long)n;
}
extern "C" int ms_prefetch(ppu_context* ctx)
{
    static const int trace = getenv("PS3_FS_TRACE") ? 1 : 0;
    static const int skip = [] {
        const char* e = getenv("FIOS_PREFETCH");
        if (e && *e) return atoi(e) ? 0 : 1;
        char m[1024], d[1024];
        if (!pf_paths(m, d, sizeof m)) return 0;
        FILE* f = fopen(m, "r"); if (!f) return 0;
        long long files = 0, bytes = 0; const int got = fscanf(f, "%lld files %lld bytes", &files, &bytes); fclose(f);
        const int ok = got == 2 && files > 0 && bytes > 0 && pf_size(d) >= bytes;
        if (ok) fprintf(stderr, "[fs] disk cache is full (%lld files): the game's prefetch is skipped\n", files);
        return ok;
    }();
    const uint32_t v = (uint32_t)ctx->gpr[4], b = vm_read32(v + 4), e = vm_read32(v + 8);
    const long n = b && e > b ? (long)((e - b) / 28) : 0;
    if (trace) fprintf(stderr, "[prefetch] %.0f %ld files%s\n", fs_now_ms(), n, skip ? " (skipped)" : "");
    if (skip) return 1;
    s_pf_last = fs_now_ms();
    __atomic_fetch_add(&s_pf_asked, n, __ATOMIC_SEQ_CST);
    return 0;
}
/* FIOS tells the game about a request (func_003C0890): r4 the op, r5 = 1 finished, r6 its error. */
extern "C" void ms_prefetch_note(ppu_context* ctx)
{
    const uint32_t op = (uint32_t)ctx->gpr[4];
    if ((uint32_t)ctx->gpr[5] != 1 || !op || !s_pf_asked || vm_read32(op + 0x38) != 17) return;
    const int err = (int)(uint32_t)ctx->gpr[6];
    if (err) __atomic_fetch_add(&s_pf_failed, 1, __ATOMIC_SEQ_CST);
    const long d = __atomic_add_fetch(&s_pf_done, 1, __ATOMIC_SEQ_CST);
    static const int trace = getenv("PS3_FS_TRACE") ? 1 : 0;
    if (trace && (err || d % 100 == 0 || d == s_pf_asked)) fprintf(stderr, "[prefetch] %.0f done %ld of %ld, error %d\n", fs_now_ms(), d, (long)s_pf_asked, err);
    if (d != s_pf_asked || s_pf_failed || fs_now_ms() - s_pf_last < 1000) return;
    char m[1024], c[1024];
    if (!pf_paths(m, c, sizeof m)) return;
    const long long bytes = pf_size(c);
    if (bytes <= 0) return;
    if (FILE* f = fopen(m, "w")) {
        fprintf(f, "%ld files %lld bytes\nThe game's disk cache is full; it is not read back at every start. Safe to delete.\n", d, bytes);
        fclose(f);
        fprintf(stderr, "[fs] the game's prefetch is done (%ld files): skipped from the next start\n", d);
    }
}

static void cellFsRead(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[6];
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_vfile(fd)) {
        if (ppu_vm_size && (uint64_t)buf + nbytes > ppu_vm_size) nbytes = ppu_vm_size - buf;
        fs_prefault(buf, nbytes);
        size_t vn = vf_read(fd, vm_base + buf, nbytes, nullptr);
        if (nread_ptr) vm_write64(nread_ptr, vn);
        ctx->gpr[3] = CELL_OK; return;
    }
    uint64_t raw_nbytes = ctx->gpr[5];
    long fpos_before = ftell(f);
    if (ppu_vm_size && (uint64_t)buf + nbytes > ppu_vm_size) nbytes = ppu_vm_size - buf;
    fs_prefault(buf, nbytes);
    const double fs_t0 = fs_now_ms();
    HOST_LOCKFILE(f);
    const double fs_t1 = fs_now_ms();
    const int64_t rpos = g_fpos[fd];
    size_t n;
    if (bc_use(fd, nbytes)) n = bc_read(fd, f, (uint64_t)rpos, vm_base + buf, nbytes);
    else {
        FS_SEEK64(f, rpos, SEEK_SET);
        fs_sim_latency(fd, (size_t)nbytes);
        n = fread(vm_base + buf, 1, (size_t)nbytes, f);   /* raw bytes, no swap */
    }
    g_fpos[fd] = rpos + (int64_t)n;
    g_fd_dir[fd] = 1;
    HOST_UNLOCKFILE(f);
    fs_stat_io(fd, 0, n, fs_t1 - fs_t0, fs_now_ms() - fs_t0);
    /* PS3_FSLOG_EOF=<fd>,<bytes>: report end-of-file past <bytes> on one descriptor.
     * The intro cinematic is 28 seconds and this port renders it at a few frames
     * a second, so it cannot be watched to its end -- truncating the stream makes
     * the demuxer see EOF and the movie finish, which is what advances the title
     * to whatever follows the intro. Deliberately a testing knob, not a fix. */
    { static int efd = -2; static long elim = 0;
      if (efd == -2) { const char* e = getenv("PS3_FSLOG_EOF");
          if (e) { efd = atoi(e); const char* c = strchr(e, 44); elim = c ? atol(c + 1) : 0; }
          else efd = -1; }
      if (efd >= 0 && fd == efd && elim > 0 && fpos_before >= elim) {
          static int once = 0;
          if (!once++) fprintf(stderr, "[fs] PS3_FSLOG_EOF: fd=%d truncated at %ld bytes\n", fd, elim);
          n = 0;
      } }
    if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] READ usm fd=%d nbytes=%llu -> %zu magic=%02X%02X%02X%02X pos=%ld lr=0x%08X\n", fd, (unsigned long long)nbytes, n, vm_base[buf], vm_base[buf+1], vm_base[buf+2], vm_base[buf+3], fpos_before, (uint32_t)ctx->lr);
    /* PS3_FSLOG_READS=<fd>: log every read on one descriptor. PS3_FSLOG caps at 20
     * lines and they are all spent before a movie ever opens, so it cannot
     * answer "is the streamer reading the .avi". */
    { static int wfd = -2;
      if (wfd == -2) { const char* e = getenv("PS3_FSLOG_READS"); wfd = e ? atoi(e) : -1; }
      if (wfd >= 0 && fd == wfd)
          fprintf(stderr, "[fsread] fd=%d want=%llu got=%zu pos=%ld\n",
                  fd, (unsigned long long)nbytes, n, fpos_before); }
    if (getenv("PS3_FSLOG")) { static int _fd=0; if(PS3_LOG_FIRST(_fd, 20)) fprintf(stderr,"[FSDBG] fd=%d raw_nbytes=0x%llX clamped=0x%llX buf=0x%08X fpos_before=%ld n=%zu eof=%d err=%d\n", fd,(unsigned long long)raw_nbytes,(unsigned long long)nbytes,buf,fpos_before,n,feof(f),ferror(f)); }
#ifdef _WIN32
    if (getenv("PS3_FSLOG") && buf==0 && raw_nbytes>0x10000) { static int _b=0; if(_b++<2){ void* fr[30]; unsigned short nn=RtlCaptureStackBackTrace(0,30,fr,0); uintptr_t mb=(uintptr_t)GetModuleHandleA(0); fprintf(stderr,"[FSBT] null-buf read caller rvas:"); for(unsigned short i=0;i<nn&&i<16;i++) fprintf(stderr," %llX",(unsigned long long)((uintptr_t)fr[i]-mb)); fprintf(stderr,"\n"); } }
#endif
    /* Per-fd totals, not just the first 50 lines. The flat cap made "this file is
     * opened and never read" unfalsifiable: reads on a later-opened fd fall off
     * the end of the log and look identical to reads that never happen.
     * FS_READ_ALL=1 logs every read; otherwise a per-fd first-read line plus a
     * periodic summary is enough to tell the two apart. */
    { static uint64_t tot=0; static int _n=0;
      static uint64_t per_fd[64]; static uint32_t cnt_fd[64];
      tot+=n;
      if (fd>=0 && fd<64) { per_fd[fd]+=n; cnt_fd[fd]++; }
      int first_for_fd = (fd>=0 && fd<64 && cnt_fd[fd]==1);
      if(PS3_LOG_FIRST(_n, 50) || first_for_fd || getenv("FS_READ_ALL"))
        fprintf(stderr,"[fs] read fd=%d nbytes=%llu -> %zu (magic=%02X%02X%02X%02X, total=%llu)%s\n",
                fd,(unsigned long long)nbytes,n,vm_base[buf],vm_base[buf+1],vm_base[buf+2],vm_base[buf+3],
                (unsigned long long)tot, first_for_fd?"  <= FIRST READ ON THIS FD":"");
      if (getenv("FS_READ_PATH") && fd>=0 && fd<64 && g_fd_path[fd][0])
          fprintf(stderr, "        from %s\n", g_fd_path[fd]);
      if ((_n % 2000)==0) { fprintf(stderr,"[fs] read summary after %d reads:",_n);
          for (int i=0;i<64;i++) if (cnt_fd[i]) fprintf(stderr," fd%d=%ux/%lluB",i,cnt_fd[i],(unsigned long long)per_fd[i]);
          fprintf(stderr,"\n"); } }
    if (getenv("PS3_FSLOG_TOC") && nbytes >= 50000) {  /* data.toc read -> who parses it? */
        fprintf(stderr, "[TOC] data.toc read into buf=0x%08X n=%zu; lr=0x%08llX; guest-stack RAs:\n", buf, n, (unsigned long long)ctx->lr);
        uint32_t sp = (uint32_t)ctx->gpr[1];
        for (uint32_t i = 0; i < 128 && sp + i*4 + 4 <= ppu_vm_size; i++) {
            uint32_t a = sp + i*4; uint32_t w = (vm_base[a]<<24)|(vm_base[a+1]<<16)|(vm_base[a+2]<<8)|vm_base[a+3];
            if (w >= 0x10000u && w < 0x600000u) fprintf(stderr, "[TOC]   ra 0x%08X (@sp+0x%X)\n", w, i*4);
        }
    }
    if (nread_ptr) vm_write64(nread_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsWrite(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nwr_ptr = (uint32_t)ctx->gpr[6];
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    fs_prefault(buf, nbytes);   /* kernel READS the buffer; same reserved-page trap */
    const double fs_t0 = fs_now_ms();
    HOST_LOCKFILE(f);
    const double fs_t1 = fs_now_ms();
    fs_sim_latency(fd, (size_t)nbytes);
    const int64_t wpos = g_fpos[fd];
    FS_SEEK64(f, wpos, SEEK_SET);
    size_t n = fwrite(vm_base + buf, 1, (size_t)nbytes, f);
    { int64_t t = FS_TELL64(f);   /* O_APPEND writes land at the end */
      g_fpos[fd] = (t > wpos + (int64_t)n) ? t : wpos + (int64_t)n; }
    g_fd_dir[fd] = 2;
    if (g_fd_fid[fd]) fflush(f);   /* read-ahead workers read through their own handles */
    HOST_UNLOCKFILE(f);
    bc_wrote(fd, (uint64_t)wpos, n);
    fs_stat_io(fd, 2, n, fs_t1 - fs_t0, fs_now_ms() - fs_t0);
    /* DIAGNOSTIC (PS3_FSLOG_BT=1): dump the guest back-chain when the game logs the
     * render-config failure, to locate setScreenRenderTargetInternal & the config obj. */
    if (getenv("PS3_FSLOG_BT") && buf && nbytes > 0 && nbytes < 4096 && vm_base) {
        char tmp[256]; uint32_t nn = (uint32_t)(nbytes < 255 ? nbytes : 255);
        memcpy(tmp, vm_base + buf, nn); tmp[nn] = 0;
        if (strstr(tmp,"config") || strstr(tmp,"Config") || strstr(tmp,"Mystery") ||
            strstr(tmp,"downsample") || strstr(tmp,"RenderTarget")) {
            uint32_t sp = (uint32_t)ctx->gpr[1];
            fprintf(stderr, "[cfgbt] write \"%.60s\" lr=0x%08X sp=0x%08X\n", tmp, (uint32_t)ctx->lr, sp);
            for (int i = 0; i < 24 && sp && sp < 0x10000000u; i++) {
                uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                if (nsp <= sp || nsp >= 0x10000000u) break;
                uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                fprintf(stderr, "[cfgbt]   #%d lr=0x%08X\n", i, lr);
                sp = nsp;
            }
            fflush(stderr);
        }
    }
    if (nwr_ptr) vm_write64(nwr_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

/* cellFsFGetBlockSize(int fd, u64* sector_size, u64* block_size)
 * cellFsGetBlockSize(const char* path, u64* sector_size, u64* block_size)
 *
 * Titles ask the filesystem what granularity it wants and then size and ALIGN
 * their reads to the answer. Left unregistered, the call fell through to the
 * unresolved-NID path: the out-params were never written, so the title read
 * whatever was already in them.
 *
 * The Orange Box's chooser does exactly this. With no answer it re-seeks to
 * offset 0 and re-reads the same 64 KB of APP_CHOOSER.GRP forever -- 241,997
 * reads and 15.86 GB of I/O against a 4 MB file in one run -- because the
 * offset arithmetic it derives from the block size collapses to zero.
 *
 * Both out-params are u64 and big-endian, so they go through vm_write64.
 * PS3_FS_BLOCK_SIZE overrides the value for a title that wants a different
 * granularity. */
static void fs_report_block_size(ppu_context* ctx, uint32_t sec_ptr, uint32_t blk_ptr)
{
    static uint64_t bs = 0;
    if (!bs) {
        const char* e = getenv("PS3_FS_BLOCK_SIZE");
        bs = (e && *e) ? (uint64_t)strtoull(e, nullptr, 0) : 4096ull;
        if (!bs) bs = 4096ull;
    }
    if (sec_ptr) vm_write64(sec_ptr, bs);
    if (blk_ptr) vm_write64(blk_ptr, bs);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsFGetBlockSize(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (!fd_file(fd)) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return;
    }
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

static void cellFsGetBlockSize(ppu_context* ctx)
{
    /* Path variant: the answer does not depend on the file, only the device,
     * and every mount we serve is backed by the same host filesystem. */
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

static void cellFsLseek(ppu_context* ctx)
{
    int fd        = (int)(uint32_t)ctx->gpr[3];
    int64_t off   = (int64_t)ctx->gpr[4];
    uint32_t wh   = (uint32_t)ctx->gpr[5];
    uint32_t pos_ptr = (uint32_t)ctx->gpr[6];
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] lseek fd=%d off=%lld whence=%u  (by %s)\n", fd, (long long)off, wh, w); }
    if (fd_vfile(fd)) {
        int64_t np;
        { std::lock_guard<std::mutex> g(g_vlock[fd]);
          np = (wh == CELL_FS_SEEK_END) ? (int64_t)g_vsize[fd] + off
             : (wh == CELL_FS_SEEK_CUR) ? (int64_t)g_vpos[fd] + off : off;
          if (np < 0) np = 0;
          g_vpos[fd] = (uint64_t)np; }
        if (pos_ptr) vm_write64(pos_ptr, (uint64_t)np);
        ctx->gpr[3] = CELL_OK; return;
    }
    int worigin = (wh == CELL_FS_SEEK_END) ? SEEK_END : (wh == CELL_FS_SEEK_CUR) ? SEEK_CUR : SEEK_SET;
    int64_t p;
    HOST_LOCKFILE(f);
    if (worigin == SEEK_END) { FS_SEEK64(f, 0, SEEK_END); p = FS_TELL64(f) + off; }
    else p = (worigin == SEEK_CUR ? g_fpos[fd] : 0) + off;
    if (p < 0) p = 0;
    FS_SEEK64(f, p, SEEK_SET);
    g_fpos[fd] = p;
    HOST_UNLOCKFILE(f);
    if (pos_ptr) vm_write64(pos_ptr, (uint64_t)p);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsStat is 0x34 (52) bytes, 4-byte aligned -- the s64/u64 members are
 * be_t<...,4> so there is NO 4-byte pad after gid (verified vs RPCS3:
 * CHECK_SIZE_ALIGN(CellFsStat, 52, 4)). Laying it out 8-byte-aligned (0x38,
 * pad@0x0C) shifts size/blksize +4 and overruns the struct by 4 bytes -- games
 * that embed a CellFsStat inside a larger object (e.g. Dantelion's
 * DLFileDeviceStream, stat@obj+0xD8) then have the trailing blksize clobber the
 * field right after the stat (the fd at obj+0x10c), which later fails lseek.
 * Layout: mode@0 uid@4 gid@8 atime@0x0C mtime@0x14 ctime@0x1C size@0x24 blksize@0x2C. */
static void write_stat(uint32_t sb, uint32_t mode, uint64_t size)
{
    vm_write32(sb + 0x00, mode);
    vm_write32(sb + 0x04, 0);            /* uid */
    vm_write32(sb + 0x08, 0);            /* gid */
    vm_write64(sb + 0x0C, 0);            /* atime */
    vm_write64(sb + 0x14, 0);            /* mtime */
    vm_write64(sb + 0x1C, 0);            /* ctime */
    vm_write64(sb + 0x24, size);         /* size */
    vm_write64(sb + 0x2C, 0x200);        /* blksize */
}

static void cellFsStat(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t sb = (uint32_t)ctx->gpr[4];
    host_path(hpath, sizeof hpath, gpath);
    fs_stat64_t st;
    if (FS_STAT64(hpath, &st) != 0) {
        if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> ENOENT\n", gpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> OK (size=%lld)\n", gpath, (long long)st.st_size);
    uint32_t mode = (st.st_mode & S_IFDIR) ? (CELL_FS_S_IFDIR | 0x1FF)
                                           : (CELL_FS_S_IFREG | 0x1B6);
    { uint64_t vsz; if (ppu_fs_vhooks.stat && ppu_fs_vhooks.stat(hpath, &vsz)) st.st_size = (decltype(st.st_size))vsz; }
    if (sb) write_stat(sb, mode, (uint64_t)st.st_size);
    if (getenv("PS3_FSLOG") && strstr(gpath,".toc")) fprintf(stderr,"[FSDBG] cellFsStat('%s') -> size=0x%llX\n",gpath,(unsigned long long)st.st_size);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsFstat(ppu_context* ctx)
{
    int fd      = (int)(uint32_t)ctx->gpr[3];
    uint32_t sb = (uint32_t)ctx->gpr[4];
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] fstat fd=%d  (by %s)\n", fd, w); }
    int64_t sz;
    if (fd_vfile(fd)) sz = (int64_t)g_vsize[fd];
    else {
    HOST_LOCKFILE(f);
    FS_SEEK64(f, 0, SEEK_END);
    sz = FS_TELL64(f);
    FS_SEEK64(f, g_fpos[fd], SEEK_SET);
    HOST_UNLOCKFILE(f);
    }
    /* FS_FSTAT_CAP=<bytes>: DIAGNOSTIC. Report a smaller size than the file
     * has. You Don't Know Jack reads a 100 KB archive whole but only probes
     * (open/fstat/close) its 500 KB and 2.4 MB ones; if that branch is driven
     * by the size it just asked for, capping it makes the title take the read
     * path. Answers whether the split is size-based -- nothing more. */
    { const char* cap = getenv("FS_FSTAT_CAP");
      const char* only = getenv("FS_FSTAT_CAP_PATH");
      if (cap && only && *only && !(g_fd_path[fd][0] && strstr(g_fd_path[fd], only))) cap = 0;
      if (cap) { long long c = strtoll(cap, 0, 0);
          if (c > 0 && sz > c) {
              fprintf(stderr, "[fs] fstat fd=%d size %lld -> capped %lld (FS_FSTAT_CAP)\n", fd, (long long)sz, c);
              sz = c; } } }
    if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, (uint64_t)sz);
    if (getenv("PS3_FSLOG")) { static int _n=0; if(PS3_LOG_FIRST(_n, 12)) fprintf(stderr,"[FSDBG] cellFsFstat(fd=%d) -> size=0x%llX\n",fd,(unsigned long long)sz); }
    ctx->gpr[3] = CELL_OK;
}

static void cellFsOpendir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t fd_ptr = (uint32_t)ctx->gpr[4];
    host_path(hpath, sizeof hpath, gpath);
    DIR* d = opendir(hpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] opendir '%s' -> %s\n", gpath, d ? "OK" : "ENOENT");
    if (!d) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    int fd = fd_alloc_dir(d);
    if (fd < 0) { closedir(d); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    strncpy(g_dir_path[fd], hpath, sizeof g_dir_path[fd] - 1);
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsDirent: d_type(1) d_namlen(1) d_name[256]; total 0x102. */
static void cellFsReaddir(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t dirent = (uint32_t)ctx->gpr[4];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[5];
    DIR* d = fd_dir(fd);
    if (!d) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    struct dirent* e = readdir(d);
    if (!e) { if (nread_ptr) vm_write64(nread_ptr, 0); ctx->gpr[3] = CELL_OK; return; }
    char full[1300]; struct stat st;
    snprintf(full, sizeof full, "%s/%s", g_dir_path[fd], e->d_name);
    uint8_t type = (stat(full, &st) == 0 && (st.st_mode & S_IFDIR))
                   ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
    size_t nl = strlen(e->d_name); if (nl > 255) nl = 255;
    vm_base[dirent + 0] = type;
    vm_base[dirent + 1] = (uint8_t)nl;
    for (size_t i = 0; i < nl; i++) vm_base[dirent + 2 + i] = (uint8_t)e->d_name[i];
    vm_base[dirent + 2 + nl] = 0;
    if (nread_ptr) vm_write64(nread_ptr, 0x102);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsDirectoryEntry is a 52-byte stat followed by a 258-byte dirent,
 * rounded to four-byte alignment: 312 bytes. entries_size is bytes, while
 * data_count is a big-endian u32 count of complete entries. The stream is
 * shared with cellFsReaddir and cellFsClosedir. */
static void cellFsGetDirectoryEntries(ppu_context* ctx)
{
    const uint32_t fd = (uint32_t)ctx->gpr[3];
    const uint32_t entries = (uint32_t)ctx->gpr[4];
    const uint32_t bytes = (uint32_t)ctx->gpr[5];
    const uint32_t count_ptr = (uint32_t)ctx->gpr[6];
    const uint64_t limit = ppu_vm_size ? ppu_vm_size : 0x100000000ull;
    if (!entries || !count_ptr || uint64_t(entries) + bytes > limit ||
        uint64_t(count_ptr) + 4 > limit) {
        ctx->gpr[3] = 0x8001000Du; // CELL_EFAULT
        return;
    }
    DIR* d = fd < 3 ? nullptr : fd_dir(fd);
    if (!d) {
        ctx->gpr[3] = 0x8001002Au; // CELL_EBADF
        return;
    }
    uint32_t count = 0;
    ctx->gpr[3] = CELL_OK;
    for (; count < bytes / 312; ++count) {
        errno = 0;
        struct dirent* entry = readdir(d);
        if (!entry) {
            if (errno) ctx->gpr[3] = 0x8001002Bu; // CELL_EIO
            break;
        }
        char path[1300];
        snprintf(path, sizeof path, "%s/%s", g_dir_path[fd], entry->d_name);
        struct stat st;
        if (stat(path, &st) != 0) {
            ctx->gpr[3] = 0x8001002Bu; // entry disappeared or cannot be inspected
            break;
        }
        uint32_t out = entries + count * 312;
        memset(vm_base + out, 0, 312);
        bool directory = (st.st_mode & S_IFDIR) != 0;
        write_stat(out, (directory ? CELL_FS_S_IFDIR : CELL_FS_S_IFREG) |
                        (uint32_t(st.st_mode) & 0777), uint64_t(st.st_size));
        vm_write64(out + 0x0C, uint64_t(st.st_atime));
        vm_write64(out + 0x14, uint64_t(st.st_mtime));
        vm_write64(out + 0x1C, uint64_t(st.st_ctime));
        size_t length = strlen(entry->d_name);
        if (length > 255) length = 255;
        vm_base[out + 52] = directory ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
        vm_base[out + 53] = uint8_t(length);
        memcpy(vm_base + out + 54, entry->d_name, length);
    }
    vm_write32(count_ptr, count);
}

static void cellFsClosedir(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    DIR* d = nullptr;
    if (fd >= 0 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        d = g_dirs[fd];
        __atomic_store_n(&g_dirs[fd], (DIR*)nullptr, __ATOMIC_RELEASE);
    }
    if (d) closedir(d);
    ctx->gpr[3] = CELL_OK;
}

#ifdef _WIN32
#include <direct.h>
#define HOST_MKDIR(p) _mkdir(p)
#else
#define HOST_MKDIR(p) mkdir((p), 0777)
#endif

/* Create `path` and any missing parent dirs on the host. Returns 0 on
 * success or if the directory already exists. */
static int host_mkdir_p(const char* path)
{
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && (tmp[len-1] == '/' || tmp[len-1] == '\\')) tmp[--len] = 0;
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') { char c = *p; *p = 0; HOST_MKDIR(tmp); *p = c; }
    }
    int r = HOST_MKDIR(tmp);
    if (r != 0) { struct stat st; if (stat(tmp, &st) == 0 && (st.st_mode & S_IFDIR)) r = 0; }
    return r;
}

/* cellFsMkdir(path, mode): create the guest directory on the host. A no-op stub
 * here silently breaks games that create then poll a dir (e.g. LBP's boot waits
 * for /dev_hdd0/game/<title>/USRDIR to appear). Create parents too. */
static void cellFsMkdir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    host_path(hpath, sizeof hpath, gpath);
    int r = host_mkdir_p(hpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] mkdir '%s' -> '%s' (%s)\n", gpath, hpath, r == 0 ? "OK" : "FAIL");
    ctx->gpr[3] = CELL_OK;   /* existing dir is benign for boot */
}
static void cellFsRmdir(ppu_context* ctx)  { ctx->gpr[3] = CELL_OK; }
static void cellFsUnlink(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }
static void cellFsFsync(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (FILE* f = fd_file(fd)) fflush(f);
    ctx->gpr[3] = CELL_OK;
}
/* File-area preallocation (LBP cache warm-up spams this): host filesystems
 * grow files on write, so accepting is correct -- no preallocation needed. */
static void cellFsAllocateFileAreaWithoutZeroFill(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

/* Free space for (path, u32* block_size, u64* free_block_count). Unregistered,
 * the call took the unresolved-NID path: CELL_OK with both out-params left as
 * unwritten, so a title sizing a cache read whatever was there. Report a
 * 4 KiB block and 32 GiB free: enough for any cache, and the same on every host. */
static void cellFsGetFreeSize(ppu_context* ctx)
{
    uint32_t bs = (uint32_t)ctx->gpr[4], fb = (uint32_t)ctx->gpr[5];
    if (bs) vm_write32(bs, 4096);
    if (fb) vm_write64(fb, (32ULL << 30) / 4096);
    ctx->gpr[3] = CELL_OK;
}
static void cellFsChmod(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }   /* host ignores PS3 mode bits */
static void cellFsUtime(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }   /* timestamps are not modelled */
/* SDATA opened from an already-open fd is not implemented: fail visibly rather
 * than return CELL_OK with *sdata_fd never written. */
static void cellFsSdataOpenByFd(ppu_context* ctx)
{
    static int n;
    if (PS3_LOG_FIRST(n, 4)) fprintf(stderr, "[fs] cellFsSdataOpenByFd(fd=%d) not implemented -> CELL_ENOSYS\n",
                         (int)(uint32_t)ctx->gpr[3]);
    ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOSYS;
}

/* ---- cellFs AIO -----------------------------------------------------------
 *
 * Scott Pilgrim loads everything through cellFsAioRead: it opens gamedata.fat
 * with cellFsOpen and then never calls cellFsRead again. With the AIO NIDs
 * unresolved, its loader thread submitted requests that nothing ever completed
 * and the whole boot parked -- one open, no reads, and the main thread spinning.
 *
 * CellFsAio, big-endian, 0x28 bytes:
 *   0x00 u32 fd    0x08 u64 offset    0x10 u32 buf    0x18 u64 size    0x20 u64 user_data
 *
 * The completion callback is (CellFsAio* aio, s32 error, s32 id, u64 size).
 *
 * ponytail: the read runs synchronously and the callback fires before the
 * submit call returns. A title that submits, THEN arms the thing the callback
 * signals, would miss it -- move completion to a worker thread if one shows up.
 */

static uint32_t guest_be32(uint32_t a)
{
    if (ppu_vm_size && (uint64_t)a + 4 > ppu_vm_size) return 0;
    return ((uint32_t)vm_base[a] << 24) | ((uint32_t)vm_base[a+1] << 16) |
           ((uint32_t)vm_base[a+2] << 8) | (uint32_t)vm_base[a+3];
}
static uint64_t guest_be64(uint32_t a)
{
    return ((uint64_t)guest_be32(a) << 32) | guest_be32(a + 4);
}

static void cellFsAioInit(ppu_context* ctx)   { ctx->gpr[3] = CELL_OK; }
static void cellFsAioFinish(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }
/* Nothing is ever outstanding, so a cancel has nothing to find. Real cellFs
 * answers CELL_FS_ENOENT for an unknown id and callers treat that as "already
 * done", which is exactly true here. */
static void cellFsAioCancel(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

static void cellFsAioRead(ppu_context* ctx)
{
    uint32_t aio    = (uint32_t)ctx->gpr[3];
    uint32_t id_ptr = (uint32_t)ctx->gpr[4];
    uint32_t cb_opd = (uint32_t)ctx->gpr[5];

    int      fd     = (int)guest_be32(aio + 0x00);
    uint64_t offset = guest_be64(aio + 0x08);
    uint32_t buf    = guest_be32(aio + 0x10);
    uint64_t size   = guest_be64(aio + 0x18);

    static std::atomic<int32_t> s_next_id{1};
    int32_t id = s_next_id++;
    if (id_ptr) vm_write32(id_ptr, (uint32_t)id);

    size_t n = 0;
    int32_t err = CELL_FS_ENOENT;
    if (fd_file(fd) && fd_vfile(fd)) {
        if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = ppu_vm_size - buf;
        fs_prefault(buf, size);
        n = vf_read(fd, vm_base + buf, size, &offset);
        err = CELL_OK;
    } else if (FILE* f = fd_file(fd)) {
        if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = ppu_vm_size - buf;
        fs_prefault(buf, size);
        /* AIO reads are absolute: they must not move the fd's own position,
         * and the guest issues them from several threads at once (FIOS media
         * threads, audio streamers) on the same fd as its plain reads. A bare
         * seek + read on the shared FILE* did both: another thread's seek
         * could land between the two, and the next cellFsRead continued from
         * wherever the AIO stopped. Hold the stream lock across seek, read
         * and the seek back (stdio's own calls take the same lock). */
        if (bc_use(fd, size)) {
            n = bc_read(fd, f, offset, vm_base + buf, size);
            err = CELL_OK;
        } else {
        const double fs_t0 = fs_now_ms();
        HOST_LOCKFILE(f);
        const double fs_t1 = fs_now_ms();
        const int64_t pos = (int64_t)HOST_FTELL64(f);
        if (HOST_FSEEK64(f, offset) == 0) {
            fs_sim_latency(fd, (size_t)size);
            n = fread(vm_base + buf, 1, (size_t)size, f);
        }
        if (pos >= 0) HOST_FSEEK64(f, pos);
        HOST_UNLOCKFILE(f);
        fs_stat_io(fd, 1, n, fs_t1 - fs_t0, fs_now_ms() - fs_t0);
        err = CELL_OK;
        }
    }
    if (getenv("PS3_FSLOG"))
        fprintf(stderr, "[fs] aio read id=%d fd=%d off=%llu size=%llu -> %zu\n",
                id, fd, (unsigned long long)offset, (unsigned long long)size, n);

    ctx->gpr[3] = CELL_OK;
    if (cb_opd) ps3_invoke_guest(cb_opd, aio, (uint64_t)(int64_t)err,
                                 (uint64_t)(int64_t)id, (uint64_t)n, 0, 0, 0, 0);
}

extern "C" void ppu_fs_register(void)
{
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpen"),     "cellFsOpen",     cellFsOpen);
    /* Register by the literal import NID: LBP imports 0xB1840B53 for
     * cellFsSdataOpen, which ps3_compute_nid("cellFsSdataOpen") does NOT match
     * (the real exported symbol name differs from the friendly name). */
    ps3_hle_register_ctx(0xB1840B53u, "cellFsSdataOpen", cellFsSdataOpen);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClose"),    "cellFsClose",    cellFsClose);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRead"),     "cellFsRead",     cellFsRead);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsWrite"),    "cellFsWrite",    cellFsWrite);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsLseek"),    "cellFsLseek",    cellFsLseek);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFGetBlockSize"), "cellFsFGetBlockSize", cellFsFGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetBlockSize"),  "cellFsGetBlockSize",  cellFsGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsStat"),     "cellFsStat",     cellFsStat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFstat"),    "cellFsFstat",    cellFsFstat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpendir"),  "cellFsOpendir",  cellFsOpendir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetDirectoryEntries"), "cellFsGetDirectoryEntries", cellFsGetDirectoryEntries);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsReaddir"),  "cellFsReaddir",  cellFsReaddir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClosedir"), "cellFsClosedir", cellFsClosedir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsMkdir"),    "cellFsMkdir",    cellFsMkdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRmdir"),    "cellFsRmdir",    cellFsRmdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsUnlink"),   "cellFsUnlink",   cellFsUnlink);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFsync"),    "cellFsFsync",    cellFsFsync);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetFreeSize"),   "cellFsGetFreeSize",   cellFsGetFreeSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsChmod"),         "cellFsChmod",         cellFsChmod);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsUtime"),         "cellFsUtime",         cellFsUtime);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsSdataOpenByFd"), "cellFsSdataOpenByFd", cellFsSdataOpenByFd);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsAllocateFileAreaWithoutZeroFill"),
                         "cellFsAllocateFileAreaWithoutZeroFill", cellFsAllocateFileAreaWithoutZeroFill);
    /* AIO by literal import NID -- ps3_compute_nid() of the friendly name does
     * not match the exported symbols. */
    ps3_hle_register_ctx(0xDB869F20u, "cellFsAioInit",   cellFsAioInit);
    ps3_hle_register_ctx(0x9F951810u, "cellFsAioFinish", cellFsAioFinish);
    ps3_hle_register_ctx(0xC1C507E7u, "cellFsAioRead",   cellFsAioRead);
    ps3_hle_register_ctx(0x7F13FC8Cu, "cellFsAioCancel", cellFsAioCancel);
}
