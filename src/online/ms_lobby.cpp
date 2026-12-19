/* MotorStorm PCific Rift online: the Medius lobby, inside the game.
 *
 * The game talks SCE-RT/Medius to its lobby servers (MUIS, MAS, MLS, MMS,
 * DME) and plain HTTP to SVO. This file serves all of them on a loopback
 * address in a thread of its own (DNS for every host name points there, see
 * ms_lobby_start). Nothing runs on a central server: what other players must
 * see goes through Epic Online Services (np_eos.h, "game lobbies"):
 *
 *   presence       a hub lobby (KIND MSHUB) every online player joins; the
 *                  SVO announcement shows players online and open lobbies
 *   custom games   CreateGame / GameList / JoinGame -> EOS lobby KIND MSG,
 *                  the Medius game fields as lobby attributes
 *   quick/ranked   MatchParty -> join or create an EOS lobby KIND MSQ
 *   the race (DME) every player's own DME is bridged over EOS P2P: the lobby
 *                  owner hands out DME player ids (channel 2), app messages
 *                  go straight to the target players (channel 3)
 *
 * Message layouts are the ones the game sends and accepts (worked out from
 * its traffic and its code); the RT cipher is the game's own (rt_crypto.h).
 * The key and certificate are ours (make_cert). */
#define _CRT_RAND_S
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

#include "rt_crypto.h"
#include "../../ps3recomp/libs/network/np_eos.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")

extern "C" int ms_mods_any_on(void);          /* mod_loader.cpp */
extern "C" void ms_mods_online_refused(void);
extern "C" int ms_drive_test_on(void);       /* drive_test.cpp */

namespace {

using rt::bytes;

/* ---- settings ---- */

enum : int { MUIS = 10071, MAS = 10075, MLS = 10078, MMS = 10079, DME = 50000, SVO = 10060, NAT = 10070 };
const int32_t HOST_TYPE = 4;          /* the host type the game asks for: client-server with aux UDP */
const int32_t ERR_GAME = -977;        /* status: no such game */
const int32_t ERR_DME = -987;         /* status: game server error */
const char* KIND_HUB = "MSHUB";
const char* KIND_GAME = "MSG";
const char* KIND_QUICK = "MSQ";
const uint32_t HUB_MAX = 64;

std::string g_ip = "127.0.0.1";
bool g_trace;

/* The lobby's RSA key (512-bit, e = 17, the size and exponent the game
 * uses), made for this port. It only wraps each connection's session key on
 * loopback, so it is no secret. */
const char* RSA_N = "9394398844686231108720655555303789281071262953617302219259831325855015677570567457034648594503453430545885422413037354847257313390341896396105068815285693";
const char* RSA_D = "4973505270716239998734464705749064913508315681326807057255204819570302417537256292509872388869954109745280915915581603406007375708620030529970272801770289";

rt::RSA g_rsa;
bytes g_cert;
ULONGLONG g_t0;
int64_t g_time_ofs;   /* DME clock: the lobby owner's */

uint32_t local_ms() { return (uint32_t)(GetTickCount64() - g_t0); }
uint32_t now_ms() { return (uint32_t)((int64_t)local_ms() + g_time_ofs); }

/* Times are GetTickCount64 seconds, as in np_eos.c's lines, so two players' logs line up. */
#define LOG(...) do { printf("[lobby %.3f] ", (double)(GetTickCount64() % 10000000) / 1000.0); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
#define TRACE(...) do { if (g_trace) LOG(__VA_ARGS__); } while (0)

/* ---- byte helpers ---- */

struct W {
    bytes b;
    W& raw(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); return *this; }
    W& raw(const bytes& o) { return raw(o.data(), o.size()); }
    W& u8(uint32_t v) { b.push_back((uint8_t)v); return *this; }
    W& u16(uint32_t v) { u8(v); return u8(v >> 8); }
    W& u32(uint32_t v) { u16(v); return u16(v >> 16); }
    W& i32(int32_t v) { return u32((uint32_t)v); }
    W& zero(size_t n) { b.insert(b.end(), n, 0); return *this; }
    W& str(const std::string& s, size_t n)   /* fixed field, NUL padded, always terminated */
    {
        size_t l = s.size() < n - 1 ? s.size() : n - 1;
        raw(s.data(), l);
        return zero(n - l);
    }
};

int32_t rd32(const bytes& b, size_t o) { return o + 4 <= b.size() ? (int32_t)rt::ld32(&b[o]) : 0; }
uint16_t rd16(const bytes& b, size_t o) { return o + 2 <= b.size() ? (uint16_t)(b[o] | b[o + 1] << 8) : 0; }
std::string rdstr(const bytes& b, size_t o, size_t n)
{
    std::string s;
    for (size_t i = o; i < o + n && i < b.size() && b[i]; i++) s += (char)b[i];
    return s;
}

std::string hex(const uint8_t* p, size_t n)
{
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}
bytes unhex(const std::string& s)
{
    bytes b;
    auto v = [](char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; };
    for (size_t i = 0; i + 1 < s.size(); i += 2) b.push_back((uint8_t)(v(s[i]) << 4 | v(s[i + 1])));
    return b;
}

uint32_t fnv(const std::string& s)
{
    uint32_t h = 2166136261u;
    for (char c : s) { h ^= (uint8_t)c; h *= 16777619u; }
    return h;
}

/* World and account ids from EOS ids: positive, never 0. */
int32_t world_of(const std::string& lobby) { return (int32_t)((fnv(lobby) & 0x3FFFFFFF) | 0x100); }
int32_t acct_of(const std::string& puid) { return (int32_t)((fnv(puid) & 0x3FFFFFFF) | 0x100); }

np_eos_attr attr(const char* key, const std::string& v)
{
    np_eos_attr a{};
    snprintf(a.key, sizeof(a.key), "%s", key);
    snprintf(a.str, sizeof(a.str), "%s", v.c_str());
    return a;
}

std::string attr_get(const np_eos_globby& g, const char* key, const char* def = "")
{
    for (int i = 0; i < g.nattr; i++) if (!strcmp(g.attr[i].key, key)) return g.attr[i].str;
    return def;
}
int attr_int(const np_eos_globby& g, const char* key, int def = 0)
{
    std::string s = attr_get(g, key);
    return s.empty() ? def : atoi(s.c_str());
}

/* ---- connections ---- */

enum Kind { K_RT, K_HTTP };

struct Conn {
    uint64_t id = 0;
    SOCKET s = INVALID_SOCKET;
    int port = 0;
    Kind kind = K_RT;
    bytes in;
    bool dead = false;
    rt::RCQ rc;          /* session cipher, both ways */
    bool has_rc = false;
    rt::RSA crsa;        /* client's key: only the session key goes this way */
    bool has_crsa = false;
    uint8_t pubkey[64] = {0};
    /* HTTP: an announcement waiting for fresh counts */
    bool announce = false;
    ULONGLONG since = 0;
    std::string mac;
};

std::map<uint64_t, std::unique_ptr<Conn>> g_conns;
uint64_t g_next_conn = 1;
std::vector<std::pair<SOCKET, int>> g_listen;
SOCKET g_udp = INVALID_SOCKET;

Conn* conn(uint64_t id)
{
    auto it = g_conns.find(id);
    return it == g_conns.end() || it->second->dead ? nullptr : it->second.get();
}

void send_raw(Conn* c, const uint8_t* p, size_t n)
{
    while (n && !c->dead) {
        int r = ::send(c->s, (const char*)p, (int)n, 0);
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        if (WSAGetLastError() == WSAEWOULDBLOCK) { Sleep(1); continue; }
        c->dead = true;
    }
}

void send_rt(Conn* c, uint8_t id, const bytes& p, bool plain = false)
{
    bytes f = rt::frame(id, p.data(), p.size(), (!plain && c->has_rc) ? &c->rc : nullptr);
    TRACE("%d -> %02x %s", c->port, id, hex(p.data(), p.size() < 64 ? p.size() : 64).c_str());
    send_raw(c, f.data(), f.size());
}

void app(Conn* c, uint8_t cls, uint8_t id, const bytes& p)
{
    W w;
    w.u8(cls).u8(id).raw(p);
    send_rt(c, 0x0A, w.b);
}

W netaddr(W w, uint32_t type, const std::string& a, int32_t port) { return w.u32(type).str(a, 16).i32(port); }

bytes conninfo(int port, int32_t world, int32_t ctype = 1)
{
    W w;
    w.i32(ctype);
    w = netaddr(w, 1, g_ip, port);
    w = netaddr(w, 0, "", 0);
    w.i32(world).zero(64).str("PCificKey0000001", 17).str("PCificAccess0001", 17).zero(2);
    return w.b;
}

/* ---- players and lobbies ---- */

std::string g_me;            /* product user id */
int32_t g_acct;
std::string g_name = "Player";
uint8_t g_stats[256];

struct Player { std::string name; bytes stats; };
std::map<int32_t, Player> g_players;

std::string g_hub;           /* joined hub lobby */
bool g_hub_busy;
std::string g_cur;           /* joined game lobby (MSG or MSQ) */
std::atomic<int> g_online_rt{0};   /* the game has a lobby connection open */
std::map<int32_t, std::string> g_worlds;   /* world id -> lobby id */

/* The game the host reports (WorldReport), pushed to the lobby when it changes. */
struct Report { int32_t count = -1, status = -1; std::string stats; bool dirty = false; ULONGLONG sent = 0; } g_report;

/* Counts for the announcement. */
int g_online = 0, g_open = 0;
int g_scan_left = 0;
ULONGLONG g_scan_at = 0, g_counts_at = 0;
bool g_active;               /* the game is online (a lobby connection is open) */
ULONGLONG g_idle_since;

bool lobby_info(const std::string& id, np_eos_globby* g, std::vector<std::string>* members)
{
    if (id.empty()) return false;
    static char m[64][NP_EOS_USER_LEN];
    uint32_t n = 0;
    if (!np_eos_gl_info(id.c_str(), g, members ? m : nullptr, 64, &n)) return false;
    if (members) { members->clear(); for (uint32_t i = 0; i < n; i++) members->push_back(m[i]); }
    return true;
}

