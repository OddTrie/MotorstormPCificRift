/*
 * ps3recomp - the connection to a psnr server. See np_psnr.h.
 */
#include "np_psnr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
static SRWLOCK s_lock = SRWLOCK_INIT;
#  define LOCK()   AcquireSRWLockExclusive(&s_lock)
#  define UNLOCK() ReleaseSRWLockExclusive(&s_lock)
#else
#  include <pthread.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#  define LOCK()   pthread_mutex_lock(&s_lock)
#  define UNLOCK() pthread_mutex_unlock(&s_lock)
#endif

/* The fake username from sceNp.c. */
extern const char* np_fake_username(void);

#define PENDING_MAX 64

static psnr_client* s_client;
static uint32_t     s_user_id;   /* ours, from HELLO: our own member entry needs no punch */
static int          s_tried;
static struct { uint32_t req; np_psnr_reply_fn fn; void* user; } s_pending[PENDING_MAX];
static void (*s_push_fn)(const psnr_msg*);

#ifdef PS3_ENABLE_EOS
/* EOS backend (np_eos.c): same messages, other transport. On when logged in. */
#  include "np_eos.h"
static int s_eos;
static volatile int s_eos_probing;   /* the probe owns EOS replies */
#endif

static void set_env(const char* k, const char* v)
{
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

/* PSN online IDs: 3-16 letters, digits, '-' and '_', starting with a letter.
 * Copies the allowed characters of `in`; 1 if the result is a valid ID. */
static int clean_online_id(const char* in, char out[17])
{
    int n = 0;
    for (; in && *in && n < 16; in++)
        if (isalnum((unsigned char)*in) || *in == '-' || *in == '_')
            out[n++] = *in;
    out[n] = 0;
    return n >= 3 && isalpha((unsigned char)out[0]);
}

static char s_id[17];
static int  s_id_state;     /* 0 unresolved, 1 a name applies, 2 none (offline) */

#if defined(PS3_ENABLE_EOS) && defined(_WIN32)
/* Wait up to ms for the reply to req, polling EOS directly. */
static int eos_probe_wait(uint32_t req, psnr_msg* out, DWORD ms)
{
    ULONGLONG until = GetTickCount64() + ms;
    while (GetTickCount64() < until) {
        psnr_msg m;
        while (np_eos_poll(&m)) {
            if (m.req == req) { *out = m; return 1; }
            printf("[eos] probe: push 0x%02X (%u bytes)\n", m.type, m.len);
            psnr_msg_free(&m);
        }
        Sleep(20);
    }
    return 0;
}

/* PS3_NET_EOS_PROBE=2: create a lobby, find it by search, leave it. */
static void eos_probe_lobby(void)
{
    psnr_msg m;
    /* max 4 | flags 0 | ext "prb1" | no internal data | no member data */
    uint8_t cr[] = { 4, 0, 0, 0, 0, 0, 4, 'p', 'r', 'b', '1', 0, 0, 0, 0 };
    uint32_t req = np_eos_send(PSNR_CREATE_ROOM, cr, sizeof(cr));
    if (!eos_probe_wait(req, &m, 15000)) { printf("[eos] probe: create room timed out\n"); return; }
    if (m.type != PSNR_ROOM_JOINED || m.len < 13) {
        printf("[eos] probe: create room -> 0x%02X\n", m.type);
        psnr_msg_free(&m);
        return;
    }
    uint64_t room = psnr_get64(m.data);
    printf("[eos] probe: created room %llu, me %u, owner %u, max %u\n",
           (unsigned long long)room, psnr_get16(m.data + 8), psnr_get16(m.data + 10), m.data[12]);
    psnr_msg_free(&m);

    uint8_t sr[] = { 0, 0, 0, 10 };
    for (int tries = 0; tries < 5; tries++) {
        Sleep(2000);   /* the search index lags creation */
        req = np_eos_send(PSNR_SEARCH_ROOMS, sr, sizeof(sr));
        if (!eos_probe_wait(req, &m, 15000)) { printf("[eos] probe: search timed out\n"); break; }
        uint16_t total = m.len >= 4 ? psnr_get16(m.data) : 0;
        uint16_t count = m.len >= 4 ? psnr_get16(m.data + 2) : 0;
        int found = 0;
        if (m.type == PSNR_ROOM_LIST) {
            const uint8_t* p = m.data + 4;
            const uint8_t* end = m.data + m.len;
            for (uint16_t k = 0; k < count && end - p >= 32; k++) {
                char owner[17] = {0};
                memcpy(owner, p + 8, 16);
                uint16_t el = psnr_get16(p + 30);
                printf("[eos] probe:   room %llu owner \"%s\" %u/%u ext %u bytes\n",
                       (unsigned long long)psnr_get64(p), owner, p[24], p[25], el);
                if (psnr_get64(p) == room) found = 1;
                p += 32 + el;
            }
        }
        printf("[eos] probe: search -> 0x%02X, total %u, listed %u, own room %s\n",
               m.type, total, count, found ? "found" : "missing");
        psnr_msg_free(&m);
        if (found) break;
    }

    uint8_t lv[8];
    psnr_put64(lv, room);
    req = np_eos_send(PSNR_LEAVE_ROOM, lv, sizeof(lv));
    if (eos_probe_wait(req, &m, 15000)) {
        printf("[eos] probe: leave -> %s\n", m.type == PSNR_OK ? "ok" : "error");
        psnr_msg_free(&m);
    } else printf("[eos] probe: leave timed out\n");
}

static DWORD WINAPI eos_probe(LPVOID arg)
{
    (void)arg;
    int ok = np_psnr_connect("NPWR00214") == 0;
    printf("[eos] probe: %s\n", ok ? "online" : "offline");
    const char* v = getenv("PS3_NET_EOS_PROBE");
    if (ok && v && atoi(v) >= 2) { s_eos_probing = 1; eos_probe_lobby(); s_eos_probing = 0; }
    fflush(stdout);
    return 0;
}
#endif

void np_psnr_setup(const char* username, const char* server)
{
    /* Before anything reads them: the runtime's getenv cache keeps the first
     * answer it sees. */
    if (server && *server) {
        set_env("PS3_NET_ONLINE", "1");
        set_env("PSNR_SERVER", server);
    }
    /* The first valid one of: --username, PS3_NP_ONLINE_ID, and -- online
     * only -- the OS login name. */
    const char* named[2] = { username, getenv("PS3_NP_ONLINE_ID") };
    int found = 0;
    for (int i = 0; i < 2 && !found; i++) {
        if (!named[i] || !*named[i]) continue;
        found = clean_online_id(named[i], s_id);
        if (!found)
            printf("[psnr] \"%s\" is not a valid online ID (3-16 letters, digits, - or _, "
                   "starting with a letter)\n", named[i]);
    }
    if (!found) {
        if (!np_psnr_enabled()) { s_id_state = 2; return; }   /* offline: "PS3Player" */
#ifdef _WIN32
        const char* os = getenv("USERNAME");
#else
        const char* os = getenv("USER");
#endif
        if (!clean_online_id(os, s_id)) strcpy(s_id, "PS3Player");
    }
    s_id_state = 1;
    printf("[psnr] player \"%s\"%s\n", s_id, np_psnr_enabled() ? "" : " (offline)");
#if defined(PS3_ENABLE_EOS) && defined(_WIN32)
    /* PS3_NET_EOS_PROBE=1: log in to EOS at boot, for titles that never make
     * the NP calls that would start it. Off the boot thread: login can take
     * up to 15 s. */
    if (getenv("PS3_NET_EOS_PROBE") && np_eos_configured()) {
        HANDLE t = CreateThread(NULL, 0, eos_probe, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
#endif
}

const char* np_psnr_identity(void)
{
    if (!s_id_state) np_psnr_setup(NULL, NULL);
    return s_id_state == 1 ? s_id : NULL;
}

int np_psnr_enabled(void)
{
#ifdef PS3_ENABLE_EOS
    if (getenv("PS3_NET_ONLINE") && np_eos_configured()) return 1;
#endif
    return getenv("PS3_NET_ONLINE") && getenv("PSNR_SERVER");
}

int np_psnr_dns_default(const char* name, uint8_t ip[4])
{
    (void)name; (void)ip;
    return 0;
}

const char* np_psnr_online_id(void)
{
    const char* id = np_psnr_identity();
    return id ? id : np_fake_username();
}

uint16_t np_psnr_p2p_port(void)
{
    const char* p = getenv("PS3_NET_P2P_PORT");
    return (uint16_t)(p ? atoi(p) : 3658);
}

int np_psnr_connected(void)
{
#ifdef PS3_ENABLE_EOS
    if (s_eos) return 1;
#endif
    return s_client != NULL;
}

int np_psnr_connect(const char* comm_id)
{
    char host[256];
    uint16_t port = 36100;
    uint32_t user_id = 0;
    uint8_t ip[4] = {0};

    if (!np_psnr_enabled()) return -1;
#ifdef PS3_ENABLE_EOS
    /* EOS first when it has credentials; psnr only if that fails and
     * PSNR_SERVER is set. */
    if (s_eos) return 0;
    if (np_eos_configured() && np_eos_connect(comm_id, np_psnr_online_id()) == 0) {
        s_eos = 1;
        return 0;
    }
    if (!getenv("PSNR_SERVER")) return -1;
#endif
    LOCK();
    if (s_client || s_tried) {
        int r = s_client ? 0 : -1;
        UNLOCK();
        return r;
    }
    /* ponytail: one attempt per process; retry on the next context start if a
     * server that comes up late turns out to matter. */
    s_tried = 1;
    snprintf(host, sizeof(host), "%s", getenv("PSNR_SERVER"));
    char* colon = strrchr(host, ':');
    if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }

    s_client = psnr_connect(host, port, comm_id, np_psnr_online_id(),
                            np_psnr_p2p_port(), &user_id, ip);
    s_user_id = user_id;
    UNLOCK();
    if (s_client)
        printf("[psnr] connected to %s:%u as \"%s\" (%s), user %u, seen from %u.%u.%u.%u, p2p port %u\n",
               host, port, np_psnr_online_id(), comm_id, user_id, ip[0], ip[1], ip[2], ip[3],
               np_psnr_p2p_port());
    else if (psnr_connect_error() == PSNR_E_NAME_TAKEN)
        printf("[psnr] %s:%u: another player there is already \"%s\" -- pick another "
               "with --username. NP stays offline\n", host, port, np_psnr_online_id());
    else
        printf("[psnr] could not reach %s:%u -- NP stays offline\n", host, port);
    return s_client ? 0 : -1;
}

uint32_t np_psnr_request(uint8_t type, const void* body, uint32_t len,
                         np_psnr_reply_fn fn, void* user)
{
    uint32_t req = 0;
    LOCK();
#ifdef PS3_ENABLE_EOS
    if (s_eos) {
        int slot = -1;
        for (int i = 0; i < PENDING_MAX; i++)
            if (!s_pending[i].req) { slot = i; break; }
        if (slot >= 0 && (req = np_eos_send(type, body, len)) != 0) {
            s_pending[slot].req = req;
            s_pending[slot].fn = fn;
            s_pending[slot].user = user;
        }
        UNLOCK();
        return req;
    }
#endif
    if (s_client) {
        int slot = -1;
        for (int i = 0; i < PENDING_MAX; i++)
            if (!s_pending[i].req) { slot = i; break; }
        if (slot >= 0 && (req = psnr_send(s_client, type, body, len)) != 0) {
            s_pending[slot].req = req;
            s_pending[slot].fn = fn;
            s_pending[slot].user = user;
        }
    }
    UNLOCK();
    return req;
}

void np_psnr_on_push(void (*fn)(const psnr_msg*))
{
    s_push_fn = fn;
}

static void (*s_tick_fn)(void);
void np_psnr_on_tick(void (*fn)(void))
{
    s_tick_fn = fn;
}

/* ---- NAT traversal and the relay, on the title's P2P socket ---- */

#define PUNCHES      5      /* per peer */
#define PUNCH_MS     200
#define PROBE_MS     500    /* until psnr answers */
#define REPROBE_MS   20000  /* after: routers forget idle UDP mappings */
#define RELAY_AFTER  3000   /* punched, nothing heard directly: use the relay */
#define MAX_PEERS    8      /* ponytail: a room has at most 4 */
#define STREAM_TIMEOUT_MS 12000

static np_psnr_p2p_send_fn s_p2p_send;
static np_psnr_stream_sink_fn s_stream_sink;
static int      s_probed;
static uint64_t s_next_probe;

/* Everyone Matching2 told us about. relay_stream comes from psnr's ROUTE
 * pushes; relay_udp is ours to decide: punched, never heard from directly. */
static struct peer {
    uint32_t user;
    uint8_t  ip[4];
    uint16_t port;
    int      punches_left;
    uint64_t next_punch, punched_at, heard_at;
    int      relay_stream, relay_udp;
} s_peers[MAX_PEERS];

static uint64_t nat_now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

/* Callers hold LOCK. */
static struct peer* peer_by_user(uint32_t user)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (s_peers[i].user == user) return &s_peers[i];
    return NULL;
}

static struct peer* peer_at(const uint8_t ip[4], uint16_t port)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (s_peers[i].user && s_peers[i].port == port && !memcmp(s_peers[i].ip, ip, 4))
            return &s_peers[i];
    return NULL;
}

