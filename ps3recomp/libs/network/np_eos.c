/*
 * ps3recomp - Epic Online Services backend for np_psnr. See np_eos.h.
 *
 * The whole file builds only with PS3_ENABLE_EOS (CMake PORT_ENABLE_EOS).
 * The SDK part also needs PS3_EOS_HAVE_SDK: CMake sets it when
 * third_party/eos-sdk/SDK/Include/eos_sdk.h exists. The headers give the
 * types; the functions come from EOSSDK-Win64-Shipping.dll at run time, so
 * there is no import library to link and a missing DLL only turns EOS off.
 */
#ifdef PS3_ENABLE_EOS

#include "np_eos.h"
#include "np_psnr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

/* ---- credentials: env, else eos.ini next to the exe ---- */

enum { K_PRODUCT, K_SANDBOX, K_DEPLOYMENT, K_CLIENT, K_SECRET, K_COUNT };
static const char* const k_env[K_COUNT] = {
    "EOS_PRODUCT_ID", "EOS_SANDBOX_ID", "EOS_DEPLOYMENT_ID", "EOS_CLIENT_ID", "EOS_CLIENT_SECRET" };
static const char* const k_ini[K_COUNT] = {
    "ProductId", "SandboxId", "DeploymentId", "ClientId", "ClientSecret" };
static char s_cfg[K_COUNT][128];
static int  s_cfg_state;   /* 0 unread, 1 complete, 2 missing */

static void trim(char* s)
{
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    size_t i = 0;
    while (s[i] && isspace((unsigned char)s[i])) i++;
    if (i) memmove(s, s + i, n - i + 1);
}

static void read_ini(void)
{
#ifdef _WIN32
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    char* slash = strrchr(path, '\\');
    if (!slash) return;
    snprintf(slash + 1, (size_t)(path + MAX_PATH - slash - 1), "eos.ini");
#else
    const char* path = "eos.ini";
#endif
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '=');
        if (!eq || line[0] == '#' || line[0] == ';') continue;
        *eq = 0;
        trim(line);
        char* v = eq + 1;
        trim(v);
        for (int k = 0; k < K_COUNT; k++)
            if (!s_cfg[k][0] && (!_stricmp(line, k_ini[k]) || !_stricmp(line, k_env[k])))
                snprintf(s_cfg[k], sizeof(s_cfg[k]), "%s", v);
    }
    fclose(f);
}

static int load_config(void)
{
    if (s_cfg_state) return s_cfg_state == 1;
    const char* off = getenv("PS3_NET_EOS");
    if (off && !strcmp(off, "0")) { s_cfg_state = 2; return 0; }
    for (int k = 0; k < K_COUNT; k++) {
        const char* v = getenv(k_env[k]);
        if (v && *v) snprintf(s_cfg[k], sizeof(s_cfg[k]), "%s", v);
    }
    read_ini();
    s_cfg_state = 1;
    for (int k = 0; k < K_COUNT; k++)
        if (!s_cfg[k][0]) s_cfg_state = 2;
    return s_cfg_state == 1;
}

#ifndef PS3_EOS_HAVE_SDK

/* Built with PORT_ENABLE_EOS but without the SDK headers. */
int np_eos_configured(void)
{
    static int warned;
    if (load_config() && !warned) {
        warned = 1;
        printf("[eos] credentials found, but this build has no EOS SDK headers "
               "(third_party/eos-sdk/SDK/Include) -- EOS stays off\n");
    }
    return 0;
}
int      np_eos_connect(const char* c, const char* o) { (void)c; (void)o; return -1; }
int      np_eos_connected(void) { return 0; }
uint32_t np_eos_send(uint8_t t, const void* b, uint32_t l) { (void)t; (void)b; (void)l; return 0; }
int      np_eos_poll(psnr_msg* out) { (void)out; return 0; }
int      np_eos_p2p_send(const void* b, uint32_t l, const uint8_t ip[4], uint16_t p) { (void)b; (void)l; (void)ip; (void)p; return -1; }
int      np_eos_p2p_recv(void* b, uint32_t c, uint8_t ip[4], uint16_t* p) { (void)b; (void)c; (void)ip; (void)p; return -1; }
int      np_eos_p2p_pending(void) { return 0; }
void np_eos_gl_sink(np_eos_gl_sink_fn fn) { (void)fn; }
int  np_eos_gl_me(char out[NP_EOS_USER_LEN]) { out[0] = 0; return 0; }
void np_eos_gl_tick(void) {}
int  np_eos_gl_create(const char* k, uint32_t m, const np_eos_attr* a, int n, const char* i, void* t) { (void)k; (void)m; (void)a; (void)n; (void)i; (void)t; return -1; }
int  np_eos_gl_search(const char* k, const np_eos_attr* e, int n, uint32_t m, void* t) { (void)k; (void)e; (void)n; (void)m; (void)t; return -1; }
int  np_eos_gl_join(const char* l, void* t) { (void)l; (void)t; return -1; }
int  np_eos_gl_join_id(const char* l, void* t) { (void)l; (void)t; return -1; }
int  np_eos_gl_leave(const char* l) { (void)l; return -1; }
int  np_eos_gl_set(const char* l, const np_eos_attr* a, int n, int m, void* t) { (void)l; (void)a; (void)n; (void)m; (void)t; return -1; }
int  np_eos_gl_info(const char* l, np_eos_globby* o, char (*m)[NP_EOS_USER_LEN], uint32_t c, uint32_t* n) { (void)l; (void)o; (void)m; (void)c; (void)n; return 0; }
int  np_eos_gl_member_attr(const char* l, const char* u, const char* k, char* o, size_t c) { (void)l; (void)u; (void)k; (void)o; (void)c; return 0; }
int  np_eos_gl_send(const char* u, uint8_t c, const void* d, uint32_t l, int r) { (void)u; (void)c; (void)d; (void)l; (void)r; return -1; }

#else /* PS3_EOS_HAVE_SDK */

#include <eos_sdk.h>
#include <eos_connect.h>
#include <eos_lobby.h>
#include <eos_p2p.h>
#include <eos_logging.h>

/* ---- the SDK, loaded at run time ---- */

#define EOS_FUNCS(X) \
    X(EOS_Initialize) X(EOS_Platform_Create) X(EOS_Platform_Tick) \
    X(EOS_Platform_GetConnectInterface) X(EOS_Platform_GetLobbyInterface) X(EOS_Platform_GetP2PInterface) \
    X(EOS_EResult_ToString) X(EOS_ProductUserId_ToString) X(EOS_ProductUserId_FromString) \
    X(EOS_Connect_CreateDeviceId) X(EOS_Connect_DeleteDeviceId) X(EOS_Connect_Login) X(EOS_Connect_CreateUser) \
    X(EOS_Lobby_CreateLobby) X(EOS_Lobby_UpdateLobbyModification) X(EOS_Lobby_UpdateLobby) \
    X(EOS_Lobby_CopyLobbyDetailsHandle) X(EOS_Lobby_CreateLobbySearch) X(EOS_Lobby_JoinLobby) X(EOS_Lobby_JoinLobbyById) \
    X(EOS_Lobby_LeaveLobby) X(EOS_Lobby_KickMember) \
    X(EOS_Lobby_AddNotifyLobbyMemberStatusReceived) X(EOS_Lobby_AddNotifyLobbyUpdateReceived) \
    X(EOS_LobbyModification_AddAttribute) X(EOS_LobbyModification_AddMemberAttribute) \
    X(EOS_LobbyModification_Release) \
    X(EOS_LobbyDetails_GetLobbyOwner) X(EOS_LobbyDetails_CopyInfo) X(EOS_LobbyDetails_Info_Release) \
    X(EOS_LobbyDetails_GetMemberCount) X(EOS_LobbyDetails_GetMemberByIndex) \
    X(EOS_LobbyDetails_CopyAttributeByKey) X(EOS_LobbyDetails_CopyMemberAttributeByKey) \
    X(EOS_Lobby_Attribute_Release) X(EOS_LobbyDetails_Release) \
    X(EOS_LobbySearch_SetParameter) X(EOS_LobbySearch_Find) X(EOS_LobbySearch_GetSearchResultCount) \
    X(EOS_LobbySearch_CopySearchResultByIndex) X(EOS_LobbySearch_Release) \
    X(EOS_P2P_SendPacket) X(EOS_P2P_GetNextReceivedPacketSize) X(EOS_P2P_ReceivePacket) \
    X(EOS_P2P_AddNotifyPeerConnectionRequest) X(EOS_P2P_AcceptConnection) \
    X(EOS_P2P_AddNotifyPeerConnectionEstablished) \
    X(EOS_LobbyDetails_GetAttributeCount) X(EOS_LobbyDetails_CopyAttributeByIndex) \
    X(EOS_Logging_SetCallback) X(EOS_Logging_SetLogLevel)

#define DECL(f) static __typeof__(f)* p_##f;
EOS_FUNCS(DECL)
#undef DECL

/* A random lobby id. Every lobby gets one of ours: EOS asks not to mix ids it
 * assigns with ids the game sets, and quick match sets its own. */
static void random_lobby_id(char out[33])
{
    static uint64_t x;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    x ^= (uint64_t)t.QuadPart * 0x9E3779B97F4A7C15ull ^ (uint64_t)GetCurrentProcessId() << 32 ^ (uint64_t)(uintptr_t)out;
    for (int i = 0; i < 32; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        out[i] = "0123456789abcdef"[x & 15];
    }
    out[32] = 0;
}

static void EOS_CALL on_sdk_log(const EOS_LogMessage* m)
{
    printf("[eos sdk] %s: %s\n", m->Category ? m->Category : "", m->Message ? m->Message : "");
}

static int load_sdk(void)
{
    HMODULE h = LoadLibraryA("EOSSDK-Win64-Shipping.dll");
    if (!h) {
        printf("[eos] EOSSDK-Win64-Shipping.dll not found next to the exe -- EOS stays off\n");
        return 0;
    }
#define GET(f) if (!(p_##f = (__typeof__(f)*)(void*)GetProcAddress(h, #f))) { \
        printf("[eos] the SDK DLL has no " #f " -- EOS stays off\n"); return 0; }
    EOS_FUNCS(GET)
#undef GET
    printf("[eos] SDK DLL loaded\n");
    return 1;
}

/* ---- state ---- */

static CRITICAL_SECTION s_cs;   /* reentrant: SDK callbacks run inside Tick */
static INIT_ONCE        s_cs_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK cs_init(PINIT_ONCE o, PVOID p, PVOID* c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&s_cs); return TRUE; }
#define LOCK()   (InitOnceExecuteOnce(&s_cs_once, cs_init, NULL, NULL), EnterCriticalSection(&s_cs))
#define UNLOCK() LeaveCriticalSection(&s_cs)

