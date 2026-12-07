#include "ps3emu/ps3_getenv_cached.h"
#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_lock = SRWLOCK_INIT;
#define LOCK()   AcquireSRWLockExclusive(&s_lock)
#define UNLOCK() ReleaseSRWLockExclusive(&s_lock)
#define PUBLISH(v) InterlockedExchange(&g_ps3_getenv_n, (v))
#else
#include <pthread.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK()   pthread_mutex_lock(&s_lock)
#define UNLOCK() pthread_mutex_unlock(&s_lock)
#define PUBLISH(v) __atomic_store_n(&g_ps3_getenv_n, (v), __ATOMIC_RELEASE)
#endif

ps3_getenv_ent g_ps3_getenv_tab[PS3_GETENV_CACHE_N];
volatile long g_ps3_getenv_n;

const char* ps3_getenv_cached_slow(const char* name)
{
    const char* v = getenv(name);
    char* copy = v ? _strdup(v) : NULL;
    LOCK();
    long n = g_ps3_getenv_n;
    for (long i = 0; i < n; i++)           /* another thread may have added it */
        if (g_ps3_getenv_tab[i].name == name) { UNLOCK(); free(copy); return g_ps3_getenv_tab[i].val; }
    if (n < PS3_GETENV_CACHE_N) {
        g_ps3_getenv_tab[n].name = name;
        g_ps3_getenv_tab[n].val = copy;
        PUBLISH(n + 1);
        UNLOCK();
        return copy;
    }
    UNLOCK();
    return v;                               /* table full: plain getenv */
}
