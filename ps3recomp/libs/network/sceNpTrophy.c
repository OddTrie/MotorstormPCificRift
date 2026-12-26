/*
 * ps3recomp - sceNpTrophy HLE implementation
 *
 * Trophy management with persistent storage.  Unlocked trophies are saved
 * to a JSON file at gamedata/trophies/{commId}.json.
 *
 * JSON format (hand-written, no external dependency):
 * { "trophies": [ { "id": N, "timestamp": T }, ... ] }
 */

#include "sceNpTrophy.h"
#include "../system/cellSysutil.h"
#include "ps3emu/guest_call.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base (guest mem) */
#include "ps3emu/endian.h"                   /* ps3_bswap64 -- guest is big-endian */
#include "../guest_struct.h"   /* GUEST_EA, guest_struct_load/store */
/* HLE args arrive as guest effective addresses; translate before deref. */
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define mkdir_p(path) _mkdir(path)
#define PATH_SEP '\\'
#else
#include <sys/stat.h>
#include <unistd.h>
#define mkdir_p(path) mkdir(path, 0755)
#define PATH_SEP '/'
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int s_trophy_initialized = 0;
static char s_storage_path[512] = "gamedata/trophies";
static int  s_storage_path_set = 0;

/* $PS3_GAMEDATA_ROOT (see cellSaveData.c) moves the default next to the saves;
 * an explicit sceNpTrophySetStoragePath still wins. */
static void trophy_adopt_gamedata_root(void)
{
    static int s_done = 0;
    if (s_done || s_storage_path_set) return;
    s_done = 1;
    const char* env = getenv("PS3_GAMEDATA_ROOT");
    if (env && *env)
        snprintf(s_storage_path, sizeof(s_storage_path), "%s/trophies", env);
}