void np_psnr_set_p2p_sender(np_psnr_p2p_send_fn fn)
{
    s_p2p_send = fn;
    s_probed = 0;
    s_next_probe = 0;
}

void np_psnr_set_stream_sink(np_psnr_stream_sink_fn fn)
{
    s_stream_sink = fn;
}

int np_psnr_p2p_filter(void* buf, uint32_t* len, uint8_t from_ip[4], uint16_t* from_port)
{
    uint8_t ip[4];
    uint16_t port;
    uint32_t from;
    const uint8_t* payload;
    size_t plen;
    int drop = 1;

    if (!psnr_is_control(buf, *len)) {
        LOCK();
        struct peer* p = peer_at(from_ip, *from_port);
        if (p) p->heard_at = nat_now_ms();   /* the direct path works */
        UNLOCK();
        return 0;
    }
    if (psnr_relay_unwrap(buf, *len, &from, &payload, &plen)) {
        /* The peer's datagram, through the relay: the title gets it as if
         * it came from the peer's usual address. */
        LOCK();
        struct peer* p = peer_by_user(from);
        if (p) {
            memmove(buf, payload, plen);
            *len = (uint32_t)plen;
            memcpy(from_ip, p->ip, 4);
            *from_port = p->port;
            drop = 0;
        }
        UNLOCK();
        return drop;
    }
    if (psnr_probe_reply(buf, *len, ip, &port)) {
        if (!s_probed) {
            s_probed = 1;
            s_next_probe = nat_now_ms() + REPROBE_MS;
            printf("[psnr] P2P socket seen at %u.%u.%u.%u:%u\n", ip[0], ip[1], ip[2], ip[3], port);
        }
    } else {   /* a punch */
        LOCK();
        struct peer* p = peer_at(from_ip, *from_port);
        if (p) p->heard_at = nat_now_ms();
        UNLOCK();
    }
    return 1;
}