bool owner_is_me(const std::string& lobby)
{
    np_eos_globby g;
    return lobby_info(lobby, &g, nullptr) && g_me == g.owner;
}

void learn_players(const std::string& lobby)
{
    std::vector<std::string> ms;
    np_eos_globby g;
    if (!lobby_info(lobby, &g, &ms)) return;
    for (auto& u : ms) {
        char name[64] = "", stats[520] = "";
        np_eos_gl_member_attr(lobby.c_str(), u.c_str(), "NAME", name, sizeof(name));
        np_eos_gl_member_attr(lobby.c_str(), u.c_str(), "STATS", stats, sizeof(stats));
        Player& p = g_players[acct_of(u)];
        if (name[0]) p.name = name;
        if (stats[0]) p.stats = unhex(stats);
    }
}

void set_member_attrs(const std::string& lobby)
{
    np_eos_attr a[2] = { attr("NAME", g_name), attr("STATS", hex(g_stats, 256)) };
    np_eos_gl_set(lobby.c_str(), a, 2, 1, nullptr);
}

/* ---- async requests ---- */

enum Req { R_NONE, R_CREATE_GAME, R_LIST, R_JOIN_GAME, R_QM_SEARCH, R_QM_JOIN, R_QM_CREATE, R_QM_CLAIMED,
           R_HUB_SCAN, R_HUB_JOIN, R_HUB_CREATE, R_COUNT_GAMES, R_COUNT_QUICK };

struct Pending {
    Req type = R_NONE;
    uint64_t conn = 0;
    uint8_t cls = 0;
    bytes msgid;
    int32_t world = 0, host = HOST_TYPE;
    /* quick match */
    int32_t sset = 0, mn = 0, mx = 0;
    bytes appdata;
    std::vector<int32_t> accts;
    std::vector<std::string> tried;
    int slot = 0;           /* quick-match lobby ids: <base>s<slot> */
};
std::map<uintptr_t, Pending> g_pending;
uintptr_t g_next_tag = 1;

void* tag_of(Pending p)
{
    uintptr_t t = g_next_tag++;
    g_pending[t] = std::move(p);
    return (void*)t;
}

/* Events from the EOS sink (it runs inside the EOS tick: copy, queue, return). */
struct Ev {
    int type = 0, ok = 0, status = 0;
    uintptr_t tag = 0;
    std::string lobby, user;
    uint8_t channel = 0;
    bytes data;
    std::vector<np_eos_globby> list;
};
std::mutex g_ev_mx;
std::deque<Ev> g_ev;

void sink(const np_eos_gl_event* e)
{
    Ev v;
    v.type = e->type; v.ok = e->ok; v.status = e->status;
    v.tag = (uintptr_t)e->tag;
    v.lobby = e->lobby; v.user = e->user;
    v.channel = e->channel;
    if (e->data && e->len) v.data.assign(e->data, e->data + e->len);
    if (e->list && e->n) v.list.assign(e->list, e->list + e->n);
    std::lock_guard<std::mutex> l(g_ev_mx);
    g_ev.push_back(std::move(v));
}

/* ---- DME bridge ---- */

/* Channel 2. P_TIME_Q {u32 member's own clock} -> P_TIME_A {that u32, u32 the owner's DME clock}. */
enum : uint8_t { P_JOIN = 1, P_READY, P_TABLE, P_LEAVE, P_TIME_Q, P_TIME_A };
enum : uint8_t { D_TCP = 0, D_UDP, D_RAW };                 /* channel 3 */
const uint8_t CH_CTRL = 2, CH_DATA = 3;

struct Peer { uint16_t id; std::string puid; uint8_t pub[64]; bool ready; };

struct Dme {
    uint64_t conn = 0;           /* the game's DME connection */
    std::string lobby;
    int my_id = -1;
    bool want_ready_reply = false;   /* CONNECT_READY_REQUIRE before we had an id */
    bool ready = false;              /* CONNECT_READY_AUX_UDP done */
    /* Members take the owner's DME clock from P_TIME_A, keeping the sample with
     * the shortest round trip (a time inside P_TABLE can sit in EOS's queue
     * until the P2P link is up, seconds old). */
    std::string time_lobby;
    uint32_t time_rtt = UINT32_MAX;
    int time_samples = 0;
    ULONGLONG time_next = 0;
    std::vector<Peer> table;         /* the owner's, as last received (ours if we own the lobby) */
    std::set<uint16_t> notified;     /* peers the game was told about */
    sockaddr_in udp{};
    bool has_udp = false;
    ULONGLONG retry = 0;
} g_dme;

Peer* peer_by_id(uint16_t id) { for (auto& p : g_dme.table) if (p.id == id) return &p; return nullptr; }
Peer* peer_by_puid(const std::string& u) { for (auto& p : g_dme.table) if (p.puid == u) return &p; return nullptr; }

bytes ip16(const std::string& ip) { W w; w.str(ip, 16); return w.b; }

void dme_sync_game();
void qm_owner_answered();

void dme_send_owner(uint8_t type, const bytes& extra)
{
    np_eos_globby g;
    if (!lobby_info(g_dme.lobby, &g, nullptr) || !g.owner[0]) return;
    W w;
    w.u8(type).raw(extra);
    np_eos_gl_send(g.owner, CH_CTRL, w.b.data(), (uint32_t)w.b.size(), 1);
}

/* Owner: send the table to every member and use it here. */
void dme_broadcast()
{
    W w;
    w.u8(P_TABLE).u32(now_ms()).u8((uint32_t)g_dme.table.size());
    for (auto& p : g_dme.table) w.u16(p.id).u8(p.ready).str(p.puid, NP_EOS_USER_LEN).raw(p.pub, 64);
    std::vector<std::string> ms;
    np_eos_globby g;
    if (lobby_info(g_dme.lobby, &g, &ms))
        for (auto& u : ms) if (u != g_me) np_eos_gl_send(u.c_str(), CH_CTRL, w.b.data(), (uint32_t)w.b.size(), 1);
    dme_sync_game();
}

void dme_owner_join(const std::string& puid, const uint8_t* pub)
{
    Peer* p = peer_by_puid(puid);
    if (!p) {
        uint16_t id = puid == g_me ? 0 : 1;   /* 0 is the host's */
        while (peer_by_id(id)) id++;
        g_dme.table.push_back(Peer{id, puid, {0}, false});
        p = &g_dme.table.back();
        LOG("DME: %s is player %u", puid.c_str(), id);
    }
    memcpy(p->pub, pub, 64);
}

void dme_owner_remove(const std::string& puid)
{
    for (size_t i = 0; i < g_dme.table.size(); i++)
        if (g_dme.table[i].puid == puid) { LOG("DME: player %u left", g_dme.table[i].id); g_dme.table.erase(g_dme.table.begin() + (long)i); return; }
}

/* Owner now (created the lobby or was promoted): drop players who left, share the table. */
void dme_take_over()
{
    std::vector<std::string> ms;
    np_eos_globby g;
    if (!lobby_info(g_dme.lobby, &g, &ms)) return;
    for (size_t i = 0; i < g_dme.table.size();) {
        bool in = false;
        for (auto& u : ms) in |= u == g_dme.table[i].puid;
        if (in) i++; else g_dme.table.erase(g_dme.table.begin() + (long)i);
    }
    dme_broadcast();
}

bytes notify_body(const Peer& p, bool with_key)
{
    W w;
    w.u16(p.id).u16(0x10EC).u16(0).raw(ip16(g_ip));
    if (with_key) w.raw(p.pub, 64);
    return w.b;
}

/* Tell the game what changed in the table: its id, and CONNECT_NOTIFY / DISCONNECT_NOTIFY. */
void dme_sync_game()
{
    Conn* c = conn(g_dme.conn);
    Peer* me = peer_by_puid(g_me);
    g_dme.my_id = me ? me->id : -1;
    if (!c) return;
    if (g_dme.want_ready_reply && me) {
        g_dme.want_ready_reply = false;
        W w;
        w.u16(me->id).u32(0x10EC).u16((uint32_t)g_dme.table.size()).raw(ip16(g_ip));
        send_rt(c, 0x07, w.b);
    }
    if (!g_dme.ready) return;
    for (auto& p : g_dme.table)
        if (p.puid != g_me && p.ready && !g_dme.notified.count(p.id)) {
            send_rt(c, 0x08, notify_body(p, true));
            g_dme.notified.insert(p.id);
            LOG("DME: player %u joined the session", p.id);
        }
    for (auto it = g_dme.notified.begin(); it != g_dme.notified.end();) {
        Peer* p = peer_by_id(*it);
        if (p && p->ready && p->puid != g_me) { ++it; continue; }
        Peer gone{*it, "", {0}, false};
        send_rt(c, 0x09, notify_body(gone, false));
        LOG("DME: player %u left the session", *it);
        it = g_dme.notified.erase(it);
    }
}

void dme_reset()
{
    g_dme.conn = 0;
    g_dme.my_id = -1;
    g_dme.want_ready_reply = g_dme.ready = g_dme.has_udp = false;
    g_dme.notified.clear();
}

/* The game connected to its DME (CONNECT_TCP_AUX_UDP). */
void dme_local_join(Conn* c)
{
    if (g_dme.conn && g_dme.conn != c->id) dme_reset();
    g_dme.conn = c->id;
    g_dme.lobby = g_cur;
    if (g_cur.empty()) { LOG("DME: connected without a game lobby"); return; }
    if (owner_is_me(g_cur)) {
        dme_owner_join(g_me, c->pubkey);
        dme_broadcast();
    } else {
        dme_send_owner(P_JOIN, bytes(c->pubkey, c->pubkey + 64));
        g_dme.retry = GetTickCount64() + 1000;
        LOG("DME: asked the owner for a player id");
    }
}