static EOS_HPlatform     s_plat;
static EOS_HConnect      s_conn;
static EOS_HLobby        s_lobby;
static EOS_HP2P          s_p2p;
static EOS_ProductUserId s_me;
static volatile LONG     s_ok;
static volatile LONG     s_busy;       /* a login is running (it holds the lock) */
static ULONGLONG         s_retry_at;   /* after a failed login: no new try before this */
static int               s_platform_failed;
static char              s_comm[32];
static EOS_P2P_SocketId  s_sock;

#define USERS_MAX 64
#define LOBBIES_MAX 32
#define OUT_MAX 128
#define DGRAM_MAX 128
#define DGRAM_LEN 1200

/* Players seen: idx+1 is their member id and the last octets of 10.77.x.x. */
static EOS_ProductUserId s_users[USERS_MAX];
static int               s_nusers;

static struct lobby {
    char             id[EOS_LOBBY_MAX_LOBBYIDOVERRIDE_LENGTH + 1 > 64 ? EOS_LOBBY_MAX_LOBBYIDOVERRIDE_LENGTH + 1 : 64];
    EOS_HLobbyDetails details;   /* last copy; NULL if none */
    int              joined;
    uint8_t          ext[512], in[512];
    uint16_t         ext_len, in_len;
    uint32_t         flags;
} s_lobbies[LOBBIES_MAX];

static psnr_msg s_out[OUT_MAX];
static int      s_out_head, s_out_n;
static struct { uint16_t from; uint16_t len; uint8_t data[DGRAM_LEN]; } s_dg[DGRAM_MAX];
static int      s_dg_head, s_dg_n;
static uint32_t s_next_req = 1;

/* Members whose MEMBER_JOINED waits for their NAME attribute (they set it
 * right after joining), at most JOIN_WAIT_MS. */
#define JOIN_WAIT_MS 3000
static struct { int lobby; uint16_t id; ULONGLONG since; } s_wait[16];

static const char* rs(EOS_EResult r) { return p_EOS_EResult_ToString ? p_EOS_EResult_ToString(r) : "?"; }

static uint16_t user_index(EOS_ProductUserId u)
{
    char a[EOS_PRODUCTUSERID_MAX_LENGTH + 1], b[EOS_PRODUCTUSERID_MAX_LENGTH + 1];
    int32_t la = sizeof(a), lb;
    if (!u || p_EOS_ProductUserId_ToString(u, a, &la) != EOS_Success) return 0;
    for (int i = 0; i < s_nusers; i++) {
        lb = sizeof(b);
        if (p_EOS_ProductUserId_ToString(s_users[i], b, &lb) == EOS_Success && !strcmp(a, b))
            return (uint16_t)(i + 1);
    }
    if (s_nusers >= USERS_MAX) return 0;
    /* A handle from a callback lives only as long as the callback: keep our own. */
    s_users[s_nusers] = p_EOS_ProductUserId_FromString(a);
    return (uint16_t)(++s_nusers);
}

static EOS_ProductUserId user_at(uint16_t id) { return id && id <= s_nusers ? s_users[id - 1] : NULL; }
static uint16_t me_id(void) { return user_index(s_me); }

static void vip(uint16_t id, uint8_t ip[4]) { ip[0] = 10; ip[1] = 77; ip[2] = (uint8_t)(id >> 8); ip[3] = (uint8_t)id; }

static int lobby_by_id(const char* id, int create)
{
    for (int i = 0; i < LOBBIES_MAX; i++)
        if (s_lobbies[i].id[0] && !strcmp(s_lobbies[i].id, id)) return i;
    if (!create) return -1;
    for (int i = 0; i < LOBBIES_MAX; i++)
        if (!s_lobbies[i].id[0]) {
            memset(&s_lobbies[i], 0, sizeof(s_lobbies[i]));
            snprintf(s_lobbies[i].id, sizeof(s_lobbies[i].id), "%s", id);
            return i;
        }
    /* Full: reuse a search result we never joined. */
    for (int i = 0; i < LOBBIES_MAX; i++)
        if (!s_lobbies[i].joined) {
            if (s_lobbies[i].details) p_EOS_LobbyDetails_Release(s_lobbies[i].details);
            memset(&s_lobbies[i], 0, sizeof(s_lobbies[i]));
            snprintf(s_lobbies[i].id, sizeof(s_lobbies[i].id), "%s", id);
            return i;
        }
    return -1;
}

static int lobby_of_room(uint64_t room)
{
    return room && room <= LOBBIES_MAX && s_lobbies[room - 1].id[0] ? (int)(room - 1) : -1;
}

static int joined_lobby(void)
{
    for (int i = 0; i < LOBBIES_MAX; i++)
        if (s_lobbies[i].joined) return i;
    return -1;
}

/* Refresh the details copy of a lobby we're in. */
static int refresh(int li)
{
    EOS_Lobby_CopyLobbyDetailsHandleOptions o = {0};
    o.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    o.LobbyId = s_lobbies[li].id;
    o.LocalUserId = s_me;
    EOS_HLobbyDetails d = NULL;
    if (p_EOS_Lobby_CopyLobbyDetailsHandle(s_lobby, &o, &d) != EOS_Success) return 0;
    if (s_lobbies[li].details) p_EOS_LobbyDetails_Release(s_lobbies[li].details);
    s_lobbies[li].details = d;
    return 1;
}

/* ---- the output queue ---- */

static void out_push(uint8_t type, uint32_t req, const uint8_t* body, uint32_t len)
{
    if (s_out_n >= OUT_MAX) { printf("[eos] reply queue full, dropped type 0x%02x\n", type); return; }
    psnr_msg* m = &s_out[(s_out_head + s_out_n++) % OUT_MAX];
    m->type = type;
    m->req = req;
    m->len = len;
    m->data = (uint8_t*)malloc(len ? len : 1);
    if (len) memcpy(m->data, body, len);
}

static void out_error(uint32_t req, uint32_t code)
{
    uint8_t b[4];
    psnr_put32(b, code);
    out_push(PSNR_ERROR, req, b, 4);
}

static uint32_t err_code(EOS_EResult r)
{
    if (r == EOS_NotFound) return PSNR_E_NOT_FOUND;
    if (r == EOS_Lobby_TooManyPlayers) return PSNR_E_ROOM_FULL;
    if (r == EOS_Lobby_NotOwner) return PSNR_E_NOT_OWNER;
    return PSNR_E_BAD_REQUEST;
}

/* ---- attributes: blobs travel as hex strings ---- */

static void to_hex(const uint8_t* b, uint32_t n, char* out)
{
    static const char h[] = "0123456789abcdef";
    for (uint32_t i = 0; i < n; i++) { out[i * 2] = h[b[i] >> 4]; out[i * 2 + 1] = h[b[i] & 15]; }
    out[n * 2] = 0;
}

static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static uint32_t from_hex(const char* s, uint8_t* out, uint32_t cap)
{
    uint32_t n = 0;
    while (s[0] && s[1] && n < cap) {
        int a = hexv(s[0]), b = hexv(s[1]);
        if (a < 0 || b < 0) break;
        out[n++] = (uint8_t)(a << 4 | b);
        s += 2;
    }
    return n;
}

/* EOS caps a string attribute at 1000 bytes: 500 bytes of blob. */
#define BLOB_MAX 500

static EOS_EResult add_attr(EOS_HLobbyModification m, int member, const char* key, const char* str, int64_t num, int is_num)
{
    EOS_Lobby_AttributeData d = {0};
    d.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    d.Key = key;
    if (is_num) { d.ValueType = EOS_AT_INT64; d.Value.AsInt64 = num; }
    else        { d.ValueType = EOS_AT_STRING; d.Value.AsUtf8 = str; }
    if (member) {
        EOS_LobbyModification_AddMemberAttributeOptions o = {0};
        o.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
        o.Attribute = &d;
        o.Visibility = EOS_LAT_PUBLIC;
        return p_EOS_LobbyModification_AddMemberAttribute(m, &o);
    }
    EOS_LobbyModification_AddAttributeOptions o = {0};
    o.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
    o.Attribute = &d;
    o.Visibility = EOS_LAT_PUBLIC;
    return p_EOS_LobbyModification_AddAttribute(m, &o);
}

static EOS_EResult add_blob(EOS_HLobbyModification m, int member, const char* key, const uint8_t* b, uint32_t n)
{
    char hex[BLOB_MAX * 2 + 1];
    if (n > BLOB_MAX) {
        printf("[eos] %s is %u bytes; EOS carries %u -- truncated\n", key, n, BLOB_MAX);
        n = BLOB_MAX;
    }
    to_hex(b, n, hex);
    return add_attr(m, member, key, hex, 0, 0);
}

/* A lobby (member == NULL) or member attribute: the string into out, or the
 * number into *num. 1 if present. */
static int get_attr(EOS_HLobbyDetails d, EOS_ProductUserId member, const char* key, char* out, size_t cap, int64_t* num)
{
    EOS_Lobby_Attribute* a = NULL;
    EOS_EResult r;
    if (!d) return 0;
    if (member) {
        EOS_LobbyDetails_CopyMemberAttributeByKeyOptions o = {0};
        o.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
        o.TargetUserId = member;
        o.AttrKey = key;
        r = p_EOS_LobbyDetails_CopyMemberAttributeByKey(d, &o, &a);
    } else {
        EOS_LobbyDetails_CopyAttributeByKeyOptions o = {0};
        o.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
        o.AttrKey = key;
        r = p_EOS_LobbyDetails_CopyAttributeByKey(d, &o, &a);
    }
    if (r != EOS_Success || !a || !a->Data) { if (a) p_EOS_Lobby_Attribute_Release(a); return 0; }
    if (a->Data->ValueType == EOS_AT_STRING && out) snprintf(out, cap, "%s", a->Data->Value.AsUtf8 ? a->Data->Value.AsUtf8 : "");
    else if (a->Data->ValueType == EOS_AT_INT64 && num) *num = a->Data->Value.AsInt64;
    p_EOS_Lobby_Attribute_Release(a);
    return 1;
}

