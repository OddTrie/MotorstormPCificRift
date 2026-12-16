/* host_env.c -- cached getenv for the whole exe.
 *
 * Why: hundreds of runtime/renderer sites read lever and debug variables with
 * getenv() on hot paths. Under Wine/Proton (Steam Deck) every call scans the
 * whole environment (Steam's ~150 variables) with a locale-aware _strnicmp:
 * a Deck race profile (2026-12-11, pb1) had it at ~2% of the RSX FIFO thread,
 * ~0.8% of the main PPU thread and ~0.8% of the SPU lanes and task threads.
 *
 * host_env_install() (called first thing in main) points the exe's own import
 * of getenv at a cache keyed by the variable's NAME (content, not pointer),
 * and the exe's imports of _putenv / _putenv_s / _wputenv / _wputenv_s at
 * wrappers that bump a generation, so a later getenv sees every change made
 * through the CRT. Returned strings are private copies that are never freed
 * (stable for the life of the process). HOST_ENV_CACHE=0 leaves the imports
 * alone. */
#ifdef _WIN32
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef char* (__cdecl *getenv_fn)(const char*);
typedef int (__cdecl *putenv_fn)(const char*);
typedef errno_t (__cdecl *putenv_s_fn)(const char*, const char*);
typedef int (__cdecl *wputenv_fn)(const wchar_t*);
typedef errno_t (__cdecl *wputenv_s_fn)(const wchar_t*, const wchar_t*);

static getenv_fn s_getenv;
static putenv_fn s_putenv;
static putenv_s_fn s_putenv_s;
static wputenv_fn s_wputenv;
static wputenv_s_fn s_wputenv_s;

enum { HE_N = 2048, HE_NAME = 96 };
typedef struct he_ent { long gen; const char* val; char name[HE_NAME]; } he_ent;
static he_ent* volatile s_tab[HE_N];
static volatile long s_gen = 1;
static SRWLOCK s_lock = SRWLOCK_INIT;

static inline uint32_t he_hash(const char* s, size_t* len)
{
    uint32_t h = 2166136261u; size_t n = 0;
    for (; s[n]; n++) h = (h ^ (uint8_t)s[n]) * 16777619u;
    *len = n;
    return h;
}

static char* __cdecl he_getenv(const char* name)
{
    if (!name) return s_getenv(name);
    size_t len;
    const uint32_t h = he_hash(name, &len);
    if (len >= HE_NAME) return s_getenv(name);
    const long gen = s_gen;
    for (uint32_t i = 0; i < HE_N; i++) {
        he_ent* e = s_tab[(h + i) & (HE_N - 1)];
        if (!e) break;
        if (memcmp(e->name, name, len + 1) == 0) {
            if (e->gen == gen) return (char*)e->val;
            break;
        }
    }
    /* Miss or stale: fetch under the lock and publish a fresh entry. */
    AcquireSRWLockExclusive(&s_lock);
    const long g2 = s_gen;
    const char* v = s_getenv(name);
    char* copy = v ? _strdup(v) : NULL;
    for (uint32_t i = 0; i < HE_N; i++) {
        he_ent* volatile* slot = &s_tab[(h + i) & (HE_N - 1)];
        he_ent* e = *slot;
        if (e && memcmp(e->name, name, len + 1) != 0) continue;
        he_ent* n = (he_ent*)malloc(sizeof *n);
        if (!n) break;
        n->gen = g2; n->val = copy;
        memcpy(n->name, name, len + 1);
        MemoryBarrier();
        *slot = n;   /* the old entry is leaked: readers may still hold it */
        ReleaseSRWLockExclusive(&s_lock);
        return copy;
    }
    ReleaseSRWLockExclusive(&s_lock);
    return copy;     /* table full: an uncached (but stable) copy */
}

static void he_bump(void)
{
    AcquireSRWLockExclusive(&s_lock);
    InterlockedIncrement(&s_gen);
    ReleaseSRWLockExclusive(&s_lock);
}
static int __cdecl he_putenv(const char* s) { int r = s_putenv(s); he_bump(); return r; }
static errno_t __cdecl he_putenv_s(const char* n, const char* v) { errno_t r = s_putenv_s(n, v); he_bump(); return r; }
static int __cdecl he_wputenv(const wchar_t* s) { int r = s_wputenv(s); he_bump(); return r; }
static errno_t __cdecl he_wputenv_s(const wchar_t* n, const wchar_t* v) { errno_t r = s_wputenv_s(n, v); he_bump(); return r; }

static int he_patch(const char* fn, void* hook, void** orig)
{
    uint8_t* base = (uint8_t*)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    int hits = 0;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, fn) != 0) continue;
            DWORD old;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) continue;
            if (!*orig) *orig = (void*)iat->u1.Function;
            iat->u1.Function = (ULONG_PTR)hook;
            VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
            hits++;
        }
    }
    return hits;
}

int host_env_install(void)
{
    const char* off = getenv("HOST_ENV_CACHE");
    if (off && off[0] == '0') return 0;
    /* Wrap the setters first, so no change can slip between the two. */
    he_patch("_putenv", (void*)he_putenv, (void**)&s_putenv);
    he_patch("_putenv_s", (void*)he_putenv_s, (void**)&s_putenv_s);
    he_patch("_wputenv", (void*)he_wputenv, (void**)&s_wputenv);
    he_patch("_wputenv_s", (void*)he_wputenv_s, (void**)&s_wputenv_s);
    if (!s_putenv) s_putenv = (putenv_fn)_putenv;
    if (!s_putenv_s) s_putenv_s = (putenv_s_fn)_putenv_s;
    if (!s_wputenv) s_wputenv = (wputenv_fn)_wputenv;
    if (!s_wputenv_s) s_wputenv_s = (wputenv_s_fn)_wputenv_s;
    s_getenv = (getenv_fn)getenv;
    return he_patch("getenv", (void*)he_getenv, (void**)&s_getenv);
}
#else
int host_env_install(void) { return 0; }
#endif