void dme_local_ready()
{
    g_dme.ready = true;
    if (owner_is_me(g_dme.lobby)) {
        if (Peer* p = peer_by_puid(g_me)) p->ready = true;
        dme_broadcast();
    } else {
        dme_send_owner(P_READY, {});
        g_dme.retry = GetTickCount64() + 1000;
        dme_sync_game();
    }
}

void dme_local_leave()
{
    if (!g_dme.lobby.empty()) {
        if (owner_is_me(g_dme.lobby)) { dme_owner_remove(g_me); dme_broadcast(); }
        else dme_send_owner(P_LEAVE, {});
    }
    dme_reset();
}

/* Members: ask again until the owner's table has us (packets can cross an owner change). */
void dme_retry()
{
    if (!g_dme.conn || g_dme.lobby.empty() || GetTickCount64() < g_dme.retry) return;
    g_dme.retry = GetTickCount64() + 1000;
    if (owner_is_me(g_dme.lobby)) return;
    Conn* c = conn(g_dme.conn);
    Peer* me = peer_by_puid(g_me);
    if (!me && c) dme_send_owner(P_JOIN, bytes(c->pubkey, c->pubkey + 64));
    else if (me && g_dme.ready && !me->ready) dme_send_owner(P_READY, {});
}

void dme_ctrl(const std::string& from, const bytes& d)
{
    if (d.empty() || g_dme.lobby.empty()) return;
    bool owner = owner_is_me(g_dme.lobby);
    switch (d[0]) {
    case P_JOIN:
        if (owner && d.size() >= 65) { dme_owner_join(from, &d[1]); dme_broadcast(); }
        break;
    case P_READY:
        if (owner) if (Peer* p = peer_by_puid(from)) { p->ready = true; dme_broadcast(); }
        break;
    case P_LEAVE:
        if (owner) { dme_owner_remove(from); dme_broadcast(); }
        break;
    case P_TABLE: {
        if (owner || d.size() < 6) break;
        np_eos_globby g;
        if (lobby_info(g_dme.lobby, &g, nullptr) && from != g.owner) break;
        uint32_t t = rt::ld32(&d[1]);
        size_t n = d[5], o = 6;
        std::vector<Peer> tab;
        for (size_t k = 0; k < n && o + 3 + NP_EOS_USER_LEN + 64 <= d.size(); k++) {
            Peer p;
            p.id = rd16(d, o);
            p.ready = d[o + 2] != 0;
            p.puid = rdstr(d, o + 3, NP_EOS_USER_LEN);
            memcpy(p.pub, &d[o + 3 + NP_EOS_USER_LEN], 64);
            tab.push_back(p);
            o += 3 + NP_EOS_USER_LEN + 64;
        }
        (void)t;
        if (g_dme.table.empty()) LOG("DME: first table from the owner (%zu players)", tab.size());
        g_dme.table = tab;
        dme_sync_game();
        break;
    }
    case P_TIME_Q:
        if (owner && d.size() >= 5) {
            W w;
            w.u8(P_TIME_A).raw(bytes(d.begin() + 1, d.begin() + 5)).u32(now_ms());
            np_eos_gl_send(from.c_str(), CH_CTRL, w.b.data(), (uint32_t)w.b.size(), 0);
        }
        break;
    case P_TIME_A: {
        if (owner || d.size() < 9) break;
        np_eos_globby g;
        if (lobby_info(g_dme.lobby, &g, nullptr) && from != g.owner) break;
        uint32_t local = local_ms(), sent = rt::ld32(&d[1]), theirs = rt::ld32(&d[5]);
        uint32_t rtt = local - sent;
        g_dme.time_samples++;
        qm_owner_answered();
        if (rtt > 60000 || rtt >= g_dme.time_rtt) break;
        g_dme.time_rtt = rtt;
        int64_t before = g_time_ofs;
        g_time_ofs = (int64_t)theirs + rtt / 2 - (int64_t)local;
        LOG("DME: owner's clock, round trip %u ms, moved %lld ms", rtt, (long long)(g_time_ofs - before));
        break;
    }
    }
}

/* MS_LOBBY_TRACE: an app message's start in hex and any text in it. */
void trace_app(const char* dir, int mid, const uint8_t* b, size_t n, bool raw)
{
    if (!g_trace) return;
    std::string hex, txt, run;
    for (size_t i = 0; i < n && i < 40; i++) { char t[4]; snprintf(t, sizeof t, "%02x", b[i]); hex += t; }
    for (size_t i = 0; i <= n; i++) {
        if (i < n && b[i] >= 0x20 && b[i] < 0x7F) { run += (char)b[i]; continue; }
        if (run.size() >= 3) txt += " \"" + run + "\"";
        run.clear();
    }
    LOG("app %s %02x%s len %zu: %s%s", dir, mid, raw ? " (enc)" : "", n, hex.c_str(), txt.c_str());
}

/* App message from the game: to the other players. */
void dme_out(int mid, const bytes& body, bool udp, const uint8_t* h)
{
    trace_app("out", mid, body.data(), body.size(), h != nullptr);
    if (g_dme.my_id < 0 || body.empty()) return;
    std::vector<const Peer*> to;
    size_t off = 0;
    if (mid == 0x02) {
        for (auto& p : g_dme.table) if (p.puid != g_me) to.push_back(&p);
    } else if (mid == 0x03) {
        if (body.size() < 2) return;
        const Peer* p = peer_by_id(rd16(body, 0));
        if (p && p->puid != g_me) to.push_back(p);
        off = 2;
    } else {
        size_t n = body[0];
        if (body.size() < 1 + n) return;
        for (auto& p : g_dme.table)
            if (p.puid != g_me && p.id < n * 8 && (body[1 + p.id / 8] >> (p.id % 8) & 1)) to.push_back(&p);
        off = 1 + n;
    }
    W w;
    w.u16((uint32_t)g_dme.my_id).u8(h ? D_RAW : udp ? D_UDP : D_TCP);
    if (h) w.raw(h, 4);
    w.raw(body.data() + off, body.size() - off);
    for (auto* p : to) np_eos_gl_send(p->puid.c_str(), CH_DATA, w.b.data(), (uint32_t)w.b.size(), !udp || h);
}

/* App message from another player: to the game, as CLIENT_APP_SINGLE from them. */
void dme_in(const bytes& d)
{
    Conn* c = conn(g_dme.conn);
    if (!c || d.size() < 3) return;
    uint16_t src = rd16(d, 0);
    uint8_t kind = d[2];
    trace_app(src ? "in from 1+" : "in from 0", kind, d.data() + 3, d.size() - 3, kind == D_RAW);
    bytes out;
    if (kind == D_RAW) {
        if (d.size() < 7) return;
        size_t n = d.size() - 7;
        W w;
        w.u8(0x83).u16((uint32_t)n + 2).raw(&d[3], 4).u16(src).raw(d.data() + 7, n);
        out = w.b;
    } else {
        size_t n = d.size() - 3;
        if (c->has_rc && n) {
            bytes enc(n);
            uint8_t h[4];
            c->rc.encrypt(d.data() + 3, n, enc.data(), h);
            W w;
            w.u8(0x83).u16((uint32_t)n + 2).raw(h, 4).u16(src).raw(enc);
            out = w.b;
        } else {
            W w;
            w.u16(src).raw(d.data() + 3, n);
            out = rt::frame(0x03, w.b.data(), w.b.size());
        }
    }
    if (kind == D_UDP && g_dme.has_udp && g_udp != INVALID_SOCKET)
        sendto(g_udp, (const char*)out.data(), (int)out.size(), 0, (const sockaddr*)&g_dme.udp, sizeof(g_dme.udp));
    else
        send_raw(c, out.data(), out.size());
}

/* ---- lobbies ---- */

void leave_game()
{
    if (g_dme.conn) dme_local_leave();
    if (!g_cur.empty()) { np_eos_gl_leave(g_cur.c_str()); LOG("left game lobby"); }
    g_cur.clear();
    g_dme.lobby.clear();
    g_dme.table.clear();
    g_report = Report();
}

/* Members: ask the owner for its clock, every second until 8 answers, then
 * every 10 s. The first ask also opens the P2P link before the game connects. */
void time_tick()
{
    if (g_cur.empty()) return;
    if (g_dme.time_lobby != g_cur) {
        g_dme.time_lobby = g_cur;
        g_dme.time_rtt = UINT32_MAX;
        g_dme.time_samples = 0;
        g_dme.time_next = 0;
    }
    ULONGLONG t = GetTickCount64();
    if (t < g_dme.time_next) return;
    g_dme.time_next = t + (g_dme.time_samples < 8 ? 1000 : 10000);
    np_eos_globby g;
    if (!lobby_info(g_cur, &g, nullptr) || !g.owner[0] || g_me == g.owner) return;
    W w;
    w.u8(P_TIME_Q).u32(local_ms());
    np_eos_gl_send(g.owner, CH_CTRL, w.b.data(), (uint32_t)w.b.size(), 0);
}

void entered_game(const std::string& lobby)
{
    g_cur = lobby;
    g_worlds[world_of(lobby)] = lobby;
    g_dme.lobby = lobby;
    g_dme.table.clear();
    set_member_attrs(lobby);
    learn_players(lobby);
    /* Open the P2P link to the owner now: the game connects to its DME a
     * few seconds later, and by then the link is up. */
    time_tick();
}

void scan_counts()
{
    if (g_scan_left) return;
    g_scan_left = 3;
    g_scan_at = GetTickCount64();
    Pending p;
    p.type = R_HUB_SCAN;
    if (np_eos_gl_search(KIND_HUB, nullptr, 0, 50, tag_of(p))) g_scan_left--;
    p.type = R_COUNT_GAMES;
    if (np_eos_gl_search(KIND_GAME, nullptr, 0, 100, tag_of(p))) g_scan_left--;
    p.type = R_COUNT_QUICK;
    if (np_eos_gl_search(KIND_QUICK, nullptr, 0, 100, tag_of(p))) g_scan_left--;
}

int g_open_games, g_open_quick, g_hub_players;