static uint32_t get_blob(EOS_HLobbyDetails d, EOS_ProductUserId member, const char* key, uint8_t* out, uint32_t cap)
{
    char hex[BLOB_MAX * 2 + 1];
    if (!get_attr(d, member, key, hex, sizeof(hex), NULL)) return 0;
    return from_hex(hex, out, cap);
}

static EOS_ProductUserId owner_of(EOS_HLobbyDetails d)
{
    EOS_LobbyDetails_GetLobbyOwnerOptions o = {0};
    o.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    return d ? p_EOS_LobbyDetails_GetLobbyOwner(d, &o) : NULL;
}

/* Cache a lobby's ext/int/flags from its details. */
static void cache_room_data(int li)
{
    struct lobby* L = &s_lobbies[li];
    int64_t f = 0;
    L->ext_len = (uint16_t)get_blob(L->details, NULL, "EXT", L->ext, sizeof(L->ext));
    L->in_len  = (uint16_t)get_blob(L->details, NULL, "INT", L->in, sizeof(L->in));
    if (get_attr(L->details, NULL, "FLAGS", NULL, 0, &f)) L->flags = (uint32_t)f;
}

/* ---- psnr bodies ---- */

/* id u16 | user u32 | online_id[16] | ip[4] | port u16 | owner u8 | u16 len + data */
static uint8_t* put_member(uint8_t* p, int li, EOS_ProductUserId u, EOS_ProductUserId owner)
{
    struct lobby* L = &s_lobbies[li];
    uint16_t id = user_index(u);
    char name[64] = {0};
    uint8_t ip[4], data[BLOB_MAX];
    if (!get_attr(L->details, u, "NAME", name, sizeof(name), NULL)) snprintf(name, sizeof(name), "eos%u", id);
    uint32_t dl = get_blob(L->details, u, "MDATA", data, sizeof(data));
    vip(id, ip);
    p = psnr_put16(p, id);
    p = psnr_put32(p, id);
    memset(p, 0, 16);
    memcpy(p, name, strlen(name) < 16 ? strlen(name) : 16);
    p += 16;
    memcpy(p, ip, 4); p += 4;
    p = psnr_put16(p, np_psnr_p2p_port());
    *p++ = (uint8_t)(owner && user_index(owner) == id);
    p = psnr_put16(p, (uint16_t)dl);
    memcpy(p, data, dl);
    return p + dl;
}
#define MEMBER_ENTRY_MAX (2 + 4 + 16 + 4 + 2 + 1 + 2 + BLOB_MAX)

static uint32_t member_count(EOS_HLobbyDetails d)
{
    EOS_LobbyDetails_GetMemberCountOptions o = {0};
    o.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    return d ? p_EOS_LobbyDetails_GetMemberCount(d, &o) : 0;
}

static EOS_ProductUserId member_at(EOS_HLobbyDetails d, uint32_t i)
{
    EOS_LobbyDetails_GetMemberByIndexOptions o = {0};
    o.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
    o.MemberIndex = i;
    return p_EOS_LobbyDetails_GetMemberByIndex(d, &o);
}

/* ROOM_JOINED: room u64 | me u16 | owner u16 | max u8 | flags u32 | u16+ext | u16+int | n u8 | members */
static void reply_joined(uint32_t req, int li)
{
    struct lobby* L = &s_lobbies[li];
    if (!refresh(li)) { out_error(req, PSNR_E_NOT_FOUND); return; }
    cache_room_data(li);
    EOS_LobbyDetails_Info* info = NULL;
    EOS_LobbyDetails_CopyInfoOptions io = {0};
    io.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
    uint8_t max = 4;
    if (p_EOS_LobbyDetails_CopyInfo(L->details, &io, &info) == EOS_Success && info) {
        max = (uint8_t)info->MaxMembers;
        p_EOS_LobbyDetails_Info_Release(info);
    }
    uint32_t n = member_count(L->details);
    if (n > 16) n = 16;
    uint8_t* body = (uint8_t*)malloc(32 + L->ext_len + L->in_len + n * MEMBER_ENTRY_MAX);
    EOS_ProductUserId owner = owner_of(L->details);
    uint8_t* p = psnr_put64(body, (uint64_t)li + 1);
    p = psnr_put16(p, me_id());
    p = psnr_put16(p, user_index(owner));
    *p++ = max;
    p = psnr_put32(p, L->flags);
    p = psnr_put16(p, L->ext_len); memcpy(p, L->ext, L->ext_len); p += L->ext_len;
    p = psnr_put16(p, L->in_len);  memcpy(p, L->in, L->in_len);   p += L->in_len;
    *p++ = (uint8_t)n;
    for (uint32_t i = 0; i < n; i++) p = put_member(p, li, member_at(L->details, i), owner);
    L->joined = 1;
    out_push(PSNR_ROOM_JOINED, req, body, (uint32_t)(p - body));
    free(body);
}

/* ---- requests ---- */

typedef struct {
    uint32_t req;
    uint8_t  type;
    int      li;
    uint8_t  max;
    uint32_t flags;
    uint8_t  ext[BLOB_MAX], in[BLOB_MAX], mdata[BLOB_MAX];
    uint16_t ext_len, in_len, mdata_len;
    uint16_t start, count;
    EOS_HLobbySearch search;
} req_ctx;

static req_ctx* ctx_new(uint32_t req, uint8_t type)
{
    req_ctx* c = (req_ctx*)calloc(1, sizeof(req_ctx));
    c->req = req;
    c->type = type;
    c->li = -1;
    return c;
}

static void EOS_CALL on_updated(const EOS_Lobby_UpdateLobbyCallbackInfo* i)
{
    req_ctx* c = (req_ctx*)i->ClientData;
    LOCK();
    if (i->ResultCode != EOS_Success) {
        printf("[eos] lobby update: %s\n", rs(i->ResultCode));
        if (c->type == PSNR_SET_ROOM_DATA) out_error(c->req, err_code(i->ResultCode));
        else if (c->type == PSNR_CREATE_ROOM || c->type == PSNR_JOIN_ROOM) reply_joined(c->req, c->li);  /* in, minus attributes */
    } else if (c->type == PSNR_SET_ROOM_DATA) {
        out_push(PSNR_OK, c->req, NULL, 0);
    } else {
        reply_joined(c->req, c->li);
    }
    UNLOCK();
    free(c);
}

/* Apply attributes to a lobby we're in; the reply comes from on_updated. */
static void update(req_ctx* c, int set_lobby, int set_member, int which)
{
    EOS_Lobby_UpdateLobbyModificationOptions mo = {0};
    mo.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    mo.LocalUserId = s_me;
    mo.LobbyId = s_lobbies[c->li].id;
    EOS_HLobbyModification m = NULL;
    EOS_EResult r = p_EOS_Lobby_UpdateLobbyModification(s_lobby, &mo, &m);
    if (r != EOS_Success) {
        EOS_Lobby_UpdateLobbyCallbackInfo fake = {0};
        fake.ResultCode = r;
        fake.ClientData = c;
        on_updated(&fake);
        return;
    }
    if (set_lobby) {
        if (which < 0 || which == 0) add_blob(m, 0, "EXT", c->ext, c->ext_len);
        if (which < 0 || which == 1) add_blob(m, 0, "INT", c->in, c->in_len);
        if (which < 0 || which == 2) add_attr(m, 0, "FLAGS", NULL, c->flags, 1);
        if (which < 0) add_attr(m, 0, "PS3COMM", s_comm, 0, 0);
        if (which < 0) add_attr(m, 0, "OWNER", np_psnr_online_id(), 0, 0);
    }
    if (set_member) {
        add_attr(m, 1, "NAME", np_psnr_online_id(), 0, 0);
        add_blob(m, 1, "MDATA", c->mdata, c->mdata_len);
    }
    EOS_Lobby_UpdateLobbyOptions uo = {0};
    uo.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    uo.LobbyModificationHandle = m;
    p_EOS_Lobby_UpdateLobby(s_lobby, &uo, c, on_updated);
    p_EOS_LobbyModification_Release(m);
}

static void EOS_CALL on_created(const EOS_Lobby_CreateLobbyCallbackInfo* i)
{
    req_ctx* c = (req_ctx*)i->ClientData;
    LOCK();
    if (i->ResultCode != EOS_Success || (c->li = lobby_by_id(i->LobbyId, 1)) < 0) {
        printf("[eos] create lobby: %s\n", rs(i->ResultCode));
        out_error(c->req, err_code(i->ResultCode));
        UNLOCK();
        free(c);
        return;
    }
    s_lobbies[c->li].joined = 1;
    printf("[eos] created lobby %s\n", i->LobbyId);
    update(c, 1, 1, -1);
    UNLOCK();
}

static void EOS_CALL on_join(const EOS_Lobby_JoinLobbyCallbackInfo* i)
{
    req_ctx* c = (req_ctx*)i->ClientData;
    LOCK();
    if (i->ResultCode != EOS_Success) {
        printf("[eos] join lobby: %s\n", rs(i->ResultCode));
        out_error(c->req, err_code(i->ResultCode));
        UNLOCK();
        free(c);
        return;
    }
    s_lobbies[c->li].joined = 1;
    printf("[eos] joined lobby %s\n", s_lobbies[c->li].id);
    update(c, 0, 1, -1);
    UNLOCK();
}

