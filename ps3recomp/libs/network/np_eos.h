/*
 * ps3recomp - an optional Epic Online Services backend for np_psnr
 *
 * Built only with the CMake option PORT_ENABLE_EOS (PS3_ENABLE_EOS). It
 * speaks the same messages as a psnr server (psnr/psnr.h) so sceNpMatching2
 * and sysNet need no EOS knowledge:
 *   - Connect: device-ID login, one per process
 *   - Lobby:   CREATE_ROOM / SEARCH / JOIN / LEAVE / KICK / SET_ROOM_DATA
 *   - P2P:     ROOM_MESSAGE (channel 1) and the title's P2P datagrams (channel 0)
 *
 * Peers get virtual addresses 10.77.0.N (N = their member id); sysNet sends
 * datagrams for those through np_eos_p2p_send and takes arriving ones from
 * np_eos_p2p_recv.
 *
 * Credentials (never in the source): env EOS_PRODUCT_ID, EOS_SANDBOX_ID,
 * EOS_DEPLOYMENT_ID, EOS_CLIENT_ID, EOS_CLIENT_SECRET, else eos.ini next to
 * the exe (same keys, key=value). PS3_NET_EOS=0 turns the backend off.
 * The SDK DLL (EOSSDK-Win64-Shipping.dll) is loaded at run time; without it,
 * or without the SDK headers at build time, EOS stays off and psnr applies.
 */
#ifndef PS3RECOMP_NP_EOS_H
#define PS3RECOMP_NP_EOS_H

#include "psnr/psnr.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Credentials present, not disabled, and the SDK compiled in. */
int      np_eos_configured(void);
/* Log in (once). 0 if logged in. */
int      np_eos_connect(const char* comm_id, const char* online_id);
int      np_eos_connected(void);
/* Queue a psnr-format request; the reply comes from np_eos_poll. 0 if not sent. */
uint32_t np_eos_send(uint8_t type, const void* body, uint32_t len);
/* Tick EOS; 1 and *out filled (data malloc'd, psnr_msg_free frees it), 0 none. */
int      np_eos_poll(psnr_msg* out);

/* 10.77.x.x: a peer reached through EOS P2P. */
static inline int np_eos_is_virtual(const uint8_t ip[4]) { return ip[0] == 10 && ip[1] == 77; }
int      np_eos_p2p_send(const void* buf, uint32_t len, const uint8_t ip[4], uint16_t port);
/* Length of the next datagram (copied, truncated to cap), -1 if none. */
int      np_eos_p2p_recv(void* buf, uint32_t cap, uint8_t ip[4], uint16_t* port);
int      np_eos_p2p_pending(void);

/* ---- Game lobbies: EOS lobbies for a port's own matchmaking ----
 * For titles that matchmake through their own servers (Medius, say) and
 * have a stand-in for them in the port. They are separate from the NP
 * rooms above (they carry no PS3COMM attribute, so room searches skip
 * them) and use P2P channels 2 and up.
 *
 * Everything is asynchronous. Results, membership changes and arriving
 * packets go to the sink, which runs inside the EOS tick with the backend's
 * lock held: copy what it needs and return; call nothing here from it. The
 * tick runs from np_eos_gl_tick and from np_eos_poll. */
#define NP_EOS_USER_LEN  40
#define NP_EOS_LOBBY_LEN 64
#define NP_EOS_ATTRS     24

typedef struct {
    char    key[24];
    char    str[520];     /* "" for a number */
    int64_t num;
    int     is_num;
} np_eos_attr;

typedef struct {
    char        id[NP_EOS_LOBBY_LEN];
    char        owner[NP_EOS_USER_LEN];
    uint32_t    members, max;
    int         nattr;
    np_eos_attr attr[NP_EOS_ATTRS];
} np_eos_globby;

enum {
    NP_EOS_GL_CREATED = 1,   /* ok, lobby */
    NP_EOS_GL_FOUND,         /* ok, list/n */
    NP_EOS_GL_JOINED,        /* ok, lobby */
    NP_EOS_GL_UPDATED,       /* ok, lobby */
    NP_EOS_GL_MEMBER,        /* lobby, user, status: 0 joined 1 left 2 disconnected 3 kicked 4 promoted 5 closed */
    NP_EOS_GL_LOBBY,         /* lobby: its attributes changed */
    NP_EOS_GL_PACKET         /* user, channel, data/len */
};

typedef struct {
    int                  type;
    void*                tag;
    int                  ok;
    char                 lobby[NP_EOS_LOBBY_LEN];
    char                 user[NP_EOS_USER_LEN];
    int                  status;
    uint8_t              channel;
    const uint8_t*       data;
    uint32_t             len;
    const np_eos_globby* list;
    uint32_t             n;
} np_eos_gl_event;

typedef void (*np_eos_gl_sink_fn)(const np_eos_gl_event* e);

void np_eos_gl_sink(np_eos_gl_sink_fn fn);
/* This player's product user ID; 0 if not logged in. */
int  np_eos_gl_me(char out[NP_EOS_USER_LEN]);
void np_eos_gl_tick(void);
/* Lobby attribute "KIND" = kind; attrs added after creation. 0 if started.
 * id (4-60 letters and digits) names the lobby; creating fails if a lobby
 * with that id exists. NULL: a random id. */
int  np_eos_gl_create(const char* kind, uint32_t max, const np_eos_attr* a, int n, const char* id, void* tag);
/* Lobbies with KIND = kind and every attribute in eq equal. */
int  np_eos_gl_search(const char* kind, const np_eos_attr* eq, int n, uint32_t max_results, void* tag);
/* A lobby from an earlier search. */
int  np_eos_gl_join(const char* lobby, void* tag);
/* A lobby by its id (no search needed). Answers NP_EOS_GL_JOINED. */
int  np_eos_gl_join_id(const char* lobby, void* tag);
int  np_eos_gl_leave(const char* lobby);
/* Lobby attributes (owner only), or with member=1 this player's member attributes. */
int  np_eos_gl_set(const char* lobby, const np_eos_attr* a, int n, int member, void* tag);
/* A joined lobby now: info, and up to cap member IDs. 0 if unknown. */
int  np_eos_gl_info(const char* lobby, np_eos_globby* out, char (*members)[NP_EOS_USER_LEN], uint32_t cap, uint32_t* n);
/* A member attribute of a joined lobby; 1 if present. */
int  np_eos_gl_member_attr(const char* lobby, const char* user, const char* key, char* out, size_t cap);
int  np_eos_gl_send(const char* user, uint8_t channel, const void* data, uint32_t len, int reliable);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_NP_EOS_H */