void scan_done()
{
    if (g_scan_left > 0 && --g_scan_left == 0) {
        g_online = g_hub_players > 0 ? g_hub_players : 1;
        g_open = g_open_games + g_open_quick;
        g_counts_at = GetTickCount64();
        LOG("%d players online, %d open lobbies", g_online, g_open);
    }
}

/* The EOS login runs on its own thread: it can take seconds (or fail, with
 * no network), and the game gives up on a lobby server that does not answer
 * in time, then hangs on "communicating with server". It starts when the
 * lobby starts, so it is normally done long before the player picks Online;
 * after a failure the lobby tries again every few seconds while online. */
std::atomic<bool> g_login_running{false};
ULONGLONG g_login_next;

void eos_login_async()
{
    ULONGLONG now = GetTickCount64();
    if (np_eos_connected() || now < g_login_next || g_login_running.exchange(true)) return;
    g_login_next = now + 5000;
    std::thread([] {
        const char* id = getenv("PS3_NP_ONLINE_ID");
        LOG("logging in to EOS");
        if (np_eos_connect("MSPR", id && *id ? id : "Player") != 0)
            LOG("EOS is not available yet -- no other players can be seen");
        g_login_running = false;
    }).detach();
}

void online_ready()
{
    char me[NP_EOS_USER_LEN];
    if (!np_eos_gl_me(me)) return;
    g_me = me;
    g_acct = acct_of(g_me);
    LOG("online as %s (account %d)", g_me.c_str(), g_acct);
    scan_counts();
}

void go_online()
{
    if (g_active) return;
    g_active = true;
    if (np_eos_connected()) online_ready();
    else eos_login_async();
}

void go_offline()
{
    if (!g_active) return;
    g_active = false;
    leave_game();
    if (!g_hub.empty()) np_eos_gl_leave(g_hub.c_str());
    g_hub.clear();
    LOG("offline");
}

/* Medius game list entry (GameList_ExtraInfo response). */
bytes game_entry(const bytes& msgid, bool ext, const np_eos_globby* g, int32_t world, bool last)
{
    W w;
    w.raw(msgid).zero(3);
    if (!g) {
        w.i32(1).zero(4 + 8 + 12 + 4 * (ext ? 8 : 3) + 12 + 64 + 256).u8(1).zero(3);
        return w.b;
    }
    int count = attr_int(*g, "COUNT", (int)g->members);
    w.i32(0).i32(world).u16((uint32_t)count).u16((uint32_t)attr_int(*g, "MIN", 2)).u16((uint32_t)attr_int(*g, "MAX", (int)g->max)).zero(2);
    w.i32(attr_int(*g, "LEVEL")).i32(attr_int(*g, "SKILL")).i32(attr_int(*g, "RULES"));
    std::string gen = attr_get(*g, "GEN");
    int gv[8] = {0};
    sscanf(gen.c_str(), "%d,%d,%d,%d,%d,%d,%d,%d", &gv[0], &gv[1], &gv[2], &gv[3], &gv[4], &gv[5], &gv[6], &gv[7]);
    for (int k = 0; k < (ext ? 8 : 3); k++) w.i32(gv[k]);
    w.i32(0).i32(attr_int(*g, "STATUS", 1)).i32(attr_int(*g, "HOST", HOST_TYPE));
    w.str(attr_get(*g, "NAME"), 64);
    bytes st = unhex(attr_get(*g, "STATS"));
    st.resize(256);
    w.raw(st).u8(last).zero(3);
    return w.b;
}

/* MatchParty: JoinAssignedGame (status 6), or a failure. */
void reply_match(const Pending& p, const std::string& lobby)
{
    Conn* c = conn(p.conn);
    if (!c) return;
    W w;
    w.raw(p.msgid);
    if (lobby.empty()) {
        w.i32(ERR_DME).i32(0).i32(0);
        app(c, 4, 0x60, w.b);
        return;
    }
    int32_t world = world_of(lobby);
    w.i32(6).i32(0).i32(world).str("", 32).i32(HOST_TYPE);
    w = netaddr(w, 1, g_ip, DME);
    w = netaddr(w, 0, "", 0);
    w.i32((int32_t)p.appdata.size()).raw(p.appdata);
    size_t q = p.accts.size();
    w.i32((int32_t)(8 + 4 + 8 * q + 8)).i32(1);
    w.i32((int32_t)(8 * q + 8)).i32((int32_t)q);
    for (int32_t a : p.accts) w.i32(0).i32(a);
    app(c, 4, 0x60, w.b);
    LOG("quick match: world %d", world);
}

/* Quick-match lobbies have fixed ids, one row per match type: the first
 * free slot. Two players who find nothing at the same moment both try to
 * create slot k; EOS lets one of them, and the other joins it by id. */
const int QM_SLOTS = 16;

std::string qm_base(const Pending& p)
{
    char b[48];
    snprintf(b, sizeof b, "msq%dx%08xs", (int)p.sset, fnv(hex(p.appdata.data(), p.appdata.size())));
    return b;
}

std::string qm_id(const Pending& p) { return qm_base(p) + std::to_string(p.slot); }

void qm_create(Pending p)
{
    p.type = R_QM_CREATE;
    np_eos_attr a[3] = { attr("SSET", std::to_string(p.sset)), attr("APPD", hex(p.appdata.data(), p.appdata.size())), attr("STATUS", "1") };
    uint32_t mx = p.mx > 0 ? (uint32_t)p.mx : 12;
    std::string id = p.slot < QM_SLOTS ? qm_id(p) : std::string();
    if (!id.empty()) LOG("quick match: claiming %s", id.c_str());
    if (np_eos_gl_create(KIND_QUICK, mx, a, 3, id.empty() ? nullptr : id.c_str(), tag_of(p))) reply_match(p, "");
}

/* The next slot: after a lobby that is full, racing or gone. */
void qm_next(Pending p)
{
    p.slot++;
    qm_create(p);
}

void qm_search(Pending p)
{
    p.type = R_QM_SEARCH;
    /* No STATUS filter: the host reports its world active (2) as soon as it is
     * up, while it is still waiting for players. */
    np_eos_attr a[2] = { attr("SSET", std::to_string(p.sset)), attr("APPD", hex(p.appdata.data(), p.appdata.size())) };
    if (np_eos_gl_search(KIND_QUICK, a, 2, 50, tag_of(p))) reply_match(p, "");
}

/* A quick-match lobby we joined: answered only once its owner answers over
 * P2P. A lobby whose owner's game died (crash, killed) lives on in EOS for
 * minutes; with fixed ids it would hold its slot and swallow every player. */
struct QmVerify { bool on = false; Pending p; std::string lobby; ULONGLONG until = 0; bool claimed = false; } g_qv;
const ULONGLONG QM_OWNER_WAIT = 12000;   /* the P2P link has taken up to ~6 s to open */

void qm_retry(Pending p, bool claimed) { if (claimed) qm_next(p); else qm_search(p); }

void qm_verify(Pending p, const std::string& lobby, bool claimed)
{
    np_eos_globby g;
    if (lobby_info(lobby, &g, nullptr) && g_me == g.owner) {
        /* Our own lobby from a game that ended without leaving it. */
        LOG("quick match: %s is left over from our last game", lobby.c_str());
        np_eos_gl_leave(lobby.c_str());
        qm_retry(p, claimed);
        return;
    }
    entered_game(lobby);   /* also asks the owner for its clock */
    g_qv.on = true;
    g_qv.p = std::move(p);
    g_qv.lobby = lobby;
    g_qv.until = GetTickCount64() + QM_OWNER_WAIT;
    g_qv.claimed = claimed;
}

void qm_owner_answered()
{
    if (!g_qv.on || g_qv.lobby != g_dme.lobby) return;
    g_qv.on = false;
    LOG("quick match: joined %s", g_qv.lobby.c_str());
    reply_match(g_qv.p, g_qv.lobby);
}

void qm_verify_tick()
{
    if (!g_qv.on) return;
    /* Ownership passed to us: the owner was gone (its leaving or timing out). */
    bool ours = owner_is_me(g_qv.lobby);
    if (!ours && GetTickCount64() < g_qv.until) return;
    g_qv.on = false;
    LOG("quick match: %s's owner %s", g_qv.lobby.c_str(), ours ? "left before we were in" : "does not answer");
    leave_game();
    if (conn(g_qv.p.conn)) qm_retry(g_qv.p, g_qv.claimed);
}