static void EOS_CALL on_found(const EOS_LobbySearch_FindCallbackInfo* i)
{
    req_ctx* c = (req_ctx*)i->ClientData;
    LOCK();
    uint32_t n = 0;
    if (i->ResultCode == EOS_Success) {
        EOS_LobbySearch_GetSearchResultCountOptions co = {0};
        co.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
        n = p_EOS_LobbySearch_GetSearchResultCount(c->search, &co);
        printf("[eos] lobby search: %u result(s)\n", n);
    } else if (i->ResultCode != EOS_NotFound) {
        printf("[eos] lobby search: %s\n", rs(i->ResultCode));
    }
    /* total u16 | count u16 | (room u64 | owner[16] | cur u8 | max u8 | flags u32 | u16+ext)... */
    uint8_t* body = (uint8_t*)malloc(4 + (size_t)c->count * (8 + 16 + 2 + 4 + 2 + BLOB_MAX));
    uint8_t* p = body + 4;
    uint16_t out = 0;
    for (uint32_t k = c->start; k < n && out < c->count; k++) {
        EOS_LobbySearch_CopySearchResultByIndexOptions ro = {0};
        ro.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        ro.LobbyIndex = k;
        EOS_HLobbyDetails d = NULL;
        if (p_EOS_LobbySearch_CopySearchResultByIndex(c->search, &ro, &d) != EOS_Success) continue;
        EOS_LobbyDetails_Info* info = NULL;
        EOS_LobbyDetails_CopyInfoOptions io = {0};
        io.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
        int li = -1;
        if (p_EOS_LobbyDetails_CopyInfo(d, &io, &info) == EOS_Success && info)
            li = lobby_by_id(info->LobbyId, 1);
        if (li < 0) { if (info) p_EOS_LobbyDetails_Info_Release(info); p_EOS_LobbyDetails_Release(d); continue; }
        struct lobby* L = &s_lobbies[li];
        if (L->details) p_EOS_LobbyDetails_Release(L->details);
        L->details = d;
        cache_room_data(li);
        char owner[64] = {0};
        get_attr(d, NULL, "OWNER", owner, sizeof(owner), NULL);
        p = psnr_put64(p, (uint64_t)li + 1);
        memset(p, 0, 16);
        memcpy(p, owner, strlen(owner) < 16 ? strlen(owner) : 16);
        p += 16;
        *p++ = (uint8_t)(info->MaxMembers - info->AvailableSlots);
        *p++ = (uint8_t)info->MaxMembers;
        p = psnr_put32(p, L->flags);
        p = psnr_put16(p, L->ext_len);
        memcpy(p, L->ext, L->ext_len);
        p += L->ext_len;
        p_EOS_LobbyDetails_Info_Release(info);
        out++;
    }
    psnr_put16(body, (uint16_t)n);
    psnr_put16(body + 2, out);
    out_push(PSNR_ROOM_LIST, c->req, body, (uint32_t)(p - body));
    free(body);
    p_EOS_LobbySearch_Release(c->search);
    UNLOCK();
    free(c);
}

static void EOS_CALL on_left(const EOS_Lobby_LeaveLobbyCallbackInfo* i)
{
    req_ctx* c = (req_ctx*)i->ClientData;
    LOCK();
    if (i->ResultCode != EOS_Success) printf("[eos] leave lobby: %s\n", rs(i->ResultCode));
    out_push(PSNR_OK, c->req, NULL, 0);   /* gone either way */
    UNLOCK();
    free(c);
}

static void EOS_CALL on_kicked(const EOS_Lobby_KickMemberCallbackInfo* i)
{
    req_ctx* c = (req_ctx*)i->ClientData;
    LOCK();
    if (i->ResultCode != EOS_Success) out_error(c->req, err_code(i->ResultCode));
    else out_push(PSNR_OK, c->req, NULL, 0);
    UNLOCK();
    free(c);
}

static EOS_EResult p2p_send_to(EOS_ProductUserId to, uint8_t channel, const void* data, uint32_t len, int reliable)
{
    EOS_P2P_SendPacketOptions o = {0};
    o.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
    o.LocalUserId = s_me;
    o.RemoteUserId = to;
    o.SocketId = &s_sock;
    o.Channel = channel;
    o.DataLengthBytes = len;
    o.Data = data;
    o.bAllowDelayedDelivery = EOS_TRUE;
    o.Reliability = reliable ? EOS_PR_ReliableOrdered : EOS_PR_UnreliableUnordered;
    return p_EOS_P2P_SendPacket(s_p2p, &o);
}

uint32_t np_eos_send(uint8_t type, const void* body_, uint32_t len)
{
    const uint8_t* b = (const uint8_t*)body_;
    const uint8_t* end = b + len;
    LOCK();
    if (!s_ok) { UNLOCK(); return 0; }
    uint32_t req = s_next_req++;
    if (!req) req = s_next_req++;

    switch (type) {
    case PSNR_CREATE_ROOM: {     /* max u8 | flags u32 | u16+ext | u16+int | u16+memberdata */
        req_ctx* c = ctx_new(req, type);
        const uint8_t* p = b;
        if (len < 5) goto bad_free;
        c->max = p[0]; c->flags = psnr_get32(p + 1); p += 5;
        uint16_t* lens[3] = { &c->ext_len, &c->in_len, &c->mdata_len };
        uint8_t* bufs[3] = { c->ext, c->in, c->mdata };
        for (int k = 0; k < 3; k++) {
            if (end - p < 2) goto bad_free;
            uint16_t l = psnr_get16(p); p += 2;
            if (end - p < l) goto bad_free;
            *lens[k] = l < BLOB_MAX ? l : BLOB_MAX;
            memcpy(bufs[k], p, *lens[k]);
            p += l;
        }
        EOS_Lobby_CreateLobbyOptions o = {0};
        o.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        o.LocalUserId = s_me;
        o.MaxLobbyMembers = c->max ? c->max : 4;
        o.PermissionLevel = EOS_LPL_PUBLICADVERTISED;
        o.bPresenceEnabled = EOS_FALSE;
        o.bAllowInvites = EOS_TRUE;
        o.BucketId = s_comm;
        char lid[33];
        random_lobby_id(lid);
        o.LobbyId = lid;
        p_EOS_Lobby_CreateLobby(s_lobby, &o, c, on_created);
        break;
    bad_free:
        free(c);
        out_error(req, PSNR_E_BAD_REQUEST);
        break;
    }
    case PSNR_SEARCH_ROOMS: {    /* start u16 | count u16 */
        if (len < 4) { out_error(req, PSNR_E_BAD_REQUEST); break; }
        req_ctx* c = ctx_new(req, type);
        c->start = psnr_get16(b);
        c->count = psnr_get16(b + 2);
        if (c->count > 100) c->count = 100;
        EOS_Lobby_CreateLobbySearchOptions so = {0};
        so.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
        so.MaxResults = (uint32_t)c->start + c->count;
        if (so.MaxResults > 200) so.MaxResults = 200;
        if (!so.MaxResults || p_EOS_Lobby_CreateLobbySearch(s_lobby, &so, &c->search) != EOS_Success) {
            free(c);
            out_error(req, PSNR_E_BAD_REQUEST);
            break;
        }
        EOS_Lobby_AttributeData d = {0};
        d.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
        d.Key = "PS3COMM";
        d.ValueType = EOS_AT_STRING;
        d.Value.AsUtf8 = s_comm;
        EOS_LobbySearch_SetParameterOptions po = {0};
        po.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
        po.Parameter = &d;
        po.ComparisonOp = EOS_CO_EQUAL;
        p_EOS_LobbySearch_SetParameter(c->search, &po);
        EOS_LobbySearch_FindOptions fo = {0};
        fo.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
        fo.LocalUserId = s_me;
        p_EOS_LobbySearch_Find(c->search, &fo, c, on_found);
        break;
    }
    case PSNR_JOIN_ROOM: {       /* room u64 | u16+memberdata */
        if (len < 10) { out_error(req, PSNR_E_BAD_REQUEST); break; }
        int li = lobby_of_room(psnr_get64(b));
        uint16_t l = psnr_get16(b + 8);
        if (li < 0 || !s_lobbies[li].details) { out_error(req, PSNR_E_NOT_FOUND); break; }
        if (len < 10u + l) { out_error(req, PSNR_E_BAD_REQUEST); break; }
        req_ctx* c = ctx_new(req, type);
        c->li = li;
        c->mdata_len = l < BLOB_MAX ? l : BLOB_MAX;
        memcpy(c->mdata, b + 10, c->mdata_len);
        EOS_Lobby_JoinLobbyOptions o = {0};
        o.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
        o.LobbyDetailsHandle = s_lobbies[li].details;
        o.LocalUserId = s_me;
        o.bPresenceEnabled = EOS_FALSE;
        p_EOS_Lobby_JoinLobby(s_lobby, &o, c, on_join);
        break;
    }
    case PSNR_LEAVE_ROOM: {      /* room u64 */
        int li = len >= 8 ? lobby_of_room(psnr_get64(b)) : -1;
        if (li < 0 || !s_lobbies[li].joined) { out_error(req, PSNR_E_NOT_IN_ROOM); break; }
        s_lobbies[li].joined = 0;
        req_ctx* c = ctx_new(req, type);
        EOS_Lobby_LeaveLobbyOptions o = {0};
        o.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
        o.LocalUserId = s_me;
        o.LobbyId = s_lobbies[li].id;
        p_EOS_Lobby_LeaveLobby(s_lobby, &o, c, on_left);
        break;
    }
    case PSNR_KICK_MEMBER: {     /* room u64 | target u16 */
        int li = len >= 10 ? lobby_of_room(psnr_get64(b)) : -1;
        EOS_ProductUserId t = len >= 10 ? user_at(psnr_get16(b + 8)) : NULL;
        if (li < 0 || !t) { out_error(req, PSNR_E_NOT_FOUND); break; }
        req_ctx* c = ctx_new(req, type);
        EOS_Lobby_KickMemberOptions o = {0};
        o.ApiVersion = EOS_LOBBY_KICKMEMBER_API_LATEST;
        o.LobbyId = s_lobbies[li].id;
        o.LocalUserId = s_me;
        o.TargetUserId = t;
        p_EOS_Lobby_KickMember(s_lobby, &o, c, on_kicked);
        break;
    }
    case PSNR_SET_ROOM_DATA: {   /* room u64 | which u8 | u16+blob */
        int li = len >= 11 ? lobby_of_room(psnr_get64(b)) : -1;
        if (li < 0 || !s_lobbies[li].joined) { out_error(req, PSNR_E_NOT_IN_ROOM); break; }
        uint8_t which = b[8];
        uint16_t l = psnr_get16(b + 9);
        if (len < 11u + l || which > 2) { out_error(req, PSNR_E_BAD_REQUEST); break; }
        req_ctx* c = ctx_new(req, type);
        c->li = li;
        uint16_t cl = l < BLOB_MAX ? l : BLOB_MAX;
        if (which == 0) { memcpy(c->ext, b + 11, cl); c->ext_len = cl; }
        if (which == 1) { memcpy(c->in, b + 11, cl); c->in_len = cl; }
        if (which == 2) c->flags = l == 4 ? psnr_get32(b + 11) : 0;
        update(c, 1, 0, which);
        break;
    }
    case PSNR_ROOM_MESSAGE: {    /* room u64 | to u16 | len u16 | bytes */
        int li = len >= 12 ? lobby_of_room(psnr_get64(b)) : -1;
        uint16_t to = len >= 12 ? psnr_get16(b + 8) : 0, l = len >= 12 ? psnr_get16(b + 10) : 0;
        if (li < 0 || !s_lobbies[li].joined) { out_error(req, PSNR_E_NOT_IN_ROOM); break; }
        if (len < 12u + l) { out_error(req, PSNR_E_BAD_REQUEST); break; }
        /* On the wire: unicast u8 | bytes. The receiver maps the rest itself. */
        uint8_t* pkt = (uint8_t*)malloc(1 + (size_t)l);
        pkt[0] = to != 0;
        memcpy(pkt + 1, b + 12, l);
        refresh(li);
        EOS_HLobbyDetails d = s_lobbies[li].details;
        uint32_t n = member_count(d);
        uint16_t me = me_id();
        for (uint32_t k = 0; k < n; k++) {
            EOS_ProductUserId u = member_at(d, k);
            uint16_t id = user_index(u);
            if (id == me || (to && id != to)) continue;
            EOS_EResult r = p2p_send_to(user_at(id), 1, pkt, 1 + (uint32_t)l, 1);
            if (r != EOS_Success) printf("[eos] room message to member %u: %s\n", id, rs(r));
        }
        free(pkt);
        out_push(PSNR_OK, req, NULL, 0);
        break;
    }
    default:
        /* Scores and the relay have no EOS counterpart here. */
        out_error(req, PSNR_E_BAD_REQUEST);
        break;
    }
    UNLOCK();
    return req;
}

