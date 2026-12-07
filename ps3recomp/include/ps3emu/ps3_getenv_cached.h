/* ps3_getenv_cached: getenv for debug/lever variables read on hot paths
 * (per SPU job, per event). The CRT getenv takes a lock and scans the whole
 * environment on every call; these names are fixed for the run, so the first
 * lookup is copied and later ones are a pointer-compare scan of a small table.
 * Only for variables nothing sets after startup. */
#ifndef PS3_GETENV_CACHED_H
#define PS3_GETENV_CACHED_H
#include <stdlib.h>
#include <string.h>

#define PS3_GETENV_CACHE_N 64
typedef struct { const char* name; const char* val; } ps3_getenv_ent;
extern ps3_getenv_ent g_ps3_getenv_tab[PS3_GETENV_CACHE_N];
extern volatile long g_ps3_getenv_n;
const char* ps3_getenv_cached_slow(const char* name);

static inline const char* ps3_getenv_cached(const char* name)
{
    long n = g_ps3_getenv_n;   /* entries [0,n) are fully published */
    for (long i = 0; i < n; i++)
        if (g_ps3_getenv_tab[i].name == name) return g_ps3_getenv_tab[i].val;
    return ps3_getenv_cached_slow(name);
}
#endif
