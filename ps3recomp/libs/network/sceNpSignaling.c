/*
 * ps3recomp - sceNpSignaling HLE implementation
 *
 * Offline stub. Init/term and context management work.
 * Connection operations return NOT_CONNECTED.
 */

#include "sceNpSignaling.h"
#include <stdio.h>
#include <string.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */
#include "../system/cellSysutil.h"
#include "np_psnr.h"
#include <stdlib.h>

/* Online: sceNpInit brings signaling up on a real PS3 (titles call CreateCtx
 * without sceNpSignalingInit), and a peer connection counts as established at
 * once. The peer's address is the lobby host (PS3_NET_HOSTS) and the game's
 * traffic itself travels through DME, so ACTIVE is all the title waits for. */
typedef struct { int in_use; u32 ctx; char peer[20]; } SignalingConn;
static SignalingConn s_conn[SCE_NP_SIGNALING_CONN_MAX];

static u32 peer_ip(void)
{
    const char* h = getenv("PS3_NET_HOSTS");    /* "*=a.b.c.d" */
    const char* eq = h ? strchr(h, '=') : NULL;
    unsigned a, b, c, d;
    if (eq && sscanf(eq + 1, "%u.%u.%u.%u", &a, &b, &c, &d) == 4)
        return (a << 24) | (b << 16) | (c << 8) | d;
    return 0x7F000001;
}

/* Internal state */

static int s_initialized = 0;

typedef struct {
    int in_use;
    SceNpSignalingHandler handler;
    void* handlerArg;
} SignalingCtx;

static SignalingCtx s_ctx[SCE_NP_SIGNALING_CTX_MAX];

static void sig_event(u32 ctx, u32 conn, u32 event)
{
    u32 opd = (u32)(uintptr_t)s_ctx[ctx].handler;
    printf("[sceNpSignaling] event ctx=%u conn=%u ev=%u -> handler 0x%08X\n", ctx, conn, event, opd);
    if (!opd) return;
    const u64 args[8] = { ctx, conn, event, 0, (u32)(uintptr_t)s_ctx[ctx].handlerArg, 0, 0, 0 };
    cellSysutilQueueGuestCallbackArgs(opd, args);
}


/* Lifecycle */

s32 sceNpSignalingInit(void)
{
    printf("[sceNpSignaling] Init()\n");
    if (s_initialized)
        return (s32)SCE_NP_SIGNALING_ERROR_ALREADY_INITIALIZED;
    memset(s_ctx, 0, sizeof(s_ctx));
    s_initialized = 1;
    return CELL_OK;
}

s32 sceNpSignalingTerm(void)
{
    printf("[sceNpSignaling] Term()\n");
    s_initialized = 0;
    return CELL_OK;
}

/* Context management */

s32 sceNpSignalingCreateCtx(const void* npId, SceNpSignalingHandler handler,
                              void* arg, SceNpSignalingCtxId* ctxId)
{
    (void)npId;
    printf("[sceNpSignaling] CreateCtx()\n");

    if (!s_initialized) {
        if (!getenv("PS3_NET_ONLINE")) return (s32)SCE_NP_SIGNALING_ERROR_NOT_INITIALIZED;
        memset(s_ctx, 0, sizeof(s_ctx));
        s_initialized = 1;
    }
    if (!ctxId) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;

    for (int i = 0; i < SCE_NP_SIGNALING_CTX_MAX; i++) {
        if (!s_ctx[i].in_use) {
            memset(&s_ctx[i], 0, sizeof(SignalingCtx));
            s_ctx[i].in_use = 1;
            s_ctx[i].handler = handler;
            s_ctx[i].handlerArg = arg;
            vm_write32((u32)(uintptr_t)ctxId, (u32)i);
            printf("[sceNpSignaling] CreateCtx -> %u handler=0x%08X\n", i, (u32)(uintptr_t)handler);
            return CELL_OK;
        }
    }
    return (s32)SCE_NP_SIGNALING_ERROR_OUT_OF_MEMORY;
}