/* ---- notifications ---- */

static void push_member_joined(int li, uint16_t id)
{
    uint8_t buf[8 + MEMBER_ENTRY_MAX];
    uint8_t* p = psnr_put64(buf, (uint64_t)li + 1);
    p = put_member(p, li, user_at(id), owner_of(s_lobbies[li].details));
    out_push(PSNR_MEMBER_JOINED, 0, buf, (uint32_t)(p - buf));
}

static void EOS_CALL on_member_status(const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* i)
{
    LOCK();
    int li = lobby_by_id(i->LobbyId, 0);
    if (li < 0 || !s_lobbies[li].joined) { UNLOCK(); return; }
    uint16_t id = user_index(i->TargetUserId), me = me_id();
    refresh(li);
    uint8_t buf[16];
    uint8_t* p = psnr_put64(buf, (uint64_t)li + 1);
    switch (i->CurrentStatus) {
    case EOS_LMS_JOINED:
        if (id == me) break;
        for (int k = 0; k < 16; k++)
            if (!s_wait[k].id) { s_wait[k].lobby = li; s_wait[k].id = id; s_wait[k].since = GetTickCount64(); break; }
        break;
    case EOS_LMS_KICKED:
    case EOS_LMS_CLOSED:
        if (id == me || i->CurrentStatus == EOS_LMS_CLOSED) {
            s_lobbies[li].joined = 0;
            out_push(PSNR_KICKED, 0, buf, 8);
            break;
        }
        /* fall through: someone else was kicked */
    case EOS_LMS_LEFT:
    case EOS_LMS_DISCONNECTED:
        if (id == me) break;
        for (int k = 0; k < 16; k++) if (s_wait[k].id == id && s_wait[k].lobby == li) s_wait[k].id = 0;
        p = psnr_put16(p, id);
        p = psnr_put16(p, user_index(owner_of(s_lobbies[li].details)));
        out_push(PSNR_MEMBER_LEFT, 0, buf, (uint32_t)(p - buf));
        break;
    default:   /* PROMOTED: the next MEMBER_LEFT carries the new owner */
        break;
    }
    UNLOCK();
}

static void EOS_CALL on_lobby_update(const EOS_Lobby_LobbyUpdateReceivedCallbackInfo* i)
{
    LOCK();
    int li = lobby_by_id(i->LobbyId, 0);
    if (li < 0 || !s_lobbies[li].joined || !refresh(li)) { UNLOCK(); return; }
    struct lobby* L = &s_lobbies[li];
    uint8_t ext[sizeof(L->ext)], in[sizeof(L->in)];
    uint16_t el = L->ext_len, il = L->in_len;
    uint32_t fl = L->flags;
    memcpy(ext, L->ext, el);
    memcpy(in, L->in, il);
    cache_room_data(li);
    /* ROOM_DATA: room u64 | which u8 | u16 len | blob, only for what changed */
    uint8_t buf[8 + 3 + sizeof(L->ext)];
    if (el != L->ext_len || memcmp(ext, L->ext, el)) {
        uint8_t* p = psnr_put64(buf, (uint64_t)li + 1);
        *p++ = 0; p = psnr_put16(p, L->ext_len); memcpy(p, L->ext, L->ext_len); p += L->ext_len;
        out_push(PSNR_ROOM_DATA, 0, buf, (uint32_t)(p - buf));
    }
    if (il != L->in_len || memcmp(in, L->in, il)) {
        uint8_t* p = psnr_put64(buf, (uint64_t)li + 1);
        *p++ = 1; p = psnr_put16(p, L->in_len); memcpy(p, L->in, L->in_len); p += L->in_len;
        out_push(PSNR_ROOM_DATA, 0, buf, (uint32_t)(p - buf));
    }
    if (fl != L->flags) {
        uint8_t* p = psnr_put64(buf, (uint64_t)li + 1);
        *p++ = 2; p = psnr_put16(p, 4); p = psnr_put32(p, L->flags);
        out_push(PSNR_ROOM_DATA, 0, buf, (uint32_t)(p - buf));
    }
    UNLOCK();
}

static void EOS_CALL on_peer_request(const EOS_P2P_OnIncomingConnectionRequestInfo* i)
{
    EOS_P2P_AcceptConnectionOptions o = {0};
    o.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
    o.LocalUserId = s_me;
    o.RemoteUserId = i->RemoteUserId;
    o.SocketId = &s_sock;
    EOS_EResult r = p_EOS_P2P_AcceptConnection(s_p2p, &o);
    if (r != EOS_Success) printf("[eos] accept peer: %s\n", rs(r));
}

static void EOS_CALL on_peer_up(const EOS_P2P_OnPeerConnectionEstablishedInfo* i)
{
    char u[NP_EOS_USER_LEN] = {0};
    int32_t n = sizeof(u);
    p_EOS_ProductUserId_ToString(i->RemoteUserId, u, &n);
    printf("[eos %.3f] p2p %s %s (%s)\n", (double)(GetTickCount64() % 10000000) / 1000.0, u,
           i->ConnectionType == EOS_CET_Reconnection ? "reconnected" : "connected",
           i->NetworkType == EOS_NCT_DirectConnection ? "direct" : i->NetworkType == EOS_NCT_RelayedConnection ? "relayed" : "none");
}

/* ---- game lobbies (np_eos.h "Game lobbies") ---- */

static np_eos_gl_sink_fn s_gl_sink;
static struct gl {
    char              id[NP_EOS_LOBBY_LEN];
    EOS_HLobbyDetails details;   /* search result or our own copy */
    int               joined;
} s_gl[32];

static void user_str(EOS_ProductUserId u, char out[NP_EOS_USER_LEN])
{
    int32_t l = NP_EOS_USER_LEN;
    out[0] = 0;
    if (!u || p_EOS_ProductUserId_ToString(u, out, &l) != EOS_Success) out[0] = 0;
}

static struct gl* gl_find(const char* id, int create)
{
    for (int i = 0; i < 32; i++) if (s_gl[i].id[0] && !strcmp(s_gl[i].id, id)) return &s_gl[i];
    if (!create) return NULL;
    struct gl* g = NULL;
    for (int i = 0; i < 32 && !g; i++) if (!s_gl[i].id[0]) g = &s_gl[i];
    for (int i = 0; i < 32 && !g; i++) if (!s_gl[i].joined) g = &s_gl[i];   /* reuse an old search result */
    if (!g) return NULL;
    if (g->details) p_EOS_LobbyDetails_Release(g->details);
    memset(g, 0, sizeof(*g));
    snprintf(g->id, sizeof(g->id), "%s", id);
    return g;
}

static void gl_emit(np_eos_gl_event* e) { if (s_gl_sink) s_gl_sink(e); }

static void gl_packet(EOS_ProductUserId from, uint8_t channel, const uint8_t* data, uint32_t len)
{
    np_eos_gl_event e;
    memset(&e, 0, sizeof(e));
    e.type = NP_EOS_GL_PACKET;
    user_str(from, e.user);
    e.channel = channel;
    e.data = data;
    e.len = len;
    gl_emit(&e);
}

/* Fill out from details: id, owner, counts and every attribute. */
static void gl_describe(EOS_HLobbyDetails d, np_eos_globby* out)
{
    memset(out, 0, sizeof(*out));
    EOS_LobbyDetails_Info* info = NULL;
    EOS_LobbyDetails_CopyInfoOptions io = {0};
    io.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
    if (p_EOS_LobbyDetails_CopyInfo(d, &io, &info) == EOS_Success && info) {
        snprintf(out->id, sizeof(out->id), "%s", info->LobbyId ? info->LobbyId : "");
        out->max = info->MaxMembers;
        out->members = info->MaxMembers - info->AvailableSlots;
        p_EOS_LobbyDetails_Info_Release(info);
    }
    user_str(owner_of(d), out->owner);
    EOS_LobbyDetails_GetAttributeCountOptions co = {0};
    co.ApiVersion = EOS_LOBBYDETAILS_GETATTRIBUTECOUNT_API_LATEST;
    uint32_t n = p_EOS_LobbyDetails_GetAttributeCount(d, &co);
    for (uint32_t k = 0; k < n && out->nattr < NP_EOS_ATTRS; k++) {
        EOS_LobbyDetails_CopyAttributeByIndexOptions ao = {0};
        ao.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYINDEX_API_LATEST;
        ao.AttrIndex = k;
        EOS_Lobby_Attribute* a = NULL;
        if (p_EOS_LobbyDetails_CopyAttributeByIndex(d, &ao, &a) != EOS_Success || !a) continue;
        if (a->Data && a->Data->Key) {
            np_eos_attr* t = &out->attr[out->nattr++];
            snprintf(t->key, sizeof(t->key), "%s", a->Data->Key);
            if (a->Data->ValueType == EOS_AT_INT64) { t->is_num = 1; t->num = a->Data->Value.AsInt64; }
            else if (a->Data->ValueType == EOS_AT_STRING && a->Data->Value.AsUtf8)
                snprintf(t->str, sizeof(t->str), "%s", a->Data->Value.AsUtf8);
        }
        p_EOS_Lobby_Attribute_Release(a);
    }
}

