/*
 * ps3recomp - buffered host stdout/stderr, flushed on a timer and on the way out
 * (see ps3_stdio.h for why)
 *
 * Win32-shaped on purpose: on Windows this is the real API, elsewhere it is
 * win32_compat.h, whose SetUnhandledExceptionFilter is called from the same
 * SIGSEGV/SIGBUS/SIGILL/SIGFPE dispatcher as the runtime's vectored handlers.
 * A fault one of those handlers resolves (demand commit, the guard pages) never
 * reaches the filter, so the crash flush runs only for a real crash.
 *
 * Atomics are the __atomic builtins, as in win32_compat.h and milestone.c.
 */
#include "ps3_stdio.h"
#include "win32_compat.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#define PS3_STDIO_BUF_BYTES        (64u * 1024u)
#define PS3_STDIO_FLUSH_MS_DEFAULT 50u
#define PS3_STDIO_FLUSH_MS_MAX     10000u
#define PS3_STDIO_CRASH_WAIT_MS    1000u

static char s_out_buf[PS3_STDIO_BUF_BYTES];
static char s_err_buf[PS3_STDIO_BUF_BYTES];

static int      s_init_done;            /* first ps3_stdio_init() call wins */
static int      s_buffered;             /* the flush thread is running */
static int      s_stop;                 /* exit has begun: the thread stops flushing */
static unsigned s_flush_ms = PS3_STDIO_FLUSH_MS_DEFAULT;
static HANDLE   s_wake;                 /* auto-reset: a crash flush wakes the thread early */
static long     s_flush_req;            /* crash flushes asked for */
static long     s_flush_done;           /* value of s_flush_req the last flush covered */

static LPTOP_LEVEL_EXCEPTION_FILTER s_prev_filter;
static void (*s_prev_abort)(int);

/* ---------------------------------------------------------------------------
 * Async file output (Windows). A log write can block for seconds when the disk
 * is slow or Windows throttles cached writes, and it blocks holding the
 * stream's lock, so every thread that prints stops with it. When stdout/stderr
 * go to a file, they go to a 1 MB pipe instead, and one thread copies the pipes
 * to the files. Game threads wait only once a pipe is full.
 * PS3_STDIO_ASYNC=0 writes to the files directly, as before.
 * -------------------------------------------------------------------------*/
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <stdint.h>

#define PS3_STDIO_PIPE_BYTES     (1024u * 1024u)
#define PS3_STDIO_COPY_MS        10u
#define PS3_STDIO_DRAIN_MS       15000u   /* at exit */
#define PS3_STDIO_CRASH_DRAIN_MS 5000u

typedef struct {
    int    fd;       /* 1 or 2 */
    int    saved;    /* fd of the real file */
    HANDLE out;      /* its OS handle */
    HANDLE rd;       /* pipe read end; NULL = this stream is not redirected */
} ps3_async_stream;

static ps3_async_stream s_async[2];
static int    s_async_n;                /* streams redirected */
static int    s_async_busy;             /* the copy thread may hold bytes it has not written */
static int    s_async_quit;
static HANDLE s_async_thread;
static char   s_async_buf[64u * 1024u];

/* Copy what is in one pipe now. Returns 1 if anything was there. */
static int ps3_async_copy(ps3_async_stream* a)
{
    DWORD avail = 0, got = 0;
    if (!a->rd || !PeekNamedPipe(a->rd, NULL, 0, NULL, &avail, NULL) || !avail) return 0;
    if (avail > sizeof s_async_buf) avail = sizeof s_async_buf;
    if (!ReadFile(a->rd, s_async_buf, avail, &got, NULL) || !got) return 0;
    for (DWORD off = 0, w = 0; off < got; off += w)
        if (!WriteFile(a->out, s_async_buf + off, got - off, &w, NULL) || !w) break;  /* disk full: drop */
    return 1;
}

/* The only reader. It polls instead of blocking in ReadFile: on a synchronous
 * handle a blocked read would also block ps3_async_drain's peek. */
static DWORD WINAPI ps3_async_copier(LPVOID arg)
{
    (void)arg;
    for (;;) {
        int quit = __atomic_load_n(&s_async_quit, __ATOMIC_SEQ_CST);
        int any = 0;
        __atomic_store_n(&s_async_busy, 1, __ATOMIC_SEQ_CST);
        for (int i = 0; i < 2; i++) any |= ps3_async_copy(&s_async[i]);
        __atomic_store_n(&s_async_busy, 0, __ATOMIC_SEQ_CST);
        if (any) continue;
        if (quit) return 0;
        Sleep(PS3_STDIO_COPY_MS);
    }
}