/* Per-context data */
typedef struct {
    int                      in_use;
    int                      registered;
    SceNpCommunicationId     commId;
    u8                       unlocked[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
    u64                      unlock_time[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
    u32                      total_trophies;
} TrophyContext;

typedef struct {
    int in_use;
} TrophyHandle;

/* ID zero is the firmware invalid sentinel; retain all four usable slots. */
static TrophyContext s_contexts[SCE_NP_TROPHY_MAX_CONTEXTS + 1];
static TrophyHandle  s_handles[SCE_NP_TROPHY_MAX_HANDLES + 1];

/* ---------------------------------------------------------------------------
 * Persistent storage helpers
 * -----------------------------------------------------------------------*/

static void trophy_ensure_dir(void)
{
    char tmp[512];
    char* p;

    trophy_adopt_gamedata_root();
    strncpy(tmp, s_storage_path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    /* Create directories recursively */
    for (p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            *p = '\0';
            mkdir_p(tmp);
            *p = PATH_SEP;
        }
    }
    mkdir_p(tmp);
}

static void trophy_get_filepath(const SceNpCommunicationId* commId,
                                 char* buf, size_t bufsize)
{
    trophy_adopt_gamedata_root();
    snprintf(buf, bufsize, "%s/%s.json", s_storage_path, commId->data);
}

static void trophy_save(TrophyContext* ctx)
{
    char filepath[1024];
    FILE* fp;
    int first = 1;

    trophy_ensure_dir();
    trophy_get_filepath(&ctx->commId, filepath, sizeof(filepath));

    fp = fopen(filepath, "w");
    if (!fp) {
        printf("[sceNpTrophy] WARNING: Could not save trophies to %s\n",
               filepath);
        return;
    }

    fprintf(fp, "{\n  \"trophies\": [");
    for (u32 i = 0; i < ctx->total_trophies; i++) {
        if (ctx->unlocked[i]) {
            if (!first) fprintf(fp, ",");
            fprintf(fp, "\n    { \"id\": %u, \"timestamp\": %llu }",
                    i, (unsigned long long)ctx->unlock_time[i]);
            first = 0;
        }
    }
    fprintf(fp, "\n  ]\n}\n");
    fclose(fp);
}

static void trophy_load(TrophyContext* ctx)
{
    char filepath[1024];
    FILE* fp;
    char line[256];

    trophy_get_filepath(&ctx->commId, filepath, sizeof(filepath));

    fp = fopen(filepath, "r");
    if (!fp)
        return; /* no saved data, all locked */

    /*
     * Simple JSON parser -- look for "id": N and "timestamp": T patterns.
     * This avoids any external JSON library dependency.
     */
    while (fgets(line, sizeof(line), fp)) {
        const char* id_pos = strstr(line, "\"id\":");
        if (id_pos) {
            u32 tid = 0;
            u64 ts = 0;
            const char* ts_pos;

            if (sscanf(id_pos, "\"id\": %u", &tid) == 1 &&
                tid < SCE_NP_TROPHY_MAX_NUM_TROPHIES) {
                ts_pos = strstr(line, "\"timestamp\":");
                if (ts_pos)
                    sscanf(ts_pos, "\"timestamp\": %llu",
                           (unsigned long long*)&ts);
                ctx->unlocked[tid] = 1;
                ctx->unlock_time[tid] = ts;
            }
        }
    }
    fclose(fp);

    printf("[sceNpTrophy] Loaded trophy data from %s\n", filepath);
}

static u32 trophy_count_unlocked(TrophyContext* ctx)
{
    u32 count = 0;
    for (u32 i = 0; i < ctx->total_trophies; i++)
        if (ctx->unlocked[i]) count++;
    return count;
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

/* ---------------------------------------------------------------------------
 * The trophy set, read from the player's own disc
 * (/dev_bdvd/PS3_GAME/TROPDIR/<commId>_<num>/TROPHY.TRP). The TRP is a plain
 * container: TROPCONF.SFM / TROP.SFM / TROP_<lang>.SFM are XML, TROP<id>.PNG
 * the icons. A copy is kept beside the saved trophies (<commId>.trp) so the
 * launcher can list them without the disc.
 * -----------------------------------------------------------------------*/

#include "../filesystem/cellFs.h"

s32 cellSysutil_host_language(void);   /* cellSysutil.c */

typedef struct {
    char name[SCE_NP_TROPHY_NAME_MAX_SIZE];
    char detail[SCE_NP_TROPHY_DESC_MAX_SIZE];
    int  grade;     /* SCE_NP_TROPHY_GRADE_* */
    int  hidden;
    int  pid;       /* the platinum it counts toward, -1 none */
    u32  png_off, png_size;
} TrophyInfo;

static struct {
    int        loaded;
    u8*        buf;          /* the whole TRP */
    u32        size;
    u32        count;
    char       title[SCE_NP_TROPHY_GAME_TITLE_MAX_SIZE];
    char       desc[SCE_NP_TROPHY_GAME_DESC_MAX_SIZE];
    u32        icon_off, icon_size;
    TrophyInfo t[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
} s_set;

static u32 trp_be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u64 trp_be64(const u8* p) { return (u64)trp_be32(p) << 32 | trp_be32(p + 4); }

/* Finds a file in the TRP; 0 = not there. */
static int trp_find(const char* name, u32* off, u32* size)
{
    if (!s_set.buf || s_set.size < 0x40 || trp_be32(s_set.buf) != 0xDCA24D00u) return 0;
    const u32 n = trp_be32(s_set.buf + 16), esz = trp_be32(s_set.buf + 20);
    for (u32 i = 0; i < n && 0x40 + (u64)(i + 1) * esz <= s_set.size; i++) {
        const u8* e = s_set.buf + 0x40 + (size_t)i * esz;
        if (strncmp((const char*)e, name, 32)) continue;
        const u64 o = trp_be64(e + 32), z = trp_be64(e + 40);
        if (o + z > s_set.size) return 0;
        *off = (u32)o; *size = (u32)z;
        return 1;
    }
    return 0;
}

/* Copies the text of <tag>...</tag> found in [p, end) to out, with the XML
 * entities undone. Returns the position after the end tag, or NULL. */
static const char* trp_tag(const char* p, const char* end, const char* tag, char* out, size_t cap)
{
    char open[40], close[40];
    snprintf(open, sizeof open, "<%s>", tag); snprintf(close, sizeof close, "</%s>", tag);
    const size_t ol = strlen(open);
    for (; p + ol <= end; p++) if (!memcmp(p, open, ol)) break;
    if (p + ol > end) return NULL;
    p += ol;
    const char* q = p; const size_t cl = strlen(close);
    for (; q + cl <= end; q++) if (!memcmp(q, close, cl)) break;
    if (q + cl > end) return NULL;
    size_t n = 0;
    while (p < q && n + 1 < cap) {
        static const struct { const char* e; char c; } ents[] = { {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''} };
        int hit = 0;
        if (*p == '&') for (size_t k = 0; k < sizeof ents / sizeof ents[0]; k++) {
            const size_t el = strlen(ents[k].e);
            if (p + el <= q && !memcmp(p, ents[k].e, el)) { out[n++] = ents[k].c; p += el; hit = 1; break; }
        }
        if (!hit) out[n++] = *p++;
    }
    out[n] = '\0';
    return q + cl;
}

/* The value of attr="..." inside the tag at [p, tag end). */
static int trp_attr(const char* p, const char* end, const char* attr, char* out, size_t cap)
{
    const char* gt = memchr(p, '>', (size_t)(end - p));
    if (!gt) return 0;
    char k[24]; snprintf(k, sizeof k, " %s=\"", attr);
    const size_t kl = strlen(k);
    for (const char* a = p; a + kl <= gt; a++) {
        if (memcmp(a, k, kl)) continue;
        a += kl;
        const char* b = memchr(a, '"', (size_t)(gt - a));
        if (!b) return 0;
        size_t n = (size_t)(b - a); if (n >= cap) n = cap - 1;
        memcpy(out, a, n); out[n] = '\0';
        return 1;
    }
    return 0;
}

static void trophy_set_load(const SceNpCommunicationId* commId)
{
    if (s_set.loaded) return;
    s_set.loaded = 1;
    char ps3[128], host[600], copy[600];
    snprintf(ps3, sizeof ps3, "/dev_bdvd/PS3_GAME/TROPDIR/%.9s_%02u/TROPHY.TRP", commId->data, (unsigned)commId->num);
    trophy_ensure_dir();
    snprintf(copy, sizeof copy, "%s/%.9s.trp", s_storage_path, commId->data);
    FILE* f = NULL;
    if (cellfs_translate_path(ps3, host, sizeof host) == 0) f = fopen(host, "rb");
    const int from_disc = f != NULL;
    if (!f) f = fopen(copy, "rb");
    if (!f) { printf("[sceNpTrophy] no trophy set at %s: names are placeholders\n", ps3); return; }
    fseek(f, 0, SEEK_END); const long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0x40 || sz > 64L * 1024 * 1024) { fclose(f); return; }
    s_set.buf = (u8*)malloc((size_t)sz);
    if (!s_set.buf) { fclose(f); return; }
    s_set.size = (u32)fread(s_set.buf, 1, (size_t)sz, f);
    fclose(f);
    if (from_disc) {
        FILE* o = fopen(copy, "rb");
        long osz = -1;
        if (o) { fseek(o, 0, SEEK_END); osz = ftell(o); fclose(o); }
        if (osz != (long)s_set.size && (o = fopen(copy, "wb")) != NULL) { fwrite(s_set.buf, 1, s_set.size, o); fclose(o); }
    }
    /* Text: the system language's TROP_<lang>.SFM, else TROP.SFM. */
    u32 off = 0, size = 0;
    char lang[20]; snprintf(lang, sizeof lang, "TROP_%02d.SFM", (int)cellSysutil_host_language());
    if (!trp_find(lang, &off, &size) && !trp_find("TROP.SFM", &off, &size)) {
        printf("[sceNpTrophy] TROPHY.TRP has no TROP.SFM\n");
        return;
    }
    const char* p = (const char*)s_set.buf + off;
    const char* end = p + size;
    trp_tag(p, end, "title-name", s_set.title, sizeof s_set.title);
    trp_tag(p, end, "title-detail", s_set.desc, sizeof s_set.desc);
    static const char kT[] = "<trophy ";
    for (const char* q = p; q + sizeof kT - 1 <= end; ) {
        if (memcmp(q, kT, sizeof kT - 1)) { q++; continue; }
        char v[16];
        int id = trp_attr(q, end, "id", v, sizeof v) ? atoi(v) : -1;
        if (id < 0 || id >= SCE_NP_TROPHY_MAX_NUM_TROPHIES) { q++; continue; }
        TrophyInfo* t = &s_set.t[id];
        t->hidden = trp_attr(q, end, "hidden", v, sizeof v) && !strcmp(v, "yes");
        t->grade = SCE_NP_TROPHY_GRADE_UNKNOWN;
        if (trp_attr(q, end, "ttype", v, sizeof v))
            t->grade = v[0] == 'P' ? SCE_NP_TROPHY_GRADE_PLATINUM : v[0] == 'G' ? SCE_NP_TROPHY_GRADE_GOLD :
                       v[0] == 'S' ? SCE_NP_TROPHY_GRADE_SILVER : v[0] == 'B' ? SCE_NP_TROPHY_GRADE_BRONZE : 0;
        t->pid = trp_attr(q, end, "pid", v, sizeof v) ? atoi(v) : -1;
        const char* z = trp_tag(q, end, "name", t->name, sizeof t->name);
        if (z) trp_tag(z, end, "detail", t->detail, sizeof t->detail);
        char png[16]; snprintf(png, sizeof png, "TROP%03d.PNG", id);
        trp_find(png, &t->png_off, &t->png_size);
        if ((u32)id + 1 > s_set.count) s_set.count = (u32)id + 1;
        q++;
    }
    trp_find("ICON0.PNG", &s_set.icon_off, &s_set.icon_size);
    printf("[sceNpTrophy] trophy set: %u trophies (%s, %s)\n", s_set.count, lang,
           from_disc ? "disc" : "saved copy");
}

/* ---- for the port's own screens (src/): unlock pop-up, trophy list ---- */

/* Called on the guest thread after a trophy is earned (and saved). */
void (*volatile sceNpTrophy_host_unlocked)(int id) = NULL;
/* Set by the port: non-zero while trophies are not to be earned (mods on). The
 * trophy is then not recorded, and sceNpTrophy_host_refused is told; the game gets
 * CELL_OK, and checks again later (it is still locked), so it comes once they are off. */
int  (*volatile sceNpTrophy_host_blocked)(void) = NULL;
void (*volatile sceNpTrophy_host_refused)(int id) = NULL;

int sceNpTrophy_host_count(void) { return (int)s_set.count; }

/* 0 = no such trophy. Pointers stay valid for the run. */
int sceNpTrophy_host_info(int id, const char** name, const char** detail, int* grade,
                          int* hidden, int* unlocked, unsigned long long* when)
{
    if (id < 0 || (u32)id >= s_set.count) return 0;
    const TrophyInfo* t = &s_set.t[id];
    if (name) *name = t->name;
    if (detail) *detail = t->detail;
    if (grade) *grade = t->grade;
    if (hidden) *hidden = t->hidden;
    int u = 0; u64 w = 0;
    for (int c = 1; c <= SCE_NP_TROPHY_MAX_CONTEXTS; c++)
        if (s_contexts[c].in_use && s_contexts[c].registered) { u = s_contexts[c].unlocked[id]; w = s_contexts[c].unlock_time[id]; break; }
    if (unlocked) *unlocked = u;
    if (when) *when = w;
    return 1;
}

/* The trophy's PNG icon (id -1: the game's), or NULL. */
/* The folder the trophies are kept in (gamedata/trophies, or PS3_GAMEDATA_ROOT's). */
const char* sceNpTrophy_host_storage(void) { return s_storage_path; }

const unsigned char* sceNpTrophy_host_icon(int id, unsigned* size)
{
    u32 off, sz;
    if (id < 0) { off = s_set.icon_off; sz = s_set.icon_size; }
    else if ((u32)id < s_set.count) { off = s_set.t[id].png_off; sz = s_set.t[id].png_size; }
    else return NULL;
    if (!s_set.buf || !sz) return NULL;
    if (size) *size = sz;
    return s_set.buf + off;
}

void sceNpTrophySetStoragePath(const char* path)
{
    path = GUEST_PTR(path, const char*);
    if (path) {
        strncpy(s_storage_path, path, sizeof(s_storage_path) - 1);
        s_storage_path[sizeof(s_storage_path) - 1] = '\0';
        s_storage_path_set = 1;
    }
}

s32 sceNpTrophyInit(void* poolPtr, u32 poolSize, u32 containerId, u64 options)
{
    (void)poolPtr; (void)poolSize; (void)containerId; (void)options;

    printf("[sceNpTrophy] Init()\n");

    if (s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED;

    memset(s_contexts, 0, sizeof(s_contexts));
    memset(s_handles, 0, sizeof(s_handles));
    s_trophy_initialized = 1;
    return CELL_OK;
}

s32 sceNpTrophyTerm(void)
{
    printf("[sceNpTrophy] Term()\n");

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    /* Save all registered contexts */
    for (int i = 1; i <= SCE_NP_TROPHY_MAX_CONTEXTS; i++) {
        if (s_contexts[i].in_use && s_contexts[i].registered)
            trophy_save(&s_contexts[i]);
    }

    memset(s_contexts, 0, sizeof(s_contexts));
    memset(s_handles, 0, sizeof(s_handles));
    s_trophy_initialized = 0;
    return CELL_OK;
}

s32 sceNpTrophyCreateContext(SceNpTrophyContext* context,
                             const SceNpCommunicationId* commId,
                             const SceNpCommunicationSignature* commSign,
                             u64 options)
{
    (void)commSign; (void)options;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (!context || !commId)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    const SceNpCommunicationId* commId_h = GUEST_PTR(commId, const SceNpCommunicationId*);

    for (s32 i = 1; i <= SCE_NP_TROPHY_MAX_CONTEXTS; i++) {
        if (!s_contexts[i].in_use) {
            memset(&s_contexts[i], 0, sizeof(TrophyContext));
            s_contexts[i].in_use = 1;
            s_contexts[i].commId = *commId_h;
            s_contexts[i].total_trophies = SCE_NP_TROPHY_MAX_NUM_TROPHIES;
            vm_write32(GUEST_EA(context), (u32)i);
            printf("[sceNpTrophy] CreateContext(commId=\"%s\") -> ctx=%d\n",
                   commId_h->data, i);
            return CELL_OK;
        }
    }

    return SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY;
}

s32 sceNpTrophyDestroyContext(SceNpTrophyContext context)
{
    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (s_contexts[context].registered)
        trophy_save(&s_contexts[context]);

    s_contexts[context].in_use = 0;
    printf("[sceNpTrophy] DestroyContext(ctx=%d)\n", context);
    return CELL_OK;
}

s32 sceNpTrophyCreateHandle(SceNpTrophyHandle* handle)
{
    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (!handle)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    for (s32 i = 1; i <= SCE_NP_TROPHY_MAX_HANDLES; i++) {
        if (!s_handles[i].in_use) {
            s_handles[i].in_use = 1;
            vm_write32(GUEST_EA(handle), (u32)i);
            printf("[sceNpTrophy] CreateHandle() -> handle=%d\n", i);
            return CELL_OK;
        }
    }

    return SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY;
}

s32 sceNpTrophyDestroyHandle(SceNpTrophyHandle handle)
{
    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (handle <= 0 || handle > SCE_NP_TROPHY_MAX_HANDLES ||
        !s_handles[handle].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;

    s_handles[handle].in_use = 0;
    printf("[sceNpTrophy] DestroyHandle(handle=%d)\n", handle);
    return CELL_OK;
}

s32 sceNpTrophyRegisterContext(SceNpTrophyContext context,
                               SceNpTrophyHandle handle,
                               u32 statusCb,
                               u32 arg,
                               u64 options)
{
    (void)options;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (handle <= 0 || handle > SCE_NP_TROPHY_MAX_HANDLES ||
        !s_handles[handle].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;

    if (s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_ALREADY_REG;

    if (!statusCb) return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!g_ps3_guest_caller) return SCE_NP_TROPHY_ERROR_UNKNOWN;

    /* The trophy set from the disc, then the saved unlocks */
    trophy_set_load(&s_contexts[context].commId);
    if (s_set.count) s_contexts[context].total_trophies = s_set.count;
    trophy_load(&s_contexts[context]);
    s_contexts[context].registered = 1;

    printf("[sceNpTrophy] RegisterContext(ctx=%d, handle=%d, statusCb=0x%08X, "
           "arg=0x%08X) -> loaded saved data\n", context, handle, statusCb, arg);

    /* Use the runner's OPD bridge, not the optional code/TOC scaffold entry
     * point. Registration status is synchronous; its terminal notification is
     * delivered through sysutil polling, after the HLE storage load completes.
     * Intermediate firmware installation progress is not simulated here. */
    g_ps3_guest_caller(statusCb, (u32)context, SCE_NP_TROPHY_STATUS_INSTALLED,
                       0, 0, arg, 0, 0, 0);
    if (!s_trophy_initialized) return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (!s_contexts[context].in_use) return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;
    if (!s_handles[handle].in_use) return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;
    const u64 completion[8] = {(u32)context, SCE_NP_TROPHY_STATUS_PROCESSING_COMPLETE,
                               0, 0, arg, 0, 0, 0};
    if (cellSysutilQueueGuestCallbackArgs(statusCb, completion) != CELL_OK) {
        s_contexts[context].registered = 0;
        return SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY;
    }

    return CELL_OK;
}

s32 sceNpTrophyGetRequiredDiskSpace(SceNpTrophyContext context,
                                    SceNpTrophyHandle handle,
                                    u64* reqSpace, u64 options)
{
    (void)handle; (void)options;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!reqSpace)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    reqSpace = GUEST_PTR(reqSpace, u64*);

    /* Typical trophy pack size. The guest is big-endian and reads this u64
     * back in BE order, so the value MUST be byte-swapped on write -- otherwise
     * a host-LE 0x100000 is read as 0x0010000000000000 (2^44). LBP feeds this
     * "required disk space" straight into its save-data free-space accounting
     * (sub_379EC0: errB = budget - usedKB - reqSpaceKB); a garbage 2^44 makes
     * errB underflow negative -> cellGame GameData check returns ERROR-B ->
     * boot bails. (Same LE-write class as the cellUserInfo fix.) */
    *reqSpace = ps3_bswap64((u64)(1024 * 1024)); /* 1 MB, big-endian */
    printf("[sceNpTrophy] GetRequiredDiskSpace(ctx=%d) -> 1MB\n", context);
    return CELL_OK;
}

s32 sceNpTrophyGetGameInfo(SceNpTrophyContext context,
                           SceNpTrophyHandle handle,
                           SceNpTrophyGameDetails* details,
                           SceNpTrophyGameData* data)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;
    details = GUEST_PTR(details, SceNpTrophyGameDetails*);
    data = GUEST_PTR(data, SceNpTrophyGameData*);

    /* Counts by grade from the disc's set (guest structs are big-endian). */
    u32 num[5] = {0}, got[5] = {0};
    const TrophyContext* ctx = &s_contexts[context];
    for (u32 i = 0; i < ctx->total_trophies && i < s_set.count; i++) {
        const int g = s_set.t[i].grade >= 1 && s_set.t[i].grade <= 4 ? s_set.t[i].grade : 4;
        num[g]++; num[0]++;
        if (ctx->unlocked[i]) { got[g]++; got[0]++; }
    }
    if (details) {
        memset(details, 0, sizeof(SceNpTrophyGameDetails));
        details->numTrophies = ps3_bswap32(num[0]);
        details->numPlatinum = ps3_bswap32(num[SCE_NP_TROPHY_GRADE_PLATINUM]);
        details->numGold     = ps3_bswap32(num[SCE_NP_TROPHY_GRADE_GOLD]);
        details->numSilver   = ps3_bswap32(num[SCE_NP_TROPHY_GRADE_SILVER]);
        details->numBronze   = ps3_bswap32(num[SCE_NP_TROPHY_GRADE_BRONZE]);
        strncpy(details->title, s_set.title, SCE_NP_TROPHY_GAME_TITLE_MAX_SIZE - 1);
        strncpy(details->description, s_set.desc, SCE_NP_TROPHY_GAME_DESC_MAX_SIZE - 1);
    }

    if (data) {
        memset(data, 0, sizeof(SceNpTrophyGameData));
        data->unlockedTrophies = ps3_bswap32(s_set.count ? got[0] : trophy_count_unlocked(&s_contexts[context]));
        data->unlockedPlatinum = ps3_bswap32(got[SCE_NP_TROPHY_GRADE_PLATINUM]);
        data->unlockedGold     = ps3_bswap32(got[SCE_NP_TROPHY_GRADE_GOLD]);
        data->unlockedSilver   = ps3_bswap32(got[SCE_NP_TROPHY_GRADE_SILVER]);
        data->unlockedBronze   = ps3_bswap32(got[SCE_NP_TROPHY_GRADE_BRONZE]);
    }

    printf("[sceNpTrophy] GetGameInfo(ctx=%d)\n", context);
    return CELL_OK;
}

s32 sceNpTrophyGetTrophyInfo(SceNpTrophyContext context,
                             SceNpTrophyHandle handle,
                             SceNpTrophyId trophyId,
                             SceNpTrophyDetails* details,
                             SceNpTrophyData* data)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (trophyId < 0 || (u32)trophyId >= s_contexts[context].total_trophies)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    details = GUEST_PTR(details, SceNpTrophyDetails*);
    data = GUEST_PTR(data, SceNpTrophyData*);

    if (details) {
        memset(details, 0, sizeof(SceNpTrophyDetails));
        const TrophyInfo* t = (u32)trophyId < s_set.count ? &s_set.t[trophyId] : NULL;
        details->trophyId = ps3_bswap32((u32)trophyId);
        details->trophyGrade = ps3_bswap32(t && t->grade ? (u32)t->grade : SCE_NP_TROPHY_GRADE_BRONZE);
        if (t && t->name[0]) {
            strncpy(details->name, t->name, SCE_NP_TROPHY_NAME_MAX_SIZE - 1);
            strncpy(details->description, t->detail, SCE_NP_TROPHY_DESC_MAX_SIZE - 1);
        } else {
            snprintf(details->name, SCE_NP_TROPHY_NAME_MAX_SIZE, "Trophy %d", trophyId);
            snprintf(details->description, SCE_NP_TROPHY_DESC_MAX_SIZE, "Trophy #%d description", trophyId);
        }
        details->hidden = t ? (u8)t->hidden : 0;
    }

    if (data) {
        memset(data, 0, sizeof(SceNpTrophyData));
        data->trophyId = ps3_bswap32((u32)trophyId);
        data->unlocked = s_contexts[context].unlocked[trophyId];
        data->timestamp = ps3_bswap64(s_contexts[context].unlock_time[trophyId]);
    }

    return CELL_OK;
}

s32 sceNpTrophyUnlockTrophy(SceNpTrophyContext context,
                            SceNpTrophyHandle handle,
                            SceNpTrophyId trophyId,
                            SceNpTrophyId* platinumId)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (trophyId < 0 || (u32)trophyId >= s_contexts[context].total_trophies)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    if (s_contexts[context].unlocked[trophyId])
        return SCE_NP_TROPHY_ERROR_ALREADY_UNLOCKED;

    if ((u32)trophyId < s_set.count && s_set.t[trophyId].grade == SCE_NP_TROPHY_GRADE_PLATINUM)
        return SCE_NP_TROPHY_ERROR_PLATINUM_CANNOT_UNLOCK;

    { int (*blocked)(void) = sceNpTrophy_host_blocked;
      if (blocked && blocked()) {
          static u8 said[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
          if (!said[trophyId]) { said[trophyId] = 1; printf("[sceNpTrophy] trophy #%d not earned: mods are on\n", trophyId); }
          void (*cb)(int) = sceNpTrophy_host_refused;
          if (cb) cb(trophyId);
          if (platinumId) vm_write32((u32)(uintptr_t)platinumId, (u32)SCE_NP_TROPHY_INVALID_TROPHY_ID);
          return CELL_OK;
      } }

    /* Unlock the trophy */
    s_contexts[context].unlocked[trophyId] = 1;
    s_contexts[context].unlock_time[trophyId] = (u64)time(NULL);

    printf("************************************************************\n");
    printf("*  TROPHY UNLOCKED!  Trophy #%d                            \n",
           trophyId);
    printf("*  Context: %d  CommId: %s                                 \n",
           context, s_contexts[context].commId.data);
    printf("************************************************************\n");

    /* Save immediately */
    trophy_save(&s_contexts[context]);

    /* The platinum comes with the last trophy that counts toward it. */
    TrophyContext* ctx = &s_contexts[context];
    s32 plat = SCE_NP_TROPHY_INVALID_TROPHY_ID;
    const int pid = (u32)trophyId < s_set.count ? s_set.t[trophyId].pid : -1;
    if (pid >= 0 && (u32)pid < s_set.count && !ctx->unlocked[pid] &&
        s_set.t[pid].grade == SCE_NP_TROPHY_GRADE_PLATINUM) {
        int all = 1;
        for (u32 i = 0; i < s_set.count && all; i++)
            if ((int)i != pid && s_set.t[i].pid == pid && !ctx->unlocked[i]) all = 0;
        if (all) {
            ctx->unlocked[pid] = 1;
            ctx->unlock_time[pid] = (u64)time(NULL);
            plat = pid;
            printf("[sceNpTrophy] platinum #%d earned\n", pid);
            trophy_save(ctx);
        }
    }
    if (platinumId)
        vm_write32((u32)(uintptr_t)platinumId, (u32)plat);

    { void (*cb)(int) = sceNpTrophy_host_unlocked;
      if (cb) { cb(trophyId); if (plat >= 0) cb(plat); } }

    return CELL_OK;
}

s32 sceNpTrophyGetTrophyUnlockState(SceNpTrophyContext context,
                                    SceNpTrophyHandle handle,
                                    SceNpTrophyFlagArray* flags,
                                    u32* count)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (!flags || !count)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    u32 flags_ea = (u32)(uintptr_t)flags;
    for (u32 o = 0; o < sizeof(SceNpTrophyFlagArray); o += 4)
        vm_write32(flags_ea + o, 0);

    for (u32 i = 0; i < s_contexts[context].total_trophies; i++) {
        if (s_contexts[context].unlocked[i])
            {
            u32 word_ea = flags_ea + (i / 32) * 4;
            vm_write32(word_ea, vm_read32(word_ea) | (1u << (i % 32)));
        }
    }

    vm_write32((u32)(uintptr_t)count, (u32)s_contexts[context].total_trophies);
    return CELL_OK;
}

s32 sceNpTrophyGetGameProgress(SceNpTrophyContext context,
                               SceNpTrophyHandle handle,
                               s32* percentage)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (!percentage)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    u32 total = s_contexts[context].total_trophies;
    u32 unlocked = trophy_count_unlocked(&s_contexts[context]);

    s32 pct = total > 0 ? (s32)((unlocked * 100) / total) : 0;
    vm_write32(GUEST_EA(percentage), (u32)pct);

    printf("[sceNpTrophy] GetGameProgress(ctx=%d) -> %d%%\n",
           context, pct);
    return CELL_OK;
}