static int gl_refresh(struct gl* g)
{
    EOS_Lobby_CopyLobbyDetailsHandleOptions o = {0};
    o.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
    o.LobbyId = g->id;
    o.LocalUserId = s_me;
    EOS_HLobbyDetails d = NULL;
    if (p_EOS_Lobby_CopyLobbyDetailsHandle(s_lobby, &o, &d) != EOS_Success) return 0;
    if (g->details) p_EOS_LobbyDetails_Release(g->details);
    g->details = d;
    return 1;
}

typedef struct { void* tag; int type; char lobby[NP_EOS_LOBBY_LEN]; EOS_HLobbySearch search; } gl_req;

static gl_req* gl_req_new(void* tag, int type, const char* lobby)
{
    gl_req* r = (gl_req*)calloc(1, sizeof(gl_req));
    r->tag = tag;
    r->type = type;
    if (lobby) snprintf(r->lobby, sizeof(r->lobby), "%s", lobby);
    return r;
}

static void gl_done(gl_req* r, int ok)
{
    np_eos_gl_event e;
    memset(&e, 0, sizeof(e));
    e.type = r->type;
    e.tag = r->tag;
    e.ok = ok;
    snprintf(e.lobby, sizeof(e.lobby), "%s", r->lobby);
    gl_emit(&e);
    free(r);
}

static void EOS_CALL gl_on_updated(const EOS_Lobby_UpdateLobbyCallbackInfo* i)
{
    gl_req* r = (gl_req*)i->ClientData;
    LOCK();
    if (i->ResultCode != EOS_Success) printf("[eos] game lobby update: %s\n", rs(i->ResultCode));
    struct gl* g = gl_find(r->lobby, 0);
    if (g) gl_refresh(g);
    /* CREATED/JOINED reach the caller only once the attributes are in. */
    gl_done(r, i->ResultCode == EOS_Success);
    UNLOCK();
}

static EOS_EResult gl_apply(const char* lobby, const np_eos_attr* a, int n, int member, const char* kind, gl_req* r)
{
    EOS_Lobby_UpdateLobbyModificationOptions mo = {0};
    mo.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
    mo.LocalUserId = s_me;
    mo.LobbyId = lobby;
    EOS_HLobbyModification m = NULL;
    EOS_EResult res = p_EOS_Lobby_UpdateLobbyModification(s_lobby, &mo, &m);
    if (res != EOS_Success) return res;
    if (kind) add_attr(m, 0, "KIND", kind, 0, 0);
    for (int k = 0; k < n; k++) {
        res = add_attr(m, member, a[k].key, a[k].str, a[k].num, a[k].is_num);
        if (res != EOS_Success) printf("[eos] attribute %s: %s\n", a[k].key, rs(res));
    }
    EOS_Lobby_UpdateLobbyOptions uo = {0};
    uo.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
    uo.LobbyModificationHandle = m;
    p_EOS_Lobby_UpdateLobby(s_lobby, &uo, r, gl_on_updated);
    p_EOS_LobbyModification_Release(m);
    return EOS_Success;
}

/* Attributes to apply once the lobby exists. */
typedef struct { gl_req* r; np_eos_attr a[NP_EOS_ATTRS]; int n; char kind[32]; } gl_create_ctx;

static void EOS_CALL gl_on_created(const EOS_Lobby_CreateLobbyCallbackInfo* i)
{
    gl_create_ctx* c = (gl_create_ctx*)i->ClientData;
    LOCK();
    struct gl* g = i->ResultCode == EOS_Success ? gl_find(i->LobbyId, 1) : NULL;
    if (!g) {
        printf("[eos] create game lobby: %s\n", rs(i->ResultCode));
        gl_done(c->r, 0);
    } else {
        g->joined = 1;
        snprintf(c->r->lobby, sizeof(c->r->lobby), "%s", i->LobbyId);
        printf("[eos] created game lobby %s (%s)\n", i->LobbyId, c->kind);
        if (gl_apply(i->LobbyId, c->a, c->n, 0, c->kind, c->r) != EOS_Success) gl_done(c->r, 0);
    }
    UNLOCK();
    free(c);
}

static void EOS_CALL gl_on_found(const EOS_LobbySearch_FindCallbackInfo* i)
{
    gl_req* r = (gl_req*)i->ClientData;
    LOCK();
    uint32_t n = 0;
    if (i->ResultCode == EOS_Success) {
        EOS_LobbySearch_GetSearchResultCountOptions co = {0};
        co.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
        n = p_EOS_LobbySearch_GetSearchResultCount(r->search, &co);
    } else if (i->ResultCode != EOS_NotFound) {
        printf("[eos] game lobby search: %s\n", rs(i->ResultCode));
    }
    np_eos_globby* list = (np_eos_globby*)calloc(n ? n : 1, sizeof(np_eos_globby));
    uint32_t m = 0;
    for (uint32_t k = 0; k < n; k++) {
        EOS_LobbySearch_CopySearchResultByIndexOptions ro = {0};
        ro.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
        ro.LobbyIndex = k;
        EOS_HLobbyDetails d = NULL;
        if (p_EOS_LobbySearch_CopySearchResultByIndex(r->search, &ro, &d) != EOS_Success || !d) continue;
        gl_describe(d, &list[m]);
        struct gl* g = list[m].id[0] ? gl_find(list[m].id, 1) : NULL;
        if (g && !g->joined) {
            if (g->details) p_EOS_LobbyDetails_Release(g->details);
            g->details = d;          /* kept for a later join */
        } else {
            p_EOS_LobbyDetails_Release(d);
        }
        m++;
    }
    p_EOS_LobbySearch_Release(r->search);
    np_eos_gl_event e;
    memset(&e, 0, sizeof(e));
    e.type = NP_EOS_GL_FOUND;
    e.tag = r->tag;
    e.ok = i->ResultCode == EOS_Success || i->ResultCode == EOS_NotFound;
    e.list = list;
    e.n = m;
    gl_emit(&e);
    free(list);
    free(r);
    UNLOCK();
}

static void EOS_CALL gl_on_join(const EOS_Lobby_JoinLobbyCallbackInfo* i)
{
    gl_req* r = (gl_req*)i->ClientData;
    LOCK();
    struct gl* g = gl_find(r->lobby, 0);
    if (i->ResultCode != EOS_Success || !g) {
        printf("[eos] join game lobby: %s\n", rs(i->ResultCode));
        gl_done(r, 0);
    } else {
        g->joined = 1;
        gl_refresh(g);
        printf("[eos] joined game lobby %s\n", r->lobby);
        gl_done(r, 1);
    }
    UNLOCK();
}

static void EOS_CALL gl_on_join_id(const EOS_Lobby_JoinLobbyByIdCallbackInfo* i)
{
    gl_req* r = (gl_req*)i->ClientData;
    LOCK();
    struct gl* g = i->ResultCode == EOS_Success ? gl_find(r->lobby, 1) : NULL;
    if (!g) {
        printf("[eos] join game lobby %s by id: %s\n", r->lobby, rs(i->ResultCode));
        gl_done(r, 0);
    } else {
        g->joined = 1;
        gl_refresh(g);
        printf("[eos] joined game lobby %s by id\n", r->lobby);
        gl_done(r, 1);
    }
    UNLOCK();
}

static void EOS_CALL gl_on_left(const EOS_Lobby_LeaveLobbyCallbackInfo* i)
{
    (void)i;
}

static void EOS_CALL gl_on_member_status(const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* i)
{
    LOCK();
    struct gl* g = gl_find(i->LobbyId, 0);
    if (g && g->joined) {
        gl_refresh(g);
        np_eos_gl_event e;
        memset(&e, 0, sizeof(e));
        e.type = NP_EOS_GL_MEMBER;
        snprintf(e.lobby, sizeof(e.lobby), "%s", i->LobbyId);
        user_str(i->TargetUserId, e.user);
        e.status = (int)i->CurrentStatus;
        if (e.status == EOS_LMS_CLOSED || (e.status == EOS_LMS_KICKED && i->TargetUserId == s_me)) g->joined = 0;
        gl_emit(&e);
    }
    UNLOCK();
}

static void EOS_CALL gl_on_lobby_update(const EOS_Lobby_LobbyUpdateReceivedCallbackInfo* i)
{
    LOCK();
    struct gl* g = gl_find(i->LobbyId, 0);
    if (g && g->joined && gl_refresh(g)) {
        np_eos_gl_event e;
        memset(&e, 0, sizeof(e));
        e.type = NP_EOS_GL_LOBBY;
        snprintf(e.lobby, sizeof(e.lobby), "%s", i->LobbyId);
        gl_emit(&e);
    }
    UNLOCK();
}

void np_eos_gl_sink(np_eos_gl_sink_fn fn) { LOCK(); s_gl_sink = fn; UNLOCK(); }

int np_eos_gl_me(char out[NP_EOS_USER_LEN])
{
    LOCK();
    int ok = s_ok;
    if (ok) user_str(s_me, out); else out[0] = 0;
    UNLOCK();
    return ok && out[0];
}

static void drain_p2p(void);
void np_eos_gl_tick(void)
{
    if (!s_ok) return;   /* not while a login holds the lock */
    LOCK();
    if (s_ok) { p_EOS_Platform_Tick(s_plat); drain_p2p(); }
    UNLOCK();
}