void on_event(Ev& e)
{
    if (e.type == NP_EOS_GL_PACKET) {
        if (e.channel == CH_CTRL) dme_ctrl(e.user, e.data);
        else if (e.channel == CH_DATA) dme_in(e.data);
        return;
    }
    if (e.type == NP_EOS_GL_MEMBER) {
        if (e.lobby == g_hub && e.status == 5) g_hub.clear();
        if (e.lobby != g_cur) return;
        if (e.status == 5 || (e.status == 3 && e.user == g_me)) {       /* closed, or we were kicked */
            LOG("game lobby closed");
            g_dme.table.clear();
            dme_sync_game();
            g_cur.clear();
            return;
        }
        if (e.status == 0) { learn_players(g_cur); return; }
        if (e.status == 4 && e.user == g_me) { LOG("now the game lobby's owner"); dme_take_over(); return; }
        if (e.status >= 1 && e.status <= 3) {
            if (owner_is_me(g_cur)) { dme_owner_remove(e.user); dme_broadcast(); }
            else if (Peer* p = peer_by_puid(e.user)) { p->ready = false; dme_sync_game(); }
        }
        return;
    }
    if (e.type == NP_EOS_GL_LOBBY) { if (e.lobby == g_cur) learn_players(g_cur); return; }

    auto it = g_pending.find(e.tag);
    if (it == g_pending.end()) return;
    Pending p = std::move(it->second);
    g_pending.erase(it);
    Conn* c = conn(p.conn);

    switch (p.type) {
    case R_CREATE_GAME:
        if (e.type != NP_EOS_GL_CREATED) break;
        if (!e.ok) { LOG("create game failed"); if (c) { W w; w.raw(p.msgid).zero(3).i32(ERR_DME).i32(0); app(c, 1, 0x1E, w.b); } break; }
        entered_game(e.lobby);
        LOG("created game lobby, world %d", world_of(e.lobby));
        if (c) { W w; w.raw(p.msgid).zero(3).i32(0).i32(world_of(e.lobby)); app(c, 1, 0x1E, w.b); }
        break;
    case R_LIST: {
        if (!c) break;
        bool ext = p.cls == 4;
        uint8_t id = ext ? 0x38 : 0xEB;
        std::vector<const np_eos_globby*> games;
        for (auto& g : e.list) {
            int st = attr_int(g, "STATUS", 1);
            if ((st == 1 || st == 2) && g.members > 0) games.push_back(&g);
        }
        LOG("game list: %zu games", games.size());
        if (games.empty()) { app(c, p.cls, id, game_entry(p.msgid, ext, nullptr, 0, true)); break; }
        for (size_t k = 0; k < games.size(); k++) {
            int32_t w = world_of(games[k]->id);
            g_worlds[w] = games[k]->id;
            app(c, p.cls, id, game_entry(p.msgid, ext, games[k], w, k + 1 == games.size()));
        }
        break;
    }
    case R_JOIN_GAME:
        if (e.ok) { entered_game(e.lobby); LOG("joined game, world %d", p.world); }
        else LOG("join game failed");
        if (c) {
            W w;
            w.raw(p.msgid).zero(3).i32(e.ok ? 0 : ERR_GAME).i32(p.host);
            if (e.ok) w.raw(conninfo(DME, p.world, 3));
            app(c, 1, 0x24, w.b);
        }
        break;
    case R_QM_SEARCH: {
        const np_eos_globby* best = nullptr;
        for (auto& g : e.list) {
            bool tried = false;
            for (auto& t : p.tried) tried |= t == g.id;
            int st = attr_int(g, "STATUS", 1);
            if (tried || g.members >= g.max || g.members == 0 || (st != 1 && st != 2)) continue;
            if (!best || g.members > best->members) best = &g;
        }
        if (best) {
            p.tried.push_back(best->id);
            p.type = R_QM_JOIN;
            std::string id = best->id;
            if (!np_eos_gl_join(id.c_str(), tag_of(p))) break;
        }
        {
            /* Nothing to join: claim the first slot no lobby in the list holds
             * (those were full, racing or tried). */
            std::string base = qm_base(p);
            for (bool used = true; used && p.slot < QM_SLOTS;) {
                used = false;
                for (auto& g : e.list) used |= g.id == base + std::to_string(p.slot);
                if (used) p.slot++;
            }
        }
        qm_create(p);
        break;
    }
    case R_QM_JOIN:
        if (e.ok) qm_verify(p, e.lobby, false);
        else qm_search(p);
        break;
    case R_QM_CREATE:
        if (e.ok) { entered_game(e.lobby); reply_match(p, e.lobby); break; }
        if (p.slot >= QM_SLOTS) { reply_match(p, ""); break; }
        /* Someone holds the slot (maybe since a moment ago): join it. */
        p.type = R_QM_CLAIMED;
        {
            std::string id = qm_id(p);
            p.tried.push_back(id);
            if (np_eos_gl_join_id(id.c_str(), tag_of(p))) reply_match(p, "");
        }
        break;
    case R_QM_CLAIMED: {
        if (!e.ok) { qm_next(p); break; }
        np_eos_globby g;
        int st = lobby_info(e.lobby, &g, nullptr) ? attr_int(g, "STATUS", 1) : 1;
        if (st != 1 && st != 2) {
            LOG("quick match: %s is racing", e.lobby.c_str());
            np_eos_gl_leave(e.lobby.c_str());
            qm_next(p);
            break;
        }
        qm_verify(p, e.lobby, true);
        break;
    }
    case R_HUB_SCAN: {
        g_hub_players = 0;
        const np_eos_globby* room = nullptr;
        for (auto& g : e.list) {
            g_hub_players += (int)g.members;
            if (g.members < g.max && (!room || g.members > room->members)) room = &g;
        }
        if (g_active && g_hub.empty() && !g_hub_busy) {
            g_hub_busy = true;
            Pending q;
            if (room) { q.type = R_HUB_JOIN; std::string id = room->id; if (np_eos_gl_join(id.c_str(), tag_of(q))) g_hub_busy = false; else g_hub_players++; }
            else { q.type = R_HUB_CREATE; if (np_eos_gl_create(KIND_HUB, HUB_MAX, nullptr, 0, nullptr, tag_of(q))) g_hub_busy = false; else g_hub_players++; }
        }
        scan_done();
        break;
    }
    case R_HUB_JOIN:
    case R_HUB_CREATE:
        g_hub_busy = false;
        if (e.ok) {
            if (!g_active) np_eos_gl_leave(e.lobby.c_str());
            else { g_hub = e.lobby; LOG("in the online hub"); }
        }
        break;
    case R_COUNT_GAMES:
    case R_COUNT_QUICK: {
        int n = 0;
        for (auto& g : e.list) {
            int st = attr_int(g, "STATUS", 1);
            if ((st == 1 || st == 2) && g.members > 0 && g.members < g.max) n++;
        }
        (p.type == R_COUNT_GAMES ? g_open_games : g_open_quick) = n;
        scan_done();
        break;
    }
    default:
        break;
    }
}

/* ---- Medius ---- */