void np_psnr_punch(uint32_t user, const uint8_t ip[4], uint16_t port)
{
    if (user == s_user_id || !port) return;
#ifdef PS3_ENABLE_EOS
    if (np_eos_is_virtual(ip)) return;   /* EOS P2P does its own NAT traversal */
#endif
    LOCK();
    struct peer* p = peer_by_user(user);
    if (!p) p = peer_by_user(0);
    if (p) {
        int known = p->user == user && p->port == port && !memcmp(p->ip, ip, 4);
        if (!known) {
            int relay_stream = p->user == user ? p->relay_stream : 0;
            memset(p, 0, sizeof(*p));
            p->user = user;
            memcpy(p->ip, ip, 4);
            p->port = port;
            p->relay_stream = relay_stream;
        }
        if (!p->punches_left) {
            p->punches_left = PUNCHES;
            p->next_punch = 0;
        }
    }
    UNLOCK();
}

int np_psnr_p2p_route(const void* buf, uint32_t len, const uint8_t ip[4], uint16_t port)
{
    uint8_t stack[1536], *pkt = stack, sip[4];
    uint16_t sport;
    uint32_t to = 0;
#ifdef PS3_ENABLE_EOS
    if (s_eos && np_eos_is_virtual(ip)) { np_eos_p2p_send(buf, len, ip, port); return 1; }
#endif
    LOCK();
    struct peer* p = peer_at(ip, port);
    if (p && p->relay_udp) to = p->user;
    UNLOCK();
    if (!to || !s_client || !s_p2p_send) return 0;
    if (len + 17 > sizeof(stack) && !(pkt = (uint8_t*)malloc(len + 17))) return 0;
    size_t n = psnr_relay_wrap(s_client, to, buf, len, pkt, len + 17);
    psnr_server_addr(s_client, sip, &sport);
    s_p2p_send(pkt, (uint32_t)n, sip, sport);
    if (pkt != stack) free(pkt);
    return 1;
}