int np_eos_gl_create(const char* kind, uint32_t max, const np_eos_attr* a, int n, const char* id, void* tag)
{
    LOCK();
    if (!s_ok) { UNLOCK(); return -1; }
    gl_create_ctx* c = (gl_create_ctx*)calloc(1, sizeof(gl_create_ctx));
    c->r = gl_req_new(tag, NP_EOS_GL_CREATED, NULL);
    c->n = n < NP_EOS_ATTRS ? n : NP_EOS_ATTRS;
    memcpy(c->a, a, sizeof(np_eos_attr) * (size_t)c->n);
    snprintf(c->kind, sizeof(c->kind), "%s", kind);
    EOS_Lobby_CreateLobbyOptions o = {0};
    o.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
    o.LocalUserId = s_me;
    o.MaxLobbyMembers = max ? (max > EOS_LOBBY_MAX_LOBBY_MEMBERS ? EOS_LOBBY_MAX_LOBBY_MEMBERS : max) : 12;
    o.PermissionLevel = EOS_LPL_PUBLICADVERTISED;
    o.bPresenceEnabled = EOS_FALSE;
    o.bAllowInvites = EOS_TRUE;
    o.BucketId = kind;
    char lid[33];
    if (!id) random_lobby_id(lid);
    o.LobbyId = id ? id : lid;
    o.bEnableJoinById = EOS_TRUE;
    p_EOS_Lobby_CreateLobby(s_lobby, &o, c, gl_on_created);
    UNLOCK();
    return 0;
}

static void search_eq(EOS_HLobbySearch s, const char* key, const char* str, int64_t num, int is_num)
{
    EOS_Lobby_AttributeData d = {0};
    d.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    d.Key = key;
    if (is_num) { d.ValueType = EOS_AT_INT64; d.Value.AsInt64 = num; }
    else        { d.ValueType = EOS_AT_STRING; d.Value.AsUtf8 = str; }
    EOS_LobbySearch_SetParameterOptions po = {0};
    po.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
    po.Parameter = &d;
    po.ComparisonOp = EOS_CO_EQUAL;
    p_EOS_LobbySearch_SetParameter(s, &po);
}

int np_eos_gl_search(const char* kind, const np_eos_attr* eq, int n, uint32_t max_results, void* tag)
{
    LOCK();
    if (!s_ok) { UNLOCK(); return -1; }
    gl_req* r = gl_req_new(tag, NP_EOS_GL_FOUND, NULL);
    EOS_Lobby_CreateLobbySearchOptions so = {0};
    so.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    so.MaxResults = max_results && max_results < EOS_LOBBY_MAX_SEARCH_RESULTS ? max_results : EOS_LOBBY_MAX_SEARCH_RESULTS;
    if (p_EOS_Lobby_CreateLobbySearch(s_lobby, &so, &r->search) != EOS_Success) { free(r); UNLOCK(); return -1; }
    search_eq(r->search, "KIND", kind, 0, 0);
    for (int k = 0; k < n; k++) search_eq(r->search, eq[k].key, eq[k].str, eq[k].num, eq[k].is_num);
    EOS_LobbySearch_FindOptions fo = {0};
    fo.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    fo.LocalUserId = s_me;
    p_EOS_LobbySearch_Find(r->search, &fo, r, gl_on_found);
    UNLOCK();
    return 0;
}

int np_eos_gl_join(const char* lobby, void* tag)
{
    LOCK();
    struct gl* g = s_ok ? gl_find(lobby, 0) : NULL;
    if (!g || !g->details) { UNLOCK(); return -1; }
    gl_req* r = gl_req_new(tag, NP_EOS_GL_JOINED, lobby);
    EOS_Lobby_JoinLobbyOptions o = {0};
    o.ApiVersion = EOS_LOBBY_JOINLOBBY_API_LATEST;
    o.LobbyDetailsHandle = g->details;
    o.LocalUserId = s_me;
    o.bPresenceEnabled = EOS_FALSE;
    p_EOS_Lobby_JoinLobby(s_lobby, &o, r, gl_on_join);
    UNLOCK();
    return 0;
}

int np_eos_gl_join_id(const char* lobby, void* tag)
{
    LOCK();
    if (!s_ok) { UNLOCK(); return -1; }
    gl_req* r = gl_req_new(tag, NP_EOS_GL_JOINED, lobby);
    EOS_Lobby_JoinLobbyByIdOptions o = {0};
    o.ApiVersion = EOS_LOBBY_JOINLOBBYBYID_API_LATEST;
    o.LobbyId = r->lobby;
    o.LocalUserId = s_me;
    o.bPresenceEnabled = EOS_FALSE;
    p_EOS_Lobby_JoinLobbyById(s_lobby, &o, r, gl_on_join_id);
    UNLOCK();
    return 0;
}

int np_eos_gl_leave(const char* lobby)
{
    LOCK();
    struct gl* g = s_ok ? gl_find(lobby, 0) : NULL;
    if (!g || !g->joined) { UNLOCK(); return -1; }
    g->joined = 0;
    EOS_Lobby_LeaveLobbyOptions o = {0};
    o.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
    o.LocalUserId = s_me;
    o.LobbyId = g->id;
    p_EOS_Lobby_LeaveLobby(s_lobby, &o, NULL, gl_on_left);
    printf("[eos] left game lobby %s\n", g->id);
    UNLOCK();
    return 0;
}

int np_eos_gl_set(const char* lobby, const np_eos_attr* a, int n, int member, void* tag)
{
    LOCK();
    struct gl* g = s_ok ? gl_find(lobby, 0) : NULL;
    if (!g || !g->joined) { UNLOCK(); return -1; }
    gl_req* r = gl_req_new(tag, NP_EOS_GL_UPDATED, lobby);
    EOS_EResult res = gl_apply(lobby, a, n, member, NULL, r);
    if (res != EOS_Success) { printf("[eos] game lobby attributes: %s\n", rs(res)); free(r); UNLOCK(); return -1; }
    UNLOCK();
    return 0;
}

int np_eos_gl_info(const char* lobby, np_eos_globby* out, char (*members)[NP_EOS_USER_LEN], uint32_t cap, uint32_t* n)
{
    LOCK();
    struct gl* g = s_ok ? gl_find(lobby, 0) : NULL;
    if (!g || !g->details || (g->joined && !gl_refresh(g))) { UNLOCK(); return 0; }
    if (out) gl_describe(g->details, out);
    if (members && n) {
        uint32_t c = member_count(g->details);
        *n = 0;
        for (uint32_t k = 0; k < c && *n < cap; k++) user_str(member_at(g->details, k), members[(*n)++]);
    }
    UNLOCK();
    return 1;
}

int np_eos_gl_member_attr(const char* lobby, const char* user, const char* key, char* out, size_t cap)
{
    LOCK();
    struct gl* g = s_ok ? gl_find(lobby, 0) : NULL;
    int ok = 0;
    if (g && g->details) {
        EOS_ProductUserId u = p_EOS_ProductUserId_FromString(user);
        ok = u && get_attr(g->details, u, key, out, cap, NULL);
    }
    UNLOCK();
    return ok;
}

int np_eos_gl_send(const char* user, uint8_t channel, const void* data, uint32_t len, int reliable)
{
    LOCK();
    EOS_ProductUserId u = s_ok ? p_EOS_ProductUserId_FromString(user) : NULL;
    EOS_EResult r = u ? p2p_send_to(u, channel, data, len, reliable) : EOS_InvalidUser;
    UNLOCK();
    return r == EOS_Success ? 0 : -1;
}

/* Move arrived P2P packets into the queues. */
static void drain_p2p(void)
{
    for (int guard = 0; guard < 256; guard++) {
        EOS_P2P_GetNextReceivedPacketSizeOptions so = {0};
        so.ApiVersion = EOS_P2P_GETNEXTRECEIVEDPACKETSIZE_API_LATEST;
        so.LocalUserId = s_me;
        uint32_t size = 0;
        if (p_EOS_P2P_GetNextReceivedPacketSize(s_p2p, &so, &size) != EOS_Success) return;
        uint8_t* buf = (uint8_t*)malloc(size ? size : 1);
        EOS_P2P_ReceivePacketOptions ro = {0};
        ro.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
        ro.LocalUserId = s_me;
        ro.MaxDataSizeBytes = size;
        EOS_ProductUserId from = NULL;
        EOS_P2P_SocketId sock;
        uint8_t channel = 0;
        uint32_t got = 0;
        if (p_EOS_P2P_ReceivePacket(s_p2p, &ro, &from, &sock, &channel, buf, &got) != EOS_Success) { free(buf); return; }
        if (channel >= 2) {
            gl_packet(from, channel, buf, got);
            free(buf);
            continue;
        }
        uint16_t id = user_index(from);
        if (channel == 0) {
            if (s_dg_n < DGRAM_MAX && got <= DGRAM_LEN) {
                int k = (s_dg_head + s_dg_n++) % DGRAM_MAX;
                s_dg[k].from = id;
                s_dg[k].len = (uint16_t)got;
                memcpy(s_dg[k].data, buf, got);
            }
        } else if (channel == 1 && got >= 1) {
            int li = joined_lobby();
            if (li >= 0) {
                /* ROOM_MSG: room u64 | from u16 | to u16 | len u16 | bytes */
                uint32_t l = got - 1;
                uint8_t* m = (uint8_t*)malloc(14 + l);
                uint8_t* p = psnr_put64(m, (uint64_t)li + 1);
                p = psnr_put16(p, id);
                p = psnr_put16(p, buf[0] ? me_id() : 0);
                p = psnr_put16(p, (uint16_t)l);
                memcpy(p, buf + 1, l);
                out_push(PSNR_ROOM_MSG, 0, m, 14 + l);
                free(m);
            }
        }
        free(buf);
    }
}

/* MEMBER_JOINED once the newcomer's NAME is in, or after JOIN_WAIT_MS. */
static void flush_waiting(void)
{
    ULONGLONG now = GetTickCount64();
    for (int k = 0; k < 16; k++) {
        if (!s_wait[k].id) continue;
        int li = s_wait[k].lobby;
        char name[64];
        refresh(li);
        if (get_attr(s_lobbies[li].details, user_at(s_wait[k].id), "NAME", name, sizeof(name), NULL) ||
            now - s_wait[k].since > JOIN_WAIT_MS) {
            push_member_joined(li, s_wait[k].id);
            s_wait[k].id = 0;
        }
    }
}

int np_eos_poll(psnr_msg* out)
{
    LOCK();
    if (!s_ok) { UNLOCK(); return 0; }
    if (!s_out_n) {
        p_EOS_Platform_Tick(s_plat);
        drain_p2p();
        flush_waiting();
    }
    if (!s_out_n) { UNLOCK(); return 0; }
    *out = s_out[s_out_head];
    s_out_head = (s_out_head + 1) % OUT_MAX;
    s_out_n--;
    UNLOCK();
    return 1;
}