/* Wait until everything in the pipes has been written to the files. Both pipes
 * are peeked before busy is read: the copier sets busy before it takes any
 * bytes, so empty pipes and then busy == 0 mean what it took is written. */
static void ps3_async_drain(unsigned ms)
{
    if (!__atomic_load_n(&s_async_n, __ATOMIC_ACQUIRE)) return;
    ULONGLONG end = GetTickCount64() + ms;
    for (;;) {
        DWORD total = 0;
        for (int i = 0; i < 2; i++) {
            DWORD avail = 0;
            if (s_async[i].rd && PeekNamedPipe(s_async[i].rd, NULL, 0, NULL, &avail, NULL)) total += avail;
        }
        if (!total && !__atomic_load_n(&s_async_busy, __ATOMIC_SEQ_CST)) return;
        if (GetTickCount64() >= end) return;
        Sleep(1);
    }
}

static int ps3_async_redirect(ps3_async_stream* a, FILE* f)
{
    int fd = _fileno(f);
    if (fd < 0) return 0;
    HANDLE cur = (HANDLE)_get_osfhandle(fd);
    if (cur == INVALID_HANDLE_VALUE || GetFileType(cur) != FILE_TYPE_DISK) return 0;
    fflush(f);
    int mode = _setmode(fd, _O_BINARY);
    if (mode == -1) return 0;
    _setmode(fd, mode);

    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, NULL, PS3_STDIO_PIPE_BYTES)) return 0;
    int tmp = _open_osfhandle((intptr_t)wr, (mode & _O_TEXT) ? _O_TEXT : 0);
    if (tmp < 0) { CloseHandle(rd); CloseHandle(wr); return 0; }
    if (!(mode & _O_TEXT)) _setmode(tmp, _O_BINARY);
    int saved = _dup(fd);
    if (saved < 0) { _close(tmp); CloseHandle(rd); return 0; }
    a->fd = fd;
    a->saved = saved;
    a->out = (HANDLE)_get_osfhandle(saved);
    if (_dup2(tmp, fd) != 0) { _close(saved); _close(tmp); CloseHandle(rd); return 0; }
    _close(tmp);
    a->rd = rd;
    return 1;
}

static void ps3_async_start(void)
{
    const char* e = getenv("PS3_STDIO_ASYNC");
    if (e && e[0] == '0') return;
    /* The thread first, suspended: no stream is redirected without a reader. */
    HANDLE t = CreateThread(NULL, 0, ps3_async_copier, NULL, CREATE_SUSPENDED, NULL);
    if (!t) return;
    int n = ps3_async_redirect(&s_async[0], stdout);
    n += ps3_async_redirect(&s_async[1], stderr);
    if (!n) __atomic_store_n(&s_async_quit, 1, __ATOMIC_SEQ_CST);
    s_async_thread = t;
    __atomic_store_n(&s_async_n, n, __ATOMIC_RELEASE);
    ResumeThread(t);
}

/* Exit: write out what is queued, then point the streams back at their files
 * so later atexit handlers print directly. */
static void ps3_async_stop(void)
{
    if (!__atomic_load_n(&s_async_n, __ATOMIC_ACQUIRE)) return;
    ps3_async_drain(PS3_STDIO_DRAIN_MS);
    for (int i = 0; i < 2; i++)
        if (s_async[i].rd) _dup2(s_async[i].saved, s_async[i].fd);
    __atomic_store_n(&s_async_quit, 1, __ATOMIC_SEQ_CST);
    WaitForSingleObject(s_async_thread, PS3_STDIO_DRAIN_MS);
}
#else
#define PS3_STDIO_CRASH_DRAIN_MS 0u
static int  s_async_n;
static void ps3_async_start(void) {}
static void ps3_async_drain(unsigned ms) { (void)ms; }
static void ps3_async_stop(void) {}
#endif

static DWORD WINAPI ps3_stdio_flusher(LPVOID arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(s_wake, s_flush_ms);
        if (__atomic_load_n(&s_stop, __ATOMIC_ACQUIRE)) return 0;
        long want = __atomic_load_n(&s_flush_req, __ATOMIC_ACQUIRE);
        fflush(stdout);
        fflush(stderr);
        __atomic_store_n(&s_flush_done, want, __ATOMIC_RELEASE);
    }
}

void ps3_stdio_flush(void)
{
    fflush(stdout);
    fflush(stderr);
}