void medius(Conn* c, const bytes& b)
{
    if (b.size() < 2) return;
    uint8_t cls = b[0], mid = b[1];
    bytes p(b.begin() + 2, b.end());
    bytes msgid(p.begin(), p.begin() + (p.size() >= 21 ? 21 : (long)p.size()));
    msgid.resize(21);
    TRACE("medius %d/%02x len %zu", cls, mid, p.size());
    W w;
    w.raw(msgid);
    auto status = [&](uint8_t rc, uint8_t rid) { W s; s.raw(msgid).zero(3).i32(0); app(c, rc, rid, s.b); };

    switch (cls << 8 | mid) {
    case 0x1C8: {   /* GetUniverseInformation -> SVO URL (4/0x1E) + UniverseVariableInformation (4/0x11) */
        go_online();
        uint32_t f = (uint32_t)rd32(p, 24) | 0x4;
        if (f & 0x200) {
            std::string url = "http://" + g_ip + ":" + std::to_string(SVO) + "/motorstormpr/index";
            bytes t(url.begin(), url.end());
            t.push_back(0);
            W s;
            s.raw(msgid);
            if (t.size() <= 0x7F) s.u8((uint32_t)t.size()); else s.u8(0x80 | (uint32_t)(t.size() >> 8)).u8((uint32_t)t.size() & 0xFF);
            s.raw(t);
            s.zero(21 + 128 - s.b.size());
            app(c, 4, 0x1E, s.b);
        }
        w.i32(0).u32(f);
        if (f & 0x4) w.u32(1);
        if (f & 0x8) w.str("PCific Rift Online", 128);
        if (f & 0x10) w.str(g_ip, 128).i32(MAS);
        if (f & 0x20) w.str("EOS lobby", 256);
        if (f & 0x40) w.i32(1).i32(0).i32(256);
        if (f & 0x80) w.zero(8 + 128);
        if (f & 0x100) w.zero(256);
        w.u8(1);
        app(c, 4, 0x11, w.b);
        break;
    }
    case 0x427:     /* ExtendedSessionBegin -> SessionBeginResponse */
        w.zero(3).i32(0).str("PCificKey0000001", 17).zero(3);
        app(c, 1, 0x04, w.b);
        break;
    case 0x458: {   /* TicketLogin -> TicketLoginResponse, pointing at MLS */
        go_online();
        W ci;
        ci.i32(1);
        ci = netaddr(ci, 1, g_ip, MLS);
        ci = netaddr(ci, 3, g_ip, NAT);
        ci.i32(1).zero(64).str("PCificKey0000001", 17).str("PCificAccess0001", 17).zero(2);
        w.zero(3).i32(0).i32(0).raw(msgid).i32(0).i32(g_acct ? g_acct : 1).i32(1).i32(1).raw(ci.b);
        app(c, 4, 0x59, w.b);
        break;
    }
    case 0x105: status(1, 0x06); break;           /* SessionEnd */
    case 0x18C:                                   /* GetLocations: one */
        w.zero(3).i32(1).str("PCific Online", 64).i32(0).u8(1).zero(3);
        app(c, 1, 0x8D, w.b);
        break;
    case 0x18E: status(1, 0x8F); break;           /* PickLocation */
    case 0x47B: status(1, 0xA4); break;           /* SetLocalizationParams */
    case 0x111:                                   /* AccountUpdateStats */
        if (p.size() >= 38 + 256) {
            memcpy(g_stats, &p[38], 256);
            if (!g_cur.empty()) set_member_attrs(g_cur);
        }
        status(1, 0x12);
        break;
    case 0x131: {   /* PlayerInfo: name, status, 256 stats bytes */
        int32_t acct = rd32(p, 40);
        std::string name = g_name;
        bytes st(g_stats, g_stats + 256);
        if (acct != g_acct) {
            if (!g_players.count(acct)) learn_players(g_cur);
            auto it = g_players.find(acct);
            name = it != g_players.end() && !it->second.name.empty() ? it->second.name : "Player";
            st = it != g_players.end() ? it->second.stats : bytes();
        }
        st.resize(256);
        TRACE("PlayerInfo %d -> %s", acct, name.c_str());
        w.zero(3).i32(0).str(name, 32).i32(0).i32(2).i32(1).raw(st);
        app(c, 1, 0x32, w.b);
        break;
    }
    case 0x46D: {   /* NpIdPost: the player's online name */
        std::string n;
        for (size_t i = 38; i < p.size(); i++) {
            if (p[i] >= 0x20 && p[i] < 0x7F) n += (char)p[i];
            else if (n.size() >= 2) break;
            else n.clear();
        }
        if (n.size() >= 2) g_name = n;
        LOG("player name %s", g_name.c_str());
        status(4, 0x6E);
        break;
    }
    case 0x45D:     /* MatchGetSupersetList: one */
        w.i32(0).u8(1).i32(0).i32(1).i32(0).i32(6).i32(0).i32(0).raw("PCific", 6);
        app(c, 4, 0x5E, w.b);
        break;
    case 0x478: {   /* MatchParty */
        if (c->port != MMS) {       /* MLS: referral to MMS */
            w.i32(8).i32(0).i32(1).raw(conninfo(MMS, 1));
            app(c, 4, 0x60, w.b);
            break;
        }
        Pending q;
        q.conn = c->id;
        q.msgid = msgid;
        q.sset = rd32(p, 38);
        int32_t psize = rd32(p, 42);
        q.mn = rd32(p, 46);
        q.mx = rd32(p, 50);
        int32_t alen = rd32(p, 58);
        for (int32_t k = 0; k < psize && k < 16; k++) q.accts.push_back(rd32(p, 62 + 4 * (size_t)k));
        size_t ao = 62 + 4 * (size_t)(psize > 0 ? psize : 0);
        if (alen > 0 && ao + (size_t)alen <= p.size()) q.appdata.assign(p.begin() + (long)ao, p.begin() + (long)(ao + alen));
        if (q.accts.empty()) q.accts.push_back(g_acct);
        LOG("quick match: superset %d, %d-%d players, app %s", q.sset, q.mn, q.mx, hex(q.appdata.data(), q.appdata.size()).c_str());
        leave_game();
        qm_search(q);
        break;
    }
    case 0x471:     /* JoinLeastPopulatedChannel -> back to MLS */
        w.i32(0).i32(1).raw(conninfo(MLS, 1));
        app(c, 4, 0x72, w.b);
        break;
    case 0x1F3: {   /* JoinGame */
        int32_t world = rd32(p, 40), host = rd32(p, 80);
        auto it = g_worlds.find(world);
        if (it != g_worlds.end() && it->second == g_cur) {
            w.zero(3).i32(0).i32(host).raw(conninfo(DME, world, 3));
            app(c, 1, 0x24, w.b);
            break;
        }
        Pending q;
        q.type = R_JOIN_GAME;
        q.conn = c->id;
        q.msgid = msgid;
        q.world = world;
        q.host = host;
        if (it != g_worlds.end()) {
            leave_game();
            if (!np_eos_gl_join(it->second.c_str(), tag_of(q))) break;
        }
        LOG("join game: world %d unknown", world);
        w.zero(3).i32(ERR_GAME).i32(host);
        app(c, 1, 0x24, w.b);
        break;
    }
    case 0x433: {   /* SetGameListFilter */
        static uint32_t n;
        w.zero(3).i32(0).u32(++n);
        app(c, 4, 0x34, w.b);
        break;
    }
    case 0x431: status(4, 0x32); break;           /* ClearGameListFilter */
    case 0x42F: {   /* CreateGame */
        size_t o = 21 + 17 + 2;
        int32_t mn = rd32(p, o + 4), mx = rd32(p, o + 8), level = rd32(p, o + 12);
        o += 16;
        std::string name = rdstr(p, o, 64);
        o += 64 + 64;
        int32_t skill = rd32(p, o), rules = rd32(p, o + 4);
        o += 8;
        char gen[128];
        snprintf(gen, sizeof(gen), "%d,%d,%d,%d,%d,%d,%d,%d", rd32(p, o), rd32(p, o + 4), rd32(p, o + 8), rd32(p, o + 12),
                 rd32(p, o + 16), rd32(p, o + 20), rd32(p, o + 24), rd32(p, o + 28));
        o += 32;
        int32_t host = rd32(p, o);
        LOG("create game \"%s\" %d-%d players", name.c_str(), mn, mx);
        leave_game();
        np_eos_attr a[10] = { attr("NAME", name), attr("MIN", std::to_string(mn)), attr("MAX", std::to_string(mx)),
                              attr("LEVEL", std::to_string(level)), attr("SKILL", std::to_string(skill)),
                              attr("RULES", std::to_string(rules)), attr("GEN", gen), attr("HOST", std::to_string(host)),
                              attr("STATUS", "1"), attr("COUNT", "0") };
        Pending q;
        q.type = R_CREATE_GAME;
        q.conn = c->id;
        q.msgid = msgid;
        if (np_eos_gl_create(KIND_GAME, mx > 0 ? (uint32_t)mx : 12, a, 10, nullptr, tag_of(q))) {
            w.zero(3).i32(ERR_DME).i32(0);
            app(c, 1, 0x1E, w.b);
        }
        break;
    }
    case 0x430: {   /* WorldReport (host, no reply): world, players, name, stats, min..gen8, status */
        int32_t world = rd32(p, 0), cnt = rd32(p, 4);
        int32_t st = p.size() >= 384 ? rd32(p, 380) : -1;
        auto it = g_worlds.find(world);
        if (it == g_worlds.end() || it->second != g_cur) break;
        std::string stats = p.size() >= 328 ? hex(&p[72], 256) : "";
        if (cnt != g_report.count || (st >= 0 && st != g_report.status) || stats != g_report.stats) {
            g_report.count = cnt;
            if (st >= 0) g_report.status = st;
            g_report.stats = stats;
            g_report.dirty = true;
        }
        break;
    }
    case 0x437:     /* GameList_ExtraInfo */
    case 0x1EA: {
        Pending q;
        q.type = R_LIST;
        q.conn = c->id;
        q.cls = cls;
        q.msgid = msgid;
        if (np_eos_gl_search(KIND_GAME, nullptr, 0, 100, tag_of(q)))
            app(c, cls, cls == 4 ? 0x38 : 0xEB, game_entry(msgid, cls == 4, nullptr, 0, true));
        break;
    }
    case 0x149:     /* UpdateUserState */
    case 0x40A:     /* DnasSignaturePost */
    case 0x101:     /* PlayerReport */
        break;
    default:
        TRACE("medius %d/%02x unhandled (%zu bytes)", cls, mid, p.size());
        break;
    }
}

/* ---- SCE-RT ---- */

bool decrypt(Conn* c, const rt::Msg& m, bytes& out)
{
    out = m.body;
    if (!m.enc || rt::hash_empty(m.h)) return true;
    int ctx = m.h[3] >> 5;
    if (ctx == rt::CTX_RSA) return g_rsa.decrypt(m.body.data(), m.body.size(), m.h, out.data());
    if (!c->has_rc) return false;
    if (c->rc.decrypt(m.body.data(), m.body.size(), m.h, out.data())) return true;
    if ((m.id != 0x03 && m.id != 0x04) || m.body.size() < 2) return false;
    size_t n = m.id == 0x03 ? 2 : 1 + (size_t)m.body[0];   /* routing bytes stay plain */
    if (n >= m.body.size()) return false;
    out = m.body;
    return c->rc.decrypt(m.body.data() + n, m.body.size() - n, m.h, out.data() + n);
}

void handle(Conn* c, uint8_t mid, const bytes& body);

void handle_msg(Conn* c, const rt::Msg& m)
{
    bytes plain;
    bool ok = decrypt(c, m, plain);
    if (!ok && (m.id == 0x02 || m.id == 0x03 || m.id == 0x04) && c->port == DME && c->id == g_dme.conn) {
        dme_out(m.id, m.body, false, m.h);   /* encrypted for the peer: pass through */
        return;
    }
    TRACE("%d <- %02x ok=%d len=%zu", c->port, m.id, ok, plain.size());
    handle(c, m.id, plain);
}

void handle(Conn* c, uint8_t mid, const bytes& body)
{
    W w;
    switch (mid) {
    case 0x24:      /* CLIENT_HELLO -> certificate */
        send_rt(c, 0x25, g_cert, true);
        break;
    case 0x12: {    /* CRYPTKEY_PUBLIC: the client's modulus -> our session key */
        if (body.size() < 64) break;
        memcpy(c->pubkey, body.data(), 64);
        c->crsa.n = rt::Big::from_le(body.data(), 64);
        c->crsa.e = rt::Big();
        c->crsa.e.w[0] = 17;
        c->has_crsa = true;
        uint8_t key[64];
        for (int i = 0; i < 64; i += 4) { unsigned r; rand_s(&r); memcpy(key + i, &r, 4); }
        bytes f = rt::frame(0x13, key, 64, nullptr, &c->crsa);
        send_raw(c, f.data(), f.size());
        memcpy(c->rc.key, key, 64);
        c->rc.ctx = rt::CTX_RC_CLIENT;
        c->has_rc = true;
        break;
    }
    case 0x00:      /* CONNECT_TCP */
    case 0x15:      /* CONNECT_TCP_AUX_UDP (DME) */
        if (mid == 0x15) dme_local_join(c);
        w.u8(0).u16(584);
        send_rt(c, 0x22, w.b);
        break;
    case 0x23:      /* CONNECT_READY_REQUIRE */
        if (c->port == DME) {
            if (g_dme.my_id < 0) { g_dme.want_ready_reply = true; break; }
            w.u16((uint32_t)g_dme.my_id).u32(0x10EC).u16((uint32_t)g_dme.table.size());
        } else {
            w.u16(0).u32(0x10EC).u16(1);
        }
        w.raw(ip16(g_ip));
        send_rt(c, 0x07, w.b);
        break;
    case 0x21:      /* CONNECT_READY_TCP */
        if (c->port == DME) {
            w.u8(4).u32(now_ms());
            send_rt(c, 0x26, w.b);
            W s;
            s.raw(ip16(g_ip)).u16(DME);
            send_rt(c, 0x18, s.b);
        } else {
            w.u16(1);
            send_rt(c, 0x1A, w.b);
            W t;
            t.u32((uint32_t)time(nullptr)).u32(0);
            send_rt(c, 0x1F, t.b);
        }
        break;
    case 0x17:      /* CONNECT_READY_AUX_UDP -> CONNECT_COMPLETE, then the other players */
        w.u16((uint32_t)(g_dme.table.size() ? g_dme.table.size() : 1));
        send_rt(c, 0x1A, w.b);
        if (c->id == g_dme.conn) dme_local_ready();
        break;
    case 0x2D:      /* TIMEBASE_QUERY */
        w.raw(body.data(), body.size() < 4 ? body.size() : 4).zero(body.size() < 4 ? 4 - body.size() : 0).u32(now_ms());
        send_rt(c, 0x2E, w.b);
        break;
    case 0x02: case 0x03: case 0x04:
        if (c->id == g_dme.conn) dme_out(mid, body, false, nullptr);
        break;
    case 0x05:      /* CLIENT_ECHO */
        send_rt(c, 0x1F, body);
        break;
    case 0x0B:
        if (c->port != DME) medius(c, body);
        break;
    case 0x3B: {    /* MULTI_APP_TOSERVER */
        bytes b = body;
        for (auto& m : rt::parse(b)) handle(c, m.id, m.body);
        break;
    }
    default:
        break;
    }
}