int np_eos_p2p_send(const void* buf, uint32_t len, const uint8_t ip[4], uint16_t port)
{
    (void)port;
    LOCK();
    EOS_ProductUserId to = s_ok ? user_at((uint16_t)(ip[2] << 8 | ip[3])) : NULL;
    EOS_EResult r = to ? p2p_send_to(to, 0, buf, len, 0) : EOS_InvalidUser;
    UNLOCK();
    return r == EOS_Success ? 0 : -1;
}

int np_eos_p2p_pending(void)
{
    LOCK();
    if (s_ok && !s_dg_n) drain_p2p();
    int n = s_dg_n;
    UNLOCK();
    return n > 0;
}

int np_eos_p2p_recv(void* buf, uint32_t cap, uint8_t ip[4], uint16_t* port)
{
    LOCK();
    if (s_ok && !s_dg_n) drain_p2p();
    if (!s_dg_n) { UNLOCK(); return -1; }
    int k = s_dg_head;
    s_dg_head = (s_dg_head + 1) % DGRAM_MAX;
    s_dg_n--;
    uint32_t n = s_dg[k].len < cap ? s_dg[k].len : cap;
    memcpy(buf, s_dg[k].data, n);
    vip(s_dg[k].from, ip);
    *port = np_psnr_p2p_port();
    UNLOCK();
    return (int)n;
}

/* ---- login ---- */

static volatile int s_step;       /* 0 waiting, 1 done, -1 failed */
static EOS_ContinuanceToken s_cont;

static void EOS_CALL on_device_id(const EOS_Connect_CreateDeviceIdCallbackInfo* i)
{
    if (i->ResultCode == EOS_Success || i->ResultCode == EOS_DuplicateNotAllowed) s_step = 1;
    else { printf("[eos] create device id: %s\n", rs(i->ResultCode)); s_step = -1; }
}

static void EOS_CALL on_delete_device_id(const EOS_Connect_DeleteDeviceIdCallbackInfo* i)
{
    /* NotFound just means there was no stored ID yet. */
    if (i->ResultCode != EOS_Success && i->ResultCode != EOS_NotFound)
        printf("[eos] delete device id: %s\n", rs(i->ResultCode));
    s_step = 1;
}

static void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo* i)
{
    if (i->ResultCode == EOS_Success) { s_me = i->LocalUserId; s_step = 1; }
    else if (i->ResultCode == EOS_InvalidUser && i->ContinuanceToken) { s_cont = i->ContinuanceToken; s_step = 2; }
    else { printf("[eos] login: %s\n", rs(i->ResultCode)); s_step = -1; }
}

static void EOS_CALL on_create_user(const EOS_Connect_CreateUserCallbackInfo* i)
{
    if (i->ResultCode == EOS_Success) { s_me = i->LocalUserId; s_step = 1; }
    else { printf("[eos] create user: %s\n", rs(i->ResultCode)); s_step = -1; }
}

/* Tick until a callback sets s_step, or until the deadline. */
static int run_until(ULONGLONG until)
{
    while (!s_step && GetTickCount64() < until) {
        p_EOS_Platform_Tick(s_plat);
        Sleep(10);
    }
    return s_step;
}

int np_eos_configured(void)
{
    return load_config();
}

int np_eos_connected(void)
{
    return s_ok;
}

int np_eos_connect(const char* comm_id, const char* online_id)
{
    /* One login at a time; after a failure (no network yet, Epic slow to
       answer) the next try waits 20 s. Callers on other threads see -1 at
       once instead of waiting on the lock for the whole login. */
    if (s_ok) return 0;
    if (s_platform_failed || GetTickCount64() < s_retry_at) return -1;
    if (InterlockedCompareExchange(&s_busy, 1, 0)) return -1;
    LOCK();
    if (s_ok) { UNLOCK(); s_busy = 0; return 0; }
    if (s_plat) goto login;
    if (!load_config() || !load_sdk()) { s_platform_failed = 1; UNLOCK(); s_busy = 0; return -1; }
    snprintf(s_comm, sizeof(s_comm), "%s", comm_id ? comm_id : "");
    snprintf(s_sock.SocketName, sizeof(s_sock.SocketName), "PS3RECOMP");
    s_sock.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;

    EOS_InitializeOptions io = {0};
    io.ApiVersion = EOS_INITIALIZE_API_LATEST;
    io.ProductName = "ps3recomp";
    io.ProductVersion = "1.0";
    EOS_EResult r = p_EOS_Initialize(&io);
    if (r != EOS_Success && r != EOS_AlreadyConfigured) {
        printf("[eos] initialize: %s\n", rs(r));
        s_platform_failed = 1;
        UNLOCK();
        s_busy = 0;
        return -1;
    }
    /* The SDK's own warnings and errors (PS3_NET_EOS_LOG=1: everything). */
    {
        const char* lv = getenv("PS3_NET_EOS_LOG");
        p_EOS_Logging_SetCallback(on_sdk_log);
        p_EOS_Logging_SetLogLevel(EOS_LC_ALL_CATEGORIES,
            lv && *lv && strcmp(lv, "0") ? EOS_LOG_Verbose : EOS_LOG_Warning);
    }
    EOS_Platform_Options po = {0};
    po.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    po.ProductId = s_cfg[K_PRODUCT];
    po.SandboxId = s_cfg[K_SANDBOX];
    po.DeploymentId = s_cfg[K_DEPLOYMENT];
    po.ClientCredentials.ClientId = s_cfg[K_CLIENT];
    po.ClientCredentials.ClientSecret = s_cfg[K_SECRET];
    po.Flags = EOS_PF_DISABLE_OVERLAY;
    s_plat = p_EOS_Platform_Create(&po);
    if (!s_plat) { printf("[eos] platform create failed (check the IDs)\n"); s_platform_failed = 1; UNLOCK(); s_busy = 0; return -1; }
    s_conn = p_EOS_Platform_GetConnectInterface(s_plat);
    s_lobby = p_EOS_Platform_GetLobbyInterface(s_plat);
    s_p2p = p_EOS_Platform_GetP2PInterface(s_plat);

login:;
    ULONGLONG until = GetTickCount64() + 15000;
    /* PS3_NET_EOS_FRESH_DEVICE=1: drop this PC's stored device ID and make a
       new one, so a second instance on the same PC logs in as a different
       EOS user (the store is per Windows user, shared by all instances).
       Instances already logged in keep their session. */
    const char* fresh = getenv("PS3_NET_EOS_FRESH_DEVICE");
    if (fresh && *fresh && strcmp(fresh, "0")) {
        EOS_Connect_DeleteDeviceIdOptions ddo = {0};
        ddo.ApiVersion = EOS_CONNECT_DELETEDEVICEID_API_LATEST;
        s_step = 0;
        p_EOS_Connect_DeleteDeviceId(s_conn, &ddo, NULL, on_delete_device_id);
        run_until(until);
        printf("[eos] fresh device id requested\n");
    }
    EOS_Connect_CreateDeviceIdOptions dio = {0};
    dio.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
    dio.DeviceModel = "PC";
    s_step = 0;
    p_EOS_Connect_CreateDeviceId(s_conn, &dio, NULL, on_device_id);
    if (run_until(until) != 1) goto fail;

    EOS_Connect_Credentials cr = {0};
    cr.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
    cr.Type = EOS_ECT_DEVICEID_ACCESS_TOKEN;
    cr.Token = NULL;
    EOS_Connect_UserLoginInfo uli = {0};
    uli.ApiVersion = EOS_CONNECT_USERLOGININFO_API_LATEST;
    uli.DisplayName = online_id;
    EOS_Connect_LoginOptions lo = {0};
    lo.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
    lo.Credentials = &cr;
    lo.UserLoginInfo = &uli;
    s_step = 0;
    p_EOS_Connect_Login(s_conn, &lo, NULL, on_login);
    int st = run_until(until);
    if (st == 2) {
        EOS_Connect_CreateUserOptions co = {0};
        co.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
        co.ContinuanceToken = s_cont;
        s_step = 0;
        p_EOS_Connect_CreateUser(s_conn, &co, NULL, on_create_user);
        st = run_until(until);
    }
    if (st != 1 || !s_me) goto fail;

    EOS_P2P_AddNotifyPeerConnectionRequestOptions pr = {0};
    pr.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONREQUEST_API_LATEST;
    pr.LocalUserId = s_me;
    pr.SocketId = &s_sock;
    p_EOS_P2P_AddNotifyPeerConnectionRequest(s_p2p, &pr, NULL, on_peer_request);
    EOS_P2P_AddNotifyPeerConnectionEstablishedOptions pe = {0};
    pe.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONESTABLISHED_API_LATEST;
    pe.LocalUserId = s_me;
    pe.SocketId = &s_sock;
    p_EOS_P2P_AddNotifyPeerConnectionEstablished(s_p2p, &pe, NULL, on_peer_up);
    EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions ms = {0};
    ms.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
    p_EOS_Lobby_AddNotifyLobbyMemberStatusReceived(s_lobby, &ms, NULL, on_member_status);
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions lu = {0};
    lu.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    p_EOS_Lobby_AddNotifyLobbyUpdateReceived(s_lobby, &lu, NULL, on_lobby_update);
    p_EOS_Lobby_AddNotifyLobbyMemberStatusReceived(s_lobby, &ms, NULL, gl_on_member_status);
    p_EOS_Lobby_AddNotifyLobbyUpdateReceived(s_lobby, &lu, NULL, gl_on_lobby_update);

    s_ok = 1;
    user_index(s_me);
    {
        /* Print the product user ID: two instances on one PC must show different ones. */
        char puid[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = "?";
        int32_t pl = sizeof(puid);
        p_EOS_ProductUserId_ToString(s_me, puid, &pl);
        printf("[eos] logged in as \"%s\" (%s), member id %u, puid %s\n", online_id, s_comm, me_id(), puid);
    }
    UNLOCK();
    s_busy = 0;
    return 0;
fail:
    printf("[eos] login did not complete -- trying again in 20 s\n");
    s_retry_at = GetTickCount64() + 20000;
    UNLOCK();
    s_busy = 0;
    return -1;
}

#endif /* PS3_EOS_HAVE_SDK */

#else
typedef int np_eos_disabled;
#endif /* PS3_ENABLE_EOS */