void ps3_stdio_flush_crash(void)
{
    if (__atomic_load_n(&s_stop, __ATOMIC_ACQUIRE)) return;        /* exit is flushing */
    if (!__atomic_load_n(&s_buffered, __ATOMIC_ACQUIRE)) {         /* nothing held in the FILEs */
        ps3_async_drain(PS3_STDIO_CRASH_DRAIN_MS);
        return;
    }
    long want = __atomic_add_fetch(&s_flush_req, 1, __ATOMIC_ACQ_REL);
    SetEvent(s_wake);
    for (unsigned waited = 0; waited < PS3_STDIO_CRASH_WAIT_MS; waited += 5) {
        if (__atomic_load_n(&s_flush_done, __ATOMIC_ACQUIRE) >= want) break;
        Sleep(5);
    }
    ps3_async_drain(PS3_STDIO_CRASH_DRAIN_MS);
}

static void ps3_stdio_at_exit(void)
{
    __atomic_store_n(&s_stop, 1, __ATOMIC_RELEASE);
    ps3_stdio_flush();
    ps3_async_stop();
}

/* abort(): flush, then whatever was installed before. Returning lets abort()
 * end the process as it would have. */
static void ps3_stdio_on_abort(int sig)
{
    ps3_stdio_flush_crash();
    if (s_prev_abort && s_prev_abort != SIG_DFL && s_prev_abort != SIG_IGN)
        s_prev_abort(sig);
}

/* A crash: flush what the run printed before it, let the previous filter
 * report, then flush its report too (unless it resolved the exception). */
static LONG WINAPI ps3_stdio_on_crash(EXCEPTION_POINTERS* ep)
{
    ps3_stdio_flush_crash();
    LONG r = s_prev_filter ? s_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
    if (r != EXCEPTION_CONTINUE_EXECUTION) ps3_stdio_flush_crash();
    return r;
}

static void ps3_stdio_hook_exits(void)
{
    atexit(ps3_stdio_at_exit);
    void (*prev)(int) = signal(SIGABRT, ps3_stdio_on_abort);
    s_prev_abort = (prev == SIG_ERR) ? NULL : prev;
    s_prev_filter = SetUnhandledExceptionFilter(ps3_stdio_on_crash);
}

static unsigned ps3_stdio_env_ms(const char* name, unsigned def)
{
    const char* s = getenv(name);
    if (!s || !*s) return def;
    char* end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (*end || v < 1 || v > PS3_STDIO_FLUSH_MS_MAX) {
        fprintf(stderr, "[stdio] %s=%s ignored (1..%u), using %u\n",
                name, s, PS3_STDIO_FLUSH_MS_MAX, def);
        return def;
    }
    return (unsigned)v;
}

void ps3_stdio_init(void)
{
    if (__atomic_exchange_n(&s_init_done, 1, __ATOMIC_ACQ_REL)) return;

    ps3_async_start();

    const char* unbuf = getenv("PS3_STDIO_UNBUFFERED");
    if (unbuf && unbuf[0] == '1') {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (s_async_n) {
            ps3_stdio_hook_exits();
            fprintf(stderr, "[stdio] %d stream(s) written to file by a background thread"
                        " (PS3_STDIO_ASYNC=0: direct)\n", s_async_n);
        }
        return;
    }

    s_flush_ms = ps3_stdio_env_ms("PS3_STDIO_FLUSH_MS", PS3_STDIO_FLUSH_MS_DEFAULT);
    s_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!s_wake) {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (s_async_n) ps3_stdio_hook_exits();
        return;
    }

    /* setvbuf on a stream that has been written to: flush first, which is
     * what the C libraries this builds against need to switch modes cleanly
     * (the old _IONBF call here relied on the same). */
    fflush(stdout);
    fflush(stderr);
    setvbuf(stdout, s_out_buf, _IOFBF, sizeof s_out_buf);
    setvbuf(stderr, s_err_buf, _IOFBF, sizeof s_err_buf);

    HANDLE t = CreateThread(NULL, 0, ps3_stdio_flusher, NULL, 0, NULL);
    if (!t) {
        setvbuf(stdout, NULL, _IONBF, 0);
        setvbuf(stderr, NULL, _IONBF, 0);
        fprintf(stderr, "[stdio] flush thread failed to start; stdout/stderr unbuffered\n");
        if (s_async_n) ps3_stdio_hook_exits();
        return;
    }
    CloseHandle(t);
    __atomic_store_n(&s_buffered, 1, __ATOMIC_RELEASE);

    ps3_stdio_hook_exits();

    fprintf(stderr, "[stdio] stdout/stderr buffered (%u KB each), flushed every %u ms"
                    " (PS3_STDIO_UNBUFFERED=1: unbuffered)\n",
            PS3_STDIO_BUF_BYTES / 1024u, s_flush_ms);
    if (s_async_n)
        fprintf(stderr, "[stdio] %d stream(s) written to file by a background thread"
                        " (PS3_STDIO_ASYNC=0: direct)\n", s_async_n);
}