/* Aux UDP for the game's DME connection. */
void udp_in()
{
    uint8_t buf[2048];
    sockaddr_in from{};
    int fl = sizeof(from);
    int n = recvfrom(g_udp, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fl);
    if (n <= 0) return;
    Conn* c = conn(g_dme.conn);
    if (!c) return;
    bytes b(buf, buf + n);
    for (auto& m : rt::parse(b)) {
        bytes plain;
        bool ok = decrypt(c, m, plain);
        if (m.id == 0x16) {   /* CONNECT_AUX_UDP -> SERVER_CONNECT_ACCEPT_AUX_UDP */
            if (!ok) continue;
            g_dme.udp = from;
            g_dme.has_udp = true;
            char ip[32];
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
            W w;
            w.u16((uint32_t)(g_dme.my_id < 0 ? 0 : g_dme.my_id)).u32(0x10EC).u16((uint32_t)g_dme.table.size()).raw(ip16(ip)).u16(ntohs(from.sin_port));
            bytes f = rt::frame(0x19, w.b.data(), w.b.size(), m.enc ? &c->rc : nullptr);
            sendto(g_udp, (const char*)f.data(), (int)f.size(), 0, (sockaddr*)&from, sizeof(from));
        } else if (m.id == 0x05) {
            bytes f = rt::frame(0x05, plain.data(), plain.size(), m.enc ? &c->rc : nullptr);
            sendto(g_udp, (const char*)f.data(), (int)f.size(), 0, (sockaddr*)&from, sizeof(from));
        } else if (m.id == 0x02 || m.id == 0x03 || m.id == 0x04) {
            if (ok) dme_out(m.id, plain, true, nullptr);
            else dme_out(m.id, m.body, true, m.h);
        }
    }
}

/* ---- SVO (HTTP) ---- */

std::string md5hex(const std::string& s)
{
    HCRYPTPROV prov = 0;
    HCRYPTHASH h = 0;
    std::string out;
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(prov, CALG_MD5, 0, 0, &h)) {
            BYTE d[16];
            DWORD dl = 16;
            CryptHashData(h, (const BYTE*)s.data(), (DWORD)s.size(), 0);
            if (CryptGetHashParam(h, HP_HASHVAL, d, &dl, 0)) out = hex(d, 16);
            CryptDestroyHash(h);
        }
        CryptReleaseContext(prov, 0);
    }
    return out;
}

/* ---- the lobby's certificate ---- */

bytes der(uint8_t tag, const bytes& body)
{
    bytes o{tag};
    size_t n = body.size();
    if (n < 0x80) o.push_back((uint8_t)n);
    else if (n < 0x100) { o.push_back(0x81); o.push_back((uint8_t)n); }
    else { o.push_back(0x82); o.push_back((uint8_t)(n >> 8)); o.push_back((uint8_t)n); }
    o.insert(o.end(), body.begin(), body.end());
    return o;
}
bytes cat(std::initializer_list<bytes> parts) { bytes o; for (auto& p : parts) o.insert(o.end(), p.begin(), p.end()); return o; }
bytes der_uint(const uint8_t* be, size_t n)   /* big-endian magnitude -> INTEGER */
{
    while (n > 1 && !*be) { be++; n--; }
    bytes v;
    if (*be & 0x80) v.push_back(0);
    v.insert(v.end(), be, be + n);
    return der(0x02, v);
}
bytes der_name(const char* cn)
{
    bytes oid = {0x06, 0x03, 0x55, 0x04, 0x03};                       /* commonName */
    return der(0x30, der(0x31, der(0x30, cat({oid, der(0x13, bytes(cn, cn + strlen(cn)))}))));
}

bool sha1(const bytes& d, uint8_t out[20])
{
    HCRYPTPROV prov = 0;
    HCRYPTHASH h = 0;
    bool ok = false;
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(prov, CALG_SHA1, 0, 0, &h)) {
            DWORD l = 20;
            ok = CryptHashData(h, d.data(), (DWORD)d.size(), 0) && CryptGetHashParam(h, HP_HASHVAL, out, &l, 0);
            CryptDestroyHash(h);
        }
        CryptReleaseContext(prov, 0);
    }
    return ok;
}

/* The certificate the lobby presents (RT hello answer): an X.509 certificate
 * for our key, signed with it (sha1WithRSA). Framed as the game expects:
 * 71 00 00 06, u16 length, the certificate, 4 zero bytes. */
bytes make_cert()
{
    uint8_t nbe[64], nle[64];
    g_rsa.n.to_le(nle, 64);
    for (int i = 0; i < 64; i++) nbe[i] = nle[63 - i];
    const uint8_t e = 17, one = 1, two = 2;
    bytes sha1rsa = der(0x30, cat({{0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x05}, {0x05, 0x00}}));
    bytes rsaenc = der(0x30, cat({{0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01}, {0x05, 0x00}}));
    bytes pub = der(0x30, cat({der_uint(nbe, 64), der_uint(&e, 1)}));
    bytes spki = der(0x30, cat({rsaenc, der(0x03, cat({{0x00}, pub}))}));
    const char* from = "250101000000Z";
    const char* to = "491231235959Z";
    bytes validity = der(0x30, cat({der(0x17, bytes(from, from + 13)), der(0x17, bytes(to, to + 13))}));
    bytes tbs = der(0x30, cat({der(0xA0, der_uint(&two, 1)), der_uint(&one, 1), sha1rsa,
                               der_name("PCific Rift"), validity, der_name("PCific Rift lobby"), spki}));
    /* PKCS#1 v1.5: 00 01 FF.. 00 DigestInfo(SHA-1) */
    uint8_t em[64], h[20] = {0};
    sha1(tbs, h);
    static const uint8_t info[15] = {0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2B, 0x0E, 0x03, 0x02, 0x1A, 0x05, 0x00, 0x04, 0x14};
    memset(em, 0xFF, sizeof(em));
    em[0] = 0; em[1] = 1;
    em[64 - 36] = 0;
    memcpy(em + 64 - 35, info, 15);
    memcpy(em + 64 - 20, h, 20);
    uint8_t le[64], s[64];
    for (int i = 0; i < 64; i++) le[i] = em[63 - i];
    rt::powmod(rt::Big::from_le(le, 64), g_rsa.d, g_rsa.n).to_le(le, 64);
    for (int i = 0; i < 64; i++) s[i] = le[63 - i];
    bytes cert = der(0x30, cat({tbs, sha1rsa, der(0x03, cat({{0x00}, bytes(s, s + 64)}))}));
    W w;
    w.u8(0x71).u8(0).u8(0).u8(0x06).u16((uint32_t)cert.size()).raw(cert).zero(4);
    return w.b;
}

void http_answer(Conn* c, const std::string& body, const std::string& extra = "")
{
    std::string h = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: text/xml;charset=UTF-8\r\n";
    if (c->mac.size() == 32) h += "X-SVOMac: " + md5hex(c->mac + "sp9ck0348sld" + std::string(20, '0')) + "\r\n";
    h += extra;
    h += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    send_raw(c, (const uint8_t*)h.data(), h.size());
    c->dead = true;
}

void http_announce(Conn* c)
{
    char msg[160];
    snprintf(msg, sizeof(msg), "%d player%s online, %d open lobb%s", g_online, g_online == 1 ? "" : "s", g_open, g_open == 1 ? "y" : "ies");
    http_answer(c, std::string("<XML>\r\n    <AnnouncementTxt>\r\n        <msg>") + msg + "</msg>\r\n    </AnnouncementTxt>\r\n</XML>\r\n");
}