int64_t np_psnr_stream_connect(const uint8_t ip[4], uint16_t port)
{
    uint32_t to = 0;
#ifdef PS3_ENABLE_EOS
    if (np_eos_is_virtual(ip)) {
        /* ponytail: no TCP-style streams over EOS P2P yet; datagrams only. */
        printf("[eos] stream to %u.%u.%u.%u:%u: not supported over EOS P2P\n",
               ip[0], ip[1], ip[2], ip[3], port);
        return -1;
    }
#endif
    LOCK();
    struct peer* p = peer_at(ip, port);
    if (p && p->relay_stream) to = p->user;
    UNLOCK();
    if (!to || !s_client) return -2;
    int64_t fd = psnr_stream_connect(s_client, to, port, STREAM_TIMEOUT_MS);
    printf("[psnr] stream to %u.%u.%u.%u:%u through the relay: %s\n",
           ip[0], ip[1], ip[2], ip[3], port, fd >= 0 ? "open" : "failed");
    return fd;
}

/* Pushes np_psnr handles itself: ROUTE and STREAM_OFFER. 1 if it took it. */
static int nat_push(const psnr_msg* m)
{
    if (m->type == PSNR_ROUTE && m->len >= 13) {
        uint32_t user = psnr_get32(m->data + 8);
        int relay = (m->data[12] & PSNR_ROUTE_STREAM_RELAY) != 0;
        LOCK();
        struct peer* p = peer_by_user(user);
        if (!p && (p = peer_by_user(0))) {
            memset(p, 0, sizeof(*p));
            p->user = user;
        }
        if (p) p->relay_stream = relay;
        UNLOCK();
        if (relay) printf("[psnr] streams to user %u go through the relay\n", user);
        return 1;
    }
    if (m->type == PSNR_STREAM_OFFER && m->len >= 10) {
        uint32_t id = psnr_get32(m->data), from = psnr_get32(m->data + 4);
        uint8_t ip[4] = {0};
        uint16_t port = 0;
        LOCK();
        struct peer* p = peer_by_user(from);
        if (p) { memcpy(ip, p->ip, 4); port = p->port; }
        UNLOCK();
        int64_t fd = s_client && s_stream_sink ? psnr_stream_accept(s_client, id, 5000) : -1;
        printf("[psnr] stream from user %u through the relay: %s\n", from, fd >= 0 ? "open" : "failed");
        if (fd >= 0) s_stream_sink(fd, ip, port);
        return 1;
    }
    return 0;
}