s32 sceNpSignalingDestroyCtx(SceNpSignalingCtxId ctxId)
{
    printf("[sceNpSignaling] DestroyCtx(%u)\n", ctxId);
    if (ctxId >= SCE_NP_SIGNALING_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    s_ctx[ctxId].in_use = 0;
    return CELL_OK;
}

/* Connection operations — offline stubs */

s32 sceNpSignalingActivateConnection(SceNpSignalingCtxId ctxId,
                                       const void* peerNpId,
                                       SceNpSignalingConnId* connId)
{
    if (ctxId >= SCE_NP_SIGNALING_CTX_MAX || !s_ctx[ctxId].in_use)
        return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    if (!peerNpId || !connId) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    char peer[20] = {0};
    for (int k = 0; k < 16; k++) peer[k] = (char)vm_read8((u32)(uintptr_t)peerNpId + k);
    int free_i = -1;
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++) {
        if (s_conn[i].in_use && s_conn[i].ctx == ctxId && !strcmp(s_conn[i].peer, peer)) {
            vm_write32((u32)(uintptr_t)connId, (u32)i);
            printf("[sceNpSignaling] ActivateConnection(%s) -> existing conn %d\n", peer, i);
            return CELL_OK;
        }
        if (!s_conn[i].in_use && free_i < 0) free_i = i;
    }
    if (free_i < 0) return (s32)SCE_NP_SIGNALING_ERROR_OUT_OF_MEMORY;
    s_conn[free_i].in_use = 1;
    s_conn[free_i].ctx = ctxId;
    strcpy(s_conn[free_i].peer, peer);
    vm_write32((u32)(uintptr_t)connId, (u32)free_i);
    printf("[sceNpSignaling] ActivateConnection(%s) -> conn %d\n", peer, free_i);
    sig_event(ctxId, (u32)free_i, SCE_NP_SIGNALING_EVENT_ESTABLISHED);
    return CELL_OK;
}

static int conn_ok(SceNpSignalingCtxId ctxId, SceNpSignalingConnId connId)
{
    return connId < SCE_NP_SIGNALING_CONN_MAX && s_conn[connId].in_use && s_conn[connId].ctx == ctxId;
}

s32 sceNpSignalingDeactivateConnection(SceNpSignalingCtxId ctxId,
                                         SceNpSignalingConnId connId)
{
    printf("[sceNpSignaling] DeactivateConnection(%u, %u)\n", ctxId, connId);
    if (!conn_ok(ctxId, connId)) return (s32)SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
    s_conn[connId].in_use = 0;
    return CELL_OK;
}

s32 sceNpSignalingGetConnectionStatus(SceNpSignalingCtxId ctxId,
                                        SceNpSignalingConnId connId,
                                        s32* connStatus,
                                        u32* peerAddr, u16* peerPort)
{
    int ok = conn_ok(ctxId, connId);
    static int logged;
    if (logged++ < 20)
        printf("[sceNpSignaling] GetConnectionStatus(%u, %u) -> %s\n", ctxId, connId, ok ? "ACTIVE" : "INACTIVE");
    if (connStatus) vm_write32((u32)(uintptr_t)connStatus, ok ? (u32)SCE_NP_SIGNALING_CONN_STATUS_ACTIVE
                                                                : (u32)SCE_NP_SIGNALING_CONN_STATUS_INACTIVE);
    if (peerAddr) vm_write32((u32)(uintptr_t)peerAddr, ok ? peer_ip() : 0);
    if (peerPort) vm_write16((u32)(uintptr_t)peerPort, ok ? np_psnr_p2p_port() : 0);
    return ok ? CELL_OK : (s32)SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
}

s32 sceNpSignalingGetConnectionInfo(SceNpSignalingCtxId ctxId,
                                      SceNpSignalingConnId connId,
                                      SceNpSignalingConnectionInfo* info)
{
    (void)ctxId; (void)connId;
    if (!info) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    u32 info_ea = (u32)(uintptr_t)info;
    for (u32 o = 0; o < sizeof(SceNpSignalingConnectionInfo); o += 4)
        vm_write32(info_ea + o, 0);
    vm_write32(info_ea, SCE_NP_SIGNALING_CONN_STATUS_INACTIVE);
    return CELL_OK;
}

s32 sceNpSignalingGetLocalNetInfo(u32* localAddr, u16* localPort)
{
    if (localAddr) vm_write32((u32)(uintptr_t)localAddr, peer_ip());
    if (localPort) vm_write16((u32)(uintptr_t)localPort, np_psnr_p2p_port());
    return CELL_OK;
}

s32 sceNpSignalingGetPeerNetInfo(SceNpSignalingCtxId ctxId,
                                   SceNpSignalingConnId connId,
                                   u32* peerAddr, u16* peerPort)
{
    (void)ctxId; (void)connId;
    if (peerAddr) vm_write32((u32)(uintptr_t)peerAddr, (u32)0);
    if (peerPort) vm_write16((u32)(uintptr_t)peerPort, (u16)0);
    return CELL_OK;
}