void http_in(Conn* c)
{
    std::string s(c->in.begin(), c->in.end());
    size_t end = s.find("\r\n\r\n");
    if (end == std::string::npos) return;
    std::string head = s.substr(0, end);
    auto header = [&](const char* name) {
        std::string low = head;
        for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
        std::string key = std::string("\r\n") + name + ":";
        for (auto& ch : key) ch = (char)tolower((unsigned char)ch);
        size_t at = low.find(key);
        if (at == std::string::npos) return std::string();
        size_t v = at + key.size(), e = head.find("\r\n", v);
        std::string r = head.substr(v, e == std::string::npos ? std::string::npos : e - v);
        while (!r.empty() && r[0] == ' ') r.erase(0, 1);
        return r;
    };
    size_t len = (size_t)atoi(header("Content-Length").c_str());
    if (s.size() < end + 4 + len) return;
    c->in.clear();
    c->mac = header("X-SVOMac");
    size_t sp = head.find(' '), sp2 = head.find(' ', sp + 1);
    std::string url = sp == std::string::npos ? "" : head.substr(sp + 1, sp2 - sp - 1);
    std::string path = url.substr(0, url.find('?'));
    for (const char* pre : {"/motorstormpr/", "/MOTORSTORM2PS3_SVML/", "/MOTORSTORM2PS3_XML/"})
        if (path.rfind(pre, 0) == 0) { path = path.substr(strlen(pre)); break; }
    while (!path.empty() && path[0] == '/') path.erase(0, 1);
    TRACE("svo %s", url.c_str());
    auto ends = [&](const char* t) { size_t l = strlen(t); return path.size() >= l && path.compare(path.size() - l, l, t) == 0; };

    if (path.empty() || path == "index" || path == "index.jsp") {
        static const char* routes[][2] = {
            {"ticketLogin", "https:ticket/login"}, {"finishGameURI", "/game/finish"},
            {"leaderboard/timeattack", "/motorstormpr/leaderboard/timeattack"}, {"leaderboard/speed", "/motorstormpr/leaderboard/speed"},
            {"leaderboard/ranked", "/motorstormpr/leaderboard/ranked"}, {"leaderboard", "/motorstormpr/leaderboard"},
            {"getRegion", "/motorstormpr/getRegion"}, {"getEula", "/motorstormpr/getEula"}, {"acceptEula", "/motorstormpr/acceptEula"},
            {"getAnnouncement", "/motorstormpr/getAnnouncement"}, {"home", "/motorstormpr/home"},
            {"speed-weekend/beaten", "/motorstormpr/speed-weekend/beaten"}, {"speed-weekend/viewed", "/motorstormpr/speed-weekend/viewed"}};
        std::string items;
        for (auto& r : routes) items += std::string("        <DATA dataType=\"URI\" name=\"") + r[0] + "\" value=\"" + r[1] + "\"/>\r\n";
        http_answer(c, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<XML>\r\n    <URL_List>\r\n" + items +
                       "        <BROWSER_INIT name=\"init\"/>\r\n    </URL_List>\r\n</XML>\r\n");
    } else if (ends("ticket/login") || ends("SP_Login.jsp")) {
        std::string ctx = "0";
        size_t q = url.find("userContext=");
        if (q != std::string::npos) ctx = url.substr(q + 12, url.find('&', q) - q - 12);
        http_answer(c, "<XML>\n    <SP_Login>\n        <status>\n            <id>20600</id>\n        </status>\n            <accountID>" +
                       std::to_string(g_acct ? g_acct : 1) + "</accountID>\n        <userContext>" + ctx + "</userContext>\n    </SP_Login>\n</XML>\n",
                    "Set-Cookie: AuthKeyTime=PCific" + std::to_string((long long)time(nullptr)) + "; path=/\r\n");
    } else if (path == "getRegion") {
        http_answer(c, "<XML>\n    <region id=\"1\" mediuslocation=\"us\"/>\n</XML>");
    } else if (path == "getEula") {
        http_answer(c, "<XML>\n    <eula>\n        <text>\n            MotorStorm PCific Rift\n        </text>\n        <accepted>true</accepted>\n    </eula>\n</XML>");
    } else if (path == "getAnnouncement") {
        /* Fresh counts if a scan is on its way (at most 3 s). */
        if (!g_counts_at || GetTickCount64() - g_counts_at > 10000) scan_counts();
        c->announce = true;
        c->since = GetTickCount64();
    } else if (path.rfind("speed-weekend/beaten", 0) == 0) {
        http_answer(c, "<XML>\r\n    <beaten_times>\r\n    </beaten_times>\r\n</XML>\r\n");
    } else {
        http_answer(c, "<XML>\r\n    <status>\r\n        <id>20407</id>\r\n    </status>\r\n</XML>");
    }
}

/* ---- the loop ---- */

SOCKET listen_on(int port, int type)
{
    SOCKET s = socket(AF_INET, type, type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    inet_pton(AF_INET, g_ip.c_str(), &a.sin_addr);
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof(excl));
    if (bind(s, (sockaddr*)&a, sizeof(a)) || (type == SOCK_STREAM && listen(s, 16))) {
        LOG("cannot listen on %s:%d (%d)", g_ip.c_str(), port, WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    return s;
}

void flush_report()
{
    if (!g_report.dirty || g_cur.empty() || GetTickCount64() - g_report.sent < 1500) return;
    if (!owner_is_me(g_cur)) { g_report.dirty = false; return; }
    g_report.dirty = false;
    g_report.sent = GetTickCount64();
    std::vector<np_eos_attr> a = { attr("COUNT", std::to_string(g_report.count)) };
    if (g_report.status >= 0) a.push_back(attr("STATUS", std::to_string(g_report.status)));
    if (!g_report.stats.empty()) a.push_back(attr("STATS", g_report.stats));
    np_eos_gl_set(g_cur.c_str(), a.data(), (int)a.size(), 0, nullptr);
}

void run()
{
    for (int port : {MUIS, MAS, MLS, MMS, DME, SVO}) {
        SOCKET s = listen_on(port, SOCK_STREAM);
        if (s != INVALID_SOCKET) g_listen.push_back({s, port});
    }
    g_udp = listen_on(DME, SOCK_DGRAM);
    LOG("serving the online lobby on %s", g_ip.c_str());
    eos_login_async();
    np_eos_gl_sink(sink);

    for (;;) {
        fd_set rd;
        FD_ZERO(&rd);
        for (auto& l : g_listen) FD_SET(l.first, &rd);
        if (g_udp != INVALID_SOCKET) FD_SET(g_udp, &rd);
        for (auto& kv : g_conns) if (!kv.second->dead && rd.fd_count < FD_SETSIZE) FD_SET(kv.second->s, &rd);
        timeval tv{0, 10000};
        select(0, &rd, nullptr, nullptr, &tv);

        for (auto& l : g_listen) {
            if (!FD_ISSET(l.first, &rd)) continue;
            SOCKET s = accept(l.first, nullptr, nullptr);
            if (s == INVALID_SOCKET) continue;
            if (ms_drive_test_on()) {   /* never online with the drive test */
                closesocket(s);
                static ULONGLONG told_dt;
                if (GetTickCount64() - told_dt > 5000) { told_dt = GetTickCount64(); LOG("refused: the drive test is on"); }
                continue;
            }
            if (ms_mods_any_on()) {   /* online play is mod-free */
                closesocket(s);
                static ULONGLONG told;
                if (GetTickCount64() - told > 5000) { told = GetTickCount64(); LOG("refused: mods are on"); ms_mods_online_refused(); }
                continue;
            }
            u_long nb = 1;
            ioctlsocket(s, FIONBIO, &nb);
            BOOL nd = TRUE;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nd, sizeof(nd));
            auto c = std::make_unique<Conn>();
            c->id = g_next_conn++;
            c->s = s;
            c->port = l.second;
            c->kind = l.second == SVO ? K_HTTP : K_RT;
            TRACE("connect %d", l.second);
            g_conns[c->id] = std::move(c);
        }
        if (g_udp != INVALID_SOCKET && FD_ISSET(g_udp, &rd)) udp_in();

        for (auto& kv : g_conns) {
            Conn* c = kv.second.get();
            if (c->dead || !FD_ISSET(c->s, &rd)) continue;
            char buf[16384];
            int n = recv(c->s, buf, sizeof(buf), 0);
            if (n <= 0) { if (n == 0 || WSAGetLastError() != WSAEWOULDBLOCK) c->dead = true; continue; }
            c->in.insert(c->in.end(), buf, buf + n);
            if (c->kind == K_HTTP) { http_in(c); continue; }
            for (auto& m : rt::parse(c->in)) { handle_msg(c, m); if (c->dead) break; }
        }

        /* EOS: tick, then what it reported. */
        np_eos_gl_tick();
        std::deque<Ev> evs;
        { std::lock_guard<std::mutex> l(g_ev_mx); evs.swap(g_ev); }
        for (auto& e : evs) on_event(e);

        ULONGLONG now = GetTickCount64();
        for (auto& kv : g_conns) {
            Conn* c = kv.second.get();
            if (c->announce && !c->dead && (g_counts_at > c->since || now - c->since > 3000)) http_announce(c);
        }
        dme_retry();
        time_tick();
        qm_verify_tick();
        if (g_active && g_me.empty()) {
            if (np_eos_connected()) online_ready();
            else eos_login_async();
        }
        flush_report();
        if (g_active && g_scan_left && now - g_scan_at > 15000) g_scan_left = 0;   /* lost results */
        if (g_active && now - g_scan_at > 30000) scan_counts();

        /* Close what is done; the game leaving its DME leaves the game lobby. */
        bool any = false;
        for (auto it = g_conns.begin(); it != g_conns.end();) {
            Conn* c = it->second.get();
            if (!c->dead) { any |= c->kind == K_RT; ++it; continue; }
            closesocket(c->s);
            if (c->id == g_dme.conn) { LOG("left the race session"); leave_game(); }
            it = g_conns.erase(it);
        }
        g_online_rt = any;
        if (any) g_idle_since = 0;
        else if (g_active) {
            if (!g_idle_since) g_idle_since = now;
            else if (now - g_idle_since > 10000) { go_offline(); g_idle_since = 0; }
        }
    }
}

} /* namespace */

/* Whether the game is talking to online play now (mods stay off meanwhile). */
extern "C" int ms_online_active(void) { return g_online_rt.load(); }

/* Serve the lobby when EOS is set up: the game's online menu then works with
 * no server anywhere. MS_LOBBY=0 turns it off; MS_LOBBY_IP picks the loopback
 * address (two copies of the game on one PC need two). A PS3_NET_HOSTS set
 * by hand (an external lobby server) wins. */
extern "C" int ms_lobby_start(void)
{
    const char* off = getenv("MS_LOBBY");
    if ((off && !strcmp(off, "0")) || !np_eos_configured()) return 0;
    const char* hosts = getenv("PS3_NET_HOSTS");
    if (hosts && *hosts) return 0;
    const char* ip = getenv("MS_LOBBY_IP");
    if (ip && *ip) g_ip = ip;
    const char* tr = getenv("MS_LOBBY_TRACE");
    g_trace = tr && *tr && strcmp(tr, "0");

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    g_t0 = GetTickCount64();
    g_rsa.n = rt::big_from_dec(RSA_N);
    g_rsa.d = rt::big_from_dec(RSA_D);
    g_rsa.e.w[0] = 17;
    g_rsa.has_d = true;
    g_cert = make_cert();

    std::string h = "*=" + g_ip;
    _putenv_s("PS3_NET_HOSTS", h.c_str());
    if (!getenv("PS3_NET_ONLINE")) _putenv_s("PS3_NET_ONLINE", "1");
    std::thread(run).detach();
    return 1;
}