/* From np_psnr_pump: probe psnr until it answers (and again now and then),
 * send the punches that are due, and move peers that never answered a punch
 * to the relay. */
static void nat_tick(void)
{
    uint8_t pkt[PSNR_UDP_PROBE_LEN], ip[4];
    uint16_t port;
    uint64_t now = nat_now_ms();
    if (!s_client || !s_p2p_send) return;
    if (now >= s_next_probe) {
        psnr_probe_packet(s_client, pkt);
        psnr_server_addr(s_client, ip, &port);
        s_p2p_send(pkt, PSNR_UDP_PROBE_LEN, ip, port);
        s_next_probe = now + (s_probed ? REPROBE_MS : PROBE_MS);
    }
    LOCK();
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer* p = &s_peers[i];
        if (!p->user) continue;
        if (p->punches_left && now >= p->next_punch) {
            psnr_punch_packet(s_client, pkt);
            s_p2p_send(pkt, PSNR_UDP_PUNCH_LEN, p->ip, p->port);
            if (!p->punched_at) p->punched_at = now;
            p->punches_left--;
            p->next_punch = now + PUNCH_MS;
        }
        if (!p->relay_udp && !p->heard_at && p->punched_at && now - p->punched_at > RELAY_AFTER &&
            psnr_relay_available(s_client)) {
            p->relay_udp = 1;
            printf("[psnr] nothing direct from %u.%u.%u.%u:%u; its datagrams go through the relay\n",
                   p->ip[0], p->ip[1], p->ip[2], p->ip[3], p->port);
        }
    }
    UNLOCK();
}

void np_psnr_pump(void)
{
    psnr_msg m;
    if (s_tick_fn) s_tick_fn();
    nat_tick();
#ifdef PS3_ENABLE_EOS
    while (s_eos && !s_eos_probing && np_eos_poll(&m)) {
        np_psnr_reply_fn fn = NULL;
        void* user = NULL;
        LOCK();
        if (m.req)
            for (int i = 0; i < PENDING_MAX; i++)
                if (s_pending[i].req == m.req) {
                    fn = s_pending[i].fn;
                    user = s_pending[i].user;
                    s_pending[i].req = 0;
                    break;
                }
        UNLOCK();
        if (m.req && fn) fn(user, &m);
        else if (!m.req && s_push_fn) s_push_fn(&m);
        psnr_msg_free(&m);
    }
#endif
    if (!s_client) return;

    for (;;) {
        np_psnr_reply_fn fn = NULL;
        void* user = NULL;
        LOCK();
        if (!s_client) { UNLOCK(); return; }
        int r = psnr_poll(s_client, &m);
        if (r < 0) {
            /* Gone: fail every outstanding request so no title waits forever. */
            printf("[psnr] connection lost\n");
            psnr_close(s_client);
            s_client = NULL;
            psnr_msg dead;
            memset(&dead, 0, sizeof(dead));
            for (int i = 0; i < PENDING_MAX; i++)
                if (s_pending[i].req) {
                    np_psnr_reply_fn f = s_pending[i].fn;
                    void* u = s_pending[i].user;
                    s_pending[i].req = 0;
                    UNLOCK();
                    if (f) f(u, &dead);
                    LOCK();
                }
            UNLOCK();
            return;
        }
        if (r == 0) { UNLOCK(); return; }
        if (m.req) {
            for (int i = 0; i < PENDING_MAX; i++)
                if (s_pending[i].req == m.req) {
                    fn = s_pending[i].fn;
                    user = s_pending[i].user;
                    s_pending[i].req = 0;
                    break;
                }
        }
        UNLOCK();

        /* Handlers run unlocked: they send follow-up requests. */
        if (m.req && fn) fn(user, &m);
        else if (!m.req && !nat_push(&m) && s_push_fn) s_push_fn(&m);
        psnr_msg_free(&m);
    }
}
