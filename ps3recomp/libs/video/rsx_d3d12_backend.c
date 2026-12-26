/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU state to D3D12 rendering commands.
 *
 * Phase 1 implementation:
 *   - Win32 window + D3D12 device + swap chain
 *   - Clear render target to RSX clear color
 *   - Present with vsync
 *   - Basic vertex-colored triangle rendering
 *
 * This file is C with COM calls (D3D12 is a COM API).
 * We use the C interface (__uuidof not available in C, so we
 * define GUIDs manually).
 */

#ifdef _WIN32

#include <time.h>
#include <stdarg.h>
#include "ps3emu/log_first.h"
#include "ps3emu/thread_name.h"
#include "rsx_d3d12_backend.h"
#include "../../include/ps3emu/ps3_ftrace.h"  /* PS3_FTRACE: render-thread spans (kinds 11/12) */
#define RFT_T0() (PS3_FT_ON() ? ps3_ft_now() : 0)
#define RFT_END(k, a, t0) do { if (t0) ps3_ft_span((k), 0, (a), 0, (t0), ps3_ft_now()); } while (0)
#include "rsx_present_policy.h"
#include "rsx_primitives.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_vp_hash_cache.h"
#include "rsx_vertex_decode4.h"
#include "rsx_vp_copy_plan.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* We need these GUIDs — define them here to avoid uuid.lib dependency.
 * initguid.h only turns DEFINE_GUID into a definition for headers included
 * after it, so it has to come first. */
#include <initguid.h>

/* D3D12 headers */
#include <d3d12.h>
#include <intrin.h>
#include <d3d12sdklayers.h>   /* ID3D12Debug / ID3D12InfoQueue */
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

/* RSX_RES_SCALE=S (1..4): every render target, depth surface and the swap
 * chain are created S times the guest size. Guest-visible sizes (OffRT/OffDS
 * w/h, s_d3d.width/height, draw viewports) stay in guest pixels; RS scales
 * them at the D3D boundary. Defined in rsx_fp_decompiler.c. */
unsigned rsx_res_scale(void);
/* The scale is kept in halves (RS2 = 2 x scale: 2 = 1x, 3 = 1.5x, 4 = 2x) so
 * 1.5x and 2.5x work. Every host size and edge is RSZ: guest px x scale,
 * rounded up, so a region's edges and a target's size always agree. */
unsigned rsx_res_scale2(void);
void rsx_res_scale2_split(int need2);   /* live changes (rsx_fp_decompiler.c) */
unsigned rsx_res_scale2_wanted(void);
void rsx_res_scale2_set(unsigned v);
#define RS2 ((u32)rsx_res_scale2())
#define RSZ2(v, s2) ((u32)(((u64)(v) * (u64)(s2) + 1u) >> 1))
#define RSZ(v) RSZ2((v), RS2)
#define RSF(s2) ((float)(s2) * 0.5f)

/* Link libraries */
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

/* ---------------------------------------------------------------------------
 * Constants
 * -----------------------------------------------------------------------*/
#define FRAME_COUNT         2   /* double buffering (3 measured: no fps change at 2x fullscreen, +1 frame latency) */
#define MAX_VERTICES    1572864 /* per-frame vertex buffer (dbgfont submits
                                 * ~7.5k verts/frame; leave generous headroom) */
#define VP_MAX_INDICES  (1u << 22)  /* per-frame index buffer of indexed VP draws, x2 parity */
#define MAX_DRAWS         8192  /* per-frame draw records (race frames exceed 4096 and were split mid-frame). Was 2048, sized from the
                                 * measured worst case (~1841, FRAME_BUDGET);
                                 * the per-draw constant buffer is
                                 * VP_CB_STRIDE * MAX_DRAWS * 2 bytes, so 16384
                                 * asked for a 264 MB upload allocation. */
/* Per-draw VP constant-buffer slot: vp_c[512] + posscale + posoffset
 * (514 vec4 = 8224 B) rounded up to D3D12's 256-byte CBV alignment.
 * Constants are snapshotted at RECORD time -- wave's passes each set their
 * own texScale/offset uniforms, so one per-frame snapshot ran every pass
 * with the LAST pass's constants. */
#define VP_CB_STRIDE      8448
/* b1 uses the existing aligned slot, with fp_alpha in the final register. */
#define VP_FPCB_STRIDE    2304  /* was 1280 (74 consts): water fp 0x07200641 has >74 and baked a stale camera */
#define VP_FPCB_BASE_CONSTS 64
#define VP_FPCB_CONSTS    138
#define VP_FPCB_ALPHA     ((5 + VP_FPCB_CONSTS) * 4)
#define VP_FPCB_BASE_ALPHA ((5 + VP_FPCB_BASE_CONSTS) * 4)
#define VP_FPCB_STR_(x) #x
#define VP_FPCB_STR(x) VP_FPCB_STR_(x)
_Static_assert((VP_FPCB_ALPHA + 4) * sizeof(float) == VP_FPCB_STRIDE,
               "Fragment constants must fit their aligned CBV slot");
#define VERTEX_STRIDE       36  /* bytes per host vertex: pos3 + col4 + uv2 */

#define NTEX 16   /* RSX texture units carried per draw; see SRV_HEAP_SIZE */

/* One texture unit as a draw saw it. */
typedef struct {
    u32 off;        /* resolved vm offset (guest upload source), 0 = none */
    u32 raw;        /* raw RSX offset (offscreen-RT matching) */
    u32 w, h, fmt;  /* dims + RSX base format */
    u32 ctrl1;      /* NV4097 TEXTURE_CONTROL1: component remap crossbar */
    u32 mips;       /* SET_TEXTURE_FORMAT bits 16..31: mipmap level count.
                     * Cube faces sit one whole mip pyramid apart, so this
                     * is what sets the face stride. */
    int cube;       /* SET_TEXTURE_FORMAT bit 2: a cube texture. Sampled
                     * with a 3-component direction, not a 2D uv -- treating
                     * one as 2D is what makes an environment-mapped chrome
                     * surface come out with black patches and banding. */
    int set;
    u32 addr, filter, ctrl0, border;   /* TEXTURE_ADDRESS/FILTER/CONTROL0/BORDER_COLOR */
    u32 vdepth;     /* 3D (volume) texture depth from CONTROL3[31:20], 0 = not 3D */
} DrawTex;
/* All units of a draw. ep..samp: answers that depend on nothing else, valid while
 * ep == s_fpm_epoch (render thread only). */
typedef struct {
    DrawTex t[NTEX];
    u32 shd_ep, shk, samp_ep;
    u8  shd[64];
    s16 samp[NTEX];
} DrawTexState;
static DrawTexState s_tex_none;      /* clears and plain quads: nothing bound */

typedef struct {
    u32 vb_byte_offset; /* offset into vb_mapped where this draw's verts live */
    u32 vertex_count;
    u32 topology;       /* rsx_topology (NOT a D3D value; see topo_to_d3d) */
    int textured;       /* 1 = sample the bound font/atlas texture (dbgfont) */
    int is_vp;          /* 1 = real VP path: vb_byte_offset indexes vp_vb (float4) */
    /* VP path per-draw shader/texture state, captured at draw_arrays time. */
    u32 fp_addr;        /* SET_SHADER_PROGRAM value (guest FP ucode location)   */
    u32 fp_ctrl;        /* SET_SHADER_CONTROL export bits at draw time (FP_CTRL_BITS) */
    u32 alpha_ctl;      /* alpha test: enable<<16 | (func&0xFF)<<8 | ref */
    u32 shader_window;  /* SET_SHADER_WINDOW, for WPOS (fp_alpha.y/.z) */
    u32 shader_packer;  /* SET_SHADER_PACKER: sRGB colour-output encode */
    u32 begin_epoch;    /* SET_BEGIN_END generation, for batch concatenation */
    u32 gprim;          /* DIAG: guest primitive | 0x100 indexed | 0x200 ix path */
    u32 cull;           /* packed face culling: bit0 enable, bit1 cull FRONT
                         * (else BACK), bit2 front face is CCW. RSX culls back
                         * faces on most solid geometry; rendering everything
                         * double-sided lets a shell's interior faces show
                         * through and shade unlit (black). */
    u64 zs_key;         /* packed guest depth/stencil state (rsx_zs_key), PSO key */
    u32 stencil_ref;    /* guest stencil reference at draw time (dynamic state) */
    float db_min, db_max; /* guest depth bounds (dynamic; used when zs_key bit 48) */
    u32 cmask;          /* D3D write mask from SET_COLOR_MASK at draw time
                         * (wave's sim passes write single lanes of the height
                         * maps; ignoring the mask stomped persistent state) */
    /* Per-unit textures (t0-t3): decompiled FPs sample up to 4 units
     * (demosaic's interpolation passes read 3). Captured at draw time.
     * Draws with the same textures in a row share one state (rec_tex_state). */
    DrawTex* tex;       /* [NTEX], never NULL */
    int tex_rt[NTEX];      /* pre-pass: OffRT index sampled by unit, -1 = none */
    u32 self_cp;           /* pre-pass: units reading their own colour target via s_selfcp */
    u32 sub_cp;            /* pre-pass: units reading a region of an RT via s_subcp */
    s8  sub_rt[NTEX];      /*   that RT's slot */
    u16 sub_x[NTEX];       /*   and the region's left edge, in guest pixels */
    u16 sub_y[NTEX];       /*   and its top row (4-player split: the lower half) */
    u32 srv_win;           /* pre-pass: draw index whose SRV window this draw binds (SRV_REUSE) */
    u32 srv_used;          /* current-code sampler mask, also part of SRV reuse identity */
    int tex_slot;       /* legacy single-slot path (atlas); -1 = none */
    int vs_idx;         /* VPVSEntry slot for this draw's vertex program (-1 = primary) */
    int blend;          /* guest blend enable at draw time */
    u32 blend_key;      /* packed guest blend state (factors+equation), PSO key */
    /* Render-to-texture: which colour surface this op targets. 0 = a display
     * buffer (the swap-chain backbuffer); else the resolved vm offset of an
     * offscreen surface (demosaic chains its effect passes through local-
     * memory buffers and composites from them). */
    u32 rt_off;
    /* Which per-draw constant slot this record's constants were written to.
     * vp_record_cb writes them keyed by the RECORD index, so any pass that
     * reorders or compacts t_batch->draws (DRAW_KEEP_TEX, DRAW_LAST_TEX,
     * DRAW_LIMIT) would otherwise make every surviving draw read some other
     * object's MVP -- silently transforming it somewhere else entirely. */
    u32 cb_slot;
    u32 rt_mrt[3];      /* colour targets B,C,D (MRT1/2/3), 0 = none. Deferred
                         * shading G-buffers write 3-4 targets in one pass. */
    u32 rt_w, rt_h;     /* surface clip dims at record time (offscreen RT size) */
    u32 rt_fmt;         /* RSX surface colour format (SET_SURFACE_FORMAT [4:0]) */
    u32 zeta_off;       /* depth surface (SET_SURFACE_ZETA_OFFSET) when the surface has one */
    int no_color;       /* colour target NONE with a depth surface: a depth-only pass */
    int tex_ds[NTEX];      /* pre-pass: OffDS read through unit u (its colour copy is tex_rt), -1 = none */
    int tex_shz[NTEX];     /* pre-pass: OffDS read as a depth-compare (shadow) texture, -1 = none */
    /* Guest viewport rect at draw time (target pixels). Sub-viewport layouts
     * (wave's debug tiles) position quads with this, not with constants --
     * forcing full-target viewports drew every tile window-sized. */
    u32 vp_x, vp_y, vp_w, vp_h;
    u32 sc_x, sc_y, sc_w, sc_h;   /* guest scissor (guest px) */
    /* Ordered clear op (offscreen surfaces only; display clears stay the
     * frame-start backbuffer clear). is_clear records also set is_vp so the
     * legacy replay pass skips them. */
    int   is_clear;
    float cc[4];
    u32   clear_mask;   /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 colour */
    float clear_z;
    u8    clear_s;
    /* Indexed VP draw (upload_tris_vp_ix): ib_first/index_count are u32
     * indices into vp_ib, relative to the vertex at vb_byte_offset. */
    int   indexed;
    u32   ib_first, index_count;
    u32   vstride, vmask;   /* packed VP vertex (0: 256 B, all 16 slots) */
    int   gpu_vb;           /* VTX_GPU_FETCH: vertices live in gf_vb, not vp_vb */
    /* ZPASS report op (is_clear record with clear_mask 0): 1 enable(a), 2 clear,
     * 3 get (query_ea = guest report address). */
    int   query_op;
    u32   query_a, query_ea;
    /* DR_MEMO: dr_cube_mask result, valid while mz_*_ep == s_fpm_epoch (render thread only). */
    u32 mz_cube_ep, mz_cube;
    u8  pview;              /* split screen: 1 + the player whose view this 2D draw is in, 0 none (button prompts) */
    u8  mdup;               /* split across monitors, paused: a menu draw to repeat in every view (ms_menu_expand); 2 = fills the frame, 3/4 = one strip from the left/right edge, 5 = one right across */
    float mdx0, mdx1;       /* 3/4: its x extent, -1..1 */
    u32 mdvb[4];            /* mdup: each view's own vertices (vb_byte_offset), 0 = the same for all */
} D3D12DrawRecord;
/* An indexed run (upload_tris_vp_ix) may take the next batch; cleared with the records. */
static int s_ix_run_valid;

/* One recorded draw batch: the records plus the per-frame upload stream
 * positions and the parity half they write. RSX_BATCH_DB=1 keeps two, so the
 * FIFO drain records batch N+1 while a render thread submits batch N
 * (patch 0108). Off: every thread uses s_batch[0], as before. */
typedef struct {
    u32             draw_count;
    u32             vb_offset, vp_vb_offset, vp_ib_offset;
    int             vp_parity;
    u32             gf_vbyte, gf_jobs, gf_verts, gf_stage;   /* VTX_GPU_FETCH cursors */
    int             bb_keep, present;   /* snapshot of s_bb_keep / s_present_this_frame */
    u32             composite_src;      /* snapshot of s_composite_src */
    u64             gpu_fence;          /* RSX_PIPE_TEST: fence the job's submission signals */
    D3D12DrawRecord draws[MAX_DRAWS];
    u32             tex_n;              /* states used in texs[] */
    DrawTexState    texs[MAX_DRAWS];
} DrawBatch;
/* RSX_PIPE_TEST (default on, =0 disables): the render thread no longer waits for the GPU after each
 * job; the drain waits on a batch's own fence before re-recording into its
 * parity half instead, so encode/drain of frame N+1 overlap GPU frame N. */
static int pipe_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_PIPE_TEST"); v = !(e && *e == '0'); }
    return v;
}
/* PIPE_RF_NOWAIT (default on, =0 disables; needs RSX_PIPE_TEST): the render thread also skips the
 * full GPU drain at the start of each encode. Everything encode rewrites is
 * then split by batch parity (allocator, tex ring, SRV windows, RT writeback),
 * and the drain's fence wait already covers the job that last used it. */
static int rf_nowait(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("PIPE_RF_NOWAIT"); v = pipe_on() && !(e && *e == '0'); }
    return v;
}
static int s_nw_on = 0;    /* this encode runs without the start wait */
static u32 s_ring_k = 0;   /* tex ring / rtwb part while s_nw_on */
static volatile u64 s_last_submit_fence;
static void burst_init(void);
static DrawBatch s_batch[2];
static DrawBatch* s_rec_batch = &s_batch[0];            /* batch the drain records into */
static __declspec(thread) DrawBatch* t_job_batch;       /* set only on the render thread */
#define t_batch     (t_job_batch ? t_job_batch : s_rec_batch)
#define t_is_worker (t_job_batch != NULL)
static int s_batch_db;                                  /* RSX_BATCH_DB (default on, =0 off), read at init */
static void db_wait_idle(void);
static volatile LONG s_db_stage;
static volatile char s_db_title[256];
static volatile LONG s_db_title_new;
#define DB_STAGE(n) do { if (t_is_worker) s_db_stage = (n); } while (0)

/* Offscreen render target (render-to-texture). Persistent across frames --
 * pass N's output is sampled by pass N+1 and possibly by later frames. */
typedef struct {
    ID3D12Resource*       res;
    ID3D12Resource*       up;          /* init-upload staging (kept alive) */
    u32                   off, w, h;   /* raw RSX offset + dims */
    u32                   dxgi;        /* DXGI_FORMAT of the resource */
    D3D12_RESOURCE_STATES st;          /* tracked resource state */
    int                   used;        /* referenced this flush */
    u64                   last_frame;  /* frame_count of the last get/find */
    u64                   self_clr_frame; /* REFL_CLEAR: frame it was last cleared on bind */
    u32                   sc;          /* host scale of this target in halves (POST_1X: 2), 0 = RS2 */
    u32                   aa_x;        /* guest samples per pixel across (SURFACE_FORMAT
                                        * antialias), 0 = not rendered to yet */
} OffRT;
/* 32: MotorStorm PR's post flush creates ~14 targets of its own; with 16 they
 * evicted the scene RT (0x00750000) the post chain samples in the same frame. */
#define MAX_OFF_RTS  64   /* split-screen runs two post chains a frame: 32 ran out and player 2's
                            * bloom targets fell back to the backbuffer (black half, olive block) */

/* Depth surface, one per guest zeta offset. The pass chain keeps several
 * (God of War HD: the scene's 2x-AA depth at 0x17F0000 and the resolved depth
 * at 0x2240000) and reads one back as a texture, so they cannot share the one
 * depth buffer that is reset whenever a pass changes targets. */
typedef struct {
    ID3D12Resource*       res;         /* R24G8_TYPELESS: a D24S8 DSV and two SRVs */
    u32                   off, w, h;
    D3D12_RESOURCE_STATES st;
    int                   cleared;     /* initialised to 1.0/0 on first use */
    u32                   gen;         /* bumped by every draw or clear that writes it */
    u32                   conv_gen;    /* gen its colour copy was made from */
    int                   conv_rt;     /* offscreen RT that colour copy lives in */
    u64                   last_frame;  /* frame_count of the last pass that bound it */
    u32                   aa_x;        /* guest samples per pixel across, 0 = unknown */
    u32                   clip_w, clip_h;   /* the guest's own surface clip (the resource can differ: s_ds_big) */
} OffDS;
#define MAX_OFF_DS   6
#define DS_SRV_BASE  (RT_SRV_BASE + MAX_OFF_RTS)  /* depth + stencil SRVs (2 per OffDS) */
#define RT_SRV_BASE  5   /* SRV heap slots 5.. hold the MAX_OFF_RTS offscreen-RT SRVs */
/* Texture units per draw: all 16 RSX units (t0-t15, s0-s15). Only 0-3 were
 * carried before, with 4-15 bound to null SRVs -- but MotorStorm PR's terrain
 * FP 0x04D81101 samples units 0-4, 10, 11, 13 (shadow map) and 15, and the
 * composite FP 0x02193941 samples 4-6, so the whole 3D scene behind the menu
 * multiplied by zero and came out black. */
/* Per-draw SRV windows: each VP draw gets NTEX consecutive descriptors
 * (t0-t15) so multi-unit fragment programs see all their textures. */
#define DRAW_SRV_BASE0 (DS_SRV_BASE + 2 * MAX_OFF_DS + 7)   /* above those and the 4 host-layer SRVs (56 at 32 RTs) */
/* PIPE_RF_NOWAIT: the window area is doubled and each batch parity uses its
 * own half, so encode can rewrite descriptors while the GPU still reads the
 * other parity's. s_srv_par stays 0 otherwise; s_srv_hi bounds the scans. */
static u32 s_srv_par = 0;
#define DRAW_SRV_BASE (DRAW_SRV_BASE0 + s_srv_par * (u32)(MAX_DRAWS * NTEX))
#define SRV_HEAP_SIZE (DRAW_SRV_BASE0 + 2 * MAX_DRAWS * NTEX)
static u32 s_srv_hi = DRAW_SRV_BASE0 + MAX_DRAWS * NTEX;
static uint8_t s_srv_null[SRV_HEAP_SIZE];   /* slot holds the plain null SRV; see srv_write_ex */
/* What each per-draw SRV slot (>= DRAW_SRV_BASE) last got from srv_write_ex.
 * The race rewrote ~70k identical views a frame (a third of the frame).
 * An entry is dropped when its resource is Released (srvc_forget*), so a
 * freed address that gets reused never matches. SRV_CACHE=0 disables. */
static struct { void* res; u32 fmt, map, cube, gen; } s_srvc[SRV_HEAP_SIZE];
/* SRVC_GEN=1: instead of scanning all ~262k slots for a released resource
 * (srvc_forget, grave_collect: ~6% of the render thread in a race, the scan
 * walks 6 MB), each pointer hash bucket carries a release generation; a slot
 * matches only while its bucket's generation is the one it was written under.
 * A release in the same bucket just costs a descriptor rewrite. */
#define SRVC_GEN_N 4096u
static u32 s_srvc_relgen[SRVC_GEN_N];
static inline u32 srvc_bucket(const void* res)
{
    const uintptr_t p = (uintptr_t)res;
    return (u32)((p >> 6) ^ (p >> 18)) & (SRVC_GEN_N - 1u);
}
static int srvc_gen_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("SRVC_GEN"); v = !(e && e[0] == '0'); }
    return v;
}
static void srvc_forget(const void* res)
{
    if (!res) return;
    if (srvc_gen_on()) { s_srvc_relgen[srvc_bucket(res)]++; return; }
    for (u32 i = 0; i < s_srv_hi; i++) if (s_srvc[i].res == res) s_srvc[i].res = NULL;
}
#define SAMP_HEAP_SIZE 2048

/* Per-frame VP texture slot: a guest texture uploaded for this frame's VP
 * draws (re-uploaded every frame -- gcm/cube's plasma animates in guest
 * memory). Each draw that samples it writes its own SRV into its window at
 * DRAW_SRV_BASE. */
typedef struct {
    ID3D12Resource* res;
    ID3D12Resource* up;
    u32 off, w, h, fmt; /* current contents (resource reused when dims match) */
    u32 csum;           /* sparse checksum of the source bytes last uploaded */
    int cube;           /* resource is a 6-face cube, sampled as TextureCube */
    u32 mips;           /* mip levels the resource was created with */
    u32 key;           /* the ORIGINAL bound offset -- the cache lookup key.
                         * off is the RESOLVED source after TEX_OFF_BIAS/TEX_REMAP
                         * shift it, so keying on off never matches the raw offset
                         * a later draw arrives with, and every draw re-uploads. */
    int used;           /* referenced this frame */
    u32 last_frame;     /* frame_count when last referenced: the slot least
                         * recently used is the one given to a new texture */
    int isrepl;         /* holds a textures\ replacement (RGBA8, rw x rh, 1 mip) */
    u32 rw, rh;
    int rcand;          /* a replacement exists for this texture in some variant */
    int rvar;           /* the input-device variant it was uploaded for */
    u32 stable;         /* consecutive checksum checks that found no change */
    u64 checked;        /* frame_count of the last checksum check or upload */
} VPTexSlot;
/* Distinct textures uploadable per frame. Four was enough for a UI/atlas-style
 * frame but not for a scene: this title binds ~20 distinct textures per frame,
 * so every draw past the fourth got slot -1 from vp_upload_tex_slot ("out of
 * slots") and drew UNTEXTURED. That reads as a correctly-lit but solid black
 * object, which is indistinguishable from a missing texture upload. */
#define VP_TEX_SLOTS 1024   /* a race frame binds 300+ distinct textures; 192 ran out and late draws (the track) sampled black */
/* Guest texture uploads are staged in one persistently mapped upload buffer,
 * a part per frame in flight, reset when that frame's command allocator is
 * (the GPU has finished its copies by then). A committed upload buffer per
 * texture cost about two thirds of a texture burst in God of War HD: 50 new
 * textures in one report interval spent 41 ms creating their upload buffers.
 * A texture that does not fit in what is left of the part uses its own buffer,
 * as before. */
#define TEX_RING_PART (32u << 20)

/* Decompiled-VS cache: one entry per distinct vertex-program ucode seen at
 * draw time (hashed). Apps switch VPs between draws (gcm/cube: its MVP cube VP
 * vs dbgfont-gcm's text VP); compiling only the first left later draws
 * transformed by the wrong program (text offscreen). */
typedef struct {
    u32 hash;               /* FNV-1a of the ucode */
    ID3DBlob* vs;
    int uses_c03;
    u32 in_mask;            /* ATTR slots the program reads (0xFFFF: unknown) */
    rsx_vp_copy_plan constants; /* exact literal references in the final HLSL */
    volatile LONG pending;  /* PSO_ASYNC: vs still compiling on a worker */
} VPVSEntry;
#define VP_VS_CACHE 512 /* wave uses 5+ distinct VPs; at 4 the cache
                         * thrashed every frame and eviction shifted slots
                         * under recorded vs_idx values -- the display mesh
                         * drew with the WRONG vertex program (sub-rect +
                         * edge slivers instead of fullscreen). A fight in
                         * SoulCalibur II HD uses more than 16. */

/* Compiled guest-FP pipeline cache: decompiled VS (by cache slot) + decompiled
 * PS (fragment ucode at fp_addr). */
typedef struct {
    u32 fp_addr;
    int vs_idx;             /* VPVSEntry slot this PSO's VS came from */
    u32 vs_hash;            /* validates the slot hasn't been evicted */
    u32 gen;
    u32 blend;              /* packed guest blend key (enable+factors+eq, PSO key) */
    int nrt;                /* bound colour target count (PSO key)       */
    u32 rtfmt;              /* DXGI format of the colour targets (PSO key) */
    u32 ctrl;               /* SHADER_CONTROL export bits (PSO key)       */
    u32 ucode_hash;         /* FNV-1a of the FP ucode: apps re-patch inline
                             * constants per frame (wave's stamp position/
                             * amplitude) -- address-only keying served the
                             * stale compile forever. */
    u32 cmask;              /* colour write mask (PSO key) */
    u32 cull;               /* packed face culling (PSO key) */
    u32 cube_mask;          /* which units are cube textures (PSO key): the HLSL
                             * declares those samplers as TextureCube, so a cube
                             * and a 2D variant of the same program are different
                             * pipelines and must not share a cache entry. */
    u64 zs;                 /* depth/stencil state, rsx_zs_key (PSO key) */
    u32 shadow_key;         /* depth-compare units and their functions (PSO key) */
    u32 gamma_key;          /* per-unit sRGB degamma lanes (PSO key) */
    u32 srgb_out;           /* sRGB output encode (PSO key) */
    u32 sample_units;       /* compiled FP's texture reads; metadata, not a key */
    ID3D12PipelineState* pso;
} VPFPEntry;
/* Guest-FP PSO cache. 16 entries thrashed badly: this title needs far more
 * distinct (fp, vs, blend, rt, cmask, ucode-hash) combinations than that in a
 * single frame, so the FIFO evicted entries that were needed again immediately
 * and ~17 shaders were recompiled EVERY frame -- about half the frame's CPU
 * time. Entries are small (a PSO pointer plus key fields). */
#define VP_FP_CACHE 4096   /* 256 still thrashed in races (defer list overflowed) */
/* PSO_BIGCACHE (default on): the 4096 FIFO was full and thrashing in races --
 * 60-75 rebuilds a frame on heavy scenes -- and every lookup scanned all 4096
 * entries. On: up to VP_FP_MAX entries in a ring (PSO_CACHE_N, default 16384)
 * with a chained hash index over the full key. PSO_BIGCACHE=0 = old path. */
#define VP_FP_MAX   32768
#define VP_FP_HBITS 16
#define VP_VB_BYTES ((u64)MAX_VERTICES * 256u)   /* one parity half: MAX_VERTICES x 16 VPSlot */
/* VTX_GPU_FETCH: raw guest vertex bytes are staged and decoded by a compute pass. */
#define GF_VB_BYTES    (128u << 20)      /* decoded vertices, per parity (DEFAULT, UAV) */
#define GF_STAGE_BYTES (64u << 20)      /* raw guest bytes, per parity (UPLOAD) */
#define GF_GI_MAX      (1u << 22)       /* per-vertex job/index words, per parity */
#define GF_GI_LIMIT    (65535u * 64u)   /* one Dispatch's thread cap */
#define GF_JOBS_MAX    16384
#define GF_JOB_BYTES   656
static int gf_env(void);
static unsigned long long s_gf_dd[2];   /* staged bytes reused / copied */
static unsigned long long s_gfc[12];  /* 0 calls 1 ok 2 cap 3 ix 4 ranges 5 sparse 6 stage 7 cpu-tris 9 gf-verts */
/* Packed VP vertex: only the slots the vertex program reads, in slot order
 * (s_vpos[i] = packed float4 index of ATTR i). Set by fp_build; the PSO input
 * layout packs the same in_mask the same way. */
static int s_vn = 16; static u32 s_vstride = 256; static u8 s_vpos[16];
static inline int vp_popc16(u32 m) { int c = 0; for (; m; m &= m - 1) c++; return c; }
/* VTX_PACK_OFF=1 (and the fetch/debug modes that compare or print full
 * 16-slot vertices) keep every slot at the 256 B stride. */
static int vtx_pack_off(void)
{
    static int off = -1;
    if (off < 0) off = (getenv("VTX_PACK_OFF") || getenv("VTX_FETCH_CHECK") ||
                        getenv("VTX_CACHE_CHECK") || getenv("VTX_FETCH_SLOW") ||
                        getenv("VTX_DUMP") || getenv("RSX_DBG_VTX") || getenv("FLOORDBG")) ? 1 : 0;
    return off;
}

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

typedef struct {
    /* Window */
    HWND hwnd;
    u32  width;
    u32  height;
    int  window_closed;

    /* D3D12 core */
    ID3D12Device*              device;
    ID3D12CommandQueue*        cmd_queue;
    IDXGISwapChain3*           swap_chain;
    int                        tearing;     /* D3D12_VSYNC=0 and the swap chain allows tearing */
    ID3D12DescriptorHeap*      rtv_heap;
    u32                        rtv_descriptor_size;
    ID3D12Resource*            render_targets[FRAME_COUNT];
    ID3D12CommandAllocator*    cmd_allocators[FRAME_COUNT];
    ID3D12GraphicsCommandList* cmd_list;
    int db_ok;                 /* depth bounds test: 0 unknown, 1 yes, -1 no */

    /* Synchronization */
    ID3D12Fence* fence;
    HANDLE       fence_event;
    u64          fence_values[FRAME_COUNT];
    u32          frame_index;

    /* Pipeline */
    ID3D12RootSignature*  root_signature;
    ID3D12PipelineState*  pipeline_state;         /* triangle class — default */
    ID3D12PipelineState*  pipeline_state_lines;   /* line class */
    ID3D12PipelineState*  pipeline_state_points;  /* point class */

    /* Depth/stencil */
    ID3D12DescriptorHeap* dsv_heap;
    ID3D12Resource*       depth_buffer;

    /* Dynamic vertex buffer (upload heap) */
    ID3D12Resource*       vertex_buffer;
    D3D12_VERTEX_BUFFER_VIEW vb_view;
    void*                 vb_mapped;      /* persistently mapped */

    int                   pipeline_ready; /* 1 if root sig + PSO created */

    /* Debug: copy the presented backbuffer to disk as BMP for the first N
     * frames (enabled by env CELLMARK_DUMP). Lets us verify what actually
     * rendered without racing the window/process lifetime. */
    ID3D12Resource*       readback_buf;
    u32                   readback_pitch;
    int                   dump_frames_left;
    int                   dump_skip_left;   /* CELLMARK_DUMP_SKIP: presents to ignore first */

    /* Textured pipeline (dbgfont / 2D atlas quads). The font atlas is an 8-bit
     * coverage texture uploaded as R8_UNORM and sampled in the pixel shader. */
    ID3D12PipelineState*  pipeline_state_tex;   /* triangle + texture + blend */
    ID3D12DescriptorHeap* srv_heap;             /* shader-visible, 1 SRV slot  */
    ID3D12Resource*       tex_resource;         /* current atlas texture       */
    ID3D12Resource*       tex_upload;           /* staging buffer for uploads  */
    u32                   tex_w, tex_h;         /* dims of tex_resource         */
    int                   tex_ready;            /* 1 once an atlas is uploaded  */
    u32                   tex_src_offset;       /* guest RSX offset of atlas    */
    int                   tex_bound;            /* a texture is bound for draws */
    int                   tex_dirty;            /* re-upload needed this frame  */

    /* Real RSX vertex-program path: the captured VP is decompiled to HLSL and
     * used as the vertex shader, fed the raw float4 attrib0 + the vp_c[]
     * constant bank. This produces exact position + texcoord (vs. the frac
     * approximation). Used for the 2D/dbgfont quad draws. */
    ID3D12RootSignature*  vp_root_sig;          /* CBV(b0) + SRV table + sampler */
    ID3D12PipelineState*  pipeline_state_vp;    /* decompiled VS + atlas PS      */
    ID3D12PipelineState*  pipeline_state_vp_color; /* decompiled VS + colour PS (untextured 3D) */
    ID3D12Resource*       vp_vb;                /* raw float4 attrib0, per-frame */
    void*                 vp_vb_mapped;
    ID3D12Resource *gf_vb, *gf_stage, *gf_gi, *gf_jobs; void *gf_stage_m, *gf_gi_m, *gf_jobs_m;
    ID3D12RootSignature* gf_root; ID3D12PipelineState* gf_pso; int gf_ready;
    ID3D12Resource*       vp_ib;                /* u32 indices of indexed VP draws, per-frame */
    void*                 vp_ib_mapped;
    ID3D12Resource*       vp_cb;                /* per-draw VP constant slots    */
    void*                 vp_cb_mapped;
    ID3D12Resource*       vp_fpcb;              /* per-draw FP texscale (b1)     */
    void*                 vp_fpcb_mapped;
    int                   vp_ready;             /* VS+PSO compiled ok            */
    u32                   vp_compiled_bytes;    /* ucode size when last compiled */
    ID3DBlob*             vp_vs_blob;           /* kept for guest-FP PSO builds  */
    u32                   vp_gen;               /* bumped per VP recompile       */
    int                   vp_uses_c03;          /* VS references vp_c[0..3]      */
    VPTexSlot             vp_tex[VP_TEX_SLOTS]; /* per-frame VP texture slots    */
    ID3D12Resource*       tex_ring;             /* texture upload ring, FRAME_COUNT parts */
    u8*                   tex_ring_ptr;         /* persistently mapped           */
    u64                   tex_ring_used[FRAME_COUNT];
    VPVSEntry             vp_vs[VP_VS_CACHE];   /* per-draw decompiled VS cache  */
    int                   vp_vs_n;
    VPFPEntry             vp_fp[VP_FP_MAX];     /* guest-FP PSO cache            */
    int                   vp_fp_n;
    u32                   srv_inc;              /* CBV_SRV_UAV descriptor size   */
    /* VP path: latest texture bound per unit (t0-t3). */
    struct { u32 off, raw, w, h, fmt, ctrl1, mips; int cube; int set;
             u32 addr, filter, ctrl0, border, vdepth; } cur_texs[NTEX];
    /* Guest sampler states, one shader-visible descriptor each (samp_key[i]
     * describes descriptor i; 0 and 1 are the defaults for units with none). */
    ID3D12DescriptorHeap* samp_heap;
    u32                   samp_inc, samp_n;
    u32                   samp_key[2048][4];

    /* Render-to-texture: offscreen RT pool + their RTV heap. */
    OffRT                 off_rt[MAX_OFF_RTS];
    OffDS                 off_ds[MAX_OFF_DS];
    ID3D12DescriptorHeap* ds_heap;              /* one DSV per OffDS              */
    ID3D12RootSignature*  dsconv_rs;            /* depth -> guest colour bytes    */
    ID3D12PipelineState*  dsconv_pso;
    /* DRAW_ARRAYS batch merging (see d3d12_draw_arrays): the vertex index one
     * past the last batch, and whether the current BEGIN/END may still be
     * extended. */
    u32                   merge_first_end;
    int                   merge_prev_draw;
    ID3D12DescriptorHeap* rt_rtv_heap;          /* MAX_OFF_RTS RTVs (CPU only)   */

    /* Frame-parity double buffering for the per-draw upload streams (vp_vb
     * vertices, vp_cb constants, vp_fpcb texscales): records for frame N+1
     * are written while frame N's GPU work may still be reading -- writes go
     * to the other half. Toggled at the end of render_frame. */

    /* Per-frame draw recording */
    int                   frame_recording; /* 1 if cmd list is open for recording */

    /* Pointer to current RSX state (set before draw calls) */
    const rsx_state*      current_rsx_state;

    /* Current frame state */
    float clear_color[4];  /* RGBA float */

    /* Stats */
    u64 frame_count;
    u64 last_fps_time;
    u32 fps;

    int initialized;
} D3D12State;

static D3D12State s_d3d;
char g_rsx_title_base[128] = "ps3recomp";
static u32 s_dbg_last_draws = 0;
static u64 s_req_verts = 0, s_req_draws = 0, s_drop_draws = 0;
/* Raw bind offset of the duck's texture, identified by CONTENT (duck.tga is
 * overwhelmingly yellow, avg 243,191,23). VRAM offsets move between runs, so a
 * hard-coded offset in a filter silently matches nothing and the run looks like
 * "renders nothing" -- which cost real time. DRAW_KEEP_TEX=duck resolves here. */
/* Copy of the last completed frame, bound wherever a draw samples a
 * DISPLAY-SIZED texture. On RSX this title renders its reflection into a corner
 * of the render surface and then samples that surface as a texture; our backend
 * renders into a D3D backbuffer, so the guest memory behind that sampler is
 * never written and it reads empty -- which is why the water had no reflection.
 * Feeding it the previous frame costs one frame of latency, which for a water
 * reflection is not visible. */
static ID3D12Resource* s_screen_copy = NULL;
/* Sub-viewport render-to-texture. This title renders its reflection/refraction
 * pre-pass into a REGION of the same surface (vp 0,208 512x512 and 0,208
 * 1024x512, cmask=F) and then samples a texture of exactly that size. On
 * hardware the pass lands in the buffer that texture points at; our backend
 * renders into D3D resources, so that guest buffer is never written and every
 * fluid sampler reads zero. Capture each region into a matching resource and
 * bind it for samplers whose guest source is empty and whose size matches.
 *
 * SUBVP_RTT=1 to enable. OFF by default because it cannot be validated on this
 * title yet: the fluid draws that would consume these captures never rasterize
 * (see below), so binding them changes nothing observable. The capture and
 * binding themselves are confirmed working -- SUBVP_DBG shows the 512x512 and
 * 256x256 regions captured and handed to fp 0x5DB81/0x5EA81/0x5EF81/0x5E381. */
#define SUBVP_SLOTS 4
static struct { ID3D12Resource* res; u32 x, y, w, h; } s_subvp[SUBVP_SLOTS];
static int s_subvp_n = 0;

static void subvp_note(u32 x, u32 y, u32 w, u32 h)
{
    if (!w || !h || w > s_d3d.width || h > s_d3d.height) return;
    if (w == s_d3d.width && h == s_d3d.height) return;      /* full-screen pass */
    for (int i = 0; i < s_subvp_n; i++)
        if (s_subvp[i].w == w && s_subvp[i].h == h) { s_subvp[i].x = x; s_subvp[i].y = y; return; }
    if (s_subvp_n >= SUBVP_SLOTS) return;
    s_subvp[s_subvp_n].x = x; s_subvp[s_subvp_n].y = y;
    s_subvp[s_subvp_n].w = w; s_subvp[s_subvp_n].h = h;
    s_subvp[s_subvp_n].res = NULL;
    s_subvp_n++;
}

/* Copy each noted region out of the backbuffer. Called at the same moment as
 * screen_copy_capture -- after the reduced-viewport passes and before the
 * full-screen scene overwrites them. */
static void subvp_capture(u32 fi)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SUBVP_RTT"); en = e ? atoi(e) : 0; }
    if (!en || !s_d3d.device || !s_subvp_n) return;
    for (int i = 0; i < s_subvp_n; i++) {
        if (!s_subvp[i].res) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = {0};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = RSZ(s_subvp[i].w); td.Height = RSZ(s_subvp[i].h);
            td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                    &IID_ID3D12Resource, (void**)&s_subvp[i].res)))
                { s_subvp[i].res = NULL; continue; }
        }
        D3D12_RESOURCE_BARRIER bb[2] = {0};
        bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bb[0].Transition.pResource   = s_d3d.render_targets[fi];
        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bb[1] = bb[0];
        bb[1].Transition.pResource   = s_subvp[i].res;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

        D3D12_TEXTURE_COPY_LOCATION dstl = {0}, srcl = {0};
        dstl.pResource = s_subvp[i].res;
        dstl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dstl.SubresourceIndex = 0;
        srcl.pResource = s_d3d.render_targets[fi];
        srcl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; srcl.SubresourceIndex = 0;
        D3D12_BOX box; box.left = RSZ(s_subvp[i].x); box.top = RSZ(s_subvp[i].y);
        box.front = 0; box.right = RSZ(s_subvp[i].x + s_subvp[i].w);
        box.bottom = RSZ(s_subvp[i].y + s_subvp[i].h); box.back = 1;
        if (box.right > RSZ(s_d3d.width))  box.right  = RSZ(s_d3d.width);
        if (box.bottom > RSZ(s_d3d.height)) box.bottom = RSZ(s_d3d.height);
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dstl, 0, 0, 0, &srcl, &box);

        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);
        { static int _n = 0; if (getenv("SUBVP_DBG") && PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[SUBVP] captured %ux%u from (%u,%u)%c",
                    s_subvp[i].w, s_subvp[i].h, s_subvp[i].x, s_subvp[i].y, 10); }
    }
}
static void screen_copy_capture(u32 fi);   /* fwd */
static int  s_sc_dump_pending = 0;
static u32 s_duck_raw = 0;   /* as BOUND (what draw records carry) */
static u32 s_duck_off = 0;   /* as RESOLVED (what the uploader sees)   */
/* PERF=1: where a frame's CPU time actually goes. Guessing at this is how you
 * spend an afternoon optimising the wrong loop. */
static double s_perf_tex = 0.0, s_perf_frame = 0.0, s_perf_vtx = 0.0, s_perf_rf = 0.0;
static double s_perf_gpu = 0.0, s_perf_pre = 0.0, s_perf_srv = 0.0, s_perf_pso = 0.0;
/* finer split of render_frame / srv for heavy scenes ([PERF2] line) */
static double s_perf_x[4];
static unsigned s_cnt_cpk[3];   /* copies: snapshot, self, sub-region */   /* srv parts: head, sub-region lookup, depth lookups, rt lookups */
static double s_perf_dbwait = 0.0;   /* drain blocked on the render thread (RSX_BATCH_DB) */
static double s_perf_jobgw = 0.0;    /* render thread's post-job GPU wait */
static double s_perf_wait = 0.0, s_perf_early = 0.0, s_perf_srvw = 0.0, s_perf_sub = 0.0, s_perf_self = 0.0;
static int s_perf_nsrvw = 0, s_perf_nsrvc = 0;
static double s_perf_rpso = 0.0, s_perf_rtgt = 0.0;   /* rec: PSO lookup, retarget */
static int s_perf_nskip = 0;
static int s_cnt_bar = 0, s_cnt_rtb = 0, s_cnt_pso = 0, s_cnt_cp = 0, s_cnt_clr = 0;  /* GPU cmds per PERF period */                           /* state sets skipped by STATE_DEDUP */
static int s_perf_nreuse = 0, s_perf_nwide = 0;
static double s_tu_repl = 0, s_tu_cr = 0, s_tu_dec = 0, s_tu_tail = 0; static int s_tu_n = 0; static u64 s_tu_b = 0;
static int s_tx_nscan = 0, s_tx_ncs = 0; static u64 s_tx_csb = 0; static double s_tx_cst = 0.0;                          /* draws that reused the previous SRV window */
static int s_perf_pso_calls = 0, s_perf_pso_miss = 0, s_perf_pso_hashbytes = 0;
static double s_pm_hlsl, s_pm_bc, s_pm_pipe;   /* PSO miss split, seconds */

/* Guest shader bytecode, cached on disk (shader_cache/ next to the exe) by a
 * hash of the HLSL. FXC takes ~50 ms a shader and a race meets new ones every
 * few seconds, each a visible hitch; from the second run on they load instead.
 * SHADER_DISK_CACHE=0 compiles every time. */
static u64 pso_cache_hash(u64 hash, const void* data, size_t size)
{
    const u8* bytes = data;
    for (size_t i = 0; i < size; i++) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

static u64 s_vp_root_hash;

/* Resolved once for all threads: the guest thread, the render thread and the
 * PSO_ASYNC workers all compile. */
static int  s_cc_on, s_cc_o3;
static char s_cc_dir[MAX_PATH];
static BOOL CALLBACK cached_compile_init(PINIT_ONCE io, PVOID arg, PVOID* ctx)
{
    (void)io; (void)arg; (void)ctx;
    char* dir = s_cc_dir;
    const char* e = getenv("SHADER_DISK_CACHE"); int on = e ? atoi(e) : 1;
    const char* cd = getenv("SHADER_CACHE_DIR");   /* test override, e.g. a cold cache */
    if (on && cd && *cd && strlen(cd) < MAX_PATH - 24) { strcpy(dir, cd); CreateDirectoryA(dir, NULL); }
    else if (on) {
        DWORD k = GetModuleFileNameA(NULL, dir, MAX_PATH);
        while (k && dir[k - 1] != '\\' && dir[k - 1] != '/') k--;
        if (k + 16 >= MAX_PATH) on = 0;
        else { memcpy(dir + k, "shader_cache", 13); CreateDirectoryA(dir, NULL); }
    }
    s_cc_on = on;
    e = getenv("FXC_O3"); s_cc_o3 = e ? e[0] != '0' : 1;   /* default on; FXC_O3=0 disables */
    return TRUE;
}
/* load_only: take the shader from the disk cache, or return S_FALSE with *out
 * NULL. Never compiles. */
static HRESULT cached_compile_ex(const char* src, const char* name, const char* target,
                                 ID3DBlob** out, ID3DBlob** err, int load_only)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, cached_compile_init, NULL, NULL);
    const int on = s_cc_on, o3 = s_cc_o3;
    const char* dir = s_cc_dir;
    const size_t n = strlen(src);
    if (load_only && !on) return S_FALSE;
    const UINT fl = o3 ? D3DCOMPILE_OPTIMIZATION_LEVEL3 : 0;
    if (!on) return D3DCompile(src, n, name, NULL, NULL, "main", target, fl, 0, out, err);
    u64 h = 1469598103934665603ull;
    if (o3) { h ^= 0x03u; h *= 1099511628211ull; }
    for (size_t i = 0; i < n; i++) { h ^= (u8)src[i]; h *= 1099511628211ull; }
    for (const char* t = target; *t; t++) { h ^= (u8)*t; h *= 1099511628211ull; }
    char path[MAX_PATH + 32], tmp[MAX_PATH + 40];
    snprintf(path, sizeof path, "%s\\%016llx.cso", dir, (unsigned long long)h);
    FILE* f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END); const long sz = ftell(f); fseek(f, 0, SEEK_SET);
        if (sz > 0 && SUCCEEDED(D3DCreateBlob((SIZE_T)sz, out))) {
            if (fread((*out)->lpVtbl->GetBufferPointer(*out), 1, (size_t)sz, f) == (size_t)sz) {
                fclose(f); return S_OK;
            }
            (*out)->lpVtbl->Release(*out); *out = NULL;
        }
        fclose(f);
    }
    if (load_only) return S_FALSE;
    const HRESULT hr = D3DCompile(src, n, name, NULL, NULL, "main", target, fl, 0, out, err);
    if (SUCCEEDED(hr) && *out) {
        snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentThreadId());
        FILE* w = fopen(tmp, "wb");
        if (w) {
            const size_t bs = (size_t)(*out)->lpVtbl->GetBufferSize(*out);
            const int ok = fwrite((*out)->lpVtbl->GetBufferPointer(*out), 1, bs, w) == bs;
            fclose(w);
            if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
        }
    }
    return hr;
}
static HRESULT cached_compile(const char* src, const char* name, const char* target,
                              ID3DBlob** out, ID3DBlob** err)
{
    return cached_compile_ex(src, name, target, out, err, 0);
}
static u64    s_perf_nverts = 0;
static u64    s_perf_texbytes = 0;
static int    s_perf_ntex = 0;
static double perf_kickw_take(void)
{
    extern volatile long long g_gcm_kickwait_ticks;
    static long long s_prev = 0; LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    long long cur = g_gcm_kickwait_ticks, d = cur - s_prev; s_prev = cur;
    return (double)d / (double)f.QuadPart;
}
static double perf_now(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}
static int perf_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("PERF"); v = e ? atoi(e) : 0; }
    return v;
}
/* Debug switches read on every draw, quad or bind go through this: getenv
 * takes the CRT environment lock and scans every variable, and a dozen of
 * them per draw was a quarter of God of War HD's drain-thread time (ucrtbase
 * in PS3_SAMPLE_DRAIN). Read once, like the switches that already cache. */
static int env_on(const char* name, int* cache)
{
    if (*cache < 0) *cache = getenv(name) ? 1 : 0;
    return *cache;
}
static int s_env_noalphatest = -1, s_env_vp_nofixproj = -1, s_env_vp_fixproj = -1,
           s_env_vp_attrs = -1, s_env_vtx_dump = -1, s_env_movie_bind = -1;
/* The switches whose VALUE is read, not just their presence, need the string
 * back rather than a flag. The cache starts at (char*)1, which getenv never
 * returns, so a switch that is genuinely unset is still only looked up once. */
static const char* env_str(const char* name, const char** cache)
{
    if (*cache == (const char*)1) *cache = getenv(name);
    return *cache;
}
static const char *s_env_rtt_dump = (const char*)1, *s_env_rtt_pass = (const char*)1,
                  *s_env_rtt_savert = (const char*)1, *s_env_mempeek = (const char*)1,
                  *s_env_rsx_cap = (const char*)1, *s_env_texfmtdbg = (const char*)1;
static void vp_sampler_defaults(void);
/* RENDERDOC_DLL=<path to renderdoc.dll>: load RenderDoc's capture layer before
 * the device exists, and after each CELLMARK_DUMP capture the next frame that
 * carries at least CELLMARK_DUMP_MINDRAWS draws, up to RENDERDOC_MAX captures
 * (default 2), as RENDERDOC_DIR/gcm_*.rdc (default directory "rdoc"). The
 * in-application API is a table of function pointers (renderdoc_app.h,
 * RENDERDOC_API_1_6_0); only the slots used here are named. */
typedef int (__cdecl* rdoc_get_api_fn)(int version, void** out);
static void** s_rdoc;
static int    s_rdoc_pending, s_rdoc_active, s_rdoc_done, s_rdoc_max;
enum { RDOC_SET_CAPTURE_PATH = 11, RDOC_START_FRAME = 19, RDOC_END_FRAME = 21 };

static void rdoc_load(void)
{
    const char* dll = getenv("RENDERDOC_DLL");
    if (!dll || !*dll) return;
    HMODULE m = LoadLibraryA(dll);
    rdoc_get_api_fn get = m ? (rdoc_get_api_fn)(void*)GetProcAddress(m, "RENDERDOC_GetAPI") : NULL;
    void* api = NULL;
    if (!get || !get(10600, &api) || !api) {
        printf("[rdoc] cannot load RenderDoc from %s%c", dll, 10);
        return;
    }
    s_rdoc = (void**)api;
    const char* dir = getenv("RENDERDOC_DIR");
    char tmpl[512];
    snprintf(tmpl, sizeof tmpl, "%s/gcm", dir && *dir ? dir : "rdoc");
    ((void (__cdecl*)(const char*))s_rdoc[RDOC_SET_CAPTURE_PATH])(tmpl);
    const char* mx = getenv("RENDERDOC_MAX");
    s_rdoc_max = mx ? atoi(mx) : 2;
    printf("[rdoc] RenderDoc loaded; up to %d captures as %s_*.rdc%c", s_rdoc_max, tmpl, 10);
}

static void rdoc_frame_begin(u32 draws)
{
    static int mind = -1;
    if (mind < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS"); mind = e ? atoi(e) : 0; }
    if (!s_rdoc || !s_rdoc_pending || draws < (u32)mind) return;
    ((void (__cdecl*)(void*, void*))s_rdoc[RDOC_START_FRAME])(NULL, NULL);
    s_rdoc_pending = 0;
    s_rdoc_active = 1;
}

static void rdoc_frame_end(void)
{
    if (!s_rdoc_active) return;
    const u32 ok = ((u32 (__cdecl*)(void*, void*))s_rdoc[RDOC_END_FRAME])(NULL, NULL);
    s_rdoc_active = 0;
    s_rdoc_done++;
    printf("[rdoc] capture %d %s%c", s_rdoc_done, ok ? "written" : "FAILED", 10);
}

/* While RenderDoc is loaded, name a D3D12 object after the guest data it holds
 * (texture offset and format, render-target offset, fragment program), so a
 * capture reads in guest terms. */
static void rdoc_name(ID3D12Object* o, const char* fmt, ...)
{
    if (!s_rdoc || !o) return;
    char s[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    WCHAR w[160];
    MultiByteToWideChar(CP_ACP, 0, s, -1, w, 160);
    o->lpVtbl->SetName(o, w);
}

static void rdoc_request(void)
{
    if (s_rdoc && !s_rdoc_pending && !s_rdoc_active && s_rdoc_done < s_rdoc_max) s_rdoc_pending = 1;
}


/* DBG_LOCK: running clip-space centroid of the tracked mesh (RSX_DBG_VTX's
 * texture), so the debug camera can follow it. The ducks are driven by the
 * physics sim and drift every frame, so a fixed DBG_CENTER loses them as soon
 * as the magnification is high enough to make one recognisable. */
static float s_lock_x = 0.0f, s_lock_y = 0.0f;
static int   s_lock_valid = 0;
/* Accumulated over one frame, published at the frame boundary. Averaging as the
 * frame is recorded makes the aim wander while it is being used, which at high
 * magnification walks the target off-screen entirely. */
static double s_lock_sx = 0.0, s_lock_sy = 0.0;
static u32    s_lock_n  = 0;

/* ---------------------------------------------------------------------------
 * Win32 window
 * -----------------------------------------------------------------------*/

#define WM_APP_FULLSCREEN (WM_APP + 0x51)   /* wp: 1 = fullscreen, 0 = window */
#define WM_APP_MULTISCREEN (WM_APP + 0x52)  /* wp: 1 = split across the monitors, 0 = one screen (rsx_multiscreen.inc) */
static void ms_set(int on);
static int cursor_hidden(void)
{
    static int hide = -1;
    if (hide < 0) { const char* e = getenv("PS3_SHOW_CURSOR"); hide = !(e && *e == '1'); }
    return hide;
}

static LRESULT CALLBACK d3d12_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE:
        s_d3d.window_closed = 1;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_APP_MULTISCREEN:
        ms_set((int)wp);
        return 0;
    case WM_APP_FULLSCREEN: {
        static RECT wnd_rect; static int have_rect;
        const int is_fs = (GetWindowLongA(hwnd, GWL_STYLE) & WS_CAPTION) != WS_CAPTION;
        if ((int)wp == is_fs) return 0;
        MONITORINFO mi = { sizeof(mi) };
        if (!GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return 0;
        if (wp) {
            have_rect = GetWindowRect(hwnd, &wnd_rect);
            SetWindowLongA(hwnd, GWL_STYLE, (LONG)(WS_POPUP | WS_VISIBLE));
            SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_FRAMECHANGED);
        } else {
            RECT r = wnd_rect;
            if (!have_rect) {   /* started in fullscreen */
                RECT c = { 0, 0, (LONG)s_d3d.width, (LONG)s_d3d.height };
                AdjustWindowRect(&c, WS_OVERLAPPEDWINDOW, FALSE);
                r.left = mi.rcWork.left + 40; r.top = mi.rcWork.top + 40;
                r.right = r.left + (c.right - c.left); r.bottom = r.top + (c.bottom - c.top);
            }
            SetWindowLongA(hwnd, GWL_STYLE, (LONG)(WS_OVERLAPPEDWINDOW | WS_VISIBLE));
            SetWindowPos(hwnd, HWND_NOTOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED);
        }
        return 0;
    }
    case WM_SETCURSOR:
        /* No mouse pointer over the picture while the game is the active
         * window (not on the title bar). PS3_SHOW_CURSOR=1 keeps it. */
        if (LOWORD(lp) == HTCLIENT && GetForegroundWindow() == hwnd && cursor_hidden()) {
            SetCursor(NULL);
            return TRUE;
        }
        break;
    case WM_ACTIVATE:
        /* WM_SETCURSOR only comes when the mouse moves: a pointer that is
         * already over the picture would stay until then. */
        if (LOWORD(wp) != WA_INACTIVE && cursor_hidden()) {
            POINT pt; RECT rc;
            if (GetCursorPos(&pt) && WindowFromPoint(pt) == hwnd && ScreenToClient(hwnd, &pt) &&
                GetClientRect(hwnd, &rc) && PtInRect(&rc, pt))
                SetCursor(NULL);
        }
        break;
    case WM_KEYDOWN:
        /* Esc is the pause key (cellPad maps it to Start). Steam Input also
         * sends Esc for a pad's Start button, so it must not quit.
         * ESC_QUITS=1 restores the old Esc-closes-the-window behaviour. */
        if (wp == VK_ESCAPE) {
            static int esc_quits = -1;
            if (esc_quits < 0) { const char* e = getenv("ESC_QUITS"); esc_quits = (e && *e == '1'); }
            if (esc_quits) { s_d3d.window_closed = 1; DestroyWindow(hwnd); }
        }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND create_window(u32 width, u32 height, const char* title)
{
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = d3d12_wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ps3recomp_d3d12";
    /* Icon resource 1 from the game's app.rc (taskbar + title bar); stock icon if absent. */
    wc.hIcon = (HICON)LoadImageA(wc.hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageA(wc.hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    if (!wc.hIcon) wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassExA(&wc);

    RECT wr = {0, 0, (LONG)width, (LONG)height};
    /* PS3_WINDOW_SIZE=<w>x<h> (testing): another client size, e.g. 1680x720 to see 21:9
     * on a 16:9 monitor. The picture is stretched to it like a resized window. */
    { const char* e = getenv("PS3_WINDOW_SIZE"); int w, h;
      if (e && sscanf(e, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) { wr.right = w; wr.bottom = h; } }
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    /* Keep the display awake (see rsx_null_backend.c). */
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    /* PS3_WINDOW_POS=<x>,<y>: open the window at that desktop position (e.g. on
     * another monitor). The window only exists once the title starts rendering,
     * so a launcher cannot reliably move it from outside. */
    int wx = CW_USEDEFAULT, wy = CW_USEDEFAULT;
    { const char* e = getenv("PS3_WINDOW_POS"); int x, y;
      if (e && sscanf(e, "%d,%d", &x, &y) == 2) { wx = x; wy = y; } }
    /* Take our console window along (no-op when there is none). */
    if (wx != CW_USEDEFAULT && GetConsoleWindow())
        SetWindowPos(GetConsoleWindow(), NULL, wx + 60, wy + 60, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    /* Automated race profiles can stay visible on a secondary screen without
     * activating the game over the user's foreground application. */
    /* Only "1" turns it on: the launcher sets "0", and a NOACTIVATE window
     * gets no taskbar button. */
    const char* na = getenv("PS3_WINDOW_NOACTIVATE");
    const DWORD exstyle = (na && *na == '1') ? WS_EX_NOACTIVATE : 0;
    /* PS3_FULLSCREEN=1: borderless window covering the whole monitor that holds
     * PS3_WINDOW_POS (primary otherwise). The swap chain keeps its own size and
     * DXGI stretches it to the window. */
    { const char* e = getenv("PS3_FULLSCREEN");
      if (e && *e == '1') {
          POINT pt = { wx == CW_USEDEFAULT ? 0 : wx, wy == CW_USEDEFAULT ? 0 : wy };
          MONITORINFO mi = { sizeof(mi) };
          if (GetMonitorInfoA(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi)) {
              RECT m = mi.rcMonitor;
              printf("[D3D12] fullscreen %ldx%ld at %ld,%ld\n",
                     m.right - m.left, m.bottom - m.top, m.left, m.top);
              return CreateWindowExA(
                  exstyle, "ps3recomp_d3d12",
                  title ? title : "ps3recomp (D3D12)",
                  WS_POPUP | WS_VISIBLE,
                  m.left, m.top, m.right - m.left, m.bottom - m.top,
                  NULL, NULL, GetModuleHandle(NULL), NULL);
          }
      } }
    return CreateWindowExA(
        exstyle, "ps3recomp_d3d12",
        title ? title : "ps3recomp (D3D12)",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        wx, wy,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, GetModuleHandle(NULL), NULL);
}

/* ---------------------------------------------------------------------------
 * D3D12 initialization
 * -----------------------------------------------------------------------*/

/* D3D12_VSYNC=0: present without waiting for the vblank, for measuring a title
 * past the display's rate. Read once. */
static int d3d12_vsync_off(void)
{
    static int off = -1;
    if (off < 0) { const char* e = getenv("D3D12_VSYNC"); off = e && *e == '0'; }
    return off;
}

/* DRED=1 (race freeze, 2026-11-04): Device Removed Extended Data. Turns on
 * auto-breadcrumbs, breadcrumb context strings and page-fault reporting before
 * the device exists; the VP draw loop then tags every draw with a marker
 * "d<i> fp=... vs=... n=...", and dred_dump() prints the ops around the last one
 * the GPU finished, so a hang names the draw that never completed. */
static int s_dred_on = 0;
/* The driver may not return marker strings (DRED 1.2 contexts), so keep our own
 * table of each list's draws, in marker order, for the last 8 frames. */
#define DRED_TABS 8
#define DRED_TAB_N 8192
typedef struct { u32 d, fp, n, first; int vs; } DredDraw;
static DredDraw s_dred_tab[DRED_TABS][DRED_TAB_N];
static u32 s_dred_cnt[DRED_TABS];
static unsigned long long s_dred_frame[DRED_TABS];
static int s_dred_slot = 0;
static void dred_begin_list(ID3D12GraphicsCommandList* cl, unsigned long long frame)
{
    if (!s_dred_on) return;
    s_dred_slot = (int)(frame % DRED_TABS);
    s_dred_cnt[s_dred_slot] = 0;
    s_dred_frame[s_dred_slot] = frame;
    wchar_t w[32];
    swprintf(w, 32, L"f%llu", frame);
    cl->lpVtbl->SetName(cl, w);
}
static void dred_enable(void)
{
    if (!getenv("DRED")) return;
    ID3D12DeviceRemovedExtendedDataSettings1* ds = NULL;
    if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12DeviceRemovedExtendedDataSettings1, (void**)&ds)) && ds) {
        ds->lpVtbl->SetAutoBreadcrumbsEnablement(ds, D3D12_DRED_ENABLEMENT_FORCED_ON);
        ds->lpVtbl->SetPageFaultEnablement(ds, D3D12_DRED_ENABLEMENT_FORCED_ON);
        ds->lpVtbl->SetBreadcrumbContextEnablement(ds, D3D12_DRED_ENABLEMENT_FORCED_ON);
        ds->lpVtbl->Release(ds);
        s_dred_on = 1;
        printf("[DRED] enabled\n");
    } else printf("[DRED] settings interface unavailable\n");
}
static void dred_mark_draw(ID3D12GraphicsCommandList* cl, u32 fp, int vs, u32 n, u32 idx, u32 first)
{
    if (!s_dred_on) return;
    { u32* c = &s_dred_cnt[s_dred_slot];
      if (*c < DRED_TAB_N) { DredDraw* e = &s_dred_tab[s_dred_slot][(*c)++];
          e->d = idx; e->fp = fp; e->n = n; e->first = first; e->vs = vs; } }
    wchar_t w[64];
    int len = swprintf(w, 64, L"d%u fp=%08X vs=%d n=%u", idx, fp, vs, n);
    if (len > 0) cl->lpVtbl->SetMarker(cl, 0, w, (UINT)((len + 1) * sizeof(wchar_t)));
}
static void dred_dump(ID3D12Device* dev)
{
    if (!s_dred_on) return;
    ID3D12DeviceRemovedExtendedData1* d = NULL;
    if (FAILED(dev->lpVtbl->QueryInterface(dev, &IID_ID3D12DeviceRemovedExtendedData1, (void**)&d)) || !d) {
        fprintf(stderr, "[DRED] no DRED1 interface\n"); return; }
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bo;
    if (SUCCEEDED(d->lpVtbl->GetAutoBreadcrumbsOutput1(d, &bo))) {
        int ni = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE1* n = bo.pHeadAutoBreadcrumbNode; n && ni < 16; n = n->pNext, ni++) {
            const UINT last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (last >= n->BreadcrumbCount) continue;   /* list finished: not the hang */
            fprintf(stderr, "[DRED] list '%s' queue '%s': %u of %u ops done\n",
                    n->pCommandListDebugNameA ? n->pCommandListDebugNameA : "?",
                    n->pCommandQueueDebugNameA ? n->pCommandQueueDebugNameA : "?",
                    last, n->BreadcrumbCount);
            /* the last marker at or before the last finished op, and the next few */
            int lo = -1;
            for (UINT c = 0; c < n->BreadcrumbContextsCount; c++)
                if (n->pBreadcrumbContexts[c].BreadcrumbIndex <= last) lo = (int)c;
            for (int c = lo < 2 ? 0 : lo - 2; c < (int)n->BreadcrumbContextsCount && c <= lo + 4; c++)
                fprintf(stderr, "[DRED]   %s op%u %ls\n", c <= lo ? "done" : "PEND",
                        n->pBreadcrumbContexts[c].BreadcrumbIndex, n->pBreadcrumbContexts[c].pContextString);
            /* marker ordinal of the hung op -> our table for that frame */
            { u32 k = 0; for (UINT o = 0; o < last && o < n->BreadcrumbCount; o++)
                  if (n->pCommandHistory[o] == D3D12_AUTO_BREADCRUMB_OP_SETMARKER) k++;
              unsigned long long fr = 0; int slot = -1;
              const char* nm = n->pCommandListDebugNameA;
              if (nm && sscanf(nm, "f%llu", &fr) == 1) slot = (int)(fr % DRED_TABS);
              fprintf(stderr, "[DRED]   hung at marker #%u (frame %s)\n", k, nm ? nm : "?");
              for (int t = 0; t < DRED_TABS; t++) {
                  if (slot >= 0 && t != slot) continue;
                  for (u32 q = k >= 3 ? k - 3 : 0; q < s_dred_cnt[t] && q <= k + 1; q++) {
                      const DredDraw* e = &s_dred_tab[t][q];
                      fprintf(stderr, "[DRED]   f%llu #%u%s d%u fp=%08X vs=%d n=%u first=%u\n",
                              s_dred_frame[t], q, q + 1 == k ? " <- HUNG" : "", e->d, e->fp, e->vs, e->n, e->first);
                  } } }
            for (UINT o = last > 3 ? last - 3 : 0; o < n->BreadcrumbCount && o < last + 4; o++)
                fprintf(stderr, "[DRED]   op%u type=%d%s\n", o, (int)n->pCommandHistory[o], o == last ? "  <- first not done" : "");
        }
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT1 pf;
    if (SUCCEEDED(d->lpVtbl->GetPageFaultAllocationOutput1(d, &pf)) && pf.PageFaultVA)
        fprintf(stderr, "[DRED] page fault VA=0x%llX\n", (unsigned long long)pf.PageFaultVA);
    fflush(stderr);
    d->lpVtbl->Release(d);
}

/* GTIME=<frames>: GPU timestamp after every VP draw. For frames whose GPU
 * time is over GTIME_MS (default 200), print the total and the 8 slowest
 * draws. Each such frame waits for the GPU right after submit (debug only). */
#define GT_MAX 8192
typedef struct { u32 d, fp, n, first, indexed, rt; int vs; } GtDraw;
/* GTIME_FP=<every>: sample one frame in <every>, add each draw's GPU time
 * to its (fragment program, render target) bucket, and print the top 20
 * buckets every 30 samples. Finds which passes cost GPU time. */
static int s_gt_fp = -1; static u32 s_gt_rt;
#define GTF_MAX 4096
typedef struct { u32 fp, rt, draws; double ms; } GtFp;
static GtFp s_gtf[GTF_MAX]; static u32 s_gtf_n, s_gtf_frames; static double s_gtf_total;
static int s_gt_left = -1;
static u32 s_gt_ms = 200;
static ID3D12QueryHeap* s_gt_heap;
static ID3D12Resource* s_gt_rb;
static GtDraw s_gt_tab[GT_MAX];
static u32 s_gt_cnt;
static int s_gt_live;
static int s_gt_sum;
static unsigned long long s_gt_sub_qpc, s_gt_done_qpc;
static void gtime_begin(ID3D12Device* dev, ID3D12GraphicsCommandList* cl)
{
    s_gt_live = 0;
    if (s_gt_left < 0) { const char* e = getenv("GTIME"); s_gt_left = e ? atoi(e) : 0;
        const char* m = getenv("GTIME_MS"); if (m) s_gt_ms = (u32)atoi(m);
        const char* su = getenv("GTIME_SUM"); if (su && su[0] == '1') { s_gt_sum = 1; s_gt_left = 1; } }
    if (s_gt_fp < 0) { const char* e = getenv("GTIME_FP"); s_gt_fp = e ? atoi(e) : 0; }
    if (s_gt_fp > 0) { static u32 k; if (++k % (u32)s_gt_fp) return; s_gt_left = 1; }
    if (s_gt_left <= 0) return;
    if (!s_gt_heap) {
        D3D12_QUERY_HEAP_DESC qd = {0};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = GT_MAX + 2;
        if (FAILED(dev->lpVtbl->CreateQueryHeap(dev, &qd, &IID_ID3D12QueryHeap, (void**)&s_gt_heap))) { s_gt_left = 0; return; }
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = (GT_MAX + 2) * 8;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_gt_rb))) { s_gt_left = 0; return; }
    }
    s_gt_live = 1; s_gt_cnt = 0;
    cl->lpVtbl->EndQuery(cl, s_gt_heap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
}
static void gtime_draw(ID3D12GraphicsCommandList* cl, u32 d, u32 fp, int vs, u32 n, u32 first, u32 indexed)
{
    if (!s_gt_live || s_gt_cnt >= GT_MAX) return;
    GtDraw* e = &s_gt_tab[s_gt_cnt++];
    e->d = d; e->fp = fp; e->rt = s_gt_rt; e->vs = vs; e->n = n; e->first = first; e->indexed = indexed;
    cl->lpVtbl->EndQuery(cl, s_gt_heap, D3D12_QUERY_TYPE_TIMESTAMP, s_gt_cnt);
}
static void gtime_end(ID3D12GraphicsCommandList* cl)
{
    if (!s_gt_live) return;
    cl->lpVtbl->EndQuery(cl, s_gt_heap, D3D12_QUERY_TYPE_TIMESTAMP, s_gt_cnt + 1);
    cl->lpVtbl->ResolveQueryData(cl, s_gt_heap, D3D12_QUERY_TYPE_TIMESTAMP, 0, s_gt_cnt + 2, s_gt_rb, 0);
}
/* Call after the frame's fence has completed. */
static void gtime_read(ID3D12CommandQueue* q, unsigned long long frame)
{
    if (!s_gt_live) return;
    s_gt_live = 0;
    UINT64 freq = 0; q->lpVtbl->GetTimestampFrequency(q, &freq);
    if (!freq) return;
    UINT64* ts = NULL; D3D12_RANGE r = {0, (SIZE_T)(s_gt_cnt + 2) * 8};
    if (FAILED(s_gt_rb->lpVtbl->Map(s_gt_rb, 0, &r, (void**)&ts)) || !ts) return;
    const double ms = 1000.0 / (double)freq;
    { u32 z = 0, back = 0, fb = 0; for (u32 i = 0; i < s_gt_cnt + 2; i++) { if (!ts[i]) z++;
          if (i && ts[i] < ts[i - 1]) { if (!back) fb = i; back++; } }
      if (z || back) { fprintf(stderr, "[GTIME] f%llu raw: %u zero, %u backwards (first %u) ts0=%llu freq=%llu:", frame, z, back, fb,
                               (unsigned long long)ts[0], (unsigned long long)freq);
          for (u32 i = fb > 3 ? fb - 3 : 0; i < s_gt_cnt + 2 && i < fb + 4; i++) fprintf(stderr, " [%u]%llu", i, (unsigned long long)ts[i]);
          fprintf(stderr, "\n"); } }
    double total = (double)(ts[s_gt_cnt + 1] - ts[0]) * ms;
    if (s_gt_fp > 0) {
        for (u32 i = 0; i < s_gt_cnt; i++) {
            const GtDraw* e = &s_gt_tab[i]; double v = (double)(ts[i + 1] - ts[i]) * ms;
            u32 j = 0; while (j < s_gtf_n && (s_gtf[j].fp != e->fp || s_gtf[j].rt != e->rt)) j++;
            if (j == s_gtf_n) { if (s_gtf_n >= GTF_MAX) continue; s_gtf_n++; s_gtf[j].fp = e->fp; s_gtf[j].rt = e->rt; s_gtf[j].draws = 0; s_gtf[j].ms = 0; }
            s_gtf[j].draws++; s_gtf[j].ms += v;
        }
        s_gtf_total += total; s_gtf_frames++;
        if (s_gtf_frames >= 30) {
            double tail = s_gtf_total; for (u32 j = 0; j < s_gtf_n; j++) tail -= s_gtf[j].ms;
            fprintf(stderr, "[GTFP] f%llu %u frames: GPU %.2f ms/frame, %u buckets, outside draws %.2f ms/frame\n",
                    frame, s_gtf_frames, s_gtf_total / s_gtf_frames, s_gtf_n, tail / s_gtf_frames);
            for (int k = 0; k < 20; k++) { int b = -1;
                for (u32 j = 0; j < s_gtf_n; j++) if (s_gtf[j].ms >= 0 && (b < 0 || s_gtf[j].ms > s_gtf[b].ms)) b = (int)j;
                if (b < 0) break;
                fprintf(stderr, "[GTFP]   %6.2f ms/frame %5.1f%%  fp=%08X rt=%08X draws/frame %.1f\n", s_gtf[b].ms / s_gtf_frames,
                        100.0 * s_gtf[b].ms / s_gtf_total, s_gtf[b].fp, s_gtf[b].rt, (double)s_gtf[b].draws / s_gtf_frames);
                s_gtf[b].ms = -1; }
            fflush(stderr); s_gtf_n = 0; s_gtf_frames = 0; s_gtf_total = 0;
        }
        D3D12_RANGE w1 = {0, 0}; s_gt_rb->lpVtbl->Unmap(s_gt_rb, 0, &w1);
        return;
    }
    if (s_gt_sum) {
        /* GTIME_SUM=1: per-job wait = queue latency (submit -> GPU start)
         * + GPU execution + wake latency (GPU end -> wait returns), via the
         * queue's GPU/CPU clock calibration. Reports every 600 jobs. */
        static UINT64 cal_gpu, cal_cpu, qpf; static unsigned long long last_end;
        static double s_exec, s_q, s_wake, s_idle, s_draws; static u32 s_jobs;
        if (!qpf) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); qpf = (UINT64)f.QuadPart;
                    q->lpVtbl->GetClockCalibration(q, &cal_gpu, &cal_cpu); }
        const double g2ms = 1000.0 / (double)freq, c2ms = 1000.0 / (double)qpf;
        const double start_c = ((double)(long long)(ts[0] - cal_gpu)) * g2ms;          /* ms since calib */
        const double end_c   = ((double)(long long)(ts[s_gt_cnt + 1] - cal_gpu)) * g2ms;
        const double sub_c   = ((double)(long long)(s_gt_sub_qpc - cal_cpu)) * c2ms;
        const double done_c  = ((double)(long long)(s_gt_done_qpc - cal_cpu)) * c2ms;
        s_exec += total; s_q += start_c - sub_c; s_wake += done_c - end_c; s_draws += s_gt_cnt;
        if (last_end && ts[0] > last_end) s_idle += (double)(ts[0] - last_end) * g2ms;
        last_end = ts[s_gt_cnt + 1];
        if (++s_jobs >= 600) {
            fprintf(stderr, "[GTIME] f%llu %u jobs: per job exec %.3f ms, queue %.3f ms, wake %.3f ms, draws %.0f | gpu idle between jobs %.3f ms/job\n",
                    frame, s_jobs, s_exec / s_jobs, s_q / s_jobs, s_wake / s_jobs, s_draws / s_jobs, s_idle / s_jobs);
            fflush(stderr);
            s_exec = s_q = s_wake = s_idle = s_draws = 0; s_jobs = 0;
            q->lpVtbl->GetClockCalibration(q, &cal_gpu, &cal_cpu);
        }
        D3D12_RANGE w0 = {0, 0}; s_gt_rb->lpVtbl->Unmap(s_gt_rb, 0, &w0);
        return;
    }
    if (total >= (double)s_gt_ms) {
        s_gt_left--;
        u32 top[8]; double tv[8]; int nt = 0;
        for (u32 i = 0; i < s_gt_cnt; i++) {
            double v = (double)(ts[i + 1] - ts[i]) * ms;
            int at = nt < 8 ? nt++ : 7;
            if (at == 7 && nt == 8 && v <= tv[7]) continue;
            while (at > 0 && tv[at - 1] < v) { tv[at] = tv[at - 1]; top[at] = top[at - 1]; at--; }
            tv[at] = v; top[at] = i;
        }
        fprintf(stderr, "[GTIME] f%llu total %.1f ms, %u draws, before-first %.1f ms, after-last %.1f ms\n",
                frame, total, s_gt_cnt, s_gt_cnt ? (double)(ts[1] - ts[0]) * ms : 0.0,
                (double)(ts[s_gt_cnt + 1] - ts[s_gt_cnt]) * ms);
        for (int k = 0; k < nt; k++) { const GtDraw* e = &s_gt_tab[top[k]];
            fprintf(stderr, "[GTIME]   %.1f ms  #%u d%u fp=%08X vs=%d %s n=%u first=%u\n", tv[k], top[k], e->d,
                    e->fp, e->vs, e->indexed ? "idx" : "arr", e->n, e->first); }
        fflush(stderr);
    }
    D3D12_RANGE w = {0, 0};
    s_gt_rb->lpVtbl->Unmap(s_gt_rb, 0, &w);
}

static int init_d3d12(u32 width, u32 height)
{
    HRESULT hr;

    /* Debug layer: only when D3D12_DBG is set. The port builds at -O2 without
     * NDEBUG, so the old "on unless NDEBUG" gate left it validating every
     * command-list call in every run (~4 us a draw, ~0.4 s per 20 race frames). */
    if (getenv("D3D12_DBG")) {
        ID3D12Debug* debug_controller = NULL;
        hr = D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&debug_controller);
        if (SUCCEEDED(hr) && debug_controller) {
            debug_controller->lpVtbl->EnableDebugLayer(debug_controller);
            debug_controller->lpVtbl->Release(debug_controller);
            printf("[D3D12] Debug layer enabled\n");
        } else {
            printf("[D3D12] Debug layer requested but unavailable (0x%08lX) -- "
                   "install 'Graphics Tools' optional feature\n", hr);
        }
    }

    rdoc_load();   /* before the factory and device: RenderDoc hooks their creation */
    dred_enable();

    /* Create DXGI factory */
    IDXGIFactory4* factory = NULL;
    hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateDXGIFactory1 failed (0x%08lX)\n", hr);
        return -1;
    }

    /* Create D3D12 device. On a dual-GPU laptop a NULL adapter usually lands on
     * the integrated GPU; explicitly pick the high-performance (discrete)
     * adapter via IDXGIFactory6. Set CELLMARK_IGPU to force the low-power one
     * (for A/B testing a suspected iGPU-driver stall). */
    {
        IDXGIFactory6* factory6 = NULL;
        if (SUCCEEDED(factory->lpVtbl->QueryInterface(
                factory, &IID_IDXGIFactory6, (void**)&factory6))) {
            DXGI_GPU_PREFERENCE pref = getenv("CELLMARK_IGPU")
                ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            IDXGIAdapter1* adapter = NULL;
            for (UINT ai = 0; factory6->lpVtbl->EnumAdapterByGpuPreference(
                     factory6, ai, pref, &IID_IDXGIAdapter1, (void**)&adapter)
                     != DXGI_ERROR_NOT_FOUND; ai++) {
                DXGI_ADAPTER_DESC1 ad;
                adapter->lpVtbl->GetDesc1(adapter, &ad);
                if (!(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    SUCCEEDED(D3D12CreateDevice((IUnknown*)adapter,
                        D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                        (void**)&s_d3d.device))) {
                    printf("[D3D12] adapter: %ls (VRAM %llu MB)\n", ad.Description,
                           (unsigned long long)(ad.DedicatedVideoMemory >> 20));
                    adapter->lpVtbl->Release(adapter);
                    break;
                }
                adapter->lpVtbl->Release(adapter);
                adapter = NULL;
            }
            factory6->lpVtbl->Release(factory6);
        }
    }
    if (!s_d3d.device) {
        hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0,
                               &IID_ID3D12Device, (void**)&s_d3d.device);
        if (FAILED(hr)) {
            printf("[D3D12] ERROR: D3D12CreateDevice failed (0x%08lX)\n", hr);
            factory->lpVtbl->Release(factory);
            return -1;
        }
        printf("[D3D12] Device created on default adapter (feature level 11.0)\n");
    }

    /* Create command queue */
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = s_d3d.device->lpVtbl->CreateCommandQueue(
        s_d3d.device, &queue_desc, &IID_ID3D12CommandQueue, (void**)&s_d3d.cmd_queue);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateCommandQueue failed\n");
        factory->lpVtbl->Release(factory);
        return -1;
    }

    /* Create swap chain */
    DXGI_SWAP_CHAIN_DESC1 sc_desc = {0};
    sc_desc.Width = RSZ(width);
    sc_desc.Height = RSZ(height);
    sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = FRAME_COUNT;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    /* D3D12_VSYNC=0 presents with a sync interval of 0, but a windowed
     * flip-model swap chain still waits for the compositor, which runs at the
     * display's rate, unless it allows tearing. So allow it where DXGI can. */
    if (d3d12_vsync_off()) {
        IDXGIFactory5* factory5 = NULL;
        BOOL tear = FALSE;
        if (SUCCEEDED(factory->lpVtbl->QueryInterface(
                factory, &IID_IDXGIFactory5, (void**)&factory5))) {
            if (FAILED(factory5->lpVtbl->CheckFeatureSupport(
                    factory5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof tear)))
                tear = FALSE;
            factory5->lpVtbl->Release(factory5);
        }
        s_d3d.tearing = tear ? 1 : 0;
        if (tear) sc_desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        printf("[D3D12] D3D12_VSYNC=0: tearing %s\n", tear ? "allowed" : "not supported");
    }

    IDXGISwapChain1* swap_chain1 = NULL;
    hr = factory->lpVtbl->CreateSwapChainForHwnd(
        factory, (IUnknown*)s_d3d.cmd_queue,
        s_d3d.hwnd, &sc_desc, NULL, NULL, &swap_chain1);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateSwapChainForHwnd failed (0x%08lX)\n", hr);
        factory->lpVtbl->Release(factory);
        return -1;
    }

    /* Disable Alt+Enter fullscreen toggle */
    factory->lpVtbl->MakeWindowAssociation(factory, s_d3d.hwnd, DXGI_MWA_NO_ALT_ENTER);
    factory->lpVtbl->Release(factory);

    /* Query SwapChain3 interface */
    hr = swap_chain1->lpVtbl->QueryInterface(
        swap_chain1, &IID_IDXGISwapChain3, (void**)&s_d3d.swap_chain);
    swap_chain1->lpVtbl->Release(swap_chain1);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: QueryInterface for SwapChain3 failed\n");
        return -1;
    }

    s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);

    /* Create RTV descriptor heap */
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc = {0};
    rtv_heap_desc.NumDescriptors = FRAME_COUNT;
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
        s_d3d.device, &rtv_heap_desc, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rtv_heap);
    if (FAILED(hr)) return -1;

    s_d3d.rtv_descriptor_size = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    /* Create RTVs for each frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);

    for (u32 i = 0; i < FRAME_COUNT; i++) {
        hr = s_d3d.swap_chain->lpVtbl->GetBuffer(
            s_d3d.swap_chain, i, &IID_ID3D12Resource, (void**)&s_d3d.render_targets[i]);
        if (FAILED(hr)) return -1;

        s_d3d.device->lpVtbl->CreateRenderTargetView(
            s_d3d.device, s_d3d.render_targets[i], NULL, rtv_handle);
        rtv_handle.ptr += s_d3d.rtv_descriptor_size;
    }

    /* ---------------------------------------------------------------
     * Depth/stencil buffer
     * 24-bit depth + 8-bit stencil (DXGI_FORMAT_D24_UNORM_S8_UINT).
     * One shared depth texture across both frames — RSX games on PS3
     * typically use a single zeta surface.
     * ---------------------------------------------------------------*/
    {
        D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc = {0};
        dsv_heap_desc.NumDescriptors = 1;
        dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
            s_d3d.device, &dsv_heap_desc, &IID_ID3D12DescriptorHeap,
            (void**)&s_d3d.dsv_heap);
        if (FAILED(hr)) {
            printf("[D3D12] DSV heap creation failed\n");
            return -1;
        }

        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depth_desc = {0};
        depth_desc.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        /* Sized to cover the LARGEST render target, not just the window:
         * D3D12 clips rasterization to the smallest bound attachment, and
         * this DSV is shared by every pass -- with a window-sized depth
         * buffer, draws into larger offscreen RTs (wave's 1920x1080 input
         * image) were silently cropped to the window rect. */
        depth_desc.Width              = RSZ(2048);
        depth_desc.Height             = RSZ(2048);
        depth_desc.DepthOrArraySize   = 1;
        depth_desc.MipLevels          = 1;
        depth_desc.Format             = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.SampleDesc.Count   = 1;
        depth_desc.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depth_desc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depth_clear = {0};
        depth_clear.Format                       = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_clear.DepthStencil.Depth           = 1.0f;
        depth_clear.DepthStencil.Stencil         = 0;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear,
            &IID_ID3D12Resource, (void**)&s_d3d.depth_buffer);
        if (FAILED(hr)) {
            printf("[D3D12] Depth buffer creation failed (0x%08lX)\n", hr);
            return -1;
        }

        D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {0};
        dsv_desc.Format         = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsv_desc.ViewDimension  = D3D12_DSV_DIMENSION_TEXTURE2D;

        D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
        s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);
        s_d3d.device->lpVtbl->CreateDepthStencilView(
            s_d3d.device, s_d3d.depth_buffer, &dsv_desc, dsv_handle);

        printf("[D3D12] Depth buffer created (%ux%u D24S8)\n", width, height);
    }

    /* Create command allocators and command list */
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        hr = s_d3d.device->lpVtbl->CreateCommandAllocator(
            s_d3d.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void**)&s_d3d.cmd_allocators[i]);
        if (FAILED(hr)) return -1;
    }

    hr = s_d3d.device->lpVtbl->CreateCommandList(
        s_d3d.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        s_d3d.cmd_allocators[0], NULL,
        &IID_ID3D12GraphicsCommandList, (void**)&s_d3d.cmd_list);
    if (FAILED(hr)) return -1;

    /* Close the command list (it starts in recording state) */
    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);

    /* Create fence */
    hr = s_d3d.device->lpVtbl->CreateFence(
        s_d3d.device, 0, D3D12_FENCE_FLAG_NONE,
        &IID_ID3D12Fence, (void**)&s_d3d.fence);
    if (FAILED(hr)) return -1;

    s_d3d.fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    memset(s_d3d.fence_values, 0, sizeof(s_d3d.fence_values));
    burst_init();

    /* ---------------------------------------------------------------
     * Create root signature with 16 root constants (one mat4 MVP at b0).
     * Visible only to the vertex shader — pixel shader doesn't need it.
     * ---------------------------------------------------------------*/
    {
        /* param 0: mat4 MVP as 16 root constants at b0 (vertex shader).
         * param 1: one SRV (t0) descriptor table for the atlas texture (pixel).
         * static sampler s0: linear clamp. The plain (untextured) PSO simply
         * never references t0/s0, so it ignores them. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors     = 1;
        srv_range.BaseShaderRegister = 0;   /* t0 */
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER root_params[2] = {0};
        root_params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root_params[0].Constants.ShaderRegister = 0;   /* b0 */
        root_params[0].Constants.RegisterSpace  = 0;
        root_params[0].Constants.Num32BitValues = 16;  /* mat4 */
        root_params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_VERTEX;
        root_params[1].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root_params[1].DescriptorTable.NumDescriptorRanges = 1;
        root_params[1].DescriptorTable.pDescriptorRanges   = &srv_range;
        root_params[1].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC samp = {0};
        samp.Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister   = 0;   /* s0 */
        samp.MaxLOD           = D3D12_FLOAT32_MAX;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rs_desc = {0};
        rs_desc.NumParameters     = 2;
        rs_desc.pParameters       = root_params;
        rs_desc.NumStaticSamplers = 1;
        rs_desc.pStaticSamplers   = &samp;
        rs_desc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        ID3DBlob* signature_blob = NULL;
        ID3DBlob* error_blob = NULL;
        hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &signature_blob, &error_blob);
        if (FAILED(hr)) {
            printf("[D3D12] Root signature serialization failed: %s\n",
                   error_blob ? (const char*)error_blob->lpVtbl->GetBufferPointer(error_blob) : "?");
            if (error_blob) error_blob->lpVtbl->Release(error_blob);
            return -1;
        }

        hr = s_d3d.device->lpVtbl->CreateRootSignature(
            s_d3d.device, 0,
            signature_blob->lpVtbl->GetBufferPointer(signature_blob),
            signature_blob->lpVtbl->GetBufferSize(signature_blob),
            &IID_ID3D12RootSignature, (void**)&s_d3d.root_signature);
        signature_blob->lpVtbl->Release(signature_blob);
        if (FAILED(hr)) {
            printf("[D3D12] Root signature creation failed\n");
            return -1;
        }
    }

    /* ---------------------------------------------------------------
     * Compile shaders and create PSO
     * ---------------------------------------------------------------*/
    {
        /* Basic vertex-colored shader.
         * The MVP matrix arrives via root constants as 4 vec4 columns
         * (PS3/OpenGL column-major convention). We multiply explicitly so
         * we don't depend on HLSL's matrix packing — matches PS3 semantics
         * `gl_Position = MVP * vec4(pos, 1.0)`. */
        static const char vs_hlsl[] =
            "cbuffer cb0 : register(b0) {\n"
            "    float4 mvp_col0;\n"
            "    float4 mvp_col1;\n"
            "    float4 mvp_col2;\n"
            "    float4 mvp_col3;\n"
            "};\n"
            "struct VSInput  { float3 pos : POSITION; float4 col : COLOR; };\n"
            "struct VSOutput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "VSOutput main(VSInput i) {\n"
            "    VSOutput o;\n"
            "    float4 p = float4(i.pos, 1.0);\n"
            "    o.pos = mvp_col0 * p.x + mvp_col1 * p.y + mvp_col2 * p.z + mvp_col3 * p.w;\n"
            "    o.col = i.col;\n"
            "    return o;\n"
            "}\n";
        static const char ps_hlsl[] =
            "struct PSInput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "float4 main(PSInput i) : SV_TARGET { return i.col; }\n";

        ID3DBlob* vs_blob = NULL;
        ID3DBlob* ps_blob = NULL;
        ID3DBlob* err = NULL;

        hr = D3DCompile(vs_hlsl, sizeof(vs_hlsl) - 1, "vs_basic", NULL, NULL,
                        "main", "vs_5_0", 0, 0, &vs_blob, &err);
        if (FAILED(hr)) {
            printf("[D3D12] VS compile failed: %s\n",
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
            if (err) err->lpVtbl->Release(err);
        }

        hr = D3DCompile(ps_hlsl, sizeof(ps_hlsl) - 1, "ps_basic", NULL, NULL,
                        "main", "ps_5_0", 0, 0, &ps_blob, &err);
        if (FAILED(hr)) {
            printf("[D3D12] PS compile failed: %s\n",
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
            if (err) err->lpVtbl->Release(err);
        }

        if (vs_blob && ps_blob) {
            D3D12_INPUT_ELEMENT_DESC input_layout[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };

            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {0};
            pso_desc.pRootSignature = s_d3d.root_signature;
            pso_desc.VS.pShaderBytecode = vs_blob->lpVtbl->GetBufferPointer(vs_blob);
            pso_desc.VS.BytecodeLength = vs_blob->lpVtbl->GetBufferSize(vs_blob);
            pso_desc.PS.pShaderBytecode = ps_blob->lpVtbl->GetBufferPointer(ps_blob);
            pso_desc.PS.BytecodeLength = ps_blob->lpVtbl->GetBufferSize(ps_blob);
            pso_desc.InputLayout.pInputElementDescs = input_layout;
            pso_desc.InputLayout.NumElements = 3;
            pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
                D3D12_COLOR_WRITE_ENABLE_ALL;
            pso_desc.SampleMask = UINT_MAX;
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso_desc.NumRenderTargets = 1;
            pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            pso_desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
            /* Depth test enabled, write enabled, LESS func.
             * Games with depth_test_enable=0 in RSX state can still render —
             * LESS just means new-z must be less than existing — but future
             * work should mirror RSX depth state into a PSO cache. */
            pso_desc.DepthStencilState.DepthEnable    = TRUE;
            pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pso_desc.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            pso_desc.DepthStencilState.StencilEnable  = FALSE;
            pso_desc.SampleDesc.Count = 1;

            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state);
            if (SUCCEEDED(hr)) {
                s_d3d.pipeline_ready = 1;
                printf("[D3D12] Pipeline state created (triangle class)\n");
            } else {
                printf("[D3D12] PSO TRIANGLE creation failed (0x%08lX)\n", hr);
            }

            /* Line-class PSO — same shader, LINE topology type. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_lines);
            if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (line class)\n");
            else printf("[D3D12] PSO LINE creation failed (0x%08lX)\n", hr);

            /* Point-class PSO. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_points);
            if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (point class)\n");
            else printf("[D3D12] PSO POINT creation failed (0x%08lX)\n", hr);

            vs_blob->lpVtbl->Release(vs_blob);
            ps_blob->lpVtbl->Release(ps_blob);
        }

        /* -----------------------------------------------------------------
         * Textured triangle PSO (dbgfont / 2D atlas quads). Same MVP VS but
         * carrying UV; the PS samples the single-channel atlas as coverage
         * and modulates the vertex color, with straight alpha blending so
         * glyph edges composite over the framebuffer. Depth off (2D overlay).
         * ----------------------------------------------------------------*/
        {
            static const char vs_tex[] =
                "cbuffer cb0 : register(b0){float4 c0;float4 c1;float4 c2;float4 c3;};\n"
                "struct VSIn { float3 pos:POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "struct VSOut{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "VSOut main(VSIn i){ VSOut o; float4 p=float4(i.pos,1.0);\n"
                "  o.pos=c0*p.x+c1*p.y+c2*p.z+c3*p.w; o.col=i.col; o.uv=i.uv; return o; }\n";
            static const char ps_tex[] =
                "Texture2D tex : register(t0);\n"
                "SamplerState smp : register(s0);\n"
                "struct PSIn{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "float4 main(PSIn i):SV_TARGET{\n"
                /* dbgfont texcoords are compressed ~10x (U) / ~8x (V) vs. the
                 * atlas; scale to recover glyph cells. Exact per-glyph offset
                 * still being calibrated. */
                "  float2 uv2 = float2(i.uv.x*10.0, i.uv.y*8.0 + 0.59);\n"
                "  float cov = tex.Sample(smp, uv2).r;\n"
                "  return float4(i.col.rgb, i.col.a * cov); }\n";

            ID3DBlob *vtb = NULL, *ptb = NULL, *e2 = NULL;
            hr = D3DCompile(vs_tex, sizeof(vs_tex) - 1, "vs_tex", NULL, NULL, "main", "vs_5_0", 0, 0, &vtb, &e2);
            if (FAILED(hr)) printf("[D3D12] VS(tex) compile failed: %s\n", e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");
            hr = D3DCompile(ps_tex, sizeof(ps_tex) - 1, "ps_tex", NULL, NULL, "main", "ps_5_0", 0, 0, &ptb, &e2);
            if (FAILED(hr)) printf("[D3D12] PS(tex) compile failed: %s\n", e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");

            if (vtb && ptb) {
                D3D12_INPUT_ELEMENT_DESC il[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                };
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
                pd.pRootSignature = s_d3d.root_signature;
                pd.VS.pShaderBytecode = vtb->lpVtbl->GetBufferPointer(vtb);
                pd.VS.BytecodeLength  = vtb->lpVtbl->GetBufferSize(vtb);
                pd.PS.pShaderBytecode = ptb->lpVtbl->GetBufferPointer(ptb);
                pd.PS.BytecodeLength  = ptb->lpVtbl->GetBufferSize(ptb);
                pd.InputLayout.pInputElementDescs = il;
                pd.InputLayout.NumElements = 3;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.BlendState.RenderTarget[0].BlendEnable    = TRUE;
                pd.BlendState.RenderTarget[0].SrcBlend       = D3D12_BLEND_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].DestBlend      = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.SampleMask = UINT_MAX;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
                pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
                pd.DepthStencilState.DepthEnable = FALSE;
                pd.DepthStencilState.StencilEnable = FALSE;
                pd.SampleDesc.Count = 1;
                hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                    s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_tex);
                if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (textured class)\n");
                else printf("[D3D12] PSO TEX creation failed (0x%08lX)\n", hr);
            }
            if (vtb) vtb->lpVtbl->Release(vtb);
            if (ptb) ptb->lpVtbl->Release(ptb);
        }

        /* SRV descriptor heap (shader-visible). Layout: slot 0 = legacy atlas
         * (dbgfont / textured 2D path), slots 1-4 = per-draw VP textures,
         * 5-20 = offscreen render targets (render-to-texture), rest spare.
         * All slots start as null SRVs so any 4-wide table window (the
         * root signature binds t0-t3) is valid on tier-1 hardware. */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            {
                D3D12_DESCRIPTOR_HEAP_DESC sh = {0};
                sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
                sh.NumDescriptors = SAMP_HEAP_SIZE;
                sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                if (FAILED(s_d3d.device->lpVtbl->CreateDescriptorHeap(
                        s_d3d.device, &sh, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.samp_heap)))
                    printf("[D3D12] sampler heap creation failed%c", 10);
                else {
                    s_d3d.samp_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
                        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                    vp_sampler_defaults();
                }
            }
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = SRV_HEAP_SIZE;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.srv_heap);
            if (FAILED(hr)) printf("[D3D12] SRV heap creation failed (0x%08lX)\n", hr);
            else {
                s_d3d.srv_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
                    s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                D3D12_SHADER_RESOURCE_VIEW_DESC nv = {0};
                nv.Format = DXGI_FORMAT_R8_UNORM;
                nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE hh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &hh);
                for (int _i = 0; _i < SRV_HEAP_SIZE; _i++) {
                    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, NULL, &nv, hh);
                    hh.ptr += s_d3d.srv_inc;
                }
                memset(s_srv_null, 0, sizeof s_srv_null);   /* R8 nulls, not the cached kind */
                memset(s_srvc, 0, sizeof s_srvc);
            }
        }

        /* RTV heap for offscreen render targets (CPU-visible only). */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = MAX_OFF_RTS * 2;   /* + an sRGB view per slot */
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rt_rtv_heap);
            if (FAILED(hr)) printf("[D3D12] offscreen RTV heap creation failed (0x%08lX)\n", hr);
        }
    }

    /* ---------------------------------------------------------------
     * Create dynamic vertex buffer (upload heap, 4MB)
     * ---------------------------------------------------------------*/
    {
        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC buf_desc = {0};
        buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf_desc.Width = 2ull * MAX_VERTICES * VERTEX_STRIDE;   /* one half per batch parity */
        buf_desc.Height = 1;
        buf_desc.DepthOrArraySize = 1;
        buf_desc.MipLevels = 1;
        buf_desc.SampleDesc.Count = 1;
        buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &buf_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.vertex_buffer);
        if (SUCCEEDED(hr)) {
            D3D12_RANGE read_range = {0, 0};
            s_d3d.vertex_buffer->lpVtbl->Map(
                s_d3d.vertex_buffer, 0, &read_range, &s_d3d.vb_mapped);
            s_d3d.vb_view.BufferLocation =
                s_d3d.vertex_buffer->lpVtbl->GetGPUVirtualAddress(s_d3d.vertex_buffer);
            s_d3d.vb_view.StrideInBytes = VERTEX_STRIDE;
            s_d3d.vb_view.SizeInBytes = MAX_VERTICES * VERTEX_STRIDE;
            printf("[D3D12] Vertex buffer created (%u KB)\n",
                   (MAX_VERTICES * VERTEX_STRIDE) / 1024);
        }
    }

    /* ---------------------------------------------------------------
     * Real vertex-program path resources: root signature (CBV b0 for the
     * vp_c[] bank + SRV t0 + static sampler s0), a raw-float4 vertex buffer,
     * and the constant-bank buffer. The PSO itself is built lazily once the
     * game uploads its VP microcode (render_frame).
     * ---------------------------------------------------------------*/
    {
        /* 4-descriptor SRV table (t0-t3) so decompiled fragment programs can
         * sample up to 4 texture units; the hardcoded atlas/colour PSs use only
         * t0 and are unaffected. Matching 4 static samplers s0-s3. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = NTEX;   /* t0-t15: the draw's whole window */
        srv_range.BaseShaderRegister = 0;
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER rp[3 + NTEX] = {0};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b0 = vp_c bank */
        rp[0].Descriptor.ShaderRegister = 0;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 1;
        rp[1].DescriptorTable.pDescriptorRanges = &srv_range;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b1 = FP texscale */
        rp[2].Descriptor.ShaderRegister = 1;
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        /* s0-s15: one sampler table per unit, filled per draw from the guest's
         * TEXTURE_ADDRESS/FILTER/CONTROL0 (vp_sampler). These were four static
         * samplers -- s0 point/clamp for the dbgfont atlas, s1-s3 linear/wrap --
         * so every unit-0 texture was point-sampled and clamped whatever the
         * title asked for: God of War HD's soldiers wrap their texture atlas
         * (v up to ~2) and drew transparent-black from its clamped bottom row.
         * Units without guest state keep those two defaults. */
        D3D12_DESCRIPTOR_RANGE samp_range[NTEX] = {0};
        for (int _s = 0; _s < NTEX; _s++) {
            samp_range[_s].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            samp_range[_s].NumDescriptors = 1;
            samp_range[_s].BaseShaderRegister = (UINT)_s;
            rp[3 + _s].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[3 + _s].DescriptorTable.NumDescriptorRanges = 1;
            rp[3 + _s].DescriptorTable.pDescriptorRanges = &samp_range[_s];
            rp[3 + _s].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }

        D3D12_ROOT_SIGNATURE_DESC rd = {0};
        rd.NumParameters = 3 + NTEX; rd.pParameters = rp;
        rd.NumStaticSamplers = 0; rd.pStaticSamplers = NULL;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
        hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (SUCCEEDED(hr)) {
            s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0,
                sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                &IID_ID3D12RootSignature, (void**)&s_d3d.vp_root_sig);
            s_vp_root_hash = pso_cache_hash(1469598103934665603ull,
                sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig));
            sig->lpVtbl->Release(sig);
        } else if (err) { printf("[D3D12] VP root sig: %s\n", (const char*)err->lpVtbl->GetBufferPointer(err)); err->lpVtbl->Release(err); }

        /* raw float4 vertex buffer + constant bank (both UPLOAD, persistently mapped) */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE nr = {0,0};

        bd.Width = (u64)MAX_VERTICES * 256 * 2;  /* generic VP vertex: 16 float4 slots,
                                          * DOUBLE-buffered by frame parity so a
                                          * new frame's upload never overwrites
                                          * vertices the in-flight GPU frame is
                                          * still reading (was: torn/missing
                                          * triangles mixing stale+new verts) */
        /* Failure here leaves vp_vb_mapped NULL and every VP draw silently
         * declines to upload -- the scene just does not render, with no error
         * anywhere. Report the size too: this buffer is
         * MAX_VERTICES * 256 * 2 bytes and grows fast. */
        fprintf(stderr, "[VPVB] per-frame vertex buffer: %llu MB (%u verts, x2 parity)%c",
                (unsigned long long)(bd.Width >> 20), (unsigned)MAX_VERTICES, 10);
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_vb)))
            s_d3d.vp_vb->lpVtbl->Map(s_d3d.vp_vb, 0, &nr, &s_d3d.vp_vb_mapped);
        else
            fprintf(stderr, "[VPVB] ALLOCATION FAILED -- no VP geometry will render%c", 10);

        bd.Width = (u64)VP_MAX_INDICES * 4 * 2;   /* u32 indices, x2 parity */
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_ib)))
            s_d3d.vp_ib->lpVtbl->Map(s_d3d.vp_ib, 0, &nr, &s_d3d.vp_ib_mapped);
        else
            fprintf(stderr, "[VPIB] allocation failed -- indexed draws are expanded to lists%c", 10);

        bd.Width = (u64)VP_CB_STRIDE * MAX_DRAWS * 2;   /* per-draw constant slots, x2 parity */
        /* A failure here is silent and catastrophic: vp_record_cb returns early,
         * every draw loses its constants, and the whole scene transforms by
         * zeros -- indistinguishable from a broken vertex program. Say so. */
        fprintf(stderr, "[VPCB] per-draw constant buffer: %llu MB (%d draws)%c",
                (unsigned long long)(bd.Width >> 20), MAX_DRAWS, 10);
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_cb)))
            s_d3d.vp_cb->lpVtbl->Map(s_d3d.vp_cb, 0, &nr, &s_d3d.vp_cb_mapped);

        bd.Width = (u64)VP_FPCB_STRIDE * MAX_DRAWS * 2;  /* per-draw FP slots (b1), x2 parity */
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_fpcb)))
            s_d3d.vp_fpcb->lpVtbl->Map(s_d3d.vp_fpcb, 0, &nr, &s_d3d.vp_fpcb_mapped);

        if (gf_env()) {   /* VTX_GPU_FETCH: compute vertex decode */
            static const char gf_src[] =
"ByteAddressBuffer stg : register(t0);\n"
"ByteAddressBuffer gix : register(t1);\n"
"ByteAddressBuffer jb  : register(t2);\n"
"RWByteAddressBuffer vb : register(u0);\n"
"cbuffer C : register(b0) { uint nverts; uint njobs; };\n"
"uint bs32(uint w) { return (w >> 24) | ((w >> 8) & 0xFF00u) | ((w << 8) & 0xFF0000u) | (w << 24); }\n"
"uint ldw(uint a) { uint b = a & ~3u; uint sh = (a & 3u) * 8u; uint w0 = stg.Load(b);\n"
"    if (sh == 0u) return w0; uint w1 = stg.Load(b + 4u); return (w0 >> sh) | (w1 << (32u - sh)); }\n"
"uint be16(uint a) { uint x = ldw(a); return ((x & 0xFFu) << 8) | ((x >> 8) & 0xFFu); }\n"
"int s16v(uint v) { return (int)(v << 16) >> 16; }\n"
"uint h2u(uint h) { uint s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;\n"
"    if (e == 0u) return s; if (e == 31u) return s | 0x7F800000u | (m << 13);\n"
"    return s | ((e + 112u) << 23) | (m << 13); }\n"
"[numthreads(64, 1, 1)]\n"
"void main(uint3 id : SV_DispatchThreadID)\n"
"{\n"
"    uint t = id.x; if (t >= nverts) return;\n"
"    uint ix = gix.Load(t * 4u); uint lo = 0u, hi = njobs - 1u;\n"
"    while (lo < hi) { uint md = (lo + hi + 1u) >> 1; if (jb.Load(md * 656u + 4u) <= t) lo = md; else hi = md - 1u; }\n"
"    uint J = lo * 656u;\n"
"    uint4 h = jb.Load4(J);\n"
"    uint o = h.x + (t - h.y) * h.z;\n"
"    uint nattr = h.w & 0xFFFFu, kn = h.w >> 16;\n"
"    for (uint j = 0u; j < kn; j++) { uint e = jb.Load(J + 272u + j * 4u);\n"
"        vb.Store4(o + (e & 0xFFu) * 16u, jb.Load4(J + 16u + ((e >> 8) & 0xFFu) * 16u)); }\n"
"    for (uint q = 0u; q < nattr; q++) {\n"
"        uint A = J + 336u + q * 20u;\n"
"        uint base = jb.Load(A), stride = jb.Load(A + 4u), freq = jb.Load(A + 8u);\n"
"        uint d = jb.Load(A + 12u), d2 = jb.Load(A + 16u);\n"
"        uint idx = d & 0xFFu, type = (d >> 8) & 0xFFu, n = (d >> 16) & 0xFFu, mode = d >> 24;\n"
"        uint ei = mode == 0u ? ix : (mode == 1u ? ix % freq : ix / freq);\n"
"        uint a = base + ei * stride;\n"
"        uint4 r = jb.Load4(J + 16u + ((d2 >> 8) & 0xFFu) * 16u);\n"
"        if (d2 & 0xFFu) { uint w = bs32(ldw(a));\n"
"            r = asuint(float4((float)(w & 0xFFFFu), (float)(w >> 16), 0.0f, 0.0f)); }\n"
"        else if (type == 6u) { uint w = bs32(ldw(a));\n"
"            int x = (int)((w & 0x7FFu) << 21) >> 21, y = (int)(((w >> 11) & 0x7FFu) << 21) >> 21, z = (int)(w & 0xFFC00000u) >> 22;\n"
"            precise float4 f = float4((float)x / 1023.0f, (float)y / 1023.0f, (float)z / 511.0f, 1.0f);\n"
"            r = asuint(f); }\n"
"        else {\n"
"            [unroll] for (uint k = 0u; k < 4u; k++) { if (k < n) {\n"
"                uint v;\n"
"                if (type == 3u) v = h2u(be16(a + k * 2u));\n"
"                else if (type == 4u) { precise float f = (float)(ldw(a + k) & 0xFFu) / 255.0f; v = asuint(f); }\n"
"                else if (type == 1u) { precise float f = (float)s16v(be16(a + k * 2u)) / 32767.0f; v = asuint(f); }\n"
"                else if (type == 5u) v = asuint((float)s16v(be16(a + k * 2u)));\n"
"                else if (type == 7u) v = asuint((float)(ldw(a + k) & 0xFFu));\n"
"                else v = bs32(ldw(a + k * 4u));\n"
"                r[k] = v; } }\n"
"        }\n"
"        vb.Store4(o + idx * 16u, r);\n"
"    }\n"
"}\n"
            ;
            int ok = 1;
            hp.Type = D3D12_HEAP_TYPE_DEFAULT; bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            bd.Width = (u64)GF_VB_BYTES * 2;
            ok = ok && SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                     D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, NULL,
                     &IID_ID3D12Resource, (void**)&s_d3d.gf_vb));
            hp.Type = D3D12_HEAP_TYPE_UPLOAD; bd.Flags = D3D12_RESOURCE_FLAG_NONE;
            ID3D12Resource** gr[3] = { &s_d3d.gf_stage, &s_d3d.gf_gi, &s_d3d.gf_jobs };
            void** gm[3] = { &s_d3d.gf_stage_m, &s_d3d.gf_gi_m, &s_d3d.gf_jobs_m };
            const u64 gw[3] = { (u64)GF_STAGE_BYTES * 2, (u64)GF_GI_MAX * 4 * 2, (u64)GF_JOBS_MAX * GF_JOB_BYTES * 2 };
            for (int i = 0; i < 3 && ok; i++) {
                bd.Width = gw[i];
                ok = SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                        D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                        &IID_ID3D12Resource, (void**)gr[i])) &&
                     SUCCEEDED((*gr[i])->lpVtbl->Map(*gr[i], 0, &nr, gm[i]));
            }
            if (ok) {
                D3D12_ROOT_PARAMETER gp[5]; memset(gp, 0, sizeof gp);
                gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                gp[0].Constants.ShaderRegister = 0; gp[0].Constants.Num32BitValues = 2;
                for (int i = 1; i <= 3; i++) { gp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; gp[i].Descriptor.ShaderRegister = i - 1; }
                gp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; gp[4].Descriptor.ShaderRegister = 0;
                for (int i = 0; i < 5; i++) gp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                D3D12_ROOT_SIGNATURE_DESC grd = {0}; grd.NumParameters = 5; grd.pParameters = gp;
                ID3DBlob *gsig = NULL, *gerr = NULL;
                ok = SUCCEEDED(D3D12SerializeRootSignature(&grd, D3D_ROOT_SIGNATURE_VERSION_1, &gsig, &gerr)) &&
                     SUCCEEDED(s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0,
                         gsig->lpVtbl->GetBufferPointer(gsig), gsig->lpVtbl->GetBufferSize(gsig),
                         &IID_ID3D12RootSignature, (void**)&s_d3d.gf_root));
                if (gsig) gsig->lpVtbl->Release(gsig);
                if (gerr) { fprintf(stderr, "[GPUFETCH] rootsig: %s\n", (const char*)gerr->lpVtbl->GetBufferPointer(gerr)); gerr->lpVtbl->Release(gerr); gerr = NULL; }
                ID3DBlob* gcs = NULL;
                if (ok && SUCCEEDED(cached_compile(gf_src, "gpu_fetch", "cs_5_0", &gcs, &gerr)) && gcs) {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC cd; memset(&cd, 0, sizeof cd);
                    cd.pRootSignature = s_d3d.gf_root;
                    cd.CS.pShaderBytecode = gcs->lpVtbl->GetBufferPointer(gcs);
                    cd.CS.BytecodeLength = gcs->lpVtbl->GetBufferSize(gcs);
                    ok = SUCCEEDED(s_d3d.device->lpVtbl->CreateComputePipelineState(s_d3d.device, &cd,
                             &IID_ID3D12PipelineState, (void**)&s_d3d.gf_pso));
                    gcs->lpVtbl->Release(gcs);
                } else {
                    ok = 0;
                    if (gerr) fprintf(stderr, "[GPUFETCH] shader: %s\n", (const char*)gerr->lpVtbl->GetBufferPointer(gerr));
                }
                if (gerr) gerr->lpVtbl->Release(gerr);
            }
            s_d3d.gf_ready = ok;
            fprintf(stderr, "[GPUFETCH] %s (vb %u MB, stage %u MB per parity)\n", ok ? "ready" : "FAILED -- CPU fetch",
                    GF_VB_BYTES >> 20, GF_STAGE_BYTES >> 20);
        }
        printf("[D3D12] VP path resources: rootsig=%p vb=%p cb=%p\n",
               (void*)s_d3d.vp_root_sig, (void*)s_d3d.vp_vb, (void*)s_d3d.vp_cb);
    }

    printf("[D3D12] Initialization complete (%ux%u, %u buffers, pipeline=%s)\n",
           width, height, FRAME_COUNT,
           s_d3d.pipeline_ready ? "ready" : "NOT ready");
    return 0;
}

/* ---------------------------------------------------------------------------
 * Frame sync helpers
 * -----------------------------------------------------------------------*/

static void wait_for_gpu(void)
{
    u32 fi = s_d3d.frame_index;
    s_d3d.fence_values[fi]++;
    s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_d3d.fence, s_d3d.fence_values[fi]);

    if (s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < s_d3d.fence_values[fi]) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(
            s_d3d.fence, s_d3d.fence_values[fi], s_d3d.fence_event);
        /* NEVER wait unbounded here: this runs on the vblank ticker, which also
         * drives the guest's vblank handlers, the FIFO drain, and the fence
         * publication. A device removal (TDR) leaves the D3D12 fence unsignaled
         * forever and an INFINITE wait silently froze the ENTIRE emulation --
         * observed on LBP as a boot that died the moment the 2048x2048
         * offscreen RT was created (last log line), every guest thread parked.
         * Degrade loudly instead: bounded waits + the removal reason, then
         * carry on (subsequent D3D calls fail visibly but the game keeps
         * running headless). */
        for (int tries = 0; tries < 3; tries++) {
            if (WaitForSingleObject(s_d3d.fence_event, 2000) != WAIT_TIMEOUT)
                return;
            HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            printf("[D3D12] wait_for_gpu STUCK %ds: want %llu got %llu removed=0x%08lX\n",
                   2 * (tries + 1),
                   (unsigned long long)s_d3d.fence_values[fi],
                   (unsigned long long)s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence),
                   (long)rr);
            fflush(stdout);
            if (rr != 0 /* S_OK: device still alive, keep waiting a bit */)
                break;
        }
    }
}

/* Burst upload pool. A race start seeds ~60 MB of new render targets and
 * uploads more textures than one tex_ring part holds, all in one job. Each
 * seed and each overflowing texture used to make its own committed upload
 * buffer. They now share one buffer made at init and mapped for good; when it
 * is missing or full the callers still make their own. The pool rewinds only
 * at a job start, once the fence signalled after the last job that used it has
 * completed, so it does not depend on parity or on the kind of the next job.
 * RSX_BURST_MB=<n> sets the size (0 = off). */
static ID3D12Resource* s_bp;
static u8* s_bp_ptr;
static u64 s_bp_size, s_bp_used, s_bp_fence;
static int s_bp_dirty;             /* used since the last signal */
static u64 s_bp_hi;                /* high-water mark, for [tuhitch] */
static int s_tu_bp_n, s_tu_fb_n;   /* texture uploads that overflowed tex_ring: */
static u64 s_tu_bp_b;              /* into the pool / into their own buffer */
static double s_tu_fb_t;

static int burst_tex_on(void)      /* BURST_TEX=0: textures do not use the pool */
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("BURST_TEX"); v = !(e && *e == '0'); }
    return v;
}

static void burst_init(void)
{
    const char* e = getenv("RSX_BURST_MB");
    long mb = e && *e ? atol(e) : 32 + 8 * (long)RS2 * (long)RS2;
    if (mb > 256 && !(e && *e)) mb = 256;
    if (mb <= 0) return;
    if (mb > 2048) mb = 2048;
    D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (u64)mb << 20;
    bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mp = NULL; D3D12_RANGE nr = {0, 0};
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&s_bp))) { s_bp = NULL; return; }
    if (FAILED(s_bp->lpVtbl->Map(s_bp, 0, &nr, &mp)) || !mp) {
        s_bp->lpVtbl->Release(s_bp); s_bp = NULL; return;
    }
    memset(mp, 0, (size_t)bd.Width);   /* fault the pages in now, not at the race start */
    s_bp_ptr = (u8*)mp; s_bp_size = bd.Width;
    fprintf(stderr, "[RSX] burst upload pool: %ld MB%c", mb, 10);
}

/* Job start: rewind if the GPU has finished with everything handed out. */
static void burst_begin_job(void)
{
    if (s_bp_used && !s_bp_dirty
        && s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) >= s_bp_fence)
        s_bp_used = 0;
}

/* 512-aligned space in the pool, or NULL. Only while a job records. */
static u8* burst_alloc(u64 bytes, u64* at)
{
    const u64 a = (s_bp_used + 511u) & ~(u64)511u;
    if (!s_bp_ptr || a + bytes > s_bp_size) return NULL;
    s_bp_used = a + bytes; s_bp_dirty = 1;
    if (s_bp_used > s_bp_hi) s_bp_hi = s_bp_used;
    *at = a;
    return s_bp_ptr + a;
}

/* Deferred release. A resource replaced mid-frame is still referenced by the
 * command list being recorded; wait_for_gpu only covers work already
 * submitted, so releasing it there leaves the list pointing at freed memory
 * (D3D12 message 921) and the GPU hangs on execute (DEVICE_HUNG). Park such
 * resources here and release them a few presented frames later, after
 * move_to_next_frame has waited on the fences that cover them. */
#define GRAVE_MAX   8192
#define GRAVE_AGE   (FRAME_COUNT + 1)
static struct { ID3D12Resource* res; u64 frame; } s_grave[GRAVE_MAX];
static u32 s_grave_n = 0;

/* Placed texture allocator (TEX_PLACED, default 1). CreateCommittedResource
 * costs 0.3-0.7 ms per texture on this driver even with NOT_ZEROED (an
 * implicit heap each), and race start creates ~80-140 in one frame. Placed
 * resources in big pre-made heaps cost a fraction of that. 128 MB heaps,
 * 64 KB units, first-fit bitmap; a block is freed when grave_collect
 * releases its resource (GPU done), so reuse never aliases live data. */
#define TP_HEAP_BYTES  (128ull << 20)
#define TP_UNIT        (64u << 10)
#define TP_UNITS       ((u32)(TP_HEAP_BYTES / TP_UNIT))
#define TP_HEAPS_MAX   24
#define TP_MAP         32768
static struct { ID3D12Heap* h; u64 bits[TP_UNITS / 64]; u32 used; } s_tp[TP_HEAPS_MAX];
static u32 s_tp_n = 0;
static struct { void* res; u32 heap, at, n; } s_tp_map[TP_MAP];
static int s_tp_on = -1;
static double s_tp_cpu = 0;

static u32 tp_slot(void* r) { return (u32)(((uintptr_t)r >> 4) * 2654435761u) & (TP_MAP - 1); }

static int tp_find(u32 hi, u32 n)
{
    u64* b = s_tp[hi].bits; u32 run = 0, st = 0;
    for (u32 u = 0; u < TP_UNITS; ) {
        if ((u & 63) == 0 && b[u >> 6] == ~0ull) { run = 0; u += 64; continue; }
        if (b[u >> 6] & (1ull << (u & 63))) run = 0;
        else { if (!run) st = u; if (++run == n) return (int)st; }
        u++;
    }
    return -1;
}

static void tp_mark(u32 hi, u32 at, u32 n, int set)
{
    for (u32 u = at; u < at + n; u++) {
        if (set) s_tp[hi].bits[u >> 6] |= 1ull << (u & 63);
        else     s_tp[hi].bits[u >> 6] &= ~(1ull << (u & 63));
    }
    if (set) s_tp[hi].used += n; else s_tp[hi].used -= n;
}

/* Returns S_OK with *out set, or a failure so the caller can go committed. */
static HRESULT tp_create(const D3D12_RESOURCE_DESC* td, D3D12_RESOURCE_STATES st, ID3D12Resource** out)
{
    if (s_tp_on < 0) { const char* e = getenv("TEX_PLACED"); s_tp_on = e ? atoi(e) : 1; }
    if (!s_tp_on) return E_FAIL;
    D3D12_RESOURCE_ALLOCATION_INFO ai;
    s_d3d.device->lpVtbl->GetResourceAllocationInfo(s_d3d.device, &ai, 0, 1, td);
    if (ai.SizeInBytes == ~0ull || ai.SizeInBytes > TP_HEAP_BYTES / 4 || ai.Alignment > TP_UNIT) return E_FAIL;
    const u32 n = (u32)((ai.SizeInBytes + TP_UNIT - 1) / TP_UNIT);
    int at = -1; u32 hi = 0;
    for (hi = 0; hi < s_tp_n; hi++)
        if (TP_UNITS - s_tp[hi].used >= n && (at = tp_find(hi, n)) >= 0) break;
    if (at < 0) {
        if (s_tp_n >= TP_HEAPS_MAX) return E_FAIL;
        D3D12_HEAP_DESC hd = {0};
        hd.SizeInBytes = TP_HEAP_BYTES;
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
        ID3D12Heap* h = NULL;
        if (FAILED(s_d3d.device->lpVtbl->CreateHeap(s_d3d.device, &hd, &IID_ID3D12Heap, (void**)&h))) {
            hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
            if (FAILED(s_d3d.device->lpVtbl->CreateHeap(s_d3d.device, &hd, &IID_ID3D12Heap, (void**)&h)))
                { s_tp_on = 0; return E_FAIL; }
        }
        hi = s_tp_n++;
        memset(&s_tp[hi], 0, sizeof s_tp[hi]); s_tp[hi].h = h;
        printf("[D3D12] tex heap %u created (128 MB)\n", hi); fflush(stdout);
        at = 0;
    }
    HRESULT hr = s_d3d.device->lpVtbl->CreatePlacedResource(s_d3d.device, s_tp[hi].h,
        (u64)at * TP_UNIT, td, st, NULL, &IID_ID3D12Resource, (void**)out);
    if (FAILED(hr)) { *out = NULL; return hr; }
    u32 k = tp_slot(*out), probe = 0;
    while (s_tp_map[k].res && probe < TP_MAP) { k = (k + 1) & (TP_MAP - 1); probe++; }
    if (probe >= TP_MAP) { (*out)->lpVtbl->Release(*out); *out = NULL; return E_FAIL; }
    s_tp_map[k].res = *out; s_tp_map[k].heap = hi; s_tp_map[k].at = (u32)at; s_tp_map[k].n = n;
    tp_mark(hi, (u32)at, n, 1);
    return S_OK;
}

/* Called after a resource's final Release: frees its block, if placed. */
static void tp_free(void* r)
{
    if (s_tp_n == 0) return;
    u32 k = tp_slot(r);
    for (u32 probe = 0; probe < TP_MAP && s_tp_map[k].res; probe++, k = (k + 1) & (TP_MAP - 1)) {
        if (s_tp_map[k].res != r) continue;
        tp_mark(s_tp_map[k].heap, s_tp_map[k].at, s_tp_map[k].n, 0);
        /* backward-shift delete keeps the probe chains intact */
        u32 i = k;
        for (;;) {
            s_tp_map[i].res = NULL;
            u32 j = i;
            for (;;) {
                j = (j + 1) & (TP_MAP - 1);
                if (!s_tp_map[j].res) return;
                u32 h = tp_slot(s_tp_map[j].res);
                if (i <= j ? (i < h && h <= j) : (i < h || h <= j)) continue;
                break;
            }
            s_tp_map[i] = s_tp_map[j]; i = j;
        }
    }
}

/* RES_STATS=1: every ~5 s, deferred releases per second by caller. */
static int s_rs_on = -1;
static struct { void* ra; u32 n; } s_rs[32]; static u32 s_rs_tot; static LARGE_INTEGER s_rs_t0;
static void rs_note(void* ra)
{
    if (s_rs_on < 0) s_rs_on = getenv("RES_STATS") ? 1 : 0;
    if (!s_rs_on) return;
    s_rs_tot++;
    int i; for (i = 0; i < 32 && s_rs[i].ra && s_rs[i].ra != ra; i++) {}
    if (i < 32) { s_rs[i].ra = ra; s_rs[i].n++; }
    LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
    if (!s_rs_t0.QuadPart) { s_rs_t0 = t; return; }
    const double sec = (double)(t.QuadPart - s_rs_t0.QuadPart) / (double)f.QuadPart;
    if (sec < 5.0) return;
    extern char __ImageBase;
    fprintf(stderr, "[res-stats] %.0f releases/s:", s_rs_tot / sec);
    for (i = 0; i < 32 && s_rs[i].ra; i++)
        fprintf(stderr, " +%llx=%.0f", (unsigned long long)((char*)s_rs[i].ra - &__ImageBase), s_rs[i].n / sec);
    fprintf(stderr, "%c", 10);
    memset(s_rs, 0, sizeof s_rs); s_rs_tot = 0; s_rs_t0 = t;
}
static __declspec(noinline) void defer_release(ID3D12Resource* res)
{
    if (!res) return;
    rs_note(_ReturnAddress());
    if (s_grave_n >= GRAVE_MAX) {   /* leak rather than free a live resource */
        static int s_warned = 0;
        if (!s_warned) { s_warned = 1; printf("[D3D12] defer_release: list full, leaking\n"); }
        return;
    }
    s_grave[s_grave_n].res = res;
    s_grave[s_grave_n].frame = s_d3d.frame_count;
    s_grave_n++;
}

/* Same hazard for an evicted PSO: the list being recorded may still bind it
 * (message 921 at f1576, then DEVICE_HUNG). Any COM object fits the list. */
static void defer_release_obj(void* obj)
{
    defer_release((ID3D12Resource*)obj);
}

static void grave_collect(void)
{
    u32 k = 0;
    /* Released this call, for one pass over the SRV slot cache. */
    static void* gone[GRAVE_MAX]; u32 ng = 0; u32 bloom[8] = {0};
    for (u32 i = 0; i < s_grave_n; i++) {
        if (s_d3d.frame_count - s_grave[i].frame >= GRAVE_AGE) {
            void* r = s_grave[i].res;
            gone[ng++] = r;
            const u32 h = (u32)((uintptr_t)r >> 6) & 255u; bloom[h >> 5] |= 1u << (h & 31);
            s_grave[i].res->lpVtbl->Release(s_grave[i].res);
            tp_free(r);
        } else
            s_grave[k++] = s_grave[i];
    }
    s_grave_n = k;
    if (!ng) return;
    if (srvc_gen_on()) { for (u32 j = 0; j < ng; j++) s_srvc_relgen[srvc_bucket(gone[j])]++; return; }
    if (ng > 256) { memset(s_srvc, 0, sizeof s_srvc); return; }
    for (u32 i = DRAW_SRV_BASE0; i < s_srv_hi; i++) {
        void* r = s_srvc[i].res;
        if (!r) continue;
        const u32 h = (u32)((uintptr_t)r >> 6) & 255u;
        if (!(bloom[h >> 5] & (1u << (h & 31)))) continue;
        for (u32 j = 0; j < ng; j++) if (gone[j] == r) { s_srvc[i].res = NULL; break; }
    }
}

static void move_to_next_frame(void)
{
    /* Fresh value: wait_for_gpu increments-then-signals, so reusing
     * fence_values[fi] here re-signalled a value already reached BEFORE this
     * job's list -- s_last_submit_fence then didn't cover the job's own GPU
     * work and RSX_PIPE_TEST's drain overwrote buffers still being read. */
    u64 current_fence = ++s_d3d.fence_values[s_d3d.frame_index];
    s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_d3d.fence, current_fence);
    s_last_submit_fence = current_fence;
    if (s_bp_dirty) { s_bp_fence = current_fence; s_bp_dirty = 0; }

    s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);

    if (s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < s_d3d.fence_values[s_d3d.frame_index]) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(
            s_d3d.fence, s_d3d.fence_values[s_d3d.frame_index], s_d3d.fence_event);
        if (WaitForSingleObject(s_d3d.fence_event, 2000) == WAIT_TIMEOUT) {
            HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            printf("[D3D12] FENCE STUCK 2s: want %llu got %llu removed=0x%08lX\n",
                   (unsigned long long)s_d3d.fence_values[s_d3d.frame_index],
                   (unsigned long long)s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence),
                   (long)rr);
        }
    }

    s_d3d.fence_values[s_d3d.frame_index] = current_fence + 1;
    grave_collect();
}

/* ---------------------------------------------------------------------------
 * Render a frame (clear + present)
 * -----------------------------------------------------------------------*/

/* Write the mapped readback buffer (R8G8B8A8, row pitch = readback_pitch) out
 * as a 24-bit bottom-up BMP. Debug-only. */
/* Name prefix for the next readback dump: lets the same writer emit the
 * backbuffer and the screen-copy texture under different filenames. */
static const char* s_dump_name = NULL;

static void dump_backbuffer_bmp(void)
{
    if (!s_d3d.readback_buf) return;
    void* mapped = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)s_d3d.readback_pitch * s_d3d.height};
    if (FAILED(s_d3d.readback_buf->lpVtbl->Map(s_d3d.readback_buf, 0, &rr, &mapped)) || !mapped)
        return;

    static int idx = 0;
    char path[512];
    const char* dir = getenv("CELLMARK_DUMP_DIR");   /* default: current dir */
    snprintf(path, sizeof(path), "%s%s%s_%03d.bmp",
             dir ? dir : "", dir ? "/" : "", s_dump_name ? s_dump_name : "frame", idx++);
    FILE* f = fopen(path, "wb");
    if (f) {
        u32 w = s_d3d.width, h = s_d3d.height;
        u32 padded = (w * 3 + 3) & ~3u;
        u32 imgsz  = padded * h;
        u32 filesz = 54 + imgsz;
        unsigned char hdr[54] = {0};
        hdr[0] = 'B'; hdr[1] = 'M';
        hdr[2]=filesz&0xFF; hdr[3]=(filesz>>8)&0xFF; hdr[4]=(filesz>>16)&0xFF; hdr[5]=(filesz>>24)&0xFF;
        hdr[10]=54; hdr[14]=40;
        hdr[18]=w&0xFF; hdr[19]=(w>>8)&0xFF; hdr[20]=(w>>16)&0xFF; hdr[21]=(w>>24)&0xFF;
        hdr[22]=h&0xFF; hdr[23]=(h>>8)&0xFF; hdr[24]=(h>>16)&0xFF; hdr[25]=(h>>24)&0xFF;
        hdr[26]=1; hdr[28]=24;
        hdr[34]=imgsz&0xFF; hdr[35]=(imgsz>>8)&0xFF; hdr[36]=(imgsz>>16)&0xFF; hdr[37]=(imgsz>>24)&0xFF;
        fwrite(hdr, 1, 54, f);
        unsigned char* row = (unsigned char*)malloc(padded);
        if (row) {
            memset(row, 0, padded);
            for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
                unsigned char* src = (unsigned char*)mapped + (u32)y * s_d3d.readback_pitch;
                for (u32 x = 0; x < w; x++) {
                    row[x*3+0] = src[x*4+2]; /* B */
                    row[x*3+1] = src[x*4+1]; /* G */
                    row[x*3+2] = src[x*4+0]; /* R */
                }
                fwrite(row, 1, padded, f);
            }
            free(row);
        }
        fclose(f);
        printf("[D3D12] dumped %s (%ux%u)\n", path, s_d3d.width, s_d3d.height);
    }
    D3D12_RANGE wr = {0, 0};
    s_d3d.readback_buf->lpVtbl->Unmap(s_d3d.readback_buf, 0, &wr);
}

/* ---------------------------------------------------------------------------
 * RSX frame capture ("rsxcap") -- a purpose-built GPU debugger. RSX_CAP=start
 * [:count[:stride]] snapshots whole frames to <RSX_CAP_DIR>/frame_NN/: a text
 * manifest of every op (in submission order, with full surface/shader/texture
 * state) plus a BMP of the backbuffer and every offscreen colour RT used that
 * frame. One frame, captured atomically -- no cross-frame guessing.
 * -----------------------------------------------------------------------*/

/* Shared 24-bit BMP writer for readbacks. R8G8B8A8_UNORM straight; the half/
 * float RT formats are |v|-tonemapped so signed/HDR data is visible. */
static void cap_write_bmp(const char* path, const void* mapped, u32 w, u32 h,
                          u32 pitch, u32 dxgi)
{
    FILE* f = fopen(path, "wb");
    if (!f) { printf("[RSXCAP] cannot open %s\n", path); return; }
    u32 rowb = (w * 3 + 3) & ~3u, datasz = rowb * h;
    u8 hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54; *(u32*)(hdr+14) = 40;
    *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
    *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
    fwrite(hdr, 1, 54, f);
    u8* line = (u8*)malloc(rowb);
    if (line) for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
        const u8* srow = (const u8*)mapped + (u64)y * pitch;
        memset(line, 0, rowb);
        for (u32 x = 0; x < w; x++) {
            float rv, gv, bv;
            if (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                const u16* hp = (const u16*)(srow + (u64)x * 8);
                float v[3];
                for (int c = 0; c < 3; c++) {
                    u16 hv = hp[c]; u32 s = (hv>>15)&1, e = (hv>>10)&0x1F, m = hv&0x3FF; float fv;
                    if (e == 0) fv = (float)m / 16777216.0f;
                    else { u32 fb = (s<<31)|((e-15+127)<<23)|(m<<13); memcpy(&fv,&fb,4); }
                    v[c] = fv;
                }
                rv = v[0]; gv = v[1]; bv = v[2];
            } else if (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                const float* fp = (const float*)(srow + (u64)x * 16);
                rv = fp[0]; gv = fp[1]; bv = fp[2];
            } else {
                const u8* p = srow + (u64)x * 4;
                rv = p[0]/255.0f; gv = p[1]/255.0f; bv = p[2]/255.0f;
            }
            float ar = rv<0?-rv:rv, ag = gv<0?-gv:gv, ab = bv<0?-bv:bv;
            if (ar>1) ar=1; if (ag>1) ag=1; if (ab>1) ab=1;
            line[x*3+0] = (u8)(ab*255.0f);
            line[x*3+1] = (u8)(ag*255.0f);
            line[x*3+2] = (u8)(ar*255.0f);
        }
        fwrite(line, 1, rowb, f);
    }
    free(line);
    fclose(f);
}

/* Copy one GPU resource into a fresh readback buffer and write it as a BMP.
 * Self-contained: waits, resets the frame command list, copies, executes,
 * waits, maps. `prior` is the resource's current tracked state (restored after
 * the copy so the caller's state tracking stays valid). */
static void cap_readback_write(ID3D12Resource* res, u32 w, u32 h, u32 dxgi,
                               D3D12_RESOURCE_STATES prior, u32 fi, const char* path)
{
    if (!res || !w || !h) { printf("[RSXCAP] skip %s (res=%p %ux%u)\n", path, (void*)res, w, h); return; }
    /* Dump at the resource's real (possibly RSX_RES_SCALE'd) size. */
    { D3D12_RESOURCE_DESC dd; res->lpVtbl->GetDesc(res, &dd);
      w = (u32)dd.Width; h = (u32)dd.Height; }
    u32 bpp = (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
              (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
    u32 pitch = (w * bpp + 255) & ~255u;

    ID3D12Resource* rb = NULL;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (u64)pitch * h; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    { HRESULT chr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&rb);
      if (FAILED(chr) || !rb) {
          printf("[RSXCAP] readback alloc failed hr=0x%08lX (%ux%u) %s\n", (unsigned long)chr, w, h, path);
          return; } }

    wait_for_gpu();
    s_d3d.cmd_allocators[fi]->lpVtbl->Reset(s_d3d.cmd_allocators[fi]);
    s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, s_d3d.cmd_allocators[fi], NULL);

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = prior;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)dxgi;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    src.pResource = res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    if (dxgi == DXGI_FORMAT_R24G8_TYPELESS) {   /* depth plane: the device says how (a typeless copy removed the device) */
        D3D12_RESOURCE_DESC dd; res->lpVtbl->GetDesc(res, &dd);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT nr = 0; UINT64 rsz = 0, tot = 0;
        s_d3d.device->lpVtbl->GetCopyableFootprints(s_d3d.device, &dd, 0, 1, 0, &fp, &nr, &rsz, &tot);
        if (tot <= (UINT64)pitch * h) dst.PlacedFootprint = fp;
    }
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        /* TEXUP_DBG=1: texture uploads per second. A cache that misses every
         * draw re-uploads megabytes per frame, which is the kind of GPU work
         * that trips a 2-second TDR while looking like nothing in a draw count. */
        { static int td = -1; if (td < 0) td = getenv("TEXUP_DBG") ? 1 : 0;
          if (td) { static long long n = 0, bytes = 0; static clock_t t0 = 0;
              n++; bytes += (long long)pitch * h;
              const clock_t now = clock();
              if (!t0) t0 = now;
              if (now - t0 >= CLOCKS_PER_SEC) {
                  fprintf(stderr, "[TEXUP] %lld uploads/s, %.1f MB/s\n",
                          n, bytes / 1048576.0);
                  n = 0; bytes = 0; t0 = now; } } }

    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter  = prior;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    ID3D12CommandList* cl[] = { (ID3D12CommandList*)s_d3d.cmd_list };
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cl);
    wait_for_gpu();

    void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)pitch * h};
    HRESULT mhr = rb->lpVtbl->Map(rb, 0, &rr, &mp);
    if (SUCCEEDED(mhr) && mp) {
        cap_write_bmp(path, mp, w, h, pitch, dxgi);
        /* Raw copy beside the BMP (the BMP clamps to 0..1 and drops alpha):
         * u32 w, h, dxgi, row bytes, then the tightly packed rows. */
        { char rp[512]; snprintf(rp, sizeof rp, "%s", path);
          char* dot = strrchr(rp, '.'); if (dot) strcpy(dot, ".raw");
          FILE* rf = fopen(rp, "wb");
          if (rf) { u32 hd[4] = { w, h, dxgi, w * bpp };
              fwrite(hd, 4, 4, rf);
              for (u32 y = 0; y < h; y++) fwrite((const u8*)mp + (size_t)y * pitch, 1, w * bpp, rf);
              fclose(rf); } }
        D3D12_RANGE wr = {0, 0};
        rb->lpVtbl->Unmap(rb, 0, &wr);
    } else printf("[RSXCAP] map failed hr=0x%08lX %s\n", (unsigned long)mhr, path);
    rb->lpVtbl->Release(rb);
}

volatile u32 g_cap_req_min = 0, g_cap_req_n = 0, g_cap_req_stride = 1;

/* RSX_CAP_SNAP_OP=<n> (off by default): copy of each off-RT op n samples,
 * taken during replay just before op n, written by the next capture. The
 * end-of-frame RT dumps miss targets that are cleared and redrawn later. */
static struct { ID3D12Resource* res; u32 off, w, h, dxgi; } s_snap[NTEX];
/* RSX_CAP_STEPS=<hex off> (debug, default off): copy of that colour target
 * taken just before each draw into it whose fragment program differs from the
 * previous snapshot's, up to STEP_MAX a batch; written by the next capture as
 * step_NN_opNNNN_fpXXXXXXXX.bmp. Bisects which draw puts something on screen. */
#define STEP_MAX 160
static struct { ID3D12Resource* res; u32 w, h, dxgi; int op; u32 fp; } s_step[STEP_MAX];
static int s_nstep = 0, s_step_valid = 0;
static u32 step_from_get(void)   /* RSX_CAP_STEPS_FROM=<op>: first op to snapshot */
{
    static int i = 0; static u32 v = 0;
    if (!i) { i = 1; const char* e = getenv("RSX_CAP_STEPS_FROM"); v = e ? (u32)strtoul(e, NULL, 10) : 0; }
    return v;
}
static u32 step_off_get(void)
{
    static int i = 0; static u32 v = 0;
    if (!i) { i = 1; const char* e = getenv("RSX_CAP_STEPS"); v = e ? (u32)strtoul(e, NULL, 16) : 0; }
    return v;
}
/* A draw that samples its own colour target (MotorStorm's tyre tracks read the
 * scene RT 0x00750000 they draw into) reads a copy taken just before the draw.
 * Sampling a resource bound as a render target is undefined in D3D12 and came
 * out as see-through blue stripes. One copy per OffRT slot. SELF_RT_COPY=0 off. */
static struct { ID3D12Resource* res; u32 w, h, dxgi; D3D12_RESOURCE_STATES st; } s_selfcp[MAX_OFF_RTS];
/* A texture whose address is inside an offscreen RT's first row samples that
 * RT from a column in: split-screen draws each player's scene into one half of
 * a 1280x720 target, and player 2's post pass binds the target 640 pixels in.
 * Matching RTs by start address alone missed it, and player 2's view was
 * black. The region is copied into s_subcp[slot] (at its left edge) right
 * before the draw. */
static struct { ID3D12Resource* res; u32 w, h, dxgi; D3D12_RESOURCE_STATES st;
                u32 kx, ky, kgen, kframe, kw, kh; int kv; } s_subcp[MAX_OFF_RTS];
/* Draws into each RT slot so far (colour), for s_subcp: a region already copied
 * this frame, of an RT not drawn to since, is not copied again. 4-player split
 * screen reads players 2-4's quadrants in many post-pass draws, and each copy
 * was most of the RT: 10 fps at 3x on an RTX 4070. SUBCP_CACHE=0 off. */
static u32 s_rt_wgen[MAX_OFF_RTS];
/* SUBCP_LOG=1 (debug): s_subcp copies, cache hits and writes to their RTs for 2 frames once the
 * frame count passes SUBCP_LOG_AT (default 3000, mid-race). */
static int subcp_log_on(void)
{
    static int en = -1; static u32 at;
    if (en < 0) { const char* e = getenv("SUBCP_LOG"); en = e && e[0] == '1';
                  const char* a = getenv("SUBCP_LOG_AT"); at = a ? (u32)atoi(a) : 3000u; }
    return en && s_d3d.frame_count >= at && s_d3d.frame_count < at + 2;
}
/* Which texture units each fragment program actually samples, filled at
 * compile time. Hundreds of draws bind their target to a unit they never read;
 * copying for those would cost a full-screen copy each. */
/* Keyed by address, so the entry also carries the code hash: a race reload puts
 * other programs at old addresses. Merging masks across them (and, once 1024
 * addresses had been seen, "unknown = every unit" for each new one) made the
 * second race convert depth / copy its target before most draws: GPU time per
 * frame 5 -> 12+ ms, 60 -> 43 fps (the player's "2nd race 100%" report). A
 * different program at an address replaces the mask; a full table overwrites
 * the home slot (8 probes) instead of forgetting the program. */
#define FPUSE_N 8192u
#define FPUSE_PROBE 8u
static struct { u32 fp, uhash, mask; } s_fpuse[FPUSE_N];
static void fpuse_set(u32 fp, u32 uhash, u32 mask)
{
    const u32 h = (fp >> 4) & (FPUSE_N - 1u);
    u32 i = h;
    for (u32 k = 0; k < FPUSE_PROBE; k++, i = (i + 1) & (FPUSE_N - 1u))
        if (!s_fpuse[i].fp || s_fpuse[i].fp == fp) {
            const int same = s_fpuse[i].fp == fp && s_fpuse[i].uhash == uhash;
            s_fpuse[i].mask = (same ? s_fpuse[i].mask : 0) | mask;
            s_fpuse[i].fp = fp; s_fpuse[i].uhash = uhash; return; }
    s_fpuse[h].fp = fp; s_fpuse[h].uhash = uhash; s_fpuse[h].mask = mask;
}
static u32 fpuse_get(u32 fp)   /* unknown program: assume every unit */
{
    u32 i = (fp >> 4) & (FPUSE_N - 1u);
    for (u32 k = 0; k < FPUSE_PROBE; k++, i = (i + 1) & (FPUSE_N - 1u)) {
        if (s_fpuse[i].fp == fp) return s_fpuse[i].mask;
        if (!s_fpuse[i].fp) break;
    }
    return 0xFFFFFFFFu;
}
/* PSOs are shared by code, but usage is looked up by guest address. A cache
 * hit at a new address must inherit the compiled program's mask; otherwise
 * it stays "unknown" and forces depth conversions for every bound unit.
 * FP_USE_ALIAS=0 restores the old cache-hit behaviour for A/B profiling. */
static void fpuse_alias(u32 fp, u32 uhash, u32 mask)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("FP_USE_ALIAS"); on = !(e && e[0] == '0'); }
    if (on) fpuse_set(fp, uhash, mask);
}
static int snap_op_get(void)
{
    static int v = -2;
    if (v == -2) { const char* e = getenv("RSX_CAP_SNAP_OP"); v = e ? atoi(e) : -1; }
    return v;
}

static void rsx_capture_frame(u32 fi, u32 ndraws, u32 capidx)
{
    char dir[300]; const char* base = getenv("RSX_CAP_DIR");
    if (!base || !*base) base = "rsxcap";
    CreateDirectoryA(base, NULL);
    snprintf(dir, sizeof dir, "%s/frame_%02u", base, capidx);
    CreateDirectoryA(dir, NULL);
    char path[512];

    /* Manifest: every op in submission order with full state. */
    snprintf(path, sizeof path, "%s/manifest.txt", dir);
    FILE* mf = fopen(path, "w");
    if (mf) {
        fprintf(mf, "frame_count=%llu draws=%u backbuffer=%ux%u\n",
                (unsigned long long)s_d3d.frame_count, ndraws, s_d3d.width, s_d3d.height);
        for (int i = 0; i < MAX_OFF_RTS; i++)
            if (s_d3d.off_rt[i].res)   /* idle ones too: a live idle RT still matches sub-region lookups */
                fprintf(mf, "offrt[%d] off=0x%08X %ux%u dxgi=%u%s\n", i, s_d3d.off_rt[i].off,
                        s_d3d.off_rt[i].w, s_d3d.off_rt[i].h, s_d3d.off_rt[i].dxgi,
                        s_d3d.off_rt[i].used ? "" : " idle");
        fprintf(mf, "--- ops ---\n");
        for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
            const D3D12DrawRecord* r = &t_batch->draws[d];
            if (r->is_clear)
                fprintf(mf, "op%03u CLEAR rt=0x%08X mrt=0x%X/0x%X/0x%X cc=(%.3f,%.3f,%.3f,%.3f) mask=0x%X nocol=%d\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->cc[0], r->cc[1], r->cc[2], r->cc[3],
                        r->clear_mask, (int)r->no_color);
            else {
                fprintf(mf, "op%03u DRAW  rt=0x%08X mrt=0x%X/0x%X/0x%X vp=%u,%u,%ux%u fp=0x%08X vs=%d "
                            "n=%u cmask=%X blend=%d bk=0x%X t0=0x%08X t1=0x%08X t2=0x%08X t3=0x%08X sfmt=0x%X "
                            "zs=0x%llX sref=%u cull=0x%X z=0x%08X gp=0x%X sc=%u,%u,%ux%u at=0x%X\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->vp_x, r->vp_y, r->vp_w, r->vp_h,
                        r->fp_addr, r->vs_idx, r->vertex_count, r->cmask, r->blend, r->blend_key,
                        r->tex[0].raw, r->tex[1].raw, r->tex[2].raw, r->tex[3].raw, r->rt_fmt,
                        (unsigned long long)r->zs_key, (unsigned)r->stencil_ref, (unsigned)r->cull,
                        r->zeta_off, r->gprim, r->sc_x, r->sc_y, r->sc_w, r->sc_h, r->alpha_ctl);
                /* a0 (position) bbox as uploaded to vp_vb, to spot a draw with an
                 * outlier/zero vertex. Parity is post-flip here (see below). */
                if (r->is_vp && s_d3d.vp_vb_mapped && !r->gpu_vb) {
                    const u32 st = (vtx_pack_off() || r->vs_idx < 0 || r->vs_idx >= s_d3d.vp_vs_n) ? 256u
                        : (u32)vp_popc16(s_d3d.vp_vs[r->vs_idx].in_mask) * 16u;
                    u32 nv = r->vertex_count; if (nv > 65536) nv = 65536;
                    if (st && (u64)r->vb_byte_offset + (u64)nv * st <= (u64)MAX_VERTICES * 256) {
                        const u8* vb = (const u8*)s_d3d.vp_vb_mapped
                            + (u64)(t_batch->vp_parity ^ 1) * MAX_VERTICES * 256 + r->vb_byte_offset;
                        float mn[4] = { 1e30f, 1e30f, 1e30f, 1e30f }, mx[4] = { -1e30f, -1e30f, -1e30f, -1e30f };
                        u32 nz = 0, nn = 0;
                        for (u32 v = 0; v < nv; v++) { const float* s = (const float*)(vb + (u64)v * st);
                            if (s[0] == 0.0f && s[1] == 0.0f && s[2] == 0.0f) nz++;
                            for (int k = 0; k < 4; k++) { float f = s[k];
                                if (!(f == f) || f > 1e20f || f < -1e20f) { nn++; continue; }
                                if (f < mn[k]) mn[k] = f; if (f > mx[k]) mx[k] = f; } }
                        fprintf(mf, "      bb=(%.4g %.4g %.4g %.4g)-(%.4g %.4g %.4g %.4g) zero=%u bad=%u st=%u idx=%d ic=%u\n",
                                mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2], mx[3], nz, nn, st,
                                r->indexed, r->index_count);
                        /* a3 (colour) range over the draw, when the program reads it. */
                        if (st != 256u && (s_d3d.vp_vs[r->vs_idx].in_mask & 8u)) {
                            const u32 cs = (u32)vp_popc16(s_d3d.vp_vs[r->vs_idx].in_mask & 7u) * 16u;
                            float cmn[4] = { 9, 9, 9, 9 }, cmx[4] = { -9, -9, -9, -9 };
                            for (u32 v = 0; v < nv; v++) { const float* s = (const float*)(vb + (u64)v * st + cs);
                                for (int k = 0; k < 4; k++) { if (s[k] < cmn[k]) cmn[k] = s[k]; if (s[k] > cmx[k]) cmx[k] = s[k]; } }
                            fprintf(mf, "      a3=(%.3f %.3f %.3f %.3f)-(%.3f %.3f %.3f %.3f)\n",
                                    cmn[0], cmn[1], cmn[2], cmn[3], cmx[0], cmx[1], cmx[2], cmx[3]);
                        }
                        /* RSX_CAP_VDUMP=<fp hex>: every packed input of every vertex. */
                        { const char* vd = getenv("RSX_CAP_VDUMP");
                          if (vd && (u32)strtoul(vd, NULL, 16) == r->fp_addr && st != 256u) {
                            const u32 na = st / 16u, im = s_d3d.vp_vs[r->vs_idx].in_mask;
                            fprintf(mf, "      vin_mask=0x%04X\n", im);
                            for (u32 v = 0; v < nv; v++) { const float* s = (const float*)(vb + (u64)v * st);
                                fprintf(mf, "      v%u", v);
                                for (u32 k = 0; k < na * 4u; k++) fprintf(mf, "%s%.4g", (k & 3) ? " " : " | ", s[k]);
                                fprintf(mf, "\n"); } } }
                    }
                }
                for (int u = 0; u < NTEX; u++)
                    if (r->tex[u].set)
                        fprintf(mf, "      t%d off=0x%08X fmt=0x%02X (%s%s) %ux%u remap=0x%04X addr=0x%X filt=0x%X bord=0x%08X\n", u,
                                r->tex[u].off, r->tex[u].fmt,
                                (r->tex[u].fmt & 0x20) ? "LN" : "SZ",
                                (r->tex[u].fmt & 0x40) ? ",NR" : "",
                                r->tex[u].w, r->tex[u].h, r->tex[u].ctrl1 & 0xFFFF,
                                r->tex[u].addr, r->tex[u].filter, r->tex[u].border);
            }
        }
        /* Per-draw VP constant banks for the first few offscreen-RT geometry
         * draws: c[0..3] is the projection row-major for most CG VPs; also scan
         * for the largest non-zero slot so a mis-placed MVP is obvious. Records
         * live at slot==draw-index; parity is post-^1 here (capture is after the
         * frame's vp_parity flip), so read the other half. */
        if (s_d3d.vp_cb_mapped) {
            u32 par = (u32)(t_batch->vp_parity ^ 1);
            fprintf(mf, "--- vp constants (first offscreen geometry draws) ---\n");
            int shown = 0;
            for (u32 d = 0; d < ndraws && d < MAX_DRAWS && shown < 4; d++) {
                const D3D12DrawRecord* r = &t_batch->draws[d];
                if (r->is_clear || !r->rt_off) continue;
                const float* c = (const float*)((const char*)s_d3d.vp_cb_mapped
                    + ((u64)par * MAX_DRAWS + d) * VP_CB_STRIDE);
                int last_nz = -1; float maxabs = 0.0f;
                for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++) {
                    float a = c[i] < 0 ? -c[i] : c[i];
                    if (a > 1e-9f) last_nz = i;
                    if (a > maxabs) maxabs = a;
                }
                fprintf(mf, "op%03u vs=%d lastNZslot=%d maxabs=%.3f\n",
                        d, r->vs_idx, last_nz / 4, maxabs);
                if (shown == 0) {   /* full non-zero slot dump for the 1st draw */
                    for (int s = 0; s <= last_nz / 4; s++) {
                        const float* v = c + s * 4;
                        if ((v[0]||v[1]||v[2]||v[3]))
                            fprintf(mf, "   c[%3d] = %9.4f %9.4f %9.4f %9.4f\n",
                                    s, v[0], v[1], v[2], v[3]);
                    }
                }
                shown++;
            }
        }
        /* White race intro (2026-11-03): b1 (texscale/alphatest/fp_k) and the
         * non-zero VP slots of the first draw of each main-scene FP, which is
         * where the colour already comes out white. */
        if (s_d3d.vp_cb_mapped && s_d3d.vp_fpcb_mapped) {
            static const u32 want[] = { 0x02B9EF81u, 0x04997D81u, 0x02193941u,
                0x0074C781u, 0x0074B181u, 0x0074AB41u, 0x07672DC1u,
                0x070B0701u, 0x07200641u, 0x02FF05C1u, 0x02B9EC81u, 0x022CD841u };
            u32 par = (u32)(t_batch->vp_parity ^ 1);
            fprintf(mf, "--- main-scene draw constants ---\n");
            for (int w = 0; w < (int)(sizeof want / sizeof want[0]); w++)
                for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
                    const D3D12DrawRecord* r = &t_batch->draws[d];
                    if (r->is_clear || r->fp_addr != want[w]) continue;
                    const float* k = (const float*)((const char*)s_d3d.vp_fpcb_mapped
                        + ((u64)par * MAX_DRAWS + r->cb_slot) * VP_FPCB_STRIDE);
                    fprintf(mf, "op%03u fp=0x%08X vs=%d slot=%u\n", d, r->fp_addr, r->vs_idx, r->cb_slot);
                    fprintf(mf, "   win=0x%08X\n", r->shader_window);
                    for (int s = 0; s < 5 + 64 + 1; s++) {
                        if (s >= 21 && !(k[s*4] || k[s*4+1] || k[s*4+2] || k[s*4+3])) continue;
                        fprintf(mf, "   b1[%2d] = %9.4f %9.4f %9.4f %9.4f%s\n", s,
                                k[s*4], k[s*4+1], k[s*4+2], k[s*4+3], s >= 5 ? "  (fp_k)" : "");
                    }
                    const float* c = (const float*)((const char*)s_d3d.vp_cb_mapped
                        + ((u64)par * MAX_DRAWS + r->cb_slot) * VP_CB_STRIDE);
                    for (int s = 0; s < RSX_MAX_VERTEX_CONSTANTS; s++) {
                        const float* v = c + s * 4;
                        if (v[0] || v[1] || v[2] || v[3])
                            fprintf(mf, "   c[%3d] = %9.4f %9.4f %9.4f %9.4f\n", s, v[0], v[1], v[2], v[3]);
                    }
                    break;
                }
        }
        fclose(mf);
    }

    /* Backbuffer (in PRESENT state at capture time) + every used offscreen RT. */
    snprintf(path, sizeof path, "%s/backbuffer.bmp", dir);
    cap_readback_write(s_d3d.render_targets[fi], s_d3d.width, s_d3d.height,
                       DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT, fi, path);
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (!r->res || !r->used) continue;
        { const char* only = getenv("RSX_CAP_ONLY");   /* debug: dump just this RT */
          if (only && *only && (u32)strtoul(only, NULL, 16) != r->off) continue; }
        snprintf(path, sizeof path, "%s/rt_%08X.bmp", dir, r->off);
        cap_readback_write(r->res, r->w, r->h, r->dxgi, r->st, fi, path);
    }
    for (int k = 0; k < s_step_valid; k++) {
        if (!s_step[k].res) continue;
        snprintf(path, sizeof path, "%s/step_%02d_op%04d_fp%08X.bmp", dir, k, s_step[k].op, s_step[k].fp);
        cap_readback_write(s_step[k].res, s_step[k].w, s_step[k].h, s_step[k].dxgi,
                           D3D12_RESOURCE_STATE_COPY_DEST, fi, path);
    }
    /* RSX_CAP_SNAP_OP=<n>: the off-RTs op n sampled, as they were just before it ran. */
    for (int u = 0; u < NTEX; u++) {
        if (!s_snap[u].res) continue;
        snprintf(path, sizeof path, "%s/snap%03d_t%d_%08X.bmp", dir, snap_op_get(), u, s_snap[u].off);
        cap_readback_write(s_snap[u].res, s_snap[u].w, s_snap[u].h, s_snap[u].dxgi,
                           D3D12_RESOURCE_STATE_COPY_DEST, fi, path);
    }
    printf("[RSXCAP] frame %llu -> %s (%u ops)\n",
           (unsigned long long)s_d3d.frame_count, dir, ndraws);
}

/* Decompile the captured RSX vertex program to HLSL and build the VP PSO
 * (decompiled VS + atlas alpha-test PS). One-shot per program. */
static void compile_vp(void)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!st || st->vp_ucode_bytes < 16 || !s_d3d.vp_root_sig) return;

    static char hlsl[64 * 1024];
    int ni = rsx_vp_decompile(st->vp_ucode, st->vp_ucode_bytes, hlsl, sizeof hlsl);
    /* Does this VP read vp_c[0..3]? Gates the garbage-projection fallback:
     * programs keeping their MVP elsewhere (gcm/cube: c[256..259]) must not
     * have c[0..3] stomped nor the viewport z-lane overridden. */
    s_d3d.vp_uses_c03 = (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
                         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    if (ni <= 0) { printf("[VP] decompile failed (%d)\n", ni); s_d3d.vp_compiled_bytes = st->vp_ucode_bytes; return; }
    if (getenv("VP_DUMP")) {
        FILE* vf = fopen("vp_dump.hlsl", "w");
        if (vf) { fwrite(hlsl, 1, strlen(hlsl), vf); fclose(vf);
                  printf("[VP] dumped vp_dump.hlsl (%d instrs)\n", ni); }
        printf("[VPRAW] first 3 instrs (%u ucode bytes):\n", st->vp_ucode_bytes);
        for (u32 _q = 0; _q < 48 && _q < st->vp_ucode_bytes; _q += 16)
            printf("[VPRAW]  d0=%02X%02X%02X%02X d1=%02X%02X%02X%02X d2=%02X%02X%02X%02X d3=%02X%02X%02X%02X\n",
                st->vp_ucode[_q+0],st->vp_ucode[_q+1],st->vp_ucode[_q+2],st->vp_ucode[_q+3],
                st->vp_ucode[_q+4],st->vp_ucode[_q+5],st->vp_ucode[_q+6],st->vp_ucode[_q+7],
                st->vp_ucode[_q+8],st->vp_ucode[_q+9],st->vp_ucode[_q+10],st->vp_ucode[_q+11],
                st->vp_ucode[_q+12],st->vp_ucode[_q+13],st->vp_ucode[_q+14],st->vp_ucode[_q+15]);
    }

    /* Pixel shader mirrors dbgfont's FP: sample the atlas coverage at TEXCOORD0
     * (VP output o[7]), alpha-test at 0.5, output the vertex color (o[1]). */
    static const char ps[] =
        "Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
        "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
        "float4 main(PSIn i):SV_TARGET{ float cov = tex.Sample(smp, i.t0.xy).r;\n"
        "  if (cov <= 0.5) discard; return float4(i.col0.rgb, 1); }\n";

    ID3DBlob *vb=NULL,*pb=NULL,*e=NULL;
    HRESULT hr = D3DCompile(hlsl, strlen(hlsl), "vp", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &e);
    if (FAILED(hr)) { printf("[VP] VS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }
    hr = D3DCompile(ps, sizeof(ps)-1, "vpps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &e);
    if (FAILED(hr)) { printf("[VP] PS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); if(vb)vb->lpVtbl->Release(vb); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }

    /* The decompiled VS declares inputs a0:ATTR0 .. a15:ATTR15 and the HLSL
     * compiler keeps whichever the program body reads. D3D12 requires EVERY VS
     * input to have a matching input-layout element (by semantic name+index),
     * so declare all 16 ATTR slots. (The old single "POSITION" element matched
     * NO VS input once the decompiler switched to ATTR semantics -> PSO failed
     * with E_INVALIDARG for every VP, blanking cellmark's text and vkcube.)
     * The VP path uploads only attrib0 to vp_vb (one float4/vertex), so every
     * slot reads that same float4 at offset 0; attributes other than position
     * therefore alias attrib0 for now (colours/uv wrong until the VP path
     * uploads multiple attributes), but geometry is correct and the PSO is
     * valid. */
    D3D12_INPUT_ELEMENT_DESC il[16];
    for (int _e = 0; _e < 16; _e++) {
        il[_e].SemanticName = "ATTR";
        il[_e].SemanticIndex = _e;
        il[_e].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        il[_e].InputSlot = 0;
        /* 256-byte generic VP vertex: every ATTRi is a float4 slot at i*16
         * (read_vp_vertex converts each enabled RSX attrib by type; disabled
         * slots hold (0,0,0,1)). Covers tiny3d (a0/a3/a8), SDK gcm samples
         * (a0/a1/a2), dbgfont -- no aliasing. */
        il[_e].AlignedByteOffset = (UINT)(_e * 16);
        il[_e].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_e].InstanceDataStepRate = 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb); pd.VS.BytecodeLength = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb); pd.PS.BytecodeLength = pb->lpVtbl->GetBufferSize(pb);
    pd.InputLayout.pInputElementDescs = il; pd.InputLayout.NumElements = 16;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* Depth test ON (LESS_EQUAL, matching the guest's rsxtiny_DepthTestFunc 515 /
     * CELL_GCM_LEQUAL). Without it the cube's faces drew in submission order and
     * back faces overwrote the front -> you saw through the near face to the
     * darker interior. The depth buffer is bound + cleared to 1.0 each frame. */
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.SampleDesc.Count = 1;
    hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_vp);

    /* Second PSO: same VS but a COLOUR-only PS (no texture sample, no alpha
     * discard) for untextured 3D geometry (vkcube's cube). The atlas PS above
     * samples a texture and discards where coverage<=0.5, which blanks any draw
     * with no atlas bound. */
    {
        static const char ps_col[] =
            "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
            "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
            "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
            "float4 main(PSIn i):SV_TARGET{ return float4(i.col0.rgb, 1); }\n";
        ID3DBlob *pcb=NULL,*ec=NULL;
        if (SUCCEEDED(D3DCompile(ps_col, sizeof(ps_col)-1, "vppsc", NULL, NULL,
                                 "main", "ps_5_0", 0, 0, &pcb, &ec)) && pcb) {
            pd.PS.pShaderBytecode = pcb->lpVtbl->GetBufferPointer(pcb);
            pd.PS.BytecodeLength  = pcb->lpVtbl->GetBufferSize(pcb);
            HRESULT hr2 = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pd, &IID_ID3D12PipelineState,
                (void**)&s_d3d.pipeline_state_vp_color);
            printf(SUCCEEDED(hr2) ? "[VP] colour pipeline ready\n"
                                  : "[VP] colour PSO FAIL (0x%08lX)\n", hr2);
            pcb->lpVtbl->Release(pcb);
        }
        if (ec) ec->lpVtbl->Release(ec);
    }
    /* Keep the VS bytecode for guest-FP PSO builds (vp_get_fp_pso); bump the
     * generation so cached FP PSOs built against the old VS are rebuilt. */
    if (s_d3d.vp_vs_blob) s_d3d.vp_vs_blob->lpVtbl->Release(s_d3d.vp_vs_blob);
    s_d3d.vp_vs_blob = vb;
    s_d3d.vp_gen++;
    pb->lpVtbl->Release(pb);
    s_d3d.vp_compiled_bytes = st->vp_ucode_bytes;
    if (SUCCEEDED(hr)) { s_d3d.vp_ready = 1; printf("[VP] pipeline ready (%d instrs)\n", ni); }
    else {
        printf("[VP] PSO creation FAIL (0x%08lX)\n", hr);
        /* Drain the debug layer's message queue to get the EXACT validation
         * reason (E_INVALIDARG is otherwise opaque). One-shot. */
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            for (UINT64 mi = 0; mi < n; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len)))
                    printf("[VP][DBG] %s\n", m->pDescription);
                free(m);
            }
            iq->lpVtbl->Release(iq);
        }
    }
}

/* Build (or fetch) a PSO pairing the current decompiled VS with the guest's
 * FRAGMENT program at fp_addr: read the FP ucode from guest memory, decompile
 * to HLSL (rsx_fp_decompiler), compile, and cache. This replaces the two
 * hardcoded pixel shaders for draws whose FP we can translate -- e.g.
 * gcm/cube's plasma FP `c = tex2D(t0, uv).x; out = (c, 0, c, 1)`. */
#include "rsx_fp_decompiler.h"
#include "rsx_vp_decompiler.h"

/* Hash + compile the CURRENT rsx_state vertex program into the VS cache;
 * returns the cache slot (or -1). Called at draw-record time so each draw
 * carries the VP that was loaded when it was submitted. */
static u32 vp_hash_ucode(const u8* p, u32 n)
{
    static rsx_vp_hash_cache cache;
    static int on = -1;
    if (on < 0) { const char* e = getenv("VP_HASH_CACHE"); on = !(e && e[0] == '0'); }
    return on ? rsx_vp_hash_cached(&cache, p, n) : rsx_vp_hash_raw(p, n);
}

static u32 s_fp_gen;   /* defined with the vertex fetch below; bumped at every draw entry */

#include "rsx_gpu_normal.h"
extern int rsx_mods_have_shaders;   /* defined with the texture-replace code below */
extern int (*rsx_mods_shader_path)(u32 fp_addr, char* out, size_t n);
static int gpu_normal_on(void)
{
    static int on=-1;
    if(on<0) {const char* e=getenv("VTX_GPU_NORMAL"); on=e && e[0]=='1' && !getenv("VTX_FETCH_SLOW");}
    return on;
}
static int vp_get_vs_impl(const rsx_state* st);
#include "rsx_shader_list.h"
static int   pso_async_on(void);
static void* paj_vs_claim(const char* hlsl, u32 hash);   /* NULL: compile it here */
static void  paj_vs_submit(void* job);
/* One lookup per draw: the vertex fetch asks for the program's input mask
 * before the draw is recorded, and the lookup hashes the whole program. */
static int vp_get_vs(const rsx_state* st)
{
    static u32 gen; static const rsx_state* mst; static int slot; static u32 mclip;
    sl_warm_guest();
    const u32 clip = st ? st->user_clip_ctl : 0;
    if (gen && gen == s_fp_gen && mst == st && mclip == clip) return slot;
    slot = vp_get_vs_impl(st); gen = s_fp_gen; mst = st; mclip = clip;
    return slot;
}

static int vp_get_vs_impl(const rsx_state* st)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    if (!st || st->vp_ucode_bytes < 16) return -1;
    /* Start at the instruction SET_TRANSFORM_PROGRAM_START selects, not at 0.
     * The microcode store holds every resident program -- this title keeps its
     * scene, fluid, caustics and droplet programs in it at once -- so
     * decompiling from 0 ran the scene's transform for every draw. That is why
     * the fluid's 114300 vertices rasterized nothing: they were being pushed
     * through the wrong program.
     * VP_START_OFF=1 restores the old always-from-zero behaviour. */
    u32 vstart = 0;
    { static int off = -1; if (off < 0) off = getenv("VP_START_OFF") ? 1 : 0;
      if (!off) vstart = st->transform_program_start * 16u; }
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* vuc = st->vp_ucode + vstart;
    u32 vlen = st->vp_ucode_bytes - vstart;
    /* Hash the program's own bytes, up to its end bit, not everything behind it in the store (as the Metal
     * backend does). A title that keeps several programs resident and uploads another one behind the program it
     * draws with changed that hash on every upload, so nearly every draw missed the cache and ran D3DCompile. */
    { extern u32 rsx_vp_program_size_instrs(const u8*, u32);
      const u32 instrs = rsx_vp_program_size_instrs(vuc, vlen);
      if (instrs) vlen = instrs * 16u; }
    u32 hash = vp_hash_ucode(vuc, vlen);
    /* User clip planes (NV4097_SET_USER_CLIP_PLANE_CONTROL, 0x1478). The VP
     * writes plane distances to o[5]/o[6]; which planes are live is register
     * state. This backend ignored it, so a planar reflection's mirrored scene
     * was never cut at the water plane and leaked as a colourful strip along
     * MotorStorm's shoreline. The ops are part of the VS identity.
     * RSX_NO_USER_CLIP=1 restores the old unclipped behaviour. */
    u32 ucp = 0;
    { static int off = -1; if (off < 0) off = getenv("RSX_NO_USER_CLIP") ? 1 : 0;
      if (!off) { const u32 ctl = st->user_clip_ctl;
        for (u32 p = 0; p < 6; p++) { const u32 op = (ctl >> (p * 4u)) & 0xFu;
          if (op == 1u || op == 2u) ucp |= op << (p * 2u); } } }
    if (ucp) hash = (hash ^ (ucp * 0x9E3779B1u)) * 0x85EBCA6Bu + 1u;
    for (int i = 0; i < s_d3d.vp_vs_n; i++)
        if (s_d3d.vp_vs[i].hash == hash) {
            if (s_d3d.vp_vs[i].pending && !s_sl_vs) paj_want_vs(hash);
            return i;
        }
    if (!s_sl_vs) sl_rec_vs(vuc, vlen, hash, st->user_clip_ctl);

    static char hlsl[262144];
    int ni = rsx_vp_decompile(vuc, vlen, hlsl, sizeof hlsl);
    if (ni <= 0) return -1;
    { extern u32 rsx_vp_txl_units(const u8*, u32);
      const u32 tu = rsx_vp_txl_units(vuc, vlen);
      if (tu) { static int _t = 0; if (PS3_LOG_FIRST(_t, 32)) {
        for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) if ((tu >> u) & 1u) {
          const rsx_texture_state* t = &st->vertex_textures[u];
          fprintf(stderr, "[VTEX] vs=%d uses TXL unit %u: ctl0=%08X off=%08X fmt=%08X rect=%08X ctl3=%08X filt=%08X addr=%08X\n",
                  s_d3d.vp_vs_n, u, t->control0, t->offset, t->format, t->image_rect, t->control3, t->filter, t->address); } } } }
    if (gpu_normal_on() && !rsx_gpu_normal_hlsl(hlsl,sizeof hlsl)) return -1;
    /* Distance fade: MotorStorm's VPs write viewdepth^2 * c57 (1/200^2) to
     * t6.w / t7.w as a shadow fade factor. Past 200 units it exceeds 1 and the
     * FP's lerp extrapolates, turning far foliage and hillsides vivid blue on
     * The Rift. Every c57 use in the game is this one fade, so cap it to 0..1.
     * RSX_NO_FADE_SAT=1 restores the uncapped value. */
    { static int off = -1; if (off < 0) off = getenv("RSX_NO_FADE_SAT") ? 1 : 0;
      if (!off) { extern void rsx_d3d_hlsl_replace_all(char*, size_t, const char*, const char*);
        rsx_d3d_hlsl_replace_all(hlsl, sizeof hlsl, "((vp_c[57]).xxxx)));",
                                 "((vp_c[57]).xxxx))); _v = saturate(_v);"); } }
    /* VP_DUMPALL=1: write every compiled vertex program to vp_<index>.hlsl, the
     * index being the one the RSX_CAP manifest prints as vs=<n>. */
    if ((getenv("VP_DUMPALL") && s_d3d.vp_vs_n < 64) ||
        (getenv("VP_DUMPONE") && atoi(getenv("VP_DUMPONE")) == s_d3d.vp_vs_n)) {
        char pn[32]; snprintf(pn, sizeof pn, "vp_%d.hlsl", s_d3d.vp_vs_n);
        FILE* f = fopen(pn, "w");
        if (f) { fprintf(f, "/* vs=%d hash=%08X %d instrs */%s", s_d3d.vp_vs_n, hash, ni, hlsl); fclose(f); } }
    if (getenv("VP_DUMP")) { static int _d=0; if (PS3_LOG_FIRST(_d, 4)) {
        FILE* f = fopen("vp2_dump.hlsl", _d==1 ? "w" : "a");
        if (f) { fprintf(f, "/* per-draw VS hash pending, %d instrs */%s%s", ni, hlsl, "\n"); fclose(f); } } }
    /* RSX_DBG_VP=<hex tex0 offset>: write the vertex program belonging to the draws
     * that bind that texture. vp2_dump.hlsl holds whichever four programs were
     * compiled first, which need not include the one under investigation -- and
     * reading the wrong program sends you chasing the wrong constants. */
    { static const char* dp = (const char*)1; static u32 wantp = 0; static int done = 0;
      if (dp == (const char*)1) { dp = getenv("RSX_DBG_VP");
                                  wantp = dp ? (u32)strtoul(dp, NULL, 16) : 0; }
      if (wantp && !done && s_d3d.cur_texs[0].raw == wantp) {
          done = 1;
          FILE* f = fopen("duck_vp.hlsl", "w");
          if (f) { fprintf(f, "/* duck VP, %d instrs, tex0=0x%X */%s", ni, wantp, hlsl);
                   fclose(f); }
          fprintf(stderr, "[DUCKVP] wrote duck_vp.hlsl (%d instrs)%c", ni, 10);
      } }
    /* VP_BYPASS=1: replace the guest transform with a direct map of attribute 0
     * into clip space. If geometry appears with this on, everything from the
     * input layout through raster/depth/present is sound and the fault is the
     * transform (constants or the decompiled program); if it stays blank, the
     * fault is upstream of the shader -- the attribute binding itself. Patched
     * in place, space-padded to the original length so offsets stay valid. */
    /* VP_W_ONE=1: keep the guest transform but force the clip-space w to 1.
     * Different from VP_BYPASS, which replaces the whole position: this tests
     * only the hypothesis that w is wrong. This title's VP ends
     *   { float4 _v = (float4)((vp_c[467]).xxxx); o[0].w = _v.w; }
     * with c467 = (-1, 1, 0, 0), so w = -1 and the clipper discards every
     * vertex. Patched in place, space-padded so offsets stay valid. */
    if (getenv("VP_W_ONE")) {
        static const char anchor[] = "o[0].w = _v.w;";
        static const char repl[]   = "o[0].w = 1.0;";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    if (getenv("VP_BYPASS")) {
        static const char anchor[] =
            "Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);";
        static const char repl[] = "Out.pos = float4(v[0].xy * 0.5, 0.5, 1.0);";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    if (ucp && rsx_vp_apply_user_clip(hlsl, sizeof hlsl, ucp) < 0) {
        static int _u=0; if (PS3_LOG_FIRST(_u, 4))
            fprintf(stderr, "[UCLIP] ctl=0x%X not applied (decompiler form), drawing unclipped\n", st->user_clip_ctl);
    } else if (ucp) { static int _u2=0; if (PS3_LOG_FIRST(_u2, 4))
            fprintf(stderr, "[UCLIP] ctl=0x%X ops=0x%X applied (hash=0x%08X)\n", st->user_clip_ctl, ucp, hash); }
    ID3DBlob* vb = NULL; ID3DBlob* e = NULL;
    /* PSO_ASYNC: a shader that isn't in the disk cache compiles on a worker. Its
     * slot is complete apart from vs, so vertices are packed as usual. */
    void* aj = NULL;
    HRESULT hr = S_FALSE;
    if (pso_async_on()) {
        hr = cached_compile_ex(hlsl, "guest_vp2", "vs_5_0", &vb, &e, 1);
        if (!vb) aj = paj_vs_claim(hlsl, hash);
    }
    if (!vb && !aj) hr = cached_compile(hlsl, "guest_vp2", "vs_5_0", &vb, &e);
    if (e) e->lpVtbl->Release(e);
    if (!aj && (FAILED(hr) || !vb)) {
        static int _e=0; if (PS3_LOG_FIRST(_e, 4)) printf("[VP] per-draw VS compile FAIL (hash=0x%08X)\n", hash);
        return -1;
    }
    int slot;
    if (s_d3d.vp_vs_n < VP_VS_CACHE) slot = s_d3d.vp_vs_n++;
    else {  /* evict slot 0 */
        { static unsigned nev; nev++;
          if (nev <= 3 || !(nev % 200)) fprintf(stderr, "[VP] vertex shader cache full: eviction %u%c", nev, 10); }
        db_wait_idle();   /* the render thread may still read vp_vs[] for its batch */
        if (s_d3d.vp_vs[0].vs) s_d3d.vp_vs[0].vs->lpVtbl->Release(s_d3d.vp_vs[0].vs);
        memmove(&s_d3d.vp_vs[0], &s_d3d.vp_vs[1], sizeof(VPVSEntry)*(VP_VS_CACHE-1));
        slot = VP_VS_CACHE - 1;
    }
    s_d3d.vp_vs[slot].hash = hash;
    s_d3d.vp_vs[slot].vs   = vb;
    s_d3d.vp_vs[slot].pending = aj != NULL;
    rsx_vp_copy_plan_build(hlsl, &s_d3d.vp_vs[slot].constants);
    s_d3d.vp_vs[slot].uses_c03 =
        (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    { rsx_vp_input_analysis an;
      s_d3d.vp_vs[slot].in_mask =
          (rsx_vp_analyze_inputs(vuc, vlen, &an) > 0 && an.exact && !getenv("VP_BYPASS"))
              ? (an.input_mask & 0xFFFFu) : 0xFFFFu; }
    if (aj) paj_vs_submit(aj);   /* last: the render thread may fill in vs from here on */
    { static int _n=0; if (PS3_LOG_FIRST(_n, 6)) printf("[VP] per-draw VS cached (hash=0x%08X, %d instrs, slot %d)\n", hash, ni, slot); }
    /* Build the base VP pipeline here if it does not exist yet. render_frame's
     * trigger reads s_d3d.current_rsx_state, which by frame end no longer has
     * the microcode -- so for a title that only ever compiles per-draw VS the
     * base pipeline was never built, s_d3d.vp_ready stayed 0, and the VP draw
     * pass it gates dropped every recorded is_vp draw. Here we are at RECORD
     * time with a live state that definitely has microcode. */
    if (!s_d3d.vp_ready && st && st->vp_ucode_bytes >= 16) {
        const rsx_state* prev = s_d3d.current_rsx_state;
        s_d3d.current_rsx_state = st;
        compile_vp();
        s_d3d.current_rsx_state = prev;
    }
    return slot;
}

/* --- Guest blend state -> packed PSO key ----------------------------------
 * RSX blend factors/equation carry GL enums; each SFACTOR/DFACTOR/EQUATION
 * word packs (alpha<<16)|colour. The key packs D3D12 enums so the PSO cache
 * distinguishes real blend modes: bit0 enable, [5:1] srcC, [10:6] dstC,
 * [15:11] srcA, [20:16] dstA, [23:21] opC, [26:24] opA. DeferredShading's
 * light accumulation is additive (ONE,ONE) -- the old hardcoded straight-
 * alpha PSO turned each light pass into a screen-blanking flash. */
static u8 gl_blend_factor_d3d(u32 f, int is_alpha)
{
    switch (f & 0xFFFF) {
    case 0x0000: return D3D12_BLEND_ZERO;
    case 0x0001: return D3D12_BLEND_ONE;
    case 0x0300: return is_alpha ? D3D12_BLEND_SRC_ALPHA     : D3D12_BLEND_SRC_COLOR;
    case 0x0301: return is_alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D12_BLEND_SRC_ALPHA;
    case 0x0303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D12_BLEND_DEST_ALPHA;
    case 0x0305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x0306: return is_alpha ? D3D12_BLEND_DEST_ALPHA     : D3D12_BLEND_DEST_COLOR;
    case 0x0307: return is_alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_COLOR   */
    case 0x8002: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_ALPHA ~ */
    case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default:     return D3D12_BLEND_ONE;
    }
}
static u8 gl_blend_op_d3d(u32 e)
{
    switch (e & 0xFFFF) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default:     return D3D12_BLEND_OP_ADD;   /* 0x8006 FUNC_ADD / unset */
    }
}
/* Pack the guest's face-culling state for the PSO key.
 * bit0 = cull enabled, bit1 = cull FRONT (else BACK), bit2 = front face is CCW.
 * RSX/GL enums: CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408;
 * FRONT_FACE CW=0x0900 CCW=0x0901. rsx_commands seeds cull_face/front_face with
 * plain 1/0 before any register arrives, so treat those defaults as BACK/CW. */
/* Polygon offset rides in the cull key (bits 8-13: 1 + index into this table of
 * distinct scale/bias pairs; 0 = none), so it reaches the pipeline through the
 * same record field and cache key. POLY_OFFSET=0 ignores it (old behaviour). */
static struct { float scale, bias; } s_poly_off[62];
static int s_poly_off_n;
/* Both the guest thread and the shader list's replay add entries. */
static u32 poly_off_key(float s, float b)
{
    if (!(s == s) || !(b == b) || (s == 0.0f && b == 0.0f)) return 0;
    for (int i = 0; i < s_poly_off_n; i++)
        if (s_poly_off[i].scale == s && s_poly_off[i].bias == b) return (u32)(i + 1) << 8;
    sl_recording();                          /* sets the lock up */
    EnterCriticalSection(&s_sl_cs);
    u32 k = 0;
    for (int i = 0; i < s_poly_off_n && !k; i++)
        if (s_poly_off[i].scale == s && s_poly_off[i].bias == b) k = (u32)(i + 1) << 8;
    if (!k && s_poly_off_n < 62) {
        s_poly_off[s_poly_off_n].scale = s; s_poly_off[s_poly_off_n].bias = b;
        fprintf(stderr, "[POLYOFF] scale=%g bias=%g -> key %d%c", s, b, s_poly_off_n + 1, 10);
        k = (u32)(++s_poly_off_n) << 8;
    }
    LeaveCriticalSection(&s_sl_cs);
    return k;
}
static u32 rsx_poly_offset_key(const rsx_state* st)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("POLY_OFFSET"); on = !(e && e[0] == '0'); }
    if (!on || !st->poly_offset_fill_enable) return 0;
    return poly_off_key(st->poly_offset_scale, st->poly_offset_bias);
}
static u32 rsx_cull_key(const rsx_state* st)
{
    if (!st) return 0;
    /* The front face counts with culling off too: two-sided stencil picks its
     * front and back state by it (shadow volumes are drawn unculled). */
    u32 k = st->front_face == 0x0901u ? 4u : 0u;                        /* CCW */
    k |= rsx_poly_offset_key(st);
    if (!st->cull_face_enable) return k;
    k |= 1u;
    if (st->cull_face == 0x0404u || st->cull_face == 0x0408u) k |= 2u;  /* FRONT */
    return k;
}

/* NV4097 texture wrap mode -> D3D12. */
static D3D12_TEXTURE_ADDRESS_MODE rsx_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;    /* CLAMP_TO_EDGE, CLAMP */
    case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case 6: case 7: case 8: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;            /* 1 = WRAP */
    }
}

/* Sampler from the guest's TEXTURE_ADDRESS (wrap S [3:0], T [11:8], R [19:16]),
 * TEXTURE_FILTER (LOD bias [12:0] signed x/256, min [18:16], mag [26:24]) and
 * TEXTURE_CONTROL0 (max anisotropy [6:4]) and BORDER_COLOR (ARGB). */
static void rsx_sampler_desc(const u32 k[4], D3D12_SAMPLER_DESC* s)
{
    const u32 addr = k[0], filter = k[1], ctrl0 = k[2], border = k[3];
    const u32 minf = (filter >> 16) & 7u, magf = (filter >> 24) & 7u;
    const int min_lin = minf == 2 || minf == 4 || minf == 6 || minf == 7;
    const int mip_lin = minf == 5 || minf == 6 || minf == 7;
    const int mag_lin = magf == 2 || magf == 4;
    static const u8 aniso[8] = { 1, 2, 4, 6, 8, 10, 12, 16 };
    memset(s, 0, sizeof *s);
    if (aniso[(ctrl0 >> 4) & 7u] > 1 && min_lin && mag_lin) {
        s->Filter = D3D12_FILTER_ANISOTROPIC;
        s->MaxAnisotropy = aniso[(ctrl0 >> 4) & 7u];
    } else {
        s->Filter = (D3D12_FILTER)((min_lin << 4) | (mag_lin << 2) | mip_lin);
        s->MaxAnisotropy = 1;
    }
    s->AddressU = rsx_wrap(addr);
    s->AddressV = rsx_wrap(addr >> 8);
    s->AddressW = rsx_wrap(addr >> 16);
    int bias = (int)(filter & 0x1FFFu);
    if (bias & 0x1000) bias -= 0x2000;
    s->MipLODBias = (float)bias / 256.0f;
    s->ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s->BorderColor[0] = (float)((border >> 16) & 0xFFu) / 255.0f;
    s->BorderColor[1] = (float)((border >> 8) & 0xFFu) / 255.0f;
    s->BorderColor[2] = (float)(border & 0xFFu) / 255.0f;
    s->BorderColor[3] = (float)(border >> 24) / 255.0f;
    /* CONTROL0 min LOD [30:19] and max LOD [18:7], unsigned 4.8 fixed point.
     * Streaming titles raise the min LOD until the top levels are resident, so
     * ignoring it samples level-0 memory that has not been written yet. */
    {
        static int honour = -1;
        if (honour < 0) { const char* e = getenv("TEX_LOD_CLAMP"); honour = !(e && e[0] == '0'); }
        if (honour) {
            float mn = (float)((ctrl0 >> 19) & 0xFFFu) / 256.0f;
            float mx = (float)((ctrl0 >> 7) & 0xFFFu) / 256.0f;
            if (mx < mn) mx = mn;
            s->MinLOD = mn; s->MaxLOD = mx;
        } else { s->MinLOD = 0.0f; s->MaxLOD = D3D12_FLOAT32_MAX; }
    }
}

static void vp_sampler_write(u32 i, const D3D12_SAMPLER_DESC* s)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.samp_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.samp_heap, &h);
    h.ptr += (SIZE_T)i * s_d3d.samp_inc;
    s_d3d.device->lpVtbl->CreateSampler(s_d3d.device, s, h);
}

/* Descriptors 0 and 1: what the four static samplers were, for units the
 * guest gave no state (s0 point/clamp for the dbgfont atlas, else linear/wrap). */
static void vp_sampler_defaults(void)
{
    D3D12_SAMPLER_DESC s = {0};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MaxAnisotropy = 1; s.MaxLOD = D3D12_FLOAT32_MAX;
    vp_sampler_write(0, &s);
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    vp_sampler_write(1, &s);
    s_d3d.samp_n = 2;
}

/* The descriptor index for a draw's unit: one per distinct guest state, made
 * on first use. A full heap falls back to the defaults. */
static int vp_sampler(const D3D12DrawRecord* dr, int u)
{
    if (!dr->tex[u].set) return u == 0 ? 0 : 1;
    if (dr->fp_addr == 0x022C20C1u) { static int _n = 0; if (_n < 8) { _n++;
        fprintf(stderr, "[DECALSAMP] u=%d addr=%08X filt=%08X ctrl0=%08X border=%08X fmt=%X %ux%u d=%u%c",
            u, dr->tex[u].addr, dr->tex[u].filter, dr->tex[u].ctrl0, dr->tex[u].border,
            (unsigned)dr->tex[u].fmt, (unsigned)dr->tex[u].w, (unsigned)dr->tex[u].h, (unsigned)dr->tex[u].vdepth, 10); } }
    const u32 k[4] ={ dr->tex[u].addr & 0x000F0F0Fu, dr->tex[u].filter & 0x07071FFFu,
                 dr->tex[u].ctrl0 & 0x7FFFFFF0u, dr->tex[u].border };
    /* SAMP_HASH=1: a hashed index in front of the linear key scan (up to 2048
     * 16-byte compares per draw unit in the replay loop). */
    static int sh = -1;
    if (sh < 0) { const char* e = getenv("SAMP_HASH"); sh = !(e && e[0] == '0'); }
    static u16 s_samp_hix[4096];
    const u32 hk = ((k[0] * 0x9E3779B1u) ^ (k[1] * 0x85EBCA77u) ^ (k[2] * 0xC2B2AE3Du) ^ (k[3] * 0x27D4EB2Fu)) >> 20;
    if (sh) {
        const u32 c = s_samp_hix[hk];
        if (c >= 2 && c < s_d3d.samp_n && !memcmp(s_d3d.samp_key[c], k, sizeof k)) return (int)c;
    }
    for (u32 i = 2; i < s_d3d.samp_n; i++)
        if (!memcmp(s_d3d.samp_key[i], k, sizeof k)) { if (sh) s_samp_hix[hk] = (u16)i; return (int)i; }
    if (s_d3d.samp_n >= SAMP_HEAP_SIZE) return u == 0 ? 0 : 1;
    const u32 i = s_d3d.samp_n++;
    if (sh) s_samp_hix[hk] = (u16)i;
    memcpy(s_d3d.samp_key[i], k, sizeof k);
    D3D12_SAMPLER_DESC s;
    rsx_sampler_desc(k, &s);
    vp_sampler_write(i, &s);
    return (int)i;
}

/* NV4097 stencil op (GL enum) -> D3D12_STENCIL_OP - 1. */
static u32 rsx_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return 1;   /* ZERO      */
    case 0x1E01: return 2;   /* REPLACE   */
    case 0x1E02: return 3;   /* INCR (saturating) */
    case 0x1E03: return 4;   /* DECR (saturating) */
    case 0x150A: return 5;   /* INVERT    */
    case 0x8507: return 6;   /* INCR_WRAP */
    case 0x8508: return 7;   /* DECR_WRAP */
    default:     return 0;   /* KEEP      */
    }
}

/* Guest depth/stencil state, packed as a PSO key. Comparison functions are
 * GL enums 0x200 NEVER .. 0x207 ALWAYS, so the low three bits are D3D12's
 * D3D12_COMPARISON_FUNC - 1. Fields that cannot matter are left zero (no
 * depth state with the test off, no stencil state with the test off), so the
 * same pipeline is not built twice.
 *   bit 0 depth test, 1 depth write, 2-4 depth func,
 *   5 stencil test, 6-8 front func, 9-17 front fail/zfail/zpass,
 *   18-20 back func, 21-29 back fail/zfail/zpass, 32-39 read mask, 40-47 write mask */
static u64 rsx_zs_key(const rsx_state* st)
{
    if (!st) return 0;
    u64 k = 0;
    if (st->depth_test_enable) {
        k |= 1u;
        if (st->depth_mask) k |= 2u;
        k |= (u64)(st->depth_func & 7u) << 2;
    }
    if (st->stencil_test_enable) {
        const int two = st->two_sided_stencil;
        k |= 1u << 5;
        k |= (u64)(st->stencil_func & 7u) << 6;
        k |= (u64)rsx_stencil_op(st->stencil_op_fail) << 9;
        k |= (u64)rsx_stencil_op(st->stencil_op_zfail) << 12;
        k |= (u64)rsx_stencil_op(st->stencil_op_zpass) << 15;
        k |= (u64)((two ? st->back_stencil_func : st->stencil_func) & 7u) << 18;
        k |= (u64)rsx_stencil_op(two ? st->back_stencil_op_fail : st->stencil_op_fail) << 21;
        k |= (u64)rsx_stencil_op(two ? st->back_stencil_op_zfail : st->stencil_op_zfail) << 24;
        k |= (u64)rsx_stencil_op(two ? st->back_stencil_op_zpass : st->stencil_op_zpass) << 27;
        k |= (u64)(st->stencil_mask & 0xFFu) << 32;
        k |= (u64)(st->stencil_write_mask & 0xFFu) << 40;
    }
    /* Depth bounds test. MotorStorm's vehicle shadow decals draw a box's back
     * faces with depth GREATER and bound the stored depth to the box's range;
     * without the bounds the ground in front of the box, outside its footprint,
     * took a faint panel at each face. DEPTH_BOUNDS=0 ignores it. */
    { static int dbon = -1;
      if (dbon < 0) { const char* e = getenv("DEPTH_BOUNDS"); dbon = e ? atoi(e) : 1; }
      if (dbon && st->depth_bounds_test_enable) k |= 1ull << 48; }
    /* SET_CLIP_MIN/MAX: RSX clips window z to [clip_min, clip_max]. A range
     * past [0,1] means no z clipping; D3D12 can only clamp, so bit 49 turns
     * DepthClipEnable off. MotorStorm keeps 0..1. CLIP_RANGE=0 ignores it. */
    { static int cr = -1;
      if (cr < 0) { const char* e = getenv("CLIP_RANGE"); cr = e ? atoi(e) : 1; }
      if (cr && (st->clip_max > 1.0f || st->clip_min < 0.0f)) k |= 1ull << 49; }
    return k;
}

static float rsx_db_float(u32 raw, float open)
{
    float v; memcpy(&v, &raw, sizeof v);
    if (!(v == v)) return open;
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

/* MRT targets B..D take their own write mask (COLOR_MASK_MRT nibble, A,R,G,B
 * at bits 0..3) and blend enable (BLEND_ENABLE_MRT bit), the hardware rule the
 * Vulkan and Metal backends follow. Packed into the PSO's cmask key: bits
 * 4..15 the D3D RGBA masks of targets 1..3, 16..18 their blend enables, 31
 * "per-target state valid". Copying target A's state everywhere let
 * MotorStorm's water blend into MRT1, the glow source its bloom squares.
 * D3D_MRT_MASK=0: target A's state on every target (the old behaviour). */
static u32 rsx_mrt_cmask_bits(const rsx_state* st)
{
    static int mode = -1;
    if (mode < 0) { const char* e = getenv("D3D_MRT_MASK"); mode = e ? atoi(e) : 1; }
    if (!mode || !st) return 0;
    u32 k = 0x80000000u;
    for (u32 r = 1; r < 4; r++) {
        const u32 nib = (st->color_mask_mrt >> (r * 4u)) & 0xFu;
        const u32 m = ((nib & 2u) ? 1u : 0u) | ((nib & 4u) ? 2u : 0u)
                    | ((nib & 8u) ? 4u : 0u) | ((nib & 1u) ? 8u : 0u);
        k |= m << (r * 4u);
        if ((st->blend_mrt >> r) & 1u) k |= 1u << (15u + r);
    }
    return k;
}

static u32 rsx_blend_key(const rsx_state* st, int enable)
{
    { static int _bd = -1; if (_bd < 0) _bd = getenv("BLENDDBG") ? 1 : 0;
      if (_bd) { static u32 seen[32]; static int ns=0;
        u32 sk = (enable?0x80000000u:0u) | (st ? (st->blend_sfactor & 0xFFFFu) : 0u);
        int f=0; for (int k2=0;k2<ns;k2++) if (seen[k2]==sk) f=1;
        if (!f && ns<32) { seen[ns++]=sk;
            fprintf(stderr, "[BLEND] enable=%d sfactor=0x%X dfactor=0x%X%c", enable,
                    st?st->blend_sfactor:0, st?st->blend_dfactor:0, 10); } } }
    if (!enable) return 0;
    /* Factors never programmed: keep the legacy straight-alpha behaviour
     * (dbgfont-style text enables blending without setting factors). */
    if (!st || (st->blend_sfactor == 0 && st->blend_dfactor == 0))
        return 1u
             | ((u32)D3D12_BLEND_SRC_ALPHA     << 1)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 6)
             | ((u32)D3D12_BLEND_ONE           << 11)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 16)
             | ((u32)D3D12_BLEND_OP_ADD << 21) | ((u32)D3D12_BLEND_OP_ADD << 24);
    return 1u
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor,       0) << 1)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor,       0) << 6)
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor >> 16, 1) << 11)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor >> 16, 1) << 16)
         | ((u32)gl_blend_op_d3d(st->blend_equation)       << 21)
         | ((u32)gl_blend_op_d3d(st->blend_equation >> 16) << 24);
}

/* Bound colour target count for a draw record: 1 (target A) + the contiguous
 * prefix of MRT B/C/D offsets. */
static int dr_num_rts(const D3D12DrawRecord* dr)
{
    if (dr->no_color) return 0;
    int n = 1;
    while (n < 4 && dr->rt_mrt[n - 1]) n++;
    return n;
}

/* Replace every occurrence of `find` with `repl` inside a NUL-terminated buffer,
 * shifting the tail. Used to retarget generated HLSL (2D sampler -> cube). */
static void hlsl_replace_all(char* buf, size_t cap, const char* find, const char* repl)
{
    size_t fl = strlen(find), rl = strlen(repl);
    if (!fl) return;
    char* at = buf;
    while ((at = strstr(at, find)) != NULL) {
        size_t used = strlen(buf) + 1;
        if (used + rl - fl > cap) return;
        memmove(at + rl, at + fl, used - (size_t)(at - buf) - fl);
        memcpy(at, repl, rl);
        at += rl;
    }
}
void rsx_d3d_hlsl_replace_all(char* buf, size_t cap, const char* find, const char* repl)
{ hlsl_replace_all(buf, cap, find, repl); }

/* Apply the per-draw b1 texcoord scale (rsx_texscale[u].xy) to every 2D
 * sample of units 0-3. The decompiler emits raw UVs; without this the b1
 * scale never reached the shader, so an RT bigger than the guest's viewport
 * (dynamic res: 1252x704 in 1280x720) was read with u=1 at x=1280 and pulled
 * the stale strip in as streaks along the right/bottom edges.
 * 3-component (cube/volume) coordinates are left alone. FP_TEXSCALE=0 off. */
static int hlsl_apply_texscale(char* buf, size_t cap, u32 cube_mask)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("FP_TEXSCALE"); en = e ? atoi(e) : 1; }
    if (!en) return 0;
    /* Unbuffered/literal FPs (no PSConstants)
     * declare no b1; the slot still starts with rsx_texscale[4], so declare
     * just that. A b1 of any other layout is left unpatched. */
    if (!strstr(buf, "float4 rsx_texscale[4];")) {
        if (strstr(buf, "register(b1)")) return 0;
        static const char anchor[] = "SamplerState rsx_samp[16] : register(s0);\n";
        /* fp_alpha uses the same slot (filled for every draw): literal programs
         * that build a UV from WPOS need the same BOTTOM-origin y flip as
         * buffered ones, or e.g. the wet-sand shader reads the ripple
         * buffer vertically mirrored (white rings around splashes). */
        static const char decl[] = "cbuffer PSTexScale : register(b1) { float4 rsx_texscale[4]; "
                                   "float4 _rsx_atpad; float4 _rsx_kpad[" VP_FPCB_STR(VP_FPCB_CONSTS) "]; float4 fp_alpha; };\n";
        char* a = strstr(buf, anchor);
        size_t used = strlen(buf) + 1, dl = sizeof decl - 1;
        if (!a || used + dl > cap) return 0;
        a += sizeof anchor - 1;
        memmove(a + dl, a, used - (size_t)(a - buf));
        memcpy(a, decl, dl);
        static int wf = -1;
        if (wf < 0) { const char* e = getenv("WPOS_FLIP_LIT"); wf = e ? atoi(e) : 1; }
        if (wf) {
            hlsl_replace_all(buf, cap, "#define _rsx_wpos(p) _rsx_ws(p)\n",
                "#define _rsx_wpos(p) float4(_rsx_ws(p).x + fp_alpha.z, "
                "(fp_alpha.y != 0.0 ? fp_alpha.y - _rsx_ws(p).y : _rsx_ws(p).y) + fp_alpha.z, (p).z, (p).w)\n");
            hlsl_replace_all(buf, cap, "#define _rsx_wpos(p) (p)\n",
                "#define _rsx_wpos(p) float4((p).x + fp_alpha.z, "
                "(fp_alpha.y != 0.0 ? fp_alpha.y - (p).y : (p).y) + fp_alpha.z, (p).z, (p).w)\n");
        }
    }
    int patched = 0;
    /* Units 4-7 use the spare .zw of rsx_texscale[u-4] (1.0 unless the
     * unit samples an RT that needs the AA/dynamic-res correction: the
     * water reads scene depth/colour at t4 declared 2560x720).
     * RT_UV_SCALE_HI=0 keeps units 4+ unscaled. */
    static int hi = -1;
    if (hi < 0) { const char* e = getenv("RT_UV_SCALE_HI"); hi = e ? atoi(e) : 1; }
    for (int u = 0; u < (hi ? 8 : 4); u++) {
        if (cube_mask & (1u << u)) continue;
        char nd[6][48];
        snprintf(nd[0], sizeof nd[0], "rsx_tex[%d].Sample(rsx_samp[%d], ", u, u);
        snprintf(nd[1], sizeof nd[1], "rsx_tex%d.Sample(rsx_samp[%d], ", u, u);
        snprintf(nd[2], sizeof nd[2], "_rsx_h2_load(rsx_tex[%d], ", u);
        snprintf(nd[3], sizeof nd[3], "rsx_tex[%d].SampleBias(rsx_samp[%d], ", u, u);
        snprintf(nd[4], sizeof nd[4], "rsx_tex[%d].SampleLevel(rsx_samp[%d], ", u, u);
        snprintf(nd[5], sizeof nd[5], "rsx_tex%d.SampleLevel(rsx_samp[%d], ", u, u);
        char tail[40];
        int tl = snprintf(tail, sizeof tail, ") * rsx_texscale[%d].%s", u & 3, u < 4 ? "xy" : "zw");
        for (int k = 0; k < 6; k++) {
            char* at = buf;
            while ((at = strstr(at, nd[k])) != NULL) {
                char* a0 = at + strlen(nd[k]);
                /* coordinate argument: up to the top-level ',' or ')' */
                char* p = a0; int depth = 0;
                for (; *p; p++) {
                    if (*p == '(') depth++;
                    else if (*p == ')') { if (!depth) break; depth--; }
                    else if (*p == ',' && !depth) break;
                }
                if (!*p) break;
                if (p - a0 >= 4 && !strncmp(p - 4, ".xyz", 4)) { at = p; continue; }
                size_t used = strlen(buf) + 1;
                if (used + 1 + (size_t)tl > cap) return patched;
                /* insert tail at p, then '(' at a0 */
                memmove(p + tl, p, used - (size_t)(p - buf));
                memcpy(p, tail, (size_t)tl);
                used += (size_t)tl;
                memmove(a0 + 1, a0, used - (size_t)(a0 - buf));
                *a0 = '(';
                patched++;
                at = p + tl + 1;
            }
        }
    }
    return patched;
}

static u32 s_fpm_epoch;   /* defined with the PSO memo below */
/* Which of a draw's texture units are cube textures, as a 4-bit mask. */
/* DR_MEMO (off by default, =1 on; measured 12-09: no gain): the per-draw texture-unit scans below are pure functions of the
 * draw record and the FP bytes within one render_frame, and ran several times per draw. */
static int dr_memo_on(void) { static int m = -1; if (m < 0) { const char* e = getenv("DR_MEMO"); m = (e && e[0] == '1'); } return m; }
static u32 dr_cube_mask_calc(const D3D12DrawRecord* dr);
static u32 dr_cube_mask(const D3D12DrawRecord* dr)
{
    if (!dr_memo_on()) return dr_cube_mask_calc(dr);
    D3D12DrawRecord* const mz = (D3D12DrawRecord*)dr;
    if (mz->mz_cube_ep != s_fpm_epoch) { mz->mz_cube = dr_cube_mask_calc(dr); mz->mz_cube_ep = s_fpm_epoch; }
    return mz->mz_cube;
}
static u32 dr_cube_mask_calc(const D3D12DrawRecord* dr)
{
    /* ON by default (RSX_CUBE_TEX=0 to disable). This was off while the cube path
     * cost 2262 PSO misses per 20 frames and 0.38 fps -- both caused by inline
     * fragment-program constants baking into the shader source. With those
     * constants hoisted into b1 the cube path costs 0 PSO misses, and with the
     * per-face stride fixed (each face is a whole mip pyramid, not one mip-0
     * image) all six faces decode as clean environment art. */
    static int en = -1;
    if (en < 0) { const char* e = getenv("RSX_CUBE_TEX"); en = e ? atoi(e) : 1; }
    if (!en) return 0;
    u32 m = 0;
    /* RSX_CUBE_HI=0: units 4-15 sampled as 2D again. The water FP reads its
     * reflection cube at t14 with a 3D direction; as a 2D lookup on .xy it
     * wrapped where the direction crossed zero -- the straight dark slab. */
    static int hi = -1;
    if (hi < 0) { const char* e = getenv("RSX_CUBE_HI"); hi = e ? atoi(e) : 1; }
    const int nu = hi ? 16 : 4;
    for (int u = 0; u < nu; u++) if (dr->tex[u].set && dr->tex[u].cube) m |= 1u << u;
    /* Texture-unit state is sticky: the water leaves its cube bound at t14/t15
     * and every later draw inherits it. Keep a high unit only when this FP
     * actually samples it, or full-screen passes flip onto the per-unit
     * decompile and the motion-blur pass wrote alpha ~180 instead of ~7
     * (blur smeared over the whole frame). */
    if (m & ~0xFu) {
        u32 used = 0;
        extern uint8_t* vm_base;
        if (dr->fp_addr && vm_base) {
            extern u32 cellGcmResolveLocated(int local, u32 offset);
            const u32 off = cellGcmResolveLocated((dr->fp_addr & 3u) == 1u, dr->fp_addr & ~3u);
            if (off != 0xFFFFFFFFu) {
                /* Per-frame memo, the same rule as the PSO memo (s_fpm_epoch, bumped at
                 * render_frame entry): this ran for every draw while a high unit stays
                 * bound (the water's cube at t14), several times per draw. CUBE_MEMO=0
                 * recomputes every call. */
                static int memo = -1;
                if (memo < 0) { const char* e = getenv("CUBE_MEMO"); memo = !(e && e[0] == '0'); }
                static struct { u32 off, epoch, used; } cm[256];
                const u32 k = ((off >> 4) * 2654435761u) >> 24;
                if (memo && cm[k].epoch == s_fpm_epoch && cm[k].off == off) used = cm[k].used;
                else {
                    const u32 size = rsx_fp_program_size(vm_base + off, 65536);
                    if (size) used = rsx_fp_texture_units(vm_base + off, size);
                    cm[k].off = off; cm[k].epoch = s_fpm_epoch; cm[k].used = used;
                }
            }
        }
        m &= 0xFu | used;
    }
    return m;
}

/* Which of a draw's texture units are 3D (volume) textures, as a 4-bit mask.
 * MotorStorm's vehicle shadow decal (FP 0x022C20C1) samples a B8 volume at t1;
 * read as 2D with .xy it gave a grey box under every car. TEX3D=0 reverts.
 * Only B8/A8R8G8B8 for now (DXT volume layout unverified). */
/* Sampler mask for SRV preparation, verified against complete guest program
 * bytes on every hit. Address reuse and in-place code/constant edits cannot
 * return a stale mask. t0 remains bound for the fallback pixel shader. */
static u32 dr_sampler_mask(const D3D12DrawRecord* dr)
{
    static int on = -1;
    static struct { u32 fp, off, size, mask; u8 code[65536]; } cache[64];
    if (on < 0) {
        const char* e = getenv("SRV_USED");
        on = e && e[0] == '1' && !getenv("FP_TEX") && !getenv("FP_PICK") &&
             !getenv("FP_FORCE") && !getenv("FP_IDCOLOR") && !getenv("FP_KILL") &&
             !getenv("FP_SHOW") && !getenv("FP_SHOW_AT") && !getenv("FP_ALPHAVIS") &&
             !getenv("FP_OPID") && !getenv("FP_OVR") && !rsx_mods_have_shaders;
    }
    if (!on || !dr->is_vp || !dr->fp_addr) return 0xFFFFu;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    const u32 off = cellGcmResolveLocated((dr->fp_addr & 3u) == 1u, dr->fp_addr & ~3u);
    if (off == 0xFFFFFFFFu || !vm_base) return 0xFFFFu;
    const u32 slot = (dr->fp_addr >> 4) & 63u;
    if (cache[slot].fp == dr->fp_addr && cache[slot].off == off && cache[slot].size &&
        !memcmp(cache[slot].code, vm_base + off, cache[slot].size)) return cache[slot].mask;
    const u32 size = rsx_fp_program_size(vm_base + off, 65536);
    if (!size || size > sizeof cache[slot].code) return 0xFFFFu;
    const u32 mask = rsx_fp_texture_units(vm_base + off, size) | 1u;
    memcpy(cache[slot].code, vm_base + off, size);
    cache[slot].fp = dr->fp_addr; cache[slot].off = off;
    cache[slot].size = size; cache[slot].mask = mask;
    return mask;
}

static u32 dr_vol_mask(const D3D12DrawRecord* dr)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("TEX3D"); en = e ? atoi(e) : 1; }
    if (!en) return 0;
    /* TEX3D_DXT=0: sample DXT volumes as 2D again (the water spray / mist
     * sprites, DXT5 256x256x4, then show as four squashed strips with hard
     * edges -- the "square splashes"). */
    static int dxt3d = -1;
    if (dxt3d < 0) { const char* e = getenv("TEX3D_DXT"); dxt3d = e ? atoi(e) : 1; }
    u32 m = 0;
    for (int u = 0; u < 4; u++) {
        const u32 bf = dr->tex[u].fmt & 0x9F;
        if (dr->tex[u].set && dr->tex[u].vdepth > 1 && !dr->tex[u].cube && dr->tex[u].off &&
            (bf == 0x81 || bf == 0x85 || (dxt3d && (bf == 0x86 || bf == 0x87 || bf == 0x88)))) m |= 1u << u;
    }
    return m;
}

/* Which of a draw's texture units the RSX reads with a depth comparison (a
 * depth format with control0 bit 31 and a compare function in address[31:28]).
 * The FP must compare the stored depth with the coordinate's z; sampling the
 * depth buffer's colour copy instead returns packed bytes, which turned
 * MotorStorm's shadow-lit menu scene black. Fills sd[16] (unsupported units
 * zeroed) and returns a key over the enabled units, 0 = none.
 * RSX_SHADOW_CMP=0 disables. */
static u32 dr_shadow_calc(const D3D12DrawRecord* dr, rsx_fp_shadow_desc sd[16]);
static u32 dr_shadow(const D3D12DrawRecord* dr, rsx_fp_shadow_desc sd[16])
{
    DrawTexState* const t = (DrawTexState*)dr->tex;     /* depends on the texture units only */
    _Static_assert(16 * sizeof(rsx_fp_shadow_desc) == sizeof t->shd, "shd size");
    if (t->shd_ep != s_fpm_epoch) { t->shk = dr_shadow_calc(dr, (rsx_fp_shadow_desc*)t->shd); t->shd_ep = s_fpm_epoch; }
    memcpy(sd, t->shd, sizeof t->shd);
    return t->shk;
}
static u32 dr_shadow_calc(const D3D12DrawRecord* dr, rsx_fp_shadow_desc sd[16])
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("RSX_SHADOW_CMP"); en = e ? atoi(e) : 1; }
    memset(sd, 0, 16 * sizeof sd[0]);
    if (!en) return 0;
    u32 key = 0;
    for (int u = 0; u < 16 && u < NTEX; u++) {
        if (!dr->tex[u].set) continue;
        rsx_fp_shadow_desc d;
        rsx_fp_shadow_desc_from_texture(&d, dr->tex[u].fmt, 2, dr->tex[u].cube,
                                        dr->tex[u].mips, dr->tex[u].filter,
                                        dr->tex[u].addr, dr->tex[u].ctrl0);
        { static u32 lf = 1; static int nl = 0; if (lf == 1) { const char* e = getenv("SHADOW_LOG_FP"); lf = e ? (u32)strtoul(e, NULL, 16) : 0; }
          if (lf && dr->fp_addr == lf && nl < 64) { nl++;
              fprintf(stderr, "[SHLOG] fp=%08X u=%d fmt=0x%02X cube=%d mips=%u filt=0x%08X addr=0x%08X ctrl0=0x%08X -> en=%d func=%d%c",
                      dr->fp_addr, u, dr->tex[u].fmt, dr->tex[u].cube, (unsigned)dr->tex[u].mips, dr->tex[u].filter,
                      dr->tex[u].addr, dr->tex[u].ctrl0, d.enabled, d.func, 10); } }
        if (d.enabled != 1) {
            static int _w = 0;
            if (d.enabled == 2 && PS3_LOG_FIRST(_w, 8))
                printf("[SHADOW] unit %d unsupported depth-compare (fmt=0x%02X ctrl0=0x%08X)\n",
                       u, dr->tex[u].fmt, dr->tex[u].ctrl0);
            continue;
        }
        sd[u] = d;
        key = (key ^ (0x100u | (u32)u << 4 | (u32)d.func << 1 | d.linear | (u32)d.unnormalized << 3)) * 16777619u;
    }
    return key;
}

/* Per-unit texture degamma: TEXTURE_ADDRESS bits 20..23 make the RSX convert
 * the named RGBA lanes from sRGB to linear on fetch. The D3D12 path ignored
 * them, so MotorStorm's albedo DXTs (sRGB-flagged) were lit in gamma space:
 * the race came out washed-out and far too bright. Fills gm[16] with each
 * set unit's lanes; vp_get_fp_pso narrows it to the units the program reads.
 * RSX_NO_TEX_GAMMA=1 disables. */
static void dr_gamma(const D3D12DrawRecord* dr, u8 gm[16])
{
    static int off = -1;
    if (off < 0) { const char* e = getenv("RSX_NO_TEX_GAMMA"); off = (e && e[0] == '1') ? 1 : 0; }
    memset(gm, 0, 16);
    if (off) return;
    for (int u = 0; u < 16 && u < NTEX; u++)
        if (dr->tex[u].set)
            gm[u] = rsx_texture_gamma_mask(dr->tex[u].fmt, dr->tex[u].ctrl1,
                                           dr->tex[u].filter, dr->tex[u].addr);
    /* 0x10: a Y16X16F (0x9F) fetch from a host RT that is RGBA8. The guest
     * packed two halves into the 4 bytes (MotorStorm's velocity buffer, read
     * by the motion-blur pass); read as UNORM every pixel blurred by ~0.45 of
     * the screen. The FP point-loads the texel and unpacks the halves.
     * RSX_NO_H2_DECODE=1 disables. */
    static int h2off = -1;
    if (h2off < 0) { const char* e = getenv("RSX_NO_H2_DECODE"); h2off = (e && e[0] == '1') ? 1 : 0; }
    if (h2off) return;
    for (int u = 0; u < 16 && u < NTEX; u++) {
        /* A region of an RT (split-screen player 2's velocity) is bound
         * through s_subcp, with sub_rt set instead of tex_rt. */
        const int rt = (u < 32 && (dr->sub_cp >> u & 1u)) ? dr->sub_rt[u] : dr->tex_rt[u];
        if (dr->tex[u].set && rt >= 0 && (dr->tex[u].fmt & 0x9F) == 0x9F &&
            s_d3d.off_rt[rt].dxgi == (u32)DXGI_FORMAT_R8G8B8A8_UNORM)
            gm[u] = 0x10;
    }
}

/* Debug switches (FP_ONE, FP_IDCOLOR, FP_SHOW, FP_KILL) rewrite a program's
 * colour output. They used to anchor on "_po.c0 = ", which the FP decompiler
 * no longer emits, so they silently did nothing. The decompiler writes
 * "float4 _o = h[0];" (one target) or "float4 _o0 = ...;" (MRT, first target).
 * Returns the start of that line's right-hand side, or NULL. */
static char* fp_out_rhs(char* hlsl)
{
    static const char* const anchors[] = { "float4 _o = ", "float4 _o0 = ", "_po.c0 = " };
    for (int i = 0; i < 3; i++) {
        char* p = strstr(hlsl, anchors[i]);
        if (p) return p + strlen(anchors[i]);
    }
    return NULL;
}
/* Replace the colour output expression with expr. Returns 1 on success. */
/* Debug: does comma-separated hex list `only` contain fp_addr? */
static int fp_in_list(const char* only, u32 fp_addr)
{
    while (only && *only) {
        char* end; u32 v = (u32)strtoul(only, &end, 16);
        if (end == only) break;
        if (v == fp_addr) return 1;
        only = (*end == ',') ? end + 1 : end;
    }
    return 0;
}

static int fp_out_splice(char* hlsl, size_t cap, const char* expr)
{
    char* rp = fp_out_rhs(hlsl);
    char* semi = rp ? strchr(rp, ';') : NULL;
    if (!semi) return 0;
    size_t newlen = strlen(expr), tail = strlen(semi) + 1;
    if ((size_t)(rp - hlsl) + newlen + tail >= cap) return 0;
    memmove(rp + newlen, semi, tail);
    memcpy(rp, expr, newlen);
    return 1;
}

/* SET_SHADER_PACKER sRGB output, decided per draw by the caller just before
 * vp_get_fp_pso (keeps its signature). The title lights in linear space,
 * degammas its textures on fetch (dr_gamma) and has the RSX re-encode to sRGB
 * on write. Without the encode MotorStorm's scene was stored linear and came
 * out washed out and blown (20% of the scene RT saturated). SRGB_OUT=0 off. */
static u32 s_srgb_next;
/* Alpha test of the next PSO: 0 = off, else 8 | compare (0..7). Keyed via
 * srgb_out bits 4+, so alpha-tested and plain draws of one program get
 * separate pipelines and only the tested one carries the discard. */
static u32 s_at_next;
/* SRGB_RTV (default on): an sRGB-output draw into an RGBA8 off-screen target
 * renders through an R8G8B8A8_UNORM_SRGB view instead of encoding in the
 * shader. The hardware then blends in linear space (decode dst, blend,
 * encode) as RSX does with an sRGB framebuffer; the shader encode blended
 * gamma-space values, which lifts translucent dark decals -- MotorStorm's
 * vehicle shadow decal (FP 022C20C1) drew pale slabs on the track.
 * SRGB_RTV=0 restores the shader encode. */
static int srgb_rtv_on(void)
{ static int on = -1; if (on < 0) { const char* e = getenv("SRGB_RTV"); on = (e && e[0] == '0') ? 0 : 1; }
  return on; }
/* vp_get_fp_pso hashed ~1 KB of ucode on every call (~2 per draw, 150 MB per
 * 20 race frames). Guest memory does not move under a render_frame, so the
 * hash and the gamma-fetch units are remembered per offset for one frame
 * (s_fpm_epoch, bumped at render_frame entry). PSO_MEMO=0 disables. */
static u32 s_fpm_epoch = 1;
static struct { u32 off, epoch, uhash, units; } s_fpm[2048];
static u32 dr_srgb(const D3D12DrawRecord* dr)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SRGB_OUT"); on = (e && e[0] == '0') ? 0 : 1; }
    return on && dr->fp_addr && rsx_fp_srgb_output_enabled(dr->shader_packer, dr->fp_ctrl, dr->rt_fmt & 0x1Fu);
}
static DXGI_FORMAT rsx_surface_dxgi(u32 fmt);
/* Draws that bind the sRGB RTV (see srgb_rtv_on); RT_FORCE_RGBA8 targets
 * stay off this path since their format does not follow rt_fmt. */
/* PSO alpha-test key: 0 = off, else 8 | compare. ALWAYS needs no discard.
 * NO_ALPHATEST=1 turns the emulation off. */
static u32 dr_alpha_test_key(const D3D12DrawRecord* dr)
{
    static int off = -1;
    if (off < 0) { const char* e = getenv("NO_ALPHATEST"); off = (e && e[0] && e[0] != '0') ? 1 : 0; }
    if (off || !dr || !((dr->alpha_ctl >> 16) & 1u)) return 0;
    const u32 cmp = (dr->alpha_ctl >> 8) & 7u;
    return cmp == 7u ? 0 : (8u | cmp);
}
static int dr_srgb_rtv(const D3D12DrawRecord* dr)
{
    return srgb_rtv_on() && dr->rt_off && !dr->no_color && dr_srgb(dr) &&
           rsx_surface_dxgi(dr->rt_fmt) == DXGI_FORMAT_R8G8B8A8_UNORM;
}
static DXGI_FORMAT dr_rt_format(const D3D12DrawRecord* dr)
{
    if (!dr->rt_off) return DXGI_FORMAT_R8G8B8A8_UNORM;
    return dr_srgb_rtv(dr) ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : rsx_surface_dxgi(dr->rt_fmt);
}
/* The PSO of a draw with the depth bounds test: the same description through a
 * pipeline state stream, with DEPTH_STENCIL1. Without device support it is an
 * ordinary PSO (no bounds), as before. */
static size_t ps_add(unsigned char* b, size_t off, int type, const void* v, size_t sz, size_t al)
{
    off = (off + 7) & ~(size_t)7;
    *(int*)(b + off) = type;
    size_t io = (off + sizeof(int) + al - 1) & ~(al - 1);
    memcpy(b + io, v, sz);
    return io + sz;
}
static HRESULT d3d_create_pso_db(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, ID3D12PipelineState** out)
{
    if (s_d3d.db_ok == 0) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 o2; memset(&o2, 0, sizeof o2);
        s_d3d.db_ok = (SUCCEEDED(s_d3d.device->lpVtbl->CheckFeatureSupport(s_d3d.device,
                           D3D12_FEATURE_D3D12_OPTIONS2, &o2, sizeof o2)) && o2.DepthBoundsTestSupported) ? 1 : -1;
        fprintf(stderr, "[DB] depth bounds test %s%c", s_d3d.db_ok > 0 ? "supported" : "NOT supported", 10);
    }
    ID3D12Device2* d2 = NULL;
    if (s_d3d.db_ok < 0 || FAILED(s_d3d.device->lpVtbl->QueryInterface(s_d3d.device,
                                      &IID_ID3D12Device2, (void**)&d2)) || !d2)
        return s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, pd,
                                      &IID_ID3D12PipelineState, (void**)out);
    _Alignas(8) unsigned char b[1024];
    size_t o = 0;
    D3D12_DEPTH_STENCIL_DESC1 ds1;
    memcpy(&ds1, &pd->DepthStencilState, sizeof pd->DepthStencilState);
    ds1.DepthBoundsTestEnable = TRUE;
    struct D3D12_RT_FORMAT_ARRAY rtf; memset(&rtf, 0, sizeof rtf);
    rtf.NumRenderTargets = pd->NumRenderTargets;
    for (int i = 0; i < 8; i++) rtf.RTFormats[i] = pd->RTVFormats[i];
#define PSA(t, v) o = ps_add(b, o, t, &(v), sizeof(v), _Alignof(__typeof__(v)))
    ID3D12RootSignature* rs = pd->pRootSignature;
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, pd->VS);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, pd->PS);
    if (pd->GS.pShaderBytecode) PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, pd->GS);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, pd->BlendState);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, pd->SampleMask);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, pd->RasterizerState);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, ds1);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, pd->InputLayout);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, pd->IBStripCutValue);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, pd->PrimitiveTopologyType);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rtf);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, pd->DSVFormat);
    PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, pd->SampleDesc);
    if (pd->CachedPSO.pCachedBlob) {
        PSA(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, pd->CachedPSO);
    }
#undef PSA
    o = (o + 7) & ~(size_t)7;
    D3D12_PIPELINE_STATE_STREAM_DESC sd = { o, b };
    HRESULT hr = d2->lpVtbl->CreatePipelineState(d2, &sd, &IID_ID3D12PipelineState, (void**)out);
    d2->lpVtbl->Release(d2);
    return hr;
}

/* Cache the driver's compiled guest graphics pipelines across launches.
 * Only the fixed input layout above (ATTR) and VP root signature use this path. */
static HRESULT create_guest_pso(D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, int depth_bounds,
                                ID3D12PipelineState** out)
{
    static int cache_enabled = -1;
    static char dir[MAX_PATH];
    if (cache_enabled < 0) {
        const char* env = getenv("PSO_DISK_CACHE");
        cache_enabled = env && !strcmp(env, "1");
        if (cache_enabled) {
            DWORD n = GetModuleFileNameA(NULL, dir, MAX_PATH);
            if (n >= MAX_PATH) n = 0;
            while (n && dir[n - 1] != '\\' && dir[n - 1] != '/') n--;
            if (!n || n + sizeof "pso_cache" > sizeof dir) cache_enabled = 0;
            else {
                memcpy(dir + n, "pso_cache", sizeof "pso_cache");
                if (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
                    cache_enabled = 0;
            }
        }
    }
    char path[MAX_PATH + 32] = {0};
    void* blob = NULL;
    if (cache_enabled && s_vp_root_hash) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC key;
        memcpy(&key, pd, sizeof key);
        key.pRootSignature = NULL;
        key.VS.pShaderBytecode = key.PS.pShaderBytecode = key.GS.pShaderBytecode = NULL;
        key.InputLayout.pInputElementDescs = NULL;
        u64 hash = pso_cache_hash(s_vp_root_hash, &key, sizeof key);
        hash = pso_cache_hash(hash, &depth_bounds, sizeof depth_bounds);
        hash = pso_cache_hash(hash, pd->VS.pShaderBytecode, pd->VS.BytecodeLength);
        hash = pso_cache_hash(hash, pd->PS.pShaderBytecode, pd->PS.BytecodeLength);
        hash = pso_cache_hash(hash, pd->GS.pShaderBytecode, pd->GS.BytecodeLength);
        for (UINT i = 0; i < pd->InputLayout.NumElements; i++) {
            const D3D12_INPUT_ELEMENT_DESC* element = &pd->InputLayout.pInputElementDescs[i];
            const UINT fields[] = {element->SemanticIndex, element->Format, element->InputSlot,
                element->AlignedByteOffset, element->InputSlotClass, element->InstanceDataStepRate};
            hash = pso_cache_hash(hash, fields, sizeof fields);
        }
        snprintf(path, sizeof path, "%s\\v1-%016llx.bin", dir, (unsigned long long)hash);
        FILE* file = fopen(path, "rb");
        if (file) {
            if (!fseek(file, 0, SEEK_END)) {
                long size = ftell(file);
                if (size > 0 && size <= 16 * 1024 * 1024 && !fseek(file, 0, SEEK_SET)) {
                    blob = malloc((size_t)size);
                    if (blob && fread(blob, 1, (size_t)size, file) == (size_t)size)
                        pd->CachedPSO = (D3D12_CACHED_PIPELINE_STATE){blob, (size_t)size};
                }
            }
            fclose(file);
        }
    }
    const int used_blob = pd->CachedPSO.pCachedBlob != NULL;
    HRESULT hr = depth_bounds ? d3d_create_pso_db(pd, out) :
        s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, pd,
            &IID_ID3D12PipelineState, (void**)out);
    free(blob);
    pd->CachedPSO = (D3D12_CACHED_PIPELINE_STATE){0};
    if (used_blob && SUCCEEDED(hr)) return hr;
    if (used_blob) {
        hr = depth_bounds ? d3d_create_pso_db(pd, out) :
            s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, pd,
                &IID_ID3D12PipelineState, (void**)out);
    }
    if (path[0] && SUCCEEDED(hr)) {
        ID3DBlob* cached = NULL;
        if (SUCCEEDED((*out)->lpVtbl->GetCachedBlob(*out, &cached)) && cached) {
            const size_t size = cached->lpVtbl->GetBufferSize(cached);
            if (size && size <= 16 * 1024 * 1024) {
                char tmp[MAX_PATH + 64];
                snprintf(tmp, sizeof tmp, "%s.%lu.%lu.tmp", path,
                         (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
                FILE* file = fopen(tmp, "wb");
                if (file) {
                    const int written = fwrite(cached->lpVtbl->GetBufferPointer(cached), 1, size, file) == size;
                    const int closed = fclose(file) == 0;
                    if (!written || !closed || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
                        DeleteFileA(tmp);
                }
            }
            cached->lpVtbl->Release(cached);
        }
    }
    return hr;
}

/* Hashed guest-FP PSO index (PSO_BIGCACHE). Entries never move: a ring of
 * slots, oldest at s_fpx_head; each slot is chained into one bucket. */
static int  s_fpx_on = -1, s_fpx_cap = VP_FP_CACHE, s_fpx_head = 0;
static int  s_fpx_bucket[1 << VP_FP_HBITS];
static int  s_fpx_next[VP_FP_MAX];
static u32  s_fpx_h[VP_FP_MAX];
static void fpx_init(void)
{
    const char* e = getenv("PSO_BIGCACHE");
    s_fpx_on = (e && atoi(e) == 0) ? 0 : 1;
    if (!s_fpx_on) { s_fpx_cap = VP_FP_CACHE; return; }
    e = getenv("PSO_CACHE_N");
    s_fpx_cap = e ? atoi(e) : 16384;
    if (s_fpx_cap < 64) s_fpx_cap = 64;
    if (s_fpx_cap > VP_FP_MAX) s_fpx_cap = VP_FP_MAX;
    for (int i = 0; i < (1 << VP_FP_HBITS); i++) s_fpx_bucket[i] = -1;
    s_fpx_head = 0;
    printf("[FP] PSO cache: hashed, %d entries%c", s_fpx_cap, 10);
}
static inline u32 fpx_mix(u32 h, u32 v) { h ^= v; h *= 0x9E3779B1u; return h ^ (h >> 15); }
static u32 fpx_hash(const VPFPEntry* k)
{
    u32 h = 0x811C9DC5u;
    h = fpx_mix(h, k->ucode_hash); h = fpx_mix(h, (u32)k->vs_idx); h = fpx_mix(h, k->vs_hash);
    h = fpx_mix(h, k->gen);        h = fpx_mix(h, k->blend);       h = fpx_mix(h, (u32)k->nrt);
    h = fpx_mix(h, k->rtfmt);      h = fpx_mix(h, k->ctrl);        h = fpx_mix(h, k->cmask);
    h = fpx_mix(h, k->cull);       h = fpx_mix(h, k->cube_mask);   h = fpx_mix(h, (u32)k->zs);
    h = fpx_mix(h, (u32)(k->zs >> 32)); h = fpx_mix(h, k->shadow_key); h = fpx_mix(h, k->gamma_key);
    h = fpx_mix(h, k->srgb_out);   h = fpx_mix(h, k->fp_addr);
    return h;
}
static int fpx_same(const VPFPEntry* a, const VPFPEntry* b)
{
    return a->ucode_hash == b->ucode_hash && a->fp_addr == b->fp_addr &&
           a->vs_idx == b->vs_idx && a->vs_hash == b->vs_hash && a->gen == b->gen &&
           a->blend == b->blend && a->nrt == b->nrt && a->rtfmt == b->rtfmt &&
           a->ctrl == b->ctrl && a->cmask == b->cmask && a->cull == b->cull &&
           a->cube_mask == b->cube_mask && a->zs == b->zs &&
           a->shadow_key == b->shadow_key && a->gamma_key == b->gamma_key &&
           a->srgb_out == b->srgb_out;
}

/* PSO_PAR (default 1): pipelines missed during the prepass are created after it,
 * in parallel. The prepass ignores vp_get_fp_pso's result, so the cache entry
 * holds NULL until pso_defer_flush fills it, before any draw is recorded. */
typedef struct {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd; D3D12_INPUT_ELEMENT_DESC il[16];
    ID3DBlob* pb; ID3DBlob* vsb; int depth_bounds, slot, cancelled; u32 fp_addr, uhash; int vs_idx;
    ID3D12PipelineState* pso; HRESULT hr;
} PsoDeferJob;
#define PDJ_MAX 512
static PsoDeferJob s_pdj[PDJ_MAX];
static int s_pdj_n = 0, s_pso_defer = 0;
static volatile LONG s_pdj_next;
static void pdj_run(PsoDeferJob* j) { j->pso = NULL; j->hr = create_guest_pso(&j->pd, j->depth_bounds, &j->pso); }
static DWORD WINAPI pdj_worker(LPVOID a) {
    (void)a; for (;;) { const LONG i = InterlockedIncrement(&s_pdj_next) - 1; if (i >= s_pdj_n) break; pdj_run(&s_pdj[i]); }
    return 0;
}
/* Named only when spawned: pso_defer_flush also runs pdj_worker inline on the render thread. */
static DWORD WINAPI pdj_spawned(LPVOID a) { ps3_thread_name("rsx pso"); return pdj_worker(a); }
static int pso_par_on(void) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("PSO_PAR"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on;
}
/* PSO_ASYNC (default 1): a missed pipeline is built -- FXC compile and driver
 * PSO -- on background threads instead of stalling the frame. Its cache slot
 * stays pending (pso NULL, s_fpx_pend set) and draws that need it are skipped
 * until it lands, normally a frame or two later. pso_defer_flush waits up to
 * PSO_ASYNC_WAIT_MS (default 4) per frame for jobs in flight, so quick ones
 * still appear on time. PSO_ASYNC=0 builds inline, as before. */
#define PAJ_MAX 256
/* state: 0 free 1 queued 2 running 3 done 4 claimed. kind 1 = a vertex
 * shader for vp_vs[] (hash vs_hash), submitted from the guest thread. */
typedef struct { PsoDeferJob j; char* hlsl; volatile LONG state; int kind; u32 vs_hash; volatile LONG pre; } PsoAsyncJob;
static PsoAsyncJob s_paj[PAJ_MAX];
static volatile LONG s_paj_live = 0;         /* non-free entries (guest + render threads) */
static volatile LONG s_paj_pre = 0;          /* of those, built ahead of need (shader list) */
#define PAJ_NEED (s_paj_live - s_paj_pre)
static volatile LONG s_paj_init = 0;         /* 0 none 1 starting 2 workers up */
static HANDLE s_paj_sem = NULL, s_paj_ev = NULL;
static u8  s_fpx_pend[VP_FP_MAX];
static int s_fp_pending = 0;                 /* the last vp_get_fp_pso hit or queued a pending slot */
static u64 s_paj_skips = 0, s_paj_built = 0, s_paj_vs = 0;
static int pso_async_on(void) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("PSO_ASYNC"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on;
}
static void paj_run(PsoAsyncJob* a) {
    PsoDeferJob* j = &a->j; ID3DBlob* e = NULL;
    j->pb = NULL; j->pso = NULL;
    if (a->kind == 1) {
        j->hr = cached_compile(a->hlsl, "guest_vp2", "vs_5_0", &j->pb, &e);
        if (FAILED(j->hr) || !j->pb) {
            static volatile LONG _v = 0;
            if (InterlockedIncrement(&_v) <= 4)
                printf("[VP] per-draw VS compile FAIL async (hash=0x%08X): %s\n", a->vs_hash,
                       e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?");
        }
        if (e) e->lpVtbl->Release(e);
        return;
    }
    j->hr = cached_compile(a->hlsl, "guest_fp", "ps_5_0", &j->pb, &e);
    if (FAILED(j->hr) || !j->pb) {
        static volatile LONG _e = 0;
        if (InterlockedIncrement(&_e) <= 16)
            printf("[FP] PS compile FAIL (fp=0x%08X): %s\n", j->fp_addr,
                   e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?");
        if (SUCCEEDED(j->hr)) j->hr = E_FAIL;
    } else {
        j->pd.PS.pShaderBytecode = j->pb->lpVtbl->GetBufferPointer(j->pb);
        j->pd.PS.BytecodeLength  = j->pb->lpVtbl->GetBufferSize(j->pb);
        j->hr = create_guest_pso(&j->pd, j->depth_bounds, &j->pso);
    }
    if (e) e->lpVtbl->Release(e);
}
/* Take one queued job in slot order. PSO_ASYNC_VSFIRST=1 takes vertex shaders
 * first; it showed no gain over three cold runs each way (2026-11-30), so it is
 * off. kind is set before state becomes 1. What a draw waits for goes before
 * jobs built ahead of need; need=1 takes only the former. */
static PsoAsyncJob* paj_take(int need) {
    static volatile LONG first = -1;
    if (first < 0) { const char* e = getenv("PSO_ASYNC_VSFIRST"); first = (e && atoi(e) == 1) ? 1 : 0; }
    for (int pass = first ? 0 : 1; pass < (need || !s_paj_pre ? 2 : 3); pass++)
        for (int i = 0; i < PAJ_MAX; i++) {
            PsoAsyncJob* a = &s_paj[i];
            if (a->state != 1 || (pass == 0 && a->kind != 1) || (pass < 2 && a->pre)) continue;
            if (InterlockedCompareExchange(&a->state, 2, 1) == 1) return a;
        }
    return NULL;
}
static DWORD WINAPI paj_worker(LPVOID p) {
    (void)p; ps3_thread_name("rsx pso async");
    for (;;) {
        /* One count per job, but a scan can pass a slot just before it is queued
         * and take a later one instead: look again until nothing is queued. */
        WaitForSingleObject(s_paj_sem, INFINITE);
        for (PsoAsyncJob* a; (a = paj_take(0)) != NULL; ) {
            paj_run(a);
            InterlockedExchange(&a->state, 3);
            SetEvent(s_paj_ev);
        }
    }
}
/* Claim a free job. The caller submits it or hands it back with paj_free. */
static PsoAsyncJob* paj_alloc(int pre) {
    if (!pso_async_on()) return NULL;
    for (int i = 0; i < PAJ_MAX; i++)
        if (InterlockedCompareExchange(&s_paj[i].state, 4, 0) == 0) {
            s_paj[i].pre = pre;
            InterlockedIncrement(&s_paj_live);
            if (pre) InterlockedIncrement(&s_paj_pre);
            return &s_paj[i];
        }
    return NULL;
}
/* A draw needs a job that was queued ahead of need. */
static void paj_needed(PsoAsyncJob* a) { if (InterlockedExchange(&a->pre, 0)) InterlockedDecrement(&s_paj_pre); }
static void paj_want_vs(u32 hash) {
    if (s_paj_pre) for (int i = 0; i < PAJ_MAX; i++)
        if (s_paj[i].pre && s_paj[i].state && s_paj[i].kind == 1 && s_paj[i].vs_hash == hash) paj_needed(&s_paj[i]);
}
static void paj_want_slot(int slot) {
    if (s_paj_pre) for (int i = 0; i < PAJ_MAX; i++)
        if (s_paj[i].pre && s_paj[i].state && s_paj[i].kind == 0 && s_paj[i].j.slot == slot) paj_needed(&s_paj[i]);
}
static void paj_free(PsoAsyncJob* a) {
    free(a->hlsl); a->hlsl = NULL;
    a->j.slot = -1;
    paj_needed(a);
    InterlockedExchange(&a->state, 0);
    InterlockedDecrement(&s_paj_live);
}
/* Start the workers once; a thread that loses the race waits for them. */
static void paj_start(void) {
    if (s_paj_init == 2) return;
    if (InterlockedCompareExchange(&s_paj_init, 1, 0) != 0) {
        while (s_paj_init != 2) Sleep(1);
        return;
    }
    s_paj_sem = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL);
    s_paj_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    SYSTEM_INFO si; GetSystemInfo(&si);
    int nt = (int)si.dwNumberOfProcessors - 4; if (nt > 4) nt = 4; if (nt < 1) nt = 1;
    { const char* e = getenv("PSO_ASYNC_THREADS"); if (e && atoi(e) > 0) nt = atoi(e) > 16 ? 16 : atoi(e); }
    int eco = 0, eco_ok = 0;                 /* PSO_ASYNC_ECO=1 (default 0) */
    { const char* e = getenv("PSO_ASYNC_ECO"); if (e) eco = atoi(e) != 0; }
    for (int i = 0; i < nt; i++) {
        HANDLE h = CreateThread(NULL, 0, paj_worker, NULL, 0, NULL);
        if (!h) continue;
        SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        if (eco) {                           /* EcoQoS: a hint to prefer E-cores */
            THREAD_POWER_THROTTLING_STATE ts;
            memset(&ts, 0, sizeof ts);
            ts.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
            ts.ControlMask = ts.StateMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
            if (SetThreadInformation(h, ThreadPowerThrottling, &ts, sizeof ts)) eco_ok++;
        }
        CloseHandle(h);
    }
    fprintf(stderr, "[PSOASYNC] %d worker threads, eco %d%c", nt, eco_ok, 10);
    InterlockedExchange(&s_paj_init, 2);
}
static void paj_submit(PsoAsyncJob* a) {
    static int first = 1;                    /* pipeline jobs only, so render thread only */
    if (a->kind == 0 && first) {
        /* First pipeline inline: one-time statics in create_guest_pso. */
        first = 0;
        paj_run(a);
        InterlockedExchange(&a->state, 3);
        return;
    }
    paj_start();
    const int pre = a->pre;
    InterlockedExchange(&a->state, 1);
    ReleaseSemaphore(s_paj_sem, 1, NULL);
    if (pre && s_sl_sem) ReleaseSemaphore(s_sl_sem, 1, NULL);
}
/* Guest thread. Two steps, so vp_get_vs_impl can fill its slot in between. */
static void* paj_vs_claim(const char* hlsl, u32 hash) {
    PsoAsyncJob* a = paj_alloc(s_sl_vs);
    if (!a) return NULL;
    a->kind = 1; a->vs_hash = hash;
    a->j.slot = -1; a->j.vsb = NULL; a->j.pb = NULL; a->j.pso = NULL;
    a->hlsl = _strdup(hlsl);
    if (!a->hlsl) { paj_free(a); return NULL; }
    return a;
}
static void paj_vs_submit(void* job) { paj_submit((PsoAsyncJob*)job); }
/* Render thread. Finds the entry by hash, because an eviction shifts the slots.
 * Evictions wait for this thread to go idle first (db_wait_idle). */
static void paj_publish_vs(PsoAsyncJob* a) {
    ID3DBlob* vb = a->j.pb;
    a->j.pb = NULL;
    if (vb && FAILED(a->j.hr)) { vb->lpVtbl->Release(vb); vb = NULL; }
    for (int i = 0; i < s_d3d.vp_vs_n; i++) {
        VPVSEntry* v = &s_d3d.vp_vs[i];
        if (v->hash != a->vs_hash || !v->pending) continue;
        if (vb && !v->vs) { v->vs = vb; vb = NULL; s_paj_vs++; }
        InterlockedExchange(&v->pending, 0);   /* if it failed, vs stays NULL: base VS */
        break;
    }
    if (vb) vb->lpVtbl->Release(vb);           /* evicted meanwhile */
}
/* Render thread: move finished jobs into their cache slots. wait=0 takes only
 * what has already finished. */
static void paj_collect(int wait) {
    if (!s_paj_live) {                       /* queue empty: log the totals if draws were skipped */
        static u64 ls = 0;
        if (s_paj_skips != ls) { ls = s_paj_skips;
            fprintf(stderr, "[PSOASYNC] drained f%llu built %llu (+%llu VS), skipped %llu draws%c",
                    (unsigned long long)s_d3d.frame_count, (unsigned long long)s_paj_built,
                    (unsigned long long)s_paj_vs, (unsigned long long)s_paj_skips, 10); }
        return;
    }
    static u64 fr = ~0ull; static double spent = 0;
    if (fr != s_d3d.frame_count) {
        fr = s_d3d.frame_count; spent = 0;
        static u64 lb = 0;
        if (s_paj_built - lb >= 64) { lb = s_paj_built;
            fprintf(stderr, "[PSOASYNC] f%llu built %llu (+%llu VS), skipped %llu draws, %d in flight%c",
                    (unsigned long long)fr, (unsigned long long)s_paj_built, (unsigned long long)s_paj_vs,
                    (unsigned long long)s_paj_skips, (int)s_paj_live, 10); }
    }
    static double budget = -1;
    if (budget < 0) { const char* e = getenv("PSO_ASYNC_WAIT_MS"); budget = e ? atof(e) : 4.0; }
    const double t0 = perf_now();
    for (;;) {
        int pending = 0;
        for (int i = 0; i < PAJ_MAX && s_paj_live; i++) {
            PsoAsyncJob* a = &s_paj[i];
            const LONG st = a->state;
            if (st == 1 || st == 2) { pending += !a->pre; continue; }
            if (st != 3) continue;
            if (a->kind == 1) { paj_publish_vs(a); paj_free(a); continue; }
            PsoDeferJob* j = &a->j;
            if (j->pb) j->pb->lpVtbl->Release(j->pb);
            j->vsb->lpVtbl->Release(j->vsb);
            const int live = !j->cancelled && j->slot >= 0;
            if (live) s_fpx_pend[j->slot] = 0;
            if (FAILED(j->hr) || !j->pso) {
                static int _e = 0;
                if (PS3_LOG_FIRST(_e, 16)) printf("[FP] PSO FAIL async (fp=0x%08X, 0x%08lX)%c", j->fp_addr, (unsigned long)j->hr, 10);
                if (j->pso) j->pso->lpVtbl->Release(j->pso);
            } else if (!live) j->pso->lpVtbl->Release(j->pso);
            else {
                rdoc_name((ID3D12Object*)j->pso, "pso fp 0x%08X ucode %08X vs %d", j->fp_addr, j->uhash, j->vs_idx);
                s_d3d.vp_fp[j->slot].pso = j->pso;
                s_paj_built++;
            }
            paj_free(a);
        }
        if (!wait) break;
        const double left = budget - spent - (perf_now() - t0) * 1e3;
        if (!pending || left <= 0.05) break;
        WaitForSingleObject(s_paj_ev, (DWORD)(left < 1.0 ? 1 : left));
    }
    spent += (perf_now() - t0) * 1e3;
}
/* PSO_HOLD (default 16): when a scene appears and at least this many shaders are
 * missing, keep the last picture on screen and compile them on every core, so
 * the frame is drawn whole. Without it a first run started its races behind a
 * black screen, the draws being skipped for 4-7 s. For 3 s after a hold, 4
 * missing ones are enough (the first frames of a scene each bring some more).
 * Fewer than that stay in the background. The game's clock stands still
 * meanwhile (not online), or the race runs on behind the held picture. 0 = off. Render thread, before any
 * draw of the frame is recorded. */
static DWORD WINAPI paj_helper(LPVOID p) {
    (void)p; ps3_thread_name("rsx pso hold");
    for (PsoAsyncJob* a; (a = paj_take(1)) != NULL; ) {
        paj_run(a);
        InterlockedExchange(&a->state, 3);
        SetEvent(s_paj_ev);
    }
    return 0;
}
extern void ps3_clock_hold(int on);           /* sys_timer.c: the game's clocks stand still */
int (*rsx_online_active)(void) = NULL;        /* set by the port: others' clocks would run on */
static void paj_hold(void) {
    static int min = -1; static ULONGLONG last = 0;
    if (min < 0) { const char* e = getenv("PSO_HOLD"); min = e ? atoi(e) : 16; if (min < 0) min = 0; }
    if (!min || s_paj_init != 2 || PAJ_NEED < 4) return;
    paj_collect(0);
    const ULONGLONG now = GetTickCount64();
    const LONG had = PAJ_NEED;
    if (had < (last && now - last < 3000 && min > 4 ? 4 : min)) return;
    const double t0 = perf_now();
    const int clk = !(rsx_online_active && rsx_online_active());
    if (clk) ps3_clock_hold(1);
    SYSTEM_INFO si; GetSystemInfo(&si);
    int nt = (int)si.dwNumberOfProcessors - 1; if (nt > 15) nt = 15; if (nt > had - 1) nt = (int)had - 1;
    HANDLE th[15]; int n = 0;
    for (int i = 0; i < nt; i++) { th[n] = CreateThread(NULL, 0, paj_helper, NULL, 0, NULL); if (th[n]) n++; }
    while (PAJ_NEED > 0 && perf_now() - t0 < 20.0) {
        PsoAsyncJob* a = paj_take(1);
        if (a) { paj_run(a); InterlockedExchange(&a->state, 3); }
        else WaitForSingleObject(s_paj_ev, 5);
        paj_collect(0);
    }
    if (n) WaitForMultipleObjects((DWORD)n, th, TRUE, INFINITE);
    for (int i = 0; i < n; i++) CloseHandle(th[i]);
    if (clk) ps3_clock_hold(0);
    last = GetTickCount64();
    fprintf(stderr, "[PSOHOLD] f%llu %ld shaders, %d threads, %.0f ms%c",
            (unsigned long long)s_d3d.frame_count, (long)had, n + 1, (perf_now() - t0) * 1e3, 10);
}
static void pso_defer_flush(void) {
    paj_hold();
    paj_collect(1);
    if (!s_pdj_n) return;
    const double t0 = perf_now();
    pdj_run(&s_pdj[0]);                      /* first one alone: one-time statics in the create path */
    s_pdj_next = 1;
    HANDLE th[8]; int nt = 0;
    if (s_pdj_n > 2) {
        SYSTEM_INFO si; GetSystemInfo(&si);
        int want = (int)si.dwNumberOfProcessors - 2; if (want > 8) want = 8;
        if (want > s_pdj_n - 2) want = s_pdj_n - 2;
        for (int i = 0; i < want; i++) { th[nt] = CreateThread(NULL, 0, pdj_spawned, NULL, 0, NULL); if (th[nt]) nt++; }
    }
    pdj_worker(NULL);
    if (nt) WaitForMultipleObjects((DWORD)nt, th, TRUE, INFINITE);
    for (int i = 0; i < nt; i++) CloseHandle(th[i]);
    for (int i = 0; i < s_pdj_n; i++) {
        PsoDeferJob* j = &s_pdj[i];
        j->pb->lpVtbl->Release(j->pb); j->vsb->lpVtbl->Release(j->vsb);
        if (FAILED(j->hr) || !j->pso) {
            static int _e = 0;
            if (PS3_LOG_FIRST(_e, 16)) printf("[FP] PSO FAIL deferred (fp=0x%08X, 0x%08lX)%c", j->fp_addr, (unsigned long)j->hr, 10);
            continue;
        }
        if (j->cancelled || j->slot < 0) { j->pso->lpVtbl->Release(j->pso); continue; }
        rdoc_name((ID3D12Object*)j->pso, "pso fp 0x%08X ucode %08X vs %d", j->fp_addr, j->uhash, j->vs_idx);
        s_d3d.vp_fp[j->slot].pso = j->pso;
    }
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 64)) fprintf(stderr, "[PSOPAR] f%llu %d PSOs on %d threads %.1f ms%c",
        (unsigned long long)s_d3d.frame_count, s_pdj_n, nt + 1, (perf_now() - t0) * 1e3, 10); }
    s_pm_pipe += perf_now() - t0;
    s_pdj_n = 0;
}

static ID3D12PipelineState* vp_get_fp_pso(int vs_idx, u32 fp_addr, u32 blend, int nrt,
                                          DXGI_FORMAT rtfmt, u32 ctrl, u32 cmask, u32 cull,
                                          u32 cube_key, u64 zs, u32 shadow_key,
                                          const rsx_fp_shadow_desc* shadow,
                                          const u8* gamma_in)
{
    s_fp_pending = 0;
    /* cube_key = cube units (bits 0-15) | volume units (bits 16-19). The whole
     * key is the PSO cache identity; the HLSL is built from the two halves.
     * Cube units 4-15 have no texscale slot and no text-patch path: the
     * decompiler declares them TextureCube itself (the vol_ex route). */
    const u32 cube_mask = cube_key & 0xFFFFu, vol_mask = (cube_key >> 16) & 0xFu;
    const u32 cube_hi = cube_mask & ~0xFu;
    if (nrt < 0) nrt = 0; if (nrt > 4) nrt = 4;   /* 0: a depth-only pass */
    if (rtfmt == 0) rtfmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);
    if (!fp_addr || !vm_base) return NULL;
    { static int _off=-1; if(_off<0)_off=getenv("FP_OFF")?1:0; if(_off) return NULL; }
    /* FP_SKIP=<hex,...>: skip the draws of these programs (GPU cost A/B, debug only). */
    { static int ns = -1; static u32 sk[16];
      if (ns < 0) { ns = 0; const char* e = getenv("FP_SKIP");
          while (e && *e && ns < 16) { char* q; u32 v = (u32)strtoul(e, &q, 16); if (q == e) break;
              sk[ns++] = v; e = (*q == ',') ? q + 1 : q; } }
      for (int i = 0; i < ns; i++) if (sk[i] == fp_addr) return NULL; }
    /* Resolve the VS: the draw's cached per-VP blob, else the primary. */
    ID3DBlob* vsb = NULL; u32 vs_hash = 0;
    if (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n) {
        /* Still compiling: skip the draw. Only the prepass takes finished ones,
         * so the answer can't change partway through the record pass. */
        if (s_d3d.vp_vs[vs_idx].pending) {
            if (s_pso_defer) paj_collect(0);
            if (s_d3d.vp_vs[vs_idx].pending) { s_fp_pending = 1; return NULL; }
        }
        vsb = s_d3d.vp_vs[vs_idx].vs; vs_hash = s_d3d.vp_vs[vs_idx].hash;
    }
    if (!vsb) { vsb = s_d3d.vp_vs_blob; vs_idx = -1; }
    if (!vsb) return NULL;

    /* SET_SHADER_PROGRAM low bits = location+1 (same as textures): 1 = LOCAL
     * (VRAM), 2 = MAIN (gcm/cube emits 0x00B90001 for its VRAM-resident FP). */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 off = s_sl_ea ? s_sl_ea : cellGcmResolveLocated((fp_addr & 0x3u) == 1, fp_addr & ~0x3u);
    if (off == 0xFFFFFFFFu) return NULL;

    /* Content hash: inline constants are patched in place per frame (wave's
     * stamp), so identity is the BYTES, not the address. */
    /* Hash the CODE, not the constants: with fp_k[] hoisted into the per-draw
     * constant buffer the compiled shader is invariant under constant changes,
     * so hashing them made the pipeline key move every draw. */
    u32 uhash, fetch_units = 0;
    static int memo = -1;
    if (memo < 0) { const char* e = getenv("PSO_MEMO"); memo = e ? atoi(e) : 1; }
    u32 mi = ((off >> 4) * 2654435761u) >> 21;
    int hit = 0;
    if (memo) {
        for (u32 k = 0; k < 8; k++, mi = (mi + 1) & 2047u) {
            if (s_fpm[mi].epoch != s_fpm_epoch) break;
            if (s_fpm[mi].off == off) { hit = 1; break; }
        }
    }
    if (hit) { uhash = s_fpm[mi].uhash; fetch_units = s_fpm[mi].units; }
    else {
        u32 usz = rsx_fp_program_size(vm_base + off, 65536);
        if (usz == 0) usz = 64;
        s_perf_pso_hashbytes += (int)usz;
        static int consts_inline = -1;
        if (consts_inline < 0) { const char* e = getenv("FP_CONSTBUF");
                                 consts_inline = (e && e[0] == '0') ? 1 : 0; }
        if (consts_inline) {
            uhash = 2166136261u;
            const u8* up = vm_base + off;
            for (u32 i = 0; i < usz; i++) { uhash ^= up[i]; uhash *= 16777619u; }
        } else {
            uhash = rsx_fp_code_hash(vm_base + off, 65536);
        }
        /* Units fetched without EXP_TEX: gamma_units with every mask set. */
        static const u8 all[16] = {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1};
        fetch_units = rsx_fp_texture_gamma_units(vm_base + off, 65536, all);
        if (memo && s_fpm[mi].epoch != s_fpm_epoch) {
            s_fpm[mi].off = off; s_fpm[mi].epoch = s_fpm_epoch;
            s_fpm[mi].uhash = uhash; s_fpm[mi].units = fetch_units;
        }
    }
    /* Degamma lanes of the units this program actually fetches (EXP_TEX
     * fetches excluded); keyed so a program bound to sRGB and linear textures
     * gets two pipelines. */
    u8 gamma[16] = {0};
    u32 gamma_key = 0;
    if (gamma_in) {
        u32 gu = 0;
        for (u32 u = 0; u < 16; u++) if ((fetch_units & (1u << u)) && gamma_in[u]) gu |= 1u << u;
        for (u32 u = 0; u < 16; u++)
            if (gu & (1u << u)) {
                gamma[u] = gamma_in[u];
                gamma_key = (gamma_key ^ (0x100u | u << 4 | gamma[u])) * 16777619u;
            }
    }

    const u32 srgb = s_srgb_next;
    const u32 srgbk = srgb | (s_at_next << 4);
    s_perf_pso_calls++;
    /* Keyed on the code, not on where it lives. The compiled shader reads its
     * inline constants from the draw's own fp_addr (fp_k[], refilled per draw),
     * so a program's pipeline is the same wherever the title puts it. God of
     * War HD uploads its fragment programs into a ring every frame: keyed on the
     * address, every draw of every frame missed and went through a full
     * decompile + D3DCompile (179 draws -> seconds per frame on its menu). */
    /* Per-fp_addr debug hooks (FP_IDCOLOR/FP_KILL/FP_PICK) rewrite the shader on
     * a miss; keyed on code alone, a later fp with identical code reused the
     * first one's PSO and the hook silently skipped it. Key on address too. */
    static int fpdbg_key = -1;
    if (fpdbg_key < 0) fpdbg_key = (getenv("FP_IDCOLOR") || getenv("FP_KILL") ||
                                    getenv("FP_PICK") || getenv("FP_SHOW") ||
                                    getenv("FP_ONE") || getenv("FP_TEX_FP") ||
                                    getenv("FP_OPID") || getenv("FP_OVR") ||
                                    rsx_mods_have_shaders) ? 1 : 0;
    /* FP_VS_LOG=<hex fp_addr>: which vertex programs pair with that FP
     * (the vs= index VP_DUMPONE takes). */
    { static const char* e = (const char*)1; static u32 want = 0; static int seen[16], ns = 0;
      if (e == (const char*)1) { e = getenv("FP_VS_LOG"); want = e ? (u32)strtoul(e, NULL, 16) : 0; }
      if (want && fp_addr == want) { int f = 0;
          for (int q = 0; q < ns; q++) if (seen[q] == vs_idx) f = 1;
          if (!f && ns < 16) { seen[ns++] = vs_idx;
              fprintf(stderr, "[FPVS] fp=0x%08X vs=%d hash=%08X%c", fp_addr, vs_idx, vs_hash, 10); } } }
    if (s_fpx_on < 0) fpx_init();
    VPFPEntry fkey;
    u32 fkh = 0;
    if (s_fpx_on) {
        memset(&fkey, 0, sizeof fkey);
        fkey.fp_addr = fpdbg_key ? fp_addr : 0; fkey.vs_idx = vs_idx; fkey.vs_hash = vs_hash;
        fkey.gen = s_d3d.vp_gen; fkey.blend = blend; fkey.nrt = nrt; fkey.rtfmt = (u32)rtfmt;
        fkey.ctrl = ctrl; fkey.ucode_hash = uhash; fkey.cmask = cmask; fkey.cull = cull;
        fkey.cube_mask = cube_key; fkey.zs = zs; fkey.shadow_key = shadow_key;
        fkey.gamma_key = gamma_key; fkey.srgb_out = srgbk;
        fkh = fpx_hash(&fkey);
        for (int i = s_fpx_bucket[fkh >> (32 - VP_FP_HBITS)]; i >= 0; i = s_fpx_next[i]) {
            if (s_fpx_h[i] != fkh) continue;
            VPFPEntry t = s_d3d.vp_fp[i];
            if (!fpdbg_key) t.fp_addr = 0;
            if (fpx_same(&t, &fkey)) {
                if (!s_sl_ea) fpuse_alias(fp_addr, uhash, s_d3d.vp_fp[i].sample_units);
                s_fp_pending = s_fpx_pend[i];
                if (s_fp_pending && !s_sl_ea) paj_want_slot(i);
                return s_d3d.vp_fp[i].pso;
            }
        }
    } else
    for (int i = 0; i < s_d3d.vp_fp_n; i++)
        if (s_d3d.vp_fp[i].ucode_hash != uhash) continue;   /* cheap reject first */
        else if (fpdbg_key && s_d3d.vp_fp[i].fp_addr != fp_addr) continue;
        else if (s_d3d.vp_fp[i].vs_idx == vs_idx &&
            s_d3d.vp_fp[i].vs_hash == vs_hash && s_d3d.vp_fp[i].gen == s_d3d.vp_gen &&
            s_d3d.vp_fp[i].blend == blend && s_d3d.vp_fp[i].nrt == nrt &&
            s_d3d.vp_fp[i].rtfmt == (u32)rtfmt && s_d3d.vp_fp[i].ctrl == ctrl &&
            s_d3d.vp_fp[i].ucode_hash == uhash && s_d3d.vp_fp[i].cmask == cmask &&
            s_d3d.vp_fp[i].cull == cull &&
            s_d3d.vp_fp[i].cube_mask == cube_key && s_d3d.vp_fp[i].zs == zs &&
            s_d3d.vp_fp[i].shadow_key == shadow_key &&
            s_d3d.vp_fp[i].gamma_key == gamma_key && s_d3d.vp_fp[i].srgb_out == srgbk)
        {
            fpuse_alias(fp_addr, uhash, s_d3d.vp_fp[i].sample_units);
            return s_d3d.vp_fp[i].pso;
        }
    const uint64_t pso_miss_start = RFT_T0();
    const double _pm0 = perf_now();
    s_perf_pso_miss++;      /* falls through to a full decompile + D3DCompile */
    if (!s_sl_ea && sl_recording()) {
        const u32 po = (cull >> 8) & 0x3Fu;
        const int hp = po && (int)po <= s_poly_off_n;
        EnterCriticalSection(&s_sl_cs);
        fprintf(s_sl_rec, "P %08X %08X %08X %u %08X %X %d %u %X %X %X %.9g %.9g %X %llX %X %X %X ",
                vs_hash, fp_addr, sl_head(vm_base + off), rsx_fp_program_size(vm_base + off, 65536), uhash,
                blend, nrt, (u32)rtfmt, ctrl, cmask, cull & ~0x3F00u,
                hp ? s_poly_off[po - 1].scale : 0.0f, hp ? s_poly_off[po - 1].bias : 0.0f,
                cube_key, (unsigned long long)zs, shadow_key, srgb, s_at_next);
        for (int i = 0; i < 16; i++) {
            const rsx_fp_shadow_desc z = {0}; const rsx_fp_shadow_desc d = shadow && shadow_key ? shadow[i] : z;
            fprintf(s_sl_rec, "%X%X%X%X", d.enabled & 15, d.func & 15, d.linear & 15, d.unnormalized & 15); }
        fputc(' ', s_sl_rec);
        for (int i = 0; i < 16; i++) fprintf(s_sl_rec, "%02X", gamma[i]);
        fprintf(s_sl_rec, " %X\n", sl_key(vm_base + off)); fflush(s_sl_rec);
        LeaveCriticalSection(&s_sl_cs);
    }
    /* PSOMISSDBG=1: on a miss, name the key field that differs from an existing
     * entry for the same program. "the cache misses" is not actionable; "it
     * misses on ucode_hash" is. */
    /* HASHDBG=1: how many DISTINCT ucode hashes each program produces. Inline
     * constants are patched into the shader bytes, so a program whose constants
     * animate yields a new hash -- and a new pipeline -- every time. */
    { static int hd = -1;
      if (hd < 0) { const char* e = getenv("HASHDBG"); hd = e ? atoi(e) : 0; }
      if (hd) { static u32 fps[32]; static u32 cnt[32]; static int nf = 0;
        int idx = -1;
        for (int i = 0; i < nf; i++) if (fps[i] == fp_addr) idx = i;
        if (idx < 0 && nf < 32) { idx = nf++; fps[idx] = fp_addr; cnt[idx] = 0; }
        if (idx >= 0) { cnt[idx]++;
          if ((cnt[idx] % 200) == 0)
            fprintf(stderr, "[HASHDBG] fp=0x%X has produced %u distinct compiles%c",
                    fp_addr, cnt[idx], 10); } } }
    { static int md = -1;
      if (md < 0) { const char* e = getenv("PSOMISSDBG"); md = e ? atoi(e) : 0; }
      if (md) { static int n = 0; static u32 mm = 0; if (n >= 12 && (++mm % 2000) == 0) n = 6;
        /* Closest cached entry (fewest differing fields) with the same code. */
        int best = -1, bd = 99; int cand = 0;
        for (int i = 0; i < VP_FP_MAX && n < 12; i++) {
            VPFPEntry* q = &s_d3d.vp_fp[i];
            if (!q->pso || q->ucode_hash != uhash) continue;
            cand++;
            int d = (q->ctrl != ctrl) + (q->cmask != cmask) + (q->cull != cull) + (q->zs != zs)
                  + (q->shadow_key != shadow_key) + (q->gamma_key != gamma_key)
                  + (q->srgb_out != s_srgb_next) + (q->cube_mask != cube_key)
                  + (q->vs_idx != vs_idx) + (q->vs_hash != vs_hash) + (q->gen != s_d3d.vp_gen)
                  + (q->blend != blend) + (q->nrt != nrt) + (q->rtfmt != (u32)rtfmt);
            if (d < bd) { bd = d; best = i; }
        }
        if (n < 12) { n++;
          if (best < 0)
            fprintf(stderr, "[PSOMISS] fp=0x%X new code (n=%d)%c", fp_addr, s_d3d.vp_fp_n, 10);
          else { VPFPEntry* q = &s_d3d.vp_fp[best];
            fprintf(stderr, "[PSOMISS] fp=0x%X cand=%d nd=%d n=%d:%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s [cube %X->%X cull %X->%X gamma %X->%X vs %d->%d gen %u->%u]%c",
                    fp_addr, cand, bd, s_d3d.vp_fp_n,
                    bd == 0                    ? " IDENTICAL(evicted/hash?)" : "",
                    q->ctrl != ctrl            ? " ctrl"       : "",
                    q->cmask != cmask          ? " cmask"      : "",
                    q->cull != cull            ? " cull"       : "",
                    q->zs != zs                ? " zs"         : "",
                    q->shadow_key != shadow_key ? " shadow"    : "",
                    q->gamma_key != gamma_key  ? " gamma"      : "",
                    q->srgb_out != s_srgb_next ? " srgb"       : "",
                    q->cube_mask != cube_key   ? " cube_key"   : "",
                    q->vs_idx != vs_idx        ? " vs_idx"     : "",
                    q->vs_hash != vs_hash      ? " vs_hash"    : "",
                    q->gen != s_d3d.vp_gen     ? " gen"        : "",
                    q->blend != blend          ? " blend"      : "",
                    q->nrt != nrt              ? " nrt"        : "",
                    q->rtfmt != (u32)rtfmt     ? " rtfmt"      : "",
                    q->cube_mask, cube_key, q->cull, cull, q->gamma_key, gamma_key,
                    q->vs_idx, vs_idx, q->gen, s_d3d.vp_gen, 10); } } } }
    /* CUBEKEYDBG=1: which (program, cube mask) pairs are being compiled. If one
     * program shows several masks, the mask is unstable and is the reason the
     * pipeline cache thrashes with cube support on. */
    { static int ck = -1;
      if (ck < 0) { const char* e = getenv("CUBEKEYDBG"); ck = e ? atoi(e) : 0; }
      if (ck) { static u32 seen[64][2]; static int ns = 0; int known = 0;
        for (int i = 0; i < ns; i++)
            if (seen[i][0] == fp_addr && seen[i][1] == cube_mask) known = 1;
        if (!known && ns < 64) { seen[ns][0] = fp_addr; seen[ns][1] = cube_mask; ns++;
            fprintf(stderr, "[CUBEKEY] fp=0x%X cube_mask=0x%X (distinct pairs=%d)%c",
                    fp_addr, cube_mask, ns, 10); } } }
    static char hlsl[RSX_FP_HLSL_BUFFER_SIZE];
    /* The third parameter is the SET_SHADER_CONTROL word; its 0x40 bit picks
     * the export registers (r0/r2/r3/r4 for 32-bit, h0/h4/h6/h8 for 16-bit).
     * Each draw records that bit (fp_ctrl, also part of the pipeline key), so
     * pass it rather than letting the decompiler guess from "was r0 written".
     * The guess fails on a program that uses r0 as a temp and exports through
     * h0: God of War HD's 2x-AA resolve computes (B-A)/2 in r0 and the average
     * in h0, and with r0 exported every 3D frame came out black. The depth
     * export bits come with it: the same resolve writes the scene depth it
     * reads from the AA depth surface into the resolved one, and without them
     * it wrote the quad's own depth there, so every depth-tested pass after it
     * (shadows, fog, rain, glows) was rejected.
     * RSX_FP_CTRL_AUTO=1 restores the guess. */
    static int ctrl_auto = -1;
    if (ctrl_auto < 0) ctrl_auto = getenv("RSX_FP_CTRL_AUTO") ? 1 : 0;
    u32 fp_ctrl = ctrl_auto ? RSX_FP_CTRL_AUTO : ctrl;
    /* Inline constants come from b1 (fp_k[], refilled from the guest ucode every
     * draw), not from literals baked in at first compile: the pipeline is keyed
     * on rsx_fp_code_hash, which skips the constants, so a baked literal never
     * sees the title re-patch it. MotorStorm's driver-select menu patches its
     * lighting constants after the first compile, and with them stuck at 0 the
     * characters and scene came out near black. The decompiler's buffered mode
     * declares its own PSConstants layout, so it is rewritten to the backend's
     * b1 slot: rsx_texscale[4] + rsx_alphatest + fp_k[] + fp_alpha. fp_alpha
     * carries the SET_SHADER_WINDOW flip/bias for WPOS: MotorStorm's tyre
     * tracks read the scene at a WPOS-derived UV, and with it hardwired to 0
     * the read came out mirrored (sky/terrain in the ruts). FP_CONSTBUF=0 bakes
     * literals again. */
    static int k_literal = -1;
    if (k_literal < 0) { const char* e = getenv("FP_CONSTBUF");
                         k_literal = (e && e[0] == '0') ? 1 : 0; }
    int n = -1;
    u32 kcount = 0;
    /* 3D textures (vol_mask): the decompiler declares those units Texture3D
     * and samples them with xyz. MotorStorm's vehicle shadow decal reads its
     * blob from an 8x8x8 / 16x16x16 volume; sampled as a 2D slab it came out
     * as a grey box under every vehicle. */
    int sep_done = 0;
    if ((vol_mask || cube_hi) && !k_literal) {
        n = rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(vm_base + off, 65536, fp_ctrl,
                cube_hi ? cube_mask : 0, vol_mask, (shadow_key && shadow) ? shadow : NULL,
                gamma_key ? gamma : NULL, NULL, hlsl, sizeof(hlsl), &kcount);
        { static int _vn = 0; if (PS3_LOG_FIRST(_vn, 6))
            fprintf(stderr, "[TEX3D] fp=0x%X volume units 0x%X cube 0x%X n=%d%c", fp_addr, vol_mask, cube_mask, n, 10); }
        sep_done = (n > 0 && cube_hi);
    }
    if (n <= 0 && shadow_key && shadow && !(gamma_key && !k_literal)) {
        n = k_literal ? rsx_fp_decompile_shadow_ex(vm_base + off, 65536, fp_ctrl, 0, shadow, hlsl, sizeof(hlsl))
                      : rsx_fp_decompile_buffered_shadow_ex(vm_base + off, 65536, fp_ctrl, 0, shadow, hlsl, sizeof(hlsl), &kcount);
        if (n <= 0) { static int _se=0; if(PS3_LOG_FIRST(_se, 8)) printf("[SHADOW] depth-compare decompile fail (fp=0x%08X), plain fallback\n", fp_addr); }
    }
    if (n <= 0 && !k_literal && gamma_key) {
        n = rsx_fp_decompile_buffered_shadow_color_ex(vm_base + off, 65536, fp_ctrl, 0,
                (shadow_key && shadow) ? shadow : NULL, gamma, hlsl, sizeof(hlsl), &kcount);
        if (n <= 0) { static int _ge=0; if(PS3_LOG_FIRST(_ge, 8)) puts("[TEXGAMMA] degamma decompile fail, plain fallback"); }
        else { static int _gs=0; if(PS3_LOG_FIRST(_gs, 6)) printf("[TEXGAMMA] degamma PSO fp=0x%08X lanes=%x/%x/%x/%x\n", fp_addr, gamma[0], gamma[1], gamma[2], gamma[3]); }
    }
    if (n <= 0 && !k_literal)
        n = rsx_fp_decompile_buffered_ex(vm_base + off, 65536, fp_ctrl, 0, hlsl, sizeof(hlsl), &kcount);
    if (n > 0 && !k_literal) {
        if (kcount > VP_FPCB_CONSTS) { static int _kl = 0; if (PS3_LOG_FIRST(_kl, 8)) fprintf(stderr, "[FPKOVER] fp=0x%08X kcount=%u%c", fp_addr, (unsigned)kcount, 10); n = -1; }   /* more than b1 carries: bake literals instead */
        else {
            hlsl_replace_all(hlsl, sizeof hlsl, "cbuffer PSConstants : register(b1) {\n",
                             "cbuffer PSConstants : register(b1) {\n"
                             "    float4 rsx_texscale[4];\n    float4 rsx_alphatest;\n");
            const u32 kc = kcount ? kcount : 1u;
            const u32 slots = kc <= VP_FPCB_BASE_CONSTS ? VP_FPCB_BASE_CONSTS : VP_FPCB_CONSTS;
            if (kc < slots) {
                char pad[96];
                snprintf(pad, sizeof pad, "    float4 _rsx_kpad[%u];\n    float4 fp_alpha;\n};\n",
                         slots - kc);
                hlsl_replace_all(hlsl, sizeof hlsl, "    float4 fp_alpha;\n};\n", pad);
            }
        }
    }
    /* Too many constants for b1 (kcount > VP_FPCB_CONSTS): the literal retry
     * used to be the plain decompile, which dropped the depth compare and the
     * cube declarations, and left sep_done set from the cube pass so the cube
     * retarget below was skipped too. MotorStorm's Kanaloa Bay water (fp
     * 0x07200641, t13 shadow map, t14/t15 cubes) then read the raw depth map as
     * colour: a dark screen-aligned rectangle on the sea. Keep shadow, cube,
     * volume and gamma in the literal form. FP_LIT_FULL=0 reverts. */
    if (n <= 0) sep_done = 0;
    /* Built with its constants as literals, and those are only right at the draw. */
    if (n <= 0 && s_sl_ea) return NULL;
    { static int lf = -1; if (lf < 0) { const char* e = getenv("FP_LIT_FULL"); lf = (e && e[0] == '0') ? 0 : 1; }
      if (n <= 0 && lf && ((shadow_key && shadow) || cube_hi || vol_mask || gamma_key)) {
          n = rsx_fp_decompile_shadow_color_vol_ex(vm_base + off, 65536, fp_ctrl,
                  cube_hi ? cube_mask : 0, vol_mask, (shadow_key && shadow) ? shadow : NULL,
                  gamma_key ? gamma : NULL, hlsl, sizeof(hlsl));
          sep_done = (n > 0 && cube_hi);
          static int _ll = 0; if (PS3_LOG_FIRST(_ll, 8))
              fprintf(stderr, "[FPLIT] fp=0x%08X literal shadow=%d cube=0x%X vol=0x%X n=%d%c",
                      fp_addr, (shadow_key && shadow) ? 1 : 0, cube_hi ? cube_mask : 0, vol_mask, n, 10); } }
    if (n <= 0) n = rsx_fp_decompile(vm_base + off, 65536, fp_ctrl, hlsl, sizeof(hlsl));
    if (n <= 0) { static int _e=0; if(PS3_LOG_FIRST(_e, 16)) printf("[FP] decompile fail (fp=0x%08X)\n", fp_addr); return NULL; }
    /* Stopgap for the post-intro loading screen (MotorStorm FP 0x02537E81):
     * the game's fade weight in TEXCOORD1.w (VP c59.w = 1 - 0.5t, set by
     * func_00329048) has no clamp and runs to about -4.4 over the ~10 s
     * loading loop, and lerp(col, tc1.rgb, w) with w < 0 overexposes the
     * screen. Clamp w at 0 for this one program. FADE_CLAMP=0 turns it off. */
    if (srgb) { const int sr = rsx_fp_apply_srgb_output(hlsl, sizeof hlsl);
      static int _sl = 0; if (PS3_LOG_FIRST(_sl, 8)) fprintf(stderr, "[SRGBOUT] fp=0x%08X %s%c", fp_addr, sr < 0 ? "FAILED" : "encode", 10); }
    /* Alpha test. D3D12 has no fixed-function alpha test and the decompiled
     * program never read rsx_alphatest, so alpha-tested draws were never
     * clipped: MotorStorm's water spray quads (soft blob, ~0.2 alpha out to
     * the quad edge, cut by the test on hardware) drew as grey squares. The
     * compare is keyed (s_at_next); the reference comes from b1 per draw. */
    if (s_at_next && strstr(hlsl, "rsx_alphatest;")) {
        const int ar = rsx_fp_apply_alpha_test_buffered(hlsl, sizeof hlsl, 0x200u | (s_at_next & 7u));
        if (ar > 0) hlsl_replace_all(hlsl, sizeof hlsl, "_rsx_alpha_ref = fp_alpha.x;", "_rsx_alpha_ref = rsx_alphatest.y;");
        static int _al = 0; if (PS3_LOG_FIRST(_al, 8))
            fprintf(stderr, "[ALPHATEST] fp=0x%08X cmp=%u %s%c", fp_addr, s_at_next & 7u, ar > 0 ? "discard" : "NOT APPLIED", 10);
    }
    { static int fc = -1; if (fc < 0) { const char* e = getenv("FADE_CLAMP"); fc = (e && e[0] == '0') ? 0 : 1; }
      if (fc && fp_addr == 0x02537E81u) {
          static const char from[] = "(input.tc1).xyzw";
          static const char to[]   = "float4((input.tc1).xyz, max((input.tc1).w, 0.0))";
          char* p = strstr(hlsl, from);
          size_t len = strlen(hlsl), grow = sizeof(to) - sizeof(from);
          if (p && len + grow < sizeof(hlsl)) {
              memmove(p + sizeof(to) - 1, p + sizeof(from) - 1, strlen(p + sizeof(from) - 1) + 1);
              memcpy(p, to, sizeof(to) - 1);
              static int _fl = 0; if (PS3_LOG_FIRST(_fl, 1)) fprintf(stderr, "[FADE_CLAMP] fp=0x%08X tc1.w clamped at 0\n", fp_addr);
          } } }
    /* FP_LIST=1: every program the title actually compiles, with its size. A
     * fragment program that hangs the GPU shows up here as an implausible
     * instruction count long before it shows up as a TDR. */
    { static int fl = -1; if (fl < 0) fl = getenv("FP_LIST") ? 1 : 0;
      if (fl) fprintf(stderr, "[FPLIST] fp=0x%08X instrs=%d hlsl=%u bytes%c",
                      fp_addr, n, (unsigned)strlen(hlsl), 10); }
    /* FP_DUMP=<n>: the first n compiled programs (1 = the old default of 4). */
    if (getenv("FP_DUMP")) { static int _d=0, _cap=-1;
      if (_cap < 0) { _cap = atoi(getenv("FP_DUMP")); if (_cap <= 1) _cap = 4; }
      if (PS3_LOG_FIRST(_d, _cap)) {
        FILE* f = fopen("fp_dump.hlsl", _d==1 ? "w" : "a");
        if (f) {
            const u8* uc = vm_base + off;
            fprintf(f, "/* fp_addr=0x%08X vmoff=0x%08X raw:", fp_addr, off);
            for (int _b = 0; _b < 32; _b++) fprintf(f, " %02X", uc[_b]);
            fprintf(f, " */\n%s\n", hlsl); fclose(f);
        } } }

    /* FP_PICK=<hex fp_addr>: write just that program, whatever order it compiles
     * in. fp_dump.hlsl keeps only the first four, same trap as vp2_dump.hlsl. */
    /* A comma list (FP_PICK=2193941,74B441) writes each to fp_pick_<addr>.hlsl. */
    { static const char* fpk = (const char*)1; static u32 wantf[32]; static int nwant = 0, done[32];
      if (fpk == (const char*)1) { fpk = getenv("FP_PICK");
          for (const char* p = fpk; p && *p && nwant < 32;) {
              char* e; const u32 v = (u32)strtoul(p, &e, 16);
              if (e == p) break;
              wantf[nwant++] = v; p = (*e == ',') ? e + 1 : e;
          } }
      /* FP_PICK_ALL=1: write every compiled variant as fp_pick_<addr>_<n>.hlsl. */
      static int pick_all = -1; if (pick_all < 0) { const char* e = getenv("FP_PICK_ALL"); pick_all = e && *e == '1'; }
      for (int i = 0; i < nwant; i++) if ((pick_all ? done[i] < 64 : !done[i]) && fp_addr == wantf[i]) { done[i]++;
          char fn[64];
          if (pick_all) snprintf(fn, sizeof fn, "fp_pick_%08X_%d.hlsl", fp_addr, done[i]);
          else snprintf(fn, sizeof fn, nwant == 1 ? "duck_fp.hlsl" : "fp_pick_%08X.hlsl", fp_addr);
          FILE* f = fopen(fn, "w");
          if (f) { fprintf(f, "/* shadow_key=0x%08X cube_key=0x%08X vol=0x%X */%c", shadow_key, (unsigned)cube_key, (unsigned)vol_mask, 10);
                   fprintf(f, "/* fp_addr=0x%08X, %d instrs, ctrl=0x%08X raw:", fp_addr, n, (unsigned)fp_ctrl);
                   for (int _b = 0; _b < (int)rsx_fp_program_size(vm_base + off, 65536u); _b++) fprintf(f, "%s%02X", (_b % 16) ? "" : "\n  ", vm_base[off + _b]);
                   fprintf(f, " */\n%s", hlsl);
                   fclose(f); }
          fprintf(stderr, "[DUCKFP] wrote %s (fp=0x%08X, %d instrs)%c", fn, fp_addr, n, 10);
      } }
    /* FP_OVR=1: replace a program's HLSL with fp_ovr_<addr>.hlsl when that file
     * exists (hand-edited copy of an FP_PICK dump), to bisect shading terms. */
    { static int ov = -1; if (ov < 0) ov = getenv("FP_OVR") ? 1 : 0;
      /* Mods may ship shaders/fp_ovr_<addr>.hlsl (rsx_mods_shader_path). */
      char fn[MAX_PATH * 2]; fn[0] = 0;
      if (!(rsx_mods_have_shaders && rsx_mods_shader_path &&
            rsx_mods_shader_path(fp_addr, fn, sizeof fn)) && ov)
          snprintf(fn, sizeof fn, "fp_ovr_%08X.hlsl", fp_addr);
      if (fn[0]) {
        FILE* f = fopen(fn, "rb");
        if (f) { size_t got = fread(hlsl, 1, sizeof hlsl - 1, f); hlsl[got] = 0; fclose(f);
                 fprintf(stderr, "[FPOVR] fp=0x%08X <- %s (%u bytes)%c", fp_addr, fn, (unsigned)got, 10); } } }

    /* Debug FP_ONE=<hex fp_addr>: force that program's colour output to
     * all-ones (e.g. wave's colour-detect -> full mask -> island borders
     * everywhere -> the water sim must visibly radiate if it works). */
    { const char* f1 = getenv("FP_ONE");
      if (f1 && (u32)strtoul(f1, NULL, 16) == fp_addr) {
          /* Match the assignment, not one exact spelling of it: the final
           * register is r[N] for some programs and h[N] for others, and the old
           * fixed "= r[0];" anchor silently did nothing for every h[] shader --
           * so this switch appeared to have no effect and was useless for
           * identifying which program draws what. Rewrite the expression with a
           * proper length-changing splice. */
          if (fp_out_splice(hlsl, sizeof hlsl, "(1.0).xxxx"))
              fprintf(stderr, "[FPONE] fp=0x%X outputs 1%c", fp_addr, 10);
      } }
    /* FP_TEX=1: make every program output its unit-0 texture sample verbatim.
     * Separates "the texture is wrong" from "the shading tints it" in one run,
     * without having to identify which program draws which surface first. */
    /* FP_SHOW=<hlsl expr>: replace a program's colour output with an arbitrary
     * expression (e.g. FP_SHOW=h[1]) so an intermediate register can be looked
     * at directly. Restrict with FP_TEX_FP=<hex>. Reading a 69-instruction
     * shader to guess which term carries a bad value is slower and less certain
     * than displaying the terms. */
    /* FP_KILL=<hex fp_addr>: make that program discard every fragment, so what
     * it covers becomes visible. Distinguishes "this surface shades black" from
     * "this surface is correct and something else is missing behind it". */
    /* MotorStorm's vehicle shadow decal (fp 0x022C20C1) draws a box around each
     * vehicle, rebuilds the ground position under each pixel from the depth
     * buffer and projects it into the shadow texture on unit 1. Where the ground
     * lies outside the box footprint that UV leaves [0,1], and clamp-to-edge
     * smeared the edge texels into a faint panel at each box face. Those pixels
     * are not under the shadow, so they are dropped. The depth axis is clipped
     * too: ground above or below the box left long dark strips behind each
     * vehicle. DECAL_CLIP_FP=<hex> picks the program, 0 disables;
     * DECAL_CLIP_Z=0 clips only x and y. */
    { static u32 dc_fp = 1; static int dc_z = 0;
      if (dc_fp == 1) { const char* e = getenv("DECAL_CLIP_FP");
          dc_fp = e ? (u32)strtoul(e, NULL, 16) : 0x022C20C1u;
          e = getenv("DECAL_CLIP_Z"); dc_z = e ? atoi(e) : 1; }
      /* "rsx_tex[1].Sample(rsx_samp[1], ((r[1]).xyzw).xy)" in the 2D form,
       * "rsx_tex1.Sample(rsx_samp[1], (((r[1]).xyzw)).xyz)" with unit 1 a volume. */
      const char* pat = "Sample(rsx_samp[1], ";
      char* hit = (dc_fp && fp_addr == dc_fp) ? strstr(hlsl, pat) : NULL;
      while (hit) { const char* e = hit; while (*e && *e != 10) e++;
          const char* q = strstr(hit, "(r[1]).xyzw");
          if (q && q < e) break;
          hit = strstr(hit + 1, pat); }
      while (hit && *hit && *hit != 10) hit++;
      if (hit && *hit == 10) {
          hit++;
          const char* ins = dc_z
              ? "    if (any(r[1].xyz != saturate(r[1].xyz))) discard;\n"
              : "    if (any(r[1].xy != saturate(r[1].xy))) discard;\n";
          size_t nl = strlen(ins), tail = strlen(hit) + 1;
          if ((size_t)(hit - hlsl) + nl + tail < sizeof(hlsl)) {
              memmove(hit + nl, hit, tail); memcpy(hit, ins, nl);
              { static int _n = 0; if (PS3_LOG_FIRST(_n, 2))
                  fprintf(stderr, "[DECALCLIP] fp=0x%X clipped to the shadow texture%c", fp_addr, 10); }
          }
      } }
    { const char* kf = getenv("FP_KILL");
      /* Comma-separated list, so a surface can be bisected over many programs. */
      int kill = 0;
      for (const char* q = kf; q && *q && !kill; ) {
          char* e; u32 v = (u32)strtoul(q, &e, 16);
          if (e == q) break;
          kill = (v == fp_addr);
          q = (*e == ',') ? e + 1 : e;
      }
      if (kill) {
          char* rp = fp_out_rhs(hlsl);
          while (rp && rp > hlsl && rp[-1] != 10) rp--;
          if (rp) {
              const char* ins = "discard; ";
              size_t nl = strlen(ins), tail = strlen(rp) + 1;
              if ((size_t)(rp - hlsl) + nl + tail < sizeof(hlsl)) {
                  memmove(rp + nl, rp, tail);
                  memcpy(rp, ins, nl);
                  fprintf(stderr, "[FPKILL] fp=0x%X discards%c", fp_addr, 10);
              }
          }
      } }
    /* FP_PRECISE=<hex list>: declare those programs' register files precise,
     * so FXC cannot fuse a*b+c into fma. The Kanaloa water (fp 0x07200641)
     * rebuilds world position from far depth (0xFFFFFF) with a w that is the
     * difference of two ~10.0007 terms; fused, it rounds to exactly 0 right of
     * screen x~370 and the divide turns the far sea into a dark rectangle. */
    { const char* pe = getenv("FP_PRECISE");
      const char* pl = pe ? pe : "07200641"; /* default on; FP_PRECISE=0 disables */
      if (strcmp(pl, "0") != 0 && fp_in_list(pl, fp_addr)) {
          const char* pat = "    float4 r[48]; float4 h[48];";
          const char* rep = "    precise float4 r[48]; precise float4 h[48];";
          char* p = strstr(hlsl, pat);
          size_t pn = strlen(pat), rn = strlen(rep);
          if (p && strlen(hlsl) + (rn - pn) + 1 < sizeof hlsl) {
              memmove(p + rn, p + pn, strlen(p + pn) + 1); memcpy(p, rep, rn);
              fprintf(stderr, "[FPPRECISE] fp=0x%X precise%c", fp_addr, 10);
          }
      } }
    { const char* sh = getenv("FP_SHOW");
      const char* only = getenv("FP_TEX_FP");
      if (sh && (!only || fp_in_list(only, fp_addr))) {
          char rep[256];
          snprintf(rep, sizeof rep, "float4((%s).xyz, 1.0)", sh);
          if (fp_out_splice(hlsl, sizeof hlsl, rep))
              fprintf(stderr, "[FPSHOW] fp=0x%X output replaced with %s%c",
                      fp_addr, sh, 10);
      }
      /* FP_SHOW_AT=<text>: return FP_SHOW early, just before the first line of
       * the body containing <text>, to look at an intermediate value. */
      const char* at = getenv("FP_SHOW_AT");
      char* bm = strstr(hlsl, " main(");
      char* hit = (sh && at && bm && (!only || fp_in_list(only, fp_addr)))
                  ? strstr(bm, at) : NULL;
      if (!hit && sh && at && bm && (!only || fp_in_list(only, fp_addr))) {
          /* cube-unit shaders declare rsx_tex12, not rsx_tex[12]: retry
           * with the brackets dropped, and log a miss either way. */
          char alt[256]; size_t k = 0;
          for (const char* c = at; *c && k + 1 < sizeof alt; c++)
              if (*c != '[' && *c != ']') alt[k++] = *c;
          alt[k] = 0;
          hit = strstr(bm, alt);
          if (!hit) fprintf(stderr, "[FPSHOW] fp=0x%X FP_SHOW_AT '%s' not found%c", fp_addr, at, 10);
      }
      while (hit && hit > hlsl && hit[-1] != 10) hit--;
      if (hit) {
          char ins[512];
          snprintf(ins, sizeof ins, "{ PSOutput _pq = (PSOutput)0; _pq.t0 = float4((%s).xyz, 1.0); return _pq; }%c", sh, 10);
          size_t nl = strlen(ins), tail = strlen(hit) + 1;
          if ((size_t)(hit - hlsl) + nl + tail < sizeof(hlsl)) {
              memmove(hit + nl, hit, tail); memcpy(hit, ins, nl);
              fprintf(stderr, "[FPSHOW] fp=0x%X early return before '%s'%c", fp_addr, at, 10);
          } else fprintf(stderr, "[FPSHOW] fp=0x%X early return: no room%c", fp_addr, 10);
      } }
    /* Retarget the samplers the guest bound as CUBE textures. The decompiler
     * always emits 2D samplers; a cube is sampled with a 3-component direction
     * and no texel-scale, and the emitted coordinate always ends in the fixed
     * tail ".xy * rsx_texscale[N].xy", so both edits are exact replacements. */
    if (cube_mask && !sep_done) {
        for (int _u = 0; _u < 4; _u++) {
            if (!(cube_mask & (1u << _u))) continue;
            char f1[64], r1[64], f2[64], r2[64];
            snprintf(f1, sizeof f1, "Texture2D    rsx_tex%d", _u);
            snprintf(r1, sizeof r1, "TextureCube  rsx_tex%d", _u);
            hlsl_replace_all(hlsl, sizeof hlsl, f1, r1);
            snprintf(f1, sizeof f1, "Texture2D rsx_tex%d", _u);
            snprintf(r1, sizeof r1, "TextureCube rsx_tex%d", _u);
            hlsl_replace_all(hlsl, sizeof hlsl, f1, r1);
            snprintf(f2, sizeof f2, ".xy * rsx_texscale[%d].xy", _u);
            snprintf(r2, sizeof r2, ".xyz");
            hlsl_replace_all(hlsl, sizeof hlsl, f2, r2);
        }
        { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
            fprintf(stderr, "[CUBE] fp=0x%X compiled with cube units mask 0x%X%c",
                    fp_addr, cube_mask, 10); }
    }
    { const int _tp = hlsl_apply_texscale(hlsl, sizeof hlsl, cube_mask | vol_mask);
      static int _n = 0; if (_tp && PS3_LOG_FIRST(_n, 4))
          fprintf(stderr, "[TEXSCALE] fp=0x%X %d sample(s) scaled%c", fp_addr, _tp, 10); }
    /* FP_NOKIL=1: strip every discard (KIL and the alpha-test emulation), to
     * tell "the fragment program throws these pixels away" from "the vertex
     * stage never produced them". Diagnostic. */
    if (getenv("FP_NOKIL")) hlsl_replace_all(hlsl, sizeof hlsl, "discard;", ";");
    /* FP_NANVIS=1: paint any output that the NaN guard would zero as solid
     * magenta, in every program, to find which draw produces NaN. Diagnostic. */
    if (getenv("FP_NANVIS")) {
        hlsl_replace_all(hlsl, sizeof hlsl, "(_o == _o) ? _o : (float4)0",
                         "all(_o == _o) ? _o : float4(1,0,1,1)");
        for (int n_ = 0; n_ < 4; n_++) {
            char f_[64], t_[64];
            snprintf(f_, sizeof f_, "(_o%d == _o%d) ? _o%d : (float4)0", n_, n_, n_);
            snprintf(t_, sizeof t_, "all(_o%d == _o%d) ? _o%d : float4(1,0,1,1)", n_, n_, n_);
            hlsl_replace_all(hlsl, sizeof hlsl, f_, t_);
        }
    }
    /* FP_ALPHAVIS=1: show each program's colour-0 output alpha as grey
     * (opaque), to see whether a particle's alpha shape survives the
     * program. Limited by FP_IDCOLOR_FP like FP_IDCOLOR. Diagnostic. */
    { char ak_[16]; snprintf(ak_, sizeof ak_, "%08X", fp_addr);
      if (getenv("FP_ALPHAVIS") && (!getenv("FP_IDCOLOR_FP") ||
                                    strstr(getenv("FP_IDCOLOR_FP"), ak_))) {
          /* FP_ALPHAVIS=2: show the tc1 interpolant instead (frac of xy). */
          /* =3: raw t0 alpha at tc1; =4: col0 alpha; =5: col0 rgb. */
          const int m_ = atoi(getenv("FP_ALPHAVIS"));
          const char* vis_ = m_ == 2
              ? "_out.t0 = float4(frac(input.tc1.xy), saturate(input.tc1.w), 1.0); "
              : m_ == 3 ? "_out.t0 = float4(rsx_tex[0].Sample(rsx_samp[0], input.tc1.xy).aaa, 1.0); "
              : m_ == 4 ? "_out.t0 = float4(saturate(input.col0).aaa, 1.0); "
              : m_ == 5 ? "_out.t0 = float4(saturate(input.col0).rgb, 1.0); "
              : "_out.t0 = float4(_out.t0.www, 1.0); ";
          char r1_[256], r2_[256];
          snprintf(r1_, sizeof r1_, "%sPSOutput _rsx_color_out = _out;", vis_);
          snprintf(r2_, sizeof r2_, "    %sreturn _out;", vis_);
          hlsl_replace_all(hlsl, sizeof hlsl, "PSOutput _rsx_color_out = _out;", r1_);
          hlsl_replace_all(hlsl, sizeof hlsl, "    return _out;", r2_);
          fprintf(stderr, "[FPAVIS] fp=0x%X%c", fp_addr, 10); } }
    /* FP_IDCOLOR=1: give every fragment program a distinct flat colour derived
     * from its address. One frame then shows which program paints which surface,
     * instead of one run per candidate to test them by elimination. */
    /* FP_IDCOLOR_FP=<hex>[,<hex>...] limits it to those programs. */
    char idk_[16]; snprintf(idk_, sizeof idk_, "%08X", fp_addr);
    /* FP_IDCOLOR_NEED=<text>: only programs whose HLSL contains it (e.g.
     * "input.tc6" picks scene shaders and skips full-screen post passes, which
     * would otherwise flood the frame with one colour). */
    if (getenv("FP_IDCOLOR") && (!getenv("FP_IDCOLOR_FP") ||
                                 strstr(getenv("FP_IDCOLOR_FP"), idk_)) &&
        (!getenv("FP_IDCOLOR_NEED") || strstr(hlsl, getenv("FP_IDCOLOR_NEED")))) {
        /* Mix properly: every fp address in a title tends to share low bits
         * (they all end 0x01/0x81 here), so a single multiply left one channel
         * constant across all programs. Force the top bit on in each channel so
         * no program lands near black ("never painted"). */
        u32 hsh = fp_addr * 2654435761u;
        hsh ^= hsh >> 13; hsh *= 0x5BD1E995u; hsh ^= hsh >> 15;
        float cr = (float)(((hsh >> 16) & 0x7F) | 0x80) / 255.0f;
        float cg = (float)(((hsh >>  8) & 0x7F) | 0x80) / 255.0f;
        float cb = (float)(((hsh      ) & 0x7F) | 0x80) / 255.0f;
        /* FP_IDCOLOR=3: pure primaries from 3 bits of the hash, starting at bit
         * FP_IDSHIFT. Post-processing shifts pastel ID colours beyond recognition,
         * but black/white/R/G/B/C/M/Y survive it, so runs at shifts 0,3,6,9 read
         * a surface's program hash 3 bits at a time. */
        if (atoi(getenv("FP_IDCOLOR")) == 3) {
            const char* sh_ = getenv("FP_IDSHIFT");
            u32 bk = (hsh >> (sh_ ? atoi(sh_) : 0)) & 7;
            cr = (bk & 1) ? 1.0f : 0.0f; cg = (bk & 2) ? 1.0f : 0.0f; cb = (bk & 4) ? 1.0f : 0.0f;
        }
        /* FP_IDCOLOR=2: tint the program's own output with its colour instead
         * of replacing it, so a surface's shading defect and the program that
         * draws it are visible in the same frame. */
        static char rep[8192];
        snprintf(rep, sizeof rep, "float4(%.3f,%.3f,%.3f,1.0)", cr, cg, cb);
        if (atoi(getenv("FP_IDCOLOR")) == 2) {
            char* rp_ = fp_out_rhs(hlsl);
            char* se_ = rp_ ? strchr(rp_, ';') : NULL;
            if (se_ && (size_t)(se_ - rp_) < sizeof rep - 96)
                snprintf(rep, sizeof rep, "((%.*s) * float4(%.3f,%.3f,%.3f,1.0))", (int)(se_ - rp_), rp_,
                         0.2f + 0.8f * (cr * 255.0f - 128.0f) / 127.0f,
                         0.2f + 0.8f * (cg * 255.0f - 128.0f) / 127.0f,
                         0.2f + 0.8f * (cb * 255.0f - 128.0f) / 127.0f);
        }
        if (fp_out_splice(hlsl, sizeof hlsl, rep))
            fprintf(stderr, "[FPID] fp=0x%X -> rgb(%.0f,%.0f,%.0f)%c",
                    fp_addr, cr*255, cg*255, cb*255, 10);
        else
            fprintf(stderr, "[FPID] fp=0x%X NO ANCHOR (colour not applied)%c", fp_addr, 10);
    }
    /* FP_OPID=1: output the draw's op index (manifest opNNN) as a colour:
     * R/G/B = nibbles 0/1/2 of the id, each *16+8. Shares the FP_IDCOLOR_FP /
     * FP_IDCOLOR_NEED filters. Decode: id = R>>4 | (G>>4)<<4 | (B>>4)<<8. */
    if (getenv("FP_OPID") && (!getenv("FP_IDCOLOR_FP") ||
                              strstr(getenv("FP_IDCOLOR_FP"), idk_)) &&
        (!getenv("FP_IDCOLOR_NEED") || strstr(hlsl, getenv("FP_IDCOLOR_NEED")))) {
        const char* f_ = strstr(hlsl, "rsx_alphatest;") ? "rsx_alphatest.w" : "_rsx_atpad.w";
        char rep[512];
        snprintf(rep, sizeof rep, "float4((fmod(%s,16.0)*16.0+8.0)/255.0,"
                 "(fmod(floor(%s/16.0),16.0)*16.0+8.0)/255.0,"
                 "(fmod(floor(%s/256.0),16.0)*16.0+8.0)/255.0,1.0)", f_, f_, f_);
        if (!fp_out_splice(hlsl, sizeof hlsl, rep))
            fprintf(stderr, "[FPOPID] fp=0x%X NO ANCHOR%c", fp_addr, 10);
    }
    /* FP_TEX=<unit>: output that unit's sample verbatim. FP_TEX_FP=<hex> limits
     * it to one program, so one surface can be inspected without repainting the
     * whole scene. FP_TEX_UV=1 samples with the same texcoord the program uses
     * for that unit rather than tc0. */
    if (getenv("FP_TEX") && (!getenv("FP_TEX_FP") ||
        (u32)strtoul(getenv("FP_TEX_FP"), NULL, 16) == fp_addr)) {
        int _un = atoi(getenv("FP_TEX"));
        if (_un < 0 || _un > 3) _un = 0;
        char* rp = strstr(hlsl, "_po.c0 = ");
        if (rp) {
            char* semi = strchr(rp, ';');
            if (semi) {
                char rep[160];
                /* FP_TEX_UV=1: sample at a fixed centre UV instead of the
                 * interpolated texcoord. If the texture is populated but the
                 * texcoords never arrive, the normal path samples texel (0,0)
                 * -- usually black -- and looks exactly like an empty texture.
                 * This tells the two apart. */
                if (getenv("FP_TEX_UV"))
                    snprintf(rep, sizeof rep,
                             "_po.c0 = rsx_tex%d.Sample(rsx_samp%d, float2(0.5, 0.5))",
                             _un, _un);
                else
                snprintf(rep, sizeof rep,
                         "_po.c0 = rsx_tex%d.Sample(rsx_samp%d, input.tc0.xy * rsx_texscale[%d].xy)",
                         _un, _un, _un);
                size_t newlen = strlen(rep), tail = strlen(semi) + 1;
                fprintf(stderr, "[FP_TEX] program 0x%X rewritten to sample unit %d%c",
                        fp_addr, _un, 10);
                if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                    memmove(rp + newlen, semi, tail);
                    memcpy(rp, rep, newlen);
                }
            }
        }
    }
    /* FP_FORCE=1: replace the translated body with solid magenta -- isolates
     * geometry/transform problems from texture/blend problems. */
    if (getenv("FP_FORCE")) {
        char* rp = strstr(hlsl, "return r[0];");
        if (rp) memcpy(rp, "return float4(1,0,1,1)", 23);
    }
    u32 sample_units = 0;
    { char tk[24];
      for (u32 _u = 0; _u < 16; _u++) {
          snprintf(tk, sizeof tk, "rsx_tex[%u]", _u);
          if (strstr(hlsl, tk)) sample_units |= 1u << _u;
      }
      if (!s_sl_ea) fpuse_set(fp_addr, uhash, sample_units); }
    /* GPU_BURN adds a never-taken discard, which turns off early depth and
     * stencil tests, so hidden pixels still pay the burn. When that discard
     * is the only one and the program writes no depth, force early tests
     * back on, as a real GPU would run the original program. */
    { const char* d1 = strstr(hlsl, "discard");
      if (d1 && strstr(hlsl, "_gb > 1e30") && !strstr(d1 + 7, "discard") && !strstr(hlsl, "SV_Depth")) {
          char* m = strstr(hlsl, "float4 main(PSInput");
          if (!m) m = strstr(hlsl, "PSOutput main(PSInput");
          const size_t len = strlen(hlsl), add = 20;
          if (m && len + add + 1 <= sizeof hlsl) {
              memmove(m + add, m, len - (size_t)(m - hlsl) + 1);
              memcpy(m, "[earlydepthstencil]\n", add);
          }
      } }
    ID3DBlob* pb = NULL; ID3DBlob* e = NULL;
    const uint64_t pso_bytecode_start = pso_miss_start ? ps3_ft_now() : 0;
    const double _pm1 = perf_now();
    PsoAsyncJob* _aj = s_fpx_on ? paj_alloc(s_sl_ea != 0) : NULL;   /* PSO_ASYNC: compile on a worker */
    HRESULT hr = S_OK;
    if (!_aj) {
    hr = cached_compile(hlsl, "guest_fp", "ps_5_0", &pb, &e);
    if (FAILED(hr) || !pb) {
        static int _e2=0; if (PS3_LOG_FIRST(_e2, 16))
            printf("[FP] PS compile FAIL (fp=0x%08X): %s\n", fp_addr,
                   e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?");
        if (e) e->lpVtbl->Release(e);
        return NULL;
    }
    if (e) e->lpVtbl->Release(e);
    }

    D3D12_INPUT_ELEMENT_DESC il[16];
    const u32 lmask = (vtx_pack_off() || vs_idx < 0) ? 0xFFFFu : s_d3d.vp_vs[vs_idx].in_mask;
    for (int _i = 0; _i < 16; _i++) {
        il[_i].SemanticName = "ATTR"; il[_i].SemanticIndex = _i;
        il[_i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; il[_i].InputSlot = 0;
        il[_i].AlignedByteOffset = (lmask & (1u << _i)) ? (UINT)(vp_popc16(lmask & ((1u << _i) - 1)) * 16) : 0;
        il[_i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_i].InstanceDataStepRate = 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vsb->lpVtbl->GetBufferPointer(vsb);
    pd.VS.BytecodeLength  = vsb->lpVtbl->GetBufferSize(vsb);
    if (pb) {
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
    pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
    }
    pd.InputLayout.pInputElementDescs = il; pd.InputLayout.NumElements = 16;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    /* Depth clipping like RSX/GL. A zeroed desc leaves it FALSE, which clamps
     * out-of-range z instead of clipping. DEPTH_CLIP=0 restores the old state. */
    { static int _dc = -1;
      if (_dc < 0) { const char *e = getenv("DEPTH_CLIP"); _dc = (e && e[0] == '0') ? 0 : 1; }
      pd.RasterizerState.DepthClipEnable = _dc ? TRUE : FALSE;
      /* No depth test and no depth write: z clipping only loses pixels.
       * MotorStorm's water reflection pass (zs=0) draws its sky dome past
       * the far plane; clipped, the RT's top band kept stale guest memory
       * that the water then sampled as a pale rectangle.
       * DEPTH_CLIP_NOZ=0 restores clipping for these draws. */
      { static int _dn = -1;
        if (_dn < 0) { const char *e = getenv("DEPTH_CLIP_NOZ"); _dn = (e && e[0] == '0') ? 0 : 1; }
        if (_dn && !(zs & 3u)) pd.RasterizerState.DepthClipEnable = FALSE; }
      if (zs & (1ull << 49)) pd.RasterizerState.DepthClipEnable = FALSE; }
    /* Guest face culling. CULL_OFF=1 forces double-sided, the old
     * unconditional behaviour -- geometry that vanishes under culling is a
     * winding/front-face problem, not a missing draw. */
    { static int _co = -1; if (_co < 0) _co = getenv("CULL_OFF") ? 1 : 0;
      pd.RasterizerState.CullMode = (!_co && (cull & 1u))
          ? ((cull & 2u) ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK)
          : D3D12_CULL_MODE_NONE;
      /* CULL_FLIP=1: invert the front-face convention. Our VP path may hand
       * D3D the opposite winding from the guest's, in which case honouring
       * CULL_FACE culls exactly the faces it should keep. */
      static int _cfl = -1; if (_cfl < 0) _cfl = getenv("CULL_FLIP") ? 1 : 0;
      pd.RasterizerState.FrontCounterClockwise =
          (((cull & 4u) ? 1 : 0) ^ _cfl) ? TRUE : FALSE; }
    /* Guest polygon offset (rsx_poly_offset_key). Same form as D3D's bias:
     * slope factor times the max depth slope plus units of the smallest step. */
    { const u32 po = (cull >> 8) & 0x3Fu;
      if (po && (int)po <= s_poly_off_n) {
          pd.RasterizerState.SlopeScaledDepthBias = s_poly_off[po - 1].scale;
          pd.RasterizerState.DepthBias = (INT)s_poly_off[po - 1].bias;
      } }
    /* Blend per the guest's packed key (see rsx_blend_key): dbgfont text needs
     * straight alpha; demosaic's effect passes blend OFF; DeferredShading's
     * light accumulation is additive ONE,ONE. */
    pd.BlendState.RenderTarget[0].BlendEnable    = (blend & 1) ? TRUE : FALSE;
    pd.BlendState.RenderTarget[0].SrcBlend       = (blend & 1) ? (D3D12_BLEND)((blend >> 1)  & 0x1F) : D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlend      = (blend & 1) ? (D3D12_BLEND)((blend >> 6)  & 0x1F) : D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOp        = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 21) & 0x7) : D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha  = (blend & 1) ? (D3D12_BLEND)((blend >> 11) & 0x1F) : D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = (blend & 1) ? (D3D12_BLEND)((blend >> 16) & 0x1F) : D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha   = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 24) & 0x7) : D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = (UINT)nrt;
    for (int _r = 0; _r < nrt; _r++) {
        pd.RTVFormats[_r] = rtfmt;
        /* Zero-init leaves RenderTargetWriteMask 0 on secondary targets --
         * every MRT-B write would be masked off. Mirror RT0's blend state. */
        pd.BlendState.RenderTarget[_r] = pd.BlendState.RenderTarget[0];
    }
    /* Guest colour write mask (RGBA nibble, already D3D-ordered). cmask is 0xF
     * by default (unset colour_mask register decodes to all-on); a literal 0
     * therefore means the guest EXPLICITLY masked every channel -- a depth-only
     * pass (e.g. DeferredShading's shadow-map generation). Honour it: forcing 0
     * back to 0xF splatters the depth pass's fragment colour onto the target. */
    /* CMASK_FORCE=1: ignore the guest colour mask (write RGBA on every draw).
     * A mis-decoded mask makes geometry rasterize correctly and write nothing,
     * which is indistinguishable from "the draw never happened". */
    { static int _cf = -1; if (_cf < 0) _cf = getenv("CMASK_FORCE") ? 1 : 0;
      if (_cf) cmask = 0xF; }
    /* The vehicle shadow decal (fp 0x022C20C1) has black RGB and blends its
     * alpha with ONE_MINUS_DST_ALPHA/ONE, so it raised the target's alpha over
     * its whole box. A later pass reads that alpha and lightened the ground:
     * a pale panel around every vehicle on the sand. Its RGB (the shadow)
     * still blends; only the alpha write is masked. DECAL_KEEP_A=1 writes it. */
    { static int ka = -1; if (ka < 0) { const char* e = getenv("DECAL_KEEP_A"); ka = e ? atoi(e) : 0; }
      if (!ka && fp_addr == 0x022C20C1u) cmask &= ~8u; }
    for (int _r = 0; _r < nrt; _r++)
        pd.BlendState.RenderTarget[_r].RenderTargetWriteMask = (UINT8)(cmask & 0xF);
    if (cmask >> 31) {
        pd.BlendState.IndependentBlendEnable = TRUE;
        for (int _r = 1; _r < nrt; _r++) {
            pd.BlendState.RenderTarget[_r].RenderTargetWriteMask = (UINT8)((cmask >> (_r * 4)) & 0xF);
            if (!((cmask >> (15 + _r)) & 1u)) {
                D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[_r];
                b->BlendEnable = FALSE;
                b->SrcBlend = b->SrcBlendAlpha = D3D12_BLEND_ONE;
                b->DestBlend = b->DestBlendAlpha = D3D12_BLEND_ZERO;
                b->BlendOp = b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
            }
        }
    }
    pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* Guest depth/stencil state (rsx_zs_key). This was a fixed LESS_EQUAL
     * depth test with writes and no stencil, whatever the title set: God of
     * War HD's stencil shadow volumes then marked nothing and its shadow pass,
     * a full-screen reverse-subtract quad meant only for the marked pixels,
     * darkened the whole frame. */
    {
        D3D12_DEPTH_STENCIL_DESC* ds = &pd.DepthStencilState;
        ds->DepthEnable    = (zs & 1u) ? TRUE : FALSE;
        ds->DepthWriteMask = (zs & 2u) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        ds->DepthFunc      = (D3D12_COMPARISON_FUNC)(((zs >> 2) & 7u) + 1u);
        ds->StencilEnable  = (zs & (1u << 5)) ? TRUE : FALSE;
        ds->StencilReadMask  = (UINT8)(zs >> 32);
        ds->StencilWriteMask = (UINT8)(zs >> 40);
        ds->FrontFace.StencilFunc        = (D3D12_COMPARISON_FUNC)(((zs >> 6) & 7u) + 1u);
        ds->FrontFace.StencilFailOp      = (D3D12_STENCIL_OP)(((zs >> 9) & 7u) + 1u);
        ds->FrontFace.StencilDepthFailOp = (D3D12_STENCIL_OP)(((zs >> 12) & 7u) + 1u);
        ds->FrontFace.StencilPassOp      = (D3D12_STENCIL_OP)(((zs >> 15) & 7u) + 1u);
        ds->BackFace.StencilFunc         = (D3D12_COMPARISON_FUNC)(((zs >> 18) & 7u) + 1u);
        ds->BackFace.StencilFailOp       = (D3D12_STENCIL_OP)(((zs >> 21) & 7u) + 1u);
        ds->BackFace.StencilDepthFailOp  = (D3D12_STENCIL_OP)(((zs >> 24) & 7u) + 1u);
        ds->BackFace.StencilPassOp       = (D3D12_STENCIL_OP)(((zs >> 27) & 7u) + 1u);
    }
    /* DEPTH_OFF=1: drop the depth test for guest-FP draws, so submission order
     * alone decides what is on top. Paired with DRAW_LAST_TEX this puts one
     * object in front of everything and answers "is it merely occluded?" --
     * which reordering alone cannot, because a relocated draw still fails the
     * depth test against whatever is already in the buffer. Diagnostic. */
    { static int doff = -1;
      if (doff < 0) { const char* e = getenv("DEPTH_OFF"); doff = e ? atoi(e) : 0; }
      if (doff) { pd.DepthStencilState.DepthEnable = FALSE;
                  pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; } }
    /* ZOFF_FP=hex,hex,...: the same, for the listed FPs only. Diagnostic. */
    { static char zl[256]; static int zi = 0;
      if (!zi) { const char* e = getenv("ZOFF_FP"); zi = 1; if (e) { strncpy(zl, e, 255); } }
      if (zl[0]) { const char* p = zl; while (*p) { char* q; unsigned long v = strtoul(p, &q, 16);
          if (q == p) break; if ((u32)v == fp_addr) { pd.DepthStencilState.DepthEnable = FALSE;
              pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; }
          p = (*q == ',') ? q + 1 : q; } } }
    /* MRT1OFF_FP=hex,hex,...: mask off targets B..D for the listed FPs. Diagnostic. */
    { static char ml[256]; static int mi = 0;
      if (!mi) { const char* e = getenv("MRT1OFF_FP"); mi = 1; if (e) { strncpy(ml, e, 255); } }
      if (ml[0]) { const char* p = ml; while (*p) { char* q; unsigned long v = strtoul(p, &q, 16);
          if (q == p) break; if ((u32)v == fp_addr) { pd.BlendState.IndependentBlendEnable = TRUE;
              for (int _r = 1; _r < nrt; _r++) pd.BlendState.RenderTarget[_r].RenderTargetWriteMask = 0; }
          p = (*q == ',') ? q + 1 : q; } } }
    /* PSOLOG_FP=hex: print the pipeline state built for that FP. Diagnostic. */
    { const char* e = getenv("PSOLOG_FP");
      if (e && (u32)strtoul(e, NULL, 16) == fp_addr)
          fprintf(stderr, "[PSOLOG] fp=0x%08X vs=%d nrt=%d rtfmt=%d blend=0x%08X cmask=0x%X cull=0x%X zs=0x%016llX bs=%d/%d/%d mask=%X%c",
                  fp_addr, vs_idx, nrt, (int)rtfmt, blend, cmask, cull, (unsigned long long)zs,
                  (int)pd.BlendState.RenderTarget[0].BlendEnable, (int)pd.BlendState.RenderTarget[0].SrcBlend,
                  (int)pd.BlendState.RenderTarget[0].DestBlend, (unsigned)pd.BlendState.RenderTarget[0].RenderTargetWriteMask, 10); }
    pd.SampleDesc.Count = 1;

    ID3D12PipelineState* pso = NULL;
    const uint64_t pso_create_start = pso_miss_start ? ps3_ft_now() : 0;
    const double _pm2 = perf_now();
    PsoDeferJob* _dj = NULL;
    if (_aj) {
        PsoDeferJob* j = &_aj->j;
        memset(j, 0, sizeof *j);
        j->pd = pd; memcpy(j->il, il, sizeof il); j->pd.InputLayout.pInputElementDescs = j->il;
        j->vsb = vsb; vsb->lpVtbl->AddRef(vsb);
        j->depth_bounds = (int)((zs >> 48) & 1u); j->fp_addr = fp_addr; j->uhash = uhash; j->vs_idx = vs_idx;
        j->slot = -1;
        _aj->kind = 0;
        _aj->hlsl = _strdup(hlsl);
        if (!_aj->hlsl) { vsb->lpVtbl->Release(vsb); paj_free(_aj); return NULL; }
        paj_submit(_aj);
        hr = S_OK;
    } else
    if (s_pso_defer && s_fpx_on && s_pdj_n < PDJ_MAX) {
        _dj = &s_pdj[s_pdj_n++];
        memset(_dj, 0, sizeof *_dj);
        _dj->pd = pd; memcpy(_dj->il, il, sizeof il); _dj->pd.InputLayout.pInputElementDescs = _dj->il;
        _dj->pb = pb; pb->lpVtbl->AddRef(pb); _dj->vsb = vsb; vsb->lpVtbl->AddRef(vsb);
        _dj->depth_bounds = (int)((zs >> 48) & 1u); _dj->fp_addr = fp_addr; _dj->uhash = uhash; _dj->vs_idx = vs_idx;
        _dj->slot = -1;
        hr = S_OK;
    } else
    hr = create_guest_pso(&pd, (int)((zs >> 48) & 1u), &pso);
    { const double _pm3 = perf_now(); s_pm_hlsl += _pm1 - _pm0; s_pm_bc += _pm2 - _pm1; s_pm_pipe += _pm3 - _pm2; }
    if (pso_miss_start) {
        const uint64_t pso_end = ps3_ft_now();
        if (pso_end - pso_miss_start >= 5000000)
            fprintf(stderr, "[PSOSTALL] fp=0x%08X frame=%llu total=%.2fms hlsl=%.2fms bytecode_state=%.2fms pipeline=%.2fms hr=0x%08lX\n",
                    fp_addr, (unsigned long long)s_d3d.frame_count, (pso_end - pso_miss_start) / 1e6,
                    (pso_bytecode_start - pso_miss_start) / 1e6,
                    (pso_create_start - pso_bytecode_start) / 1e6,
                    (pso_end - pso_create_start) / 1e6, (unsigned long)hr);
    }
    if (pb) pb->lpVtbl->Release(pb);
    if (FAILED(hr)) {
        static int _e3=0;
        if (PS3_LOG_FIRST(_e3, 16)) {
            printf("[FP] PSO FAIL (fp=0x%08X, 0x%08lX) nrt=%d rtfmt=%d blend=0x%08X cmask=0x%X cull=0x%X zs=0x%016llX cube=0x%X vs=%d\n",
                   fp_addr, hr, nrt, (int)rtfmt, blend, cmask, cull, (unsigned long long)zs, cube_mask, vs_idx);
            /* The debug layer (D3D12_DBG=1) says which field E_INVALIDARG is about. */
            ID3D12InfoQueue* iq = NULL;
            if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                    s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
                UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
                for (UINT64 mi = 0; mi < n; mi++) {
                    SIZE_T len = 0;
                    iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                    D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                    if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len)))
                        printf("[FP][DBG] %s\n", m->pDescription);
                    free(m);
                }
                if (n) iq->lpVtbl->ClearStoredMessages(iq);
                iq->lpVtbl->Release(iq);
            }
        }
        return NULL;
    }
    if (!_dj && !_aj) { static int _ok=0; if (PS3_LOG_FIRST(_ok, 32)) printf("[FP] guest FP pipeline ready (fp=0x%08X)\n", fp_addr); }
    if (!_dj && !_aj) rdoc_name((ID3D12Object*)pso, "pso fp 0x%08X ucode %08X vs %d", fp_addr, uhash, vs_idx);

    /* insert (evict oldest when full) */
    { static u64 _nc = 0, _fr = 0, _nf = 0;   /* PSO creations per presented frame */
      if (s_d3d.frame_count != _fr) { if (_nf >= 8 && _nc < 4000) { printf("[FP] f%llu built %llu PSOs (cache %d)\n", (unsigned long long)_fr, (unsigned long long)_nf, s_d3d.vp_fp_n); _nc++; } _fr = s_d3d.frame_count; _nf = 0; }
      _nf++; }
    if (s_fpx_on) {
        if (s_d3d.vp_fp_n >= s_fpx_cap) {          /* evict the oldest slot */
            const int o = s_fpx_head;
            int* pp = &s_fpx_bucket[s_fpx_h[o] >> (32 - VP_FP_HBITS)];
            while (*pp >= 0 && *pp != o) pp = &s_fpx_next[*pp];
            if (*pp == o) *pp = s_fpx_next[o];
            { static u32 ev = 0; if ((++ev % 1000) == 1) fprintf(stderr, "[PSOEVICT] %u evictions (cap %d)%c", ev, s_fpx_cap, 10); }
            if (s_d3d.vp_fp[o].pso) defer_release_obj(s_d3d.vp_fp[o].pso);
            s_d3d.vp_fp[o].pso = NULL;
            for (int _k = 0; _k < s_pdj_n; _k++) if (s_pdj[_k].slot == o) s_pdj[_k].cancelled = 1;
            s_fpx_pend[o] = 0;
            if (s_paj_live) for (int _k = 0; _k < PAJ_MAX; _k++)
                if (s_paj[_k].state && s_paj[_k].kind == 0 && s_paj[_k].j.slot == o) s_paj[_k].j.cancelled = 1;
            s_fpx_head = (s_fpx_head + 1) % s_fpx_cap;
            s_d3d.vp_fp_n--;
        }
        const int sl = (s_fpx_head + s_d3d.vp_fp_n) % s_fpx_cap;
        s_d3d.vp_fp[sl] = fkey;
        s_d3d.vp_fp[sl].fp_addr = fp_addr;
        s_d3d.vp_fp[sl].sample_units = sample_units;
        s_d3d.vp_fp[sl].pso = pso;
        s_fpx_h[sl] = fkh;
        int* b = &s_fpx_bucket[fkh >> (32 - VP_FP_HBITS)];
        s_fpx_next[sl] = *b; *b = sl;
        s_d3d.vp_fp_n++;
        if (_dj) _dj->slot = sl;
        s_fpx_pend[sl] = _aj != NULL;
        if (_aj) _aj->j.slot = sl;
        s_fp_pending = _aj != NULL;
        return pso;
    }
    if (s_d3d.vp_fp_n >= VP_FP_CACHE) {
        if (s_d3d.vp_fp[0].pso) defer_release_obj(s_d3d.vp_fp[0].pso);
        memmove(&s_d3d.vp_fp[0], &s_d3d.vp_fp[1], sizeof(VPFPEntry) * (VP_FP_CACHE - 1));
        s_d3d.vp_fp_n = VP_FP_CACHE - 1;
    }
    s_d3d.vp_fp[s_d3d.vp_fp_n].fp_addr = fp_addr;
    s_d3d.vp_fp[s_d3d.vp_fp_n].vs_idx  = vs_idx;
    s_d3d.vp_fp[s_d3d.vp_fp_n].vs_hash = vs_hash;
    s_d3d.vp_fp[s_d3d.vp_fp_n].gen     = s_d3d.vp_gen;
    s_d3d.vp_fp[s_d3d.vp_fp_n].blend   = blend;
    s_d3d.vp_fp[s_d3d.vp_fp_n].nrt     = nrt;
    s_d3d.vp_fp[s_d3d.vp_fp_n].rtfmt   = (u32)rtfmt;
    s_d3d.vp_fp[s_d3d.vp_fp_n].ctrl    = ctrl;
    s_d3d.vp_fp[s_d3d.vp_fp_n].ucode_hash = uhash;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cmask   = cmask;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cull    = cull;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cube_mask = cube_key;
    s_d3d.vp_fp[s_d3d.vp_fp_n].zs      = zs;
    s_d3d.vp_fp[s_d3d.vp_fp_n].shadow_key = shadow_key;
    s_d3d.vp_fp[s_d3d.vp_fp_n].gamma_key = gamma_key;
    s_d3d.vp_fp[s_d3d.vp_fp_n].srgb_out = srgbk;
    s_d3d.vp_fp[s_d3d.vp_fp_n].sample_units = sample_units;
    s_d3d.vp_fp[s_d3d.vp_fp_n].pso     = pso;
    s_d3d.vp_fp_n++;
    return pso;
}

#include "rsx_shader_warm.h"

/* Upload the guest texture for a VP draw into a per-frame texture slot
 * (re-uploaded every frame: gcm/cube's plasma animates in guest memory).
 * Returns the slot index or -1. Must run while the command list is open,
 * before the draw passes. */
/* NV4097 TEXTURE_CONTROL1 component remap -> D3D12 Shader4ComponentMapping.
 * The crossbar decode itself is RSX semantics and lives in
 * rsx_texture_layout.c; all that is left here is packing the four selectors
 * into D3D12's word. Its force-zero/force-one encodings are 4 and 5, which is
 * what RSX_REMAP_ZERO/ONE already are, so the selectors pass straight through.
 *
 * out[] arrives in the crossbar's field order A,R,G,B; D3D12 wants
 * destR | destG<<3 | destB<<6 | destA<<9 | valid<<12. */
static u32 rsx_remap_to_d3d(u32 c1, u32 basef)
{
    u8 out[4];
    rsx_texture_component_remap(c1, basef, out);
    /* TEX_REMAP_ID=<n>: override the derived crossbar with a fixed mapping, to
     * test channel order directly. The resource holds the guest's A8R8G8B8
     * bytes straight through, so its components are (R=A, G=R, B=G, A=B) and
     * the shader needs destR=1, destG=2, destB=3, destA=0 to see real RGBA.
     *   1 = identity   2 = rotate (the ARGB fix)   3 = BGRA swap */
    { static int fixed = -1;
      if (fixed < 0) { const char* e = getenv("TEX_REMAP_ID"); fixed = e ? atoi(e) : 0; }
      if (fixed == 1) return 0u | (1u<<3) | (2u<<6) | (3u<<9) | (1u<<12);
      if (fixed == 2) return 1u | (2u<<3) | (3u<<6) | (0u<<9) | (1u<<12);
      if (fixed == 3) return 2u | (1u<<3) | (0u<<6) | (3u<<9) | (1u<<12); }
    /* D3D12 mapping: destR | destG<<3 | destB<<6 | destA<<9 | valid bit */
    { static int _rd = -1; if (_rd < 0) _rd = getenv("REMAPDBG") ? 1 : 0;
      if (_rd) { static u32 seen[32]; static int ns=0;
        u32 k = (basef << 16) | (c1 & 0xFFFFu); int f=0;
        for (int i2=0;i2<ns;i2++) if (seen[i2]==k) f=1;
        if (!f && ns<32) { seen[ns++]=k;
            fprintf(stderr, "[REMAP] basef=0x%02X c1=0x%04X -> destR=%u destG=%u destB=%u destA=%u%c",
                    basef, c1 & 0xFFFFu, out[1], out[2], out[3], out[0], 10); } } }
    return out[1] | (out[2] << 3) | (out[3] << 6) | (out[0] << 9) | (1u << 12);
}

/* Morton/Z-order texel offset for RSX swizzled textures (LN bit clear).
 * Interleaves x (even bit positions) and y (odd) until the smaller dimension's
 * bits run out, then the larger dimension's remaining bits ride above -- the
 * NV40 layout (matches RPCS3 convert_linear_swizzle). POT dims only, which is
 * what the hardware requires for swizzled textures. */

/* Sparse FNV-1a over a texture's source bytes -- enough to notice an animated
 * surface changing, cheap enough to run on every bind. Kept a function rather
 * than a statement-expression macro so the file still compiles under MSVC;
 * ps3recomp builds with clang-cl, but titles like Tokyo Jungle drive the build
 * through the Visual Studio generator. */
/* The stride is odd so it never lines up with a power-of-two row pitch: with
 * nbytes/1024 a 2048x1024 8-bit atlas was sampled once per row, always at
 * column 0, so glyphs MotorStorm renders into its font cache after the first
 * upload never changed the checksum and the menu showed no text. 8-bit
 * textures (font and glyph caches) are hashed in full: even ~64K samples
 * missed single glyphs (the driver menu's square-button label read "ule
 * Driver" instead of "Male Drivers"). The cache hashes a texture at most
 * once per frame, so this is one pass over the atlas per frame. Everything
 * else keeps ~1024 samples. */
/* Rotated DXT5 block order. Some particle textures (water foam, leaves,
 * debris) reach VRAM with their 16-byte blocks stored at rotl2(linear index)
 * within log2(block count) bits: the four horizontal quarter-slabs end up
 * interleaved block by block, and the sprites render as square noise. The
 * writer is not found yet (not SPU DMA, not an RSX 2D transfer), so detect it
 * here: un-rotate only when that makes neighbouring blocks much more alike.
 * On the dumped set, good textures score >= 1.4x the linear order and the
 * rotated ones <= 0.82x. DXT_UNROT=0 turns it off. */
static u32 dxt5_rot_idx(u32 L, u32 n) { u32 m = (1u << n) - 1u; return ((L << 2) | (L >> (n - 2))) & m; }
/* Block kind k: 1 = BC1 (8-byte blocks, colour at 0), 2 = BC2, 3 = BC3
 * (16-byte blocks, alpha in bytes 0-7, colour at 8). */
static u32 s_dxt_kind = 3;
static u32 dxt_bs(void) { return s_dxt_kind == 1 ? 8u : 16u; }
static u32 dxt5_blk_diff(const u8* a, const u8* b)
{
    u32 co = s_dxt_kind == 1 ? 0 : 8;
    u32 c0 = a[co] | (a[co + 1] << 8), c1 = b[co] | (b[co + 1] << 8);
    int d = abs((int)(c0 >> 11) - (int)(c1 >> 11)) * 8
          + abs((int)((c0 >> 5) & 63) - (int)((c1 >> 5) & 63)) * 4
          + abs((int)(c0 & 31) - (int)(c1 & 31)) * 8;
    if (s_dxt_kind == 3) d += abs((int)a[0] - b[0]) + abs((int)a[1] - b[1]);
    else if (s_dxt_kind == 2) { int sa = 0, sb = 0;
        for (int i = 0; i < 8; i++) { sa += (a[i] & 15) + (a[i] >> 4); sb += (b[i] & 15) + (b[i] >> 4); }
        d += abs(sa - sb); }
    return (u32)d;
}
/* Returns 1 when the blocks at src (bw x bh, linear) are stored rotated. */
static int dxt5_is_rotated(const u8* src, u32 bw, u32 bh)
{
    u32 N = bw * bh, n = 0;
    u32 bs = dxt_bs(); u32 minN = 64;
    { static int sm = -1; if (sm < 0) { const char* e = getenv("DXTROT_SMALL"); sm = e && e[0] == '1'; } if (sm) minN = 16; }
    if (N < minN || (N & (N - 1))) return 0;
    while ((1u << n) < N) n++;
    u64 lin = 0, rot = 0;
    for (u32 y = 0; y < bh; y++)
        for (u32 x = 0; x < bw; x++) {
            u32 L = y * bw + x;
            const u8* p = src + (u64)L * bs;
            const u8* q = src + (u64)dxt5_rot_idx(L, n) * bs;
            if (x + 1 < bw) { lin += dxt5_blk_diff(p, p + bs);
                              rot += dxt5_blk_diff(q, src + (u64)dxt5_rot_idx(L + 1, n) * bs); }
            if (y + 1 < bh) { lin += dxt5_blk_diff(p, p + (u64)bw * bs);
                              rot += dxt5_blk_diff(q, src + (u64)dxt5_rot_idx(L + bw, n) * bs); }
        }
    /* DXTROT_LOG=2: print each candidate's scores once (rot/lin < 0.85 = rotated). */
    { static int lg = -1; if (lg < 0) { const char* e = getenv("DXTROT_LOG"); lg = e && e[0] == '2'; }
      if (lg) { static u32 seen[256]; static int ns; u32 a = (u32)(src - vm_base); int k = 0;
          for (; k < ns; k++) if (seen[k] == (a ^ N ^ (s_dxt_kind << 28))) break;
          if (k == ns && ns < 256) { seen[ns++] = a ^ N ^ (s_dxt_kind << 28);
              fprintf(stderr, "[DXTSCORE] bc%u off=%08X blocks=%ux%u lin=%llu rot=%llu ratio=%.3f%c", s_dxt_kind, a, bw, bh,
                      (unsigned long long)lin, (unsigned long long)rot, lin ? (double)rot / (double)lin : 0.0, 10); } } }
    return lin > 0 && rot * 100 < lin * 85;
}
/* Rewrite the upload rows of one level in un-rotated order. */
static int s_dxt_unrot_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("DXT_UNROT"); v = !(e && e[0] == '0'); }
    return v;
}
static void dxt5_unrotate(u8* dst, u32 pitch, const u8* src, u32 bw, u32 bh)
{
    u32 N = bw * bh, n = 0;
    while ((1u << n) < N) n++;
    for (u32 y = 0; y < bh; y++) {
        u8* row = dst + (u64)y * pitch;
        for (u32 x = 0; x < bw; x++)
            memcpy(row + x * dxt_bs(), src + (u64)dxt5_rot_idx(y * bw + x, n) * dxt_bs(), dxt_bs());
    }
}

static u32 tex_csum(const u8* base, u32 nbytes, int dense)
{
    if (dense) {
        u64 h64 = 14695981039346656037ull;
        u32 i = 0;
        for (; i + 7 < nbytes; i += 8) {
            u64 w64; memcpy(&w64, base + i, sizeof w64);
            h64 = (h64 ^ w64) * 1099511628211ull;
        }
        for (; i < nbytes; i++) h64 = (h64 ^ base[i]) * 1099511628211ull;
        return (u32)(h64 ^ (h64 >> 32));
    }
    u32 h = 2166136261u;
    u32 step = nbytes > 1024u * 4u ? (nbytes / 1024u) | 1u : 4u;
    for (u32 i = 0; i + 3 < nbytes; i += step) {
        u32 w32; memcpy(&w32, base + i, sizeof w32);
        h ^= w32; h *= 16777619u;
    }
    return h;
}

/* ---------------------------------------------------------------------------
 * Texture dump / replacement, keyed by a dense hash of the guest's level-0
 * bytes (so it survives the texture moving in guest memory).
 *
 * TEX_DUMPCS=1  writes each distinct 2D texture once to texdump\ as
 *               HHHHHHHH_FF_WxH.dds (decoded RGBA8, or the raw BC blocks).
 * textures\     (next to the exe, or TEX_REPLACE_DIR) holds replacements named
 *               HHHHHHHH_FF_WxH_<variant>.rpl: "RPL1", u32 w, u32 h, RGBA8.
 *               "RPO1" is an overlay instead: same size as the texture, alpha-
 *               blended over the game's own decoded image at upload (DXT5 and
 *               RGBA8 sources), so only the changed parts need shipping.
 *               "RPO2" is an overlay followed by one byte per pixel: 0 blends
 *               the pixel as RPO1 does, 1 replaces it outright (alpha too), so
 *               an overlay can also clear parts of a see-through texture.
 *               <variant> is any | kbm | xbox | ps | switch | generic, matched
 *               against the input device in use, so prompts and the controls
 *               map follow whatever the player last touched. TEX_REPLACE=0 off.
 * ------------------------------------------------------------------------- */
typedef struct { u32 hash, w, h, fmt; int var, ov; u32 rw, rh; u8* px; u8* mode; } TexRepl;
static TexRepl* s_repl = NULL;
static int s_nrepl = -1;
static const char* const s_repl_vars[] = { "kbm", "xbox", "ps", "switch", "generic", "any" };
enum { TREPL_ANY = 5 };
/* cellPad.c: 0 keyboard/mouse, 1 Xbox/XInput, 2 PlayStation, 3 Switch, 4 generic. */
extern int cellPad_host_glyph_kind(void);
extern int cellPad_host_glyph_kind_player(int p);   /* split screen: that player's device */
static int s_tex_view;      /* pview of the draw whose textures are being resolved (render thread) */

static void tex_repl_dir(char* out, size_t n, const char* sub)
{
    const char* e = getenv(strcmp(sub, "textures") ? "TEX_DUMP_DIR" : "TEX_REPLACE_DIR");
    if (e && *e) { snprintf(out, n, "%s", e); return; }
    char exe[MAX_PATH]; DWORD k = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (k == 0 || k >= MAX_PATH) { snprintf(out, n, "%s", sub); return; }
    char* sl = strrchr(exe, '\\'); if (sl) sl[1] = 0; else exe[0] = 0;
    snprintf(out, n, "%s%s", exe, sub);
}

/* Mods (src/mods/mod_loader.cpp) add texture folders after the base one;
 * entries loaded later win in tex_repl_find. */
int (*rsx_mods_texture_dir)(int i, char* out, size_t n) = NULL;
int (*rsx_mods_shader_path)(u32 fp_addr, char* out, size_t n) = NULL;
int rsx_mods_have_shaders = 0;
static int s_repl_cap = 0;

static void tex_repl_scan(const char* dir)
{
    char pat[MAX_PATH + 8];
    const int before = s_nrepl;
    snprintf(pat, sizeof pat, "%s\\*.rpl", dir);
    WIN32_FIND_DATAA fd; HANDLE hf = FindFirstFileA(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) return;
    int cap = s_repl_cap;
    do {
        u32 hs = 0, fm = 0, w = 0, h = 0; char var[16] = {0};
        if (sscanf(fd.cFileName, "%8x_%2x_%ux%u_%15[a-z]", &hs, &fm, &w, &h, var) != 5) continue;
        int vi = -1;
        for (int i = 0; i < 6; i++) if (!strcmp(var, s_repl_vars[i])) vi = i;
        if (vi < 0) continue;
        char pn[MAX_PATH * 2]; snprintf(pn, sizeof pn, "%s\\%s", dir, fd.cFileName);
        FILE* f = fopen(pn, "rb"); if (!f) continue;
        u32 hdr[3] = {0}; u8* px = NULL; u8* mode = NULL;
        int ov = 0;
        if (fread(hdr, 4, 3, f) == 3 &&
            (hdr[0] == 0x314C5052u /* "RPL1" */ ||
             ((hdr[0] == 0x314F5052u /* "RPO1" */ || hdr[0] == 0x324F5052u /* "RPO2" */) &&
              hdr[1] == w && hdr[2] == h && (ov = 1))) &&
            hdr[1] && hdr[2] && hdr[1] <= 8192 && hdr[2] <= 8192) {
            size_t nb = (size_t)hdr[1] * hdr[2] * 4;
            px = (u8*)malloc(nb);
            if (px && fread(px, 1, nb, f) != nb) { free(px); px = NULL; }
            if (px && hdr[0] == 0x324F5052u) {
                mode = (u8*)malloc(nb / 4);
                if (!mode || fread(mode, 1, nb / 4, f) != nb / 4) { free(mode); mode = NULL; free(px); px = NULL; }
            }
        }
        fclose(f);
        if (!px) continue;
        if (s_nrepl == cap) {
            cap = cap ? cap * 2 : 16;
            TexRepl* nr = (TexRepl*)realloc(s_repl, sizeof(TexRepl) * (size_t)cap);
            if (!nr) { free(px); free(mode); break; }
            s_repl = nr;
        }
        TexRepl* r = &s_repl[s_nrepl++];
        r->hash = hs; r->fmt = fm; r->w = w; r->h = h; r->var = vi;
        r->rw = hdr[1]; r->rh = hdr[2]; r->px = px; r->ov = ov; r->mode = mode;
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    s_repl_cap = cap;
    fprintf(stderr, "[TEXREPL] %d replacement image(s) from %s%c", s_nrepl - before, dir, 10);
}

static void tex_repl_load(void)
{
    s_nrepl = 0;
    { const char* e = getenv("TEX_REPLACE"); if (e && atoi(e) == 0) return; }
    char dir[MAX_PATH];
    tex_repl_dir(dir, sizeof dir, "textures");
    tex_repl_scan(dir);
    /* textures\logo: the PCific recomp title logo; MS_RECOMP_LOGO=0 (launcher toggle) keeps the original. */
    { const char* e = getenv("MS_RECOMP_LOGO");
      if (!(e && atoi(e) == 0)) {
          char sub[MAX_PATH + 8]; snprintf(sub, sizeof sub, "%s\\logo", dir);
          tex_repl_scan(sub);
      } }
    if (rsx_mods_texture_dir)
        for (int i = 0; rsx_mods_texture_dir(i, dir, sizeof dir); i++) tex_repl_scan(dir);
}

/* The variant wanted right now, sampled once per frame. */
static int tex_repl_variant(void)
{
    static u64 at[5] = { ~0ull, ~0ull, ~0ull, ~0ull, ~0ull }; static int v[5];
    const int k = s_tex_view >= 0 && s_tex_view < 5 ? s_tex_view : 0;
    if (at[k] != (u64)s_d3d.frame_count) { at[k] = (u64)s_d3d.frame_count; v[k] = k ? cellPad_host_glyph_kind_player(k - 1) : cellPad_host_glyph_kind(); }
    return v[k];
}

/* The port's say over a per-device image (src/prompt_glyphs.cpp: button
 * prompts that follow the player's bindings). Called with the image about to
 * be uploaded (RGBA8, w x h, the replacement or else the game's own decoded
 * image), which it may draw on; returns 1 if it did. With rgba NULL it only
 * says whether it would. rsx_host_repl_gen changes whenever its answers would,
 * so textures drawn for the old bindings are redone. */
int (*rsx_host_repl_edit)(u32 hash, u32 w, u32 h, int variant, u8* rgba) = NULL;
u32 (*rsx_host_repl_gen)(void) = NULL;

/* What a per-device texture was uploaded for: the variant and the bindings. */
static int tex_repl_key(void)
{
    static u64 at = ~0ull; static int g = 0;
    if (at != (u64)s_d3d.frame_count) {
        at = (u64)s_d3d.frame_count;
        g = rsx_host_repl_gen ? (int)((rsx_host_repl_gen() & 0xFFFFFFu) << 4) : 0;
    }
    return tex_repl_variant() | g;
}

/* *cand is set when some replacement exists for this w/h/fmt and hash (in any
 * variant) -- such a texture must be re-checked when the device changes. */
static const TexRepl* tex_repl_find(const u8* src, u32 nbytes, u32 w, u32 h, u32 fmt,
                                    u32* hash_io, int* cand)
{
    *cand = 0;
    if (s_nrepl < 0) tex_repl_load();
    if (s_nrepl <= 0) return NULL;
    int any = 0;
    for (int i = 0; i < s_nrepl; i++)
        if (s_repl[i].w == w && s_repl[i].h == h && s_repl[i].fmt == (fmt & 0xFF)) { any = 1; break; }
    /* the port also draws some prompts with no file (variant -1: "known?",
     * hash 0: "any of this size?") */
    const int host = rsx_host_repl_edit && rsx_host_repl_edit(0, w, h, -1, NULL);
    if (!any && !host) return NULL;
    if (!*hash_io) *hash_io = tex_csum(src, nbytes, 1) | 1u;
    const u32 hs = *hash_io;
    const int want = tex_repl_variant();
    const TexRepl *exact = NULL, *xbox = NULL, *anyv = NULL;
    for (int i = 0; i < s_nrepl; i++) {
        const TexRepl* r = &s_repl[i];
        if (r->hash != hs || r->w != w || r->h != h || r->fmt != (fmt & 0xFF)) continue;
        *cand = 1;
        if (r->var == want) exact = r;
        else if (r->var == 1) xbox = r;
        else if (r->var == TREPL_ANY) anyv = r;
    }
    if (host && !*cand && rsx_host_repl_edit(hs, w, h, -1, NULL)) *cand = 1;
    if (exact) return exact;
    if (want == 4 && xbox) return xbox;   /* generic pads borrow the Xbox art */
    return anyv;
}

/* One DXT5/BC3 4x4 block -> RGBA8 (for overlay replacements). */
static void bc3_block(const u8* b, u8 out[16][4])
{
    u8 a[8]; a[0] = b[0]; a[1] = b[1];
    for (int i = 2; i < 8; i++)
        a[i] = (u8)(a[0] > a[1] ? ((8 - i) * a[0] + (i - 1) * a[1]) / 7
                  : i < 6 ? ((6 - i) * a[0] + (i - 1) * a[1]) / 5 : (i == 6 ? 0 : 255));
    u64 ab = 0; for (int i = 0; i < 6; i++) ab |= (u64)b[2 + i] << (8 * i);
    const u32 c0 = b[8] | (b[9] << 8), c1 = b[10] | (b[11] << 8);
    u8 c[4][3];
    c[0][0] = (u8)(((c0 >> 11) & 31) * 255 / 31); c[0][1] = (u8)(((c0 >> 5) & 63) * 255 / 63);
    c[0][2] = (u8)((c0 & 31) * 255 / 31);
    c[1][0] = (u8)(((c1 >> 11) & 31) * 255 / 31); c[1][1] = (u8)(((c1 >> 5) & 63) * 255 / 63);
    c[1][2] = (u8)((c1 & 31) * 255 / 31);
    for (int k = 0; k < 3; k++) {
        c[2][k] = (u8)((2 * c[0][k] + c[1][k]) / 3);
        c[3][k] = (u8)((c[0][k] + 2 * c[1][k]) / 3);
    }
    const u32 ci = b[12] | (b[13] << 8) | (b[14] << 16) | ((u32)b[15] << 24);
    for (int i = 0; i < 16; i++) {
        const int s = (ci >> (2 * i)) & 3;
        out[i][0] = c[s][0]; out[i][1] = c[s][1]; out[i][2] = c[s][2];
        out[i][3] = a[(ab >> (3 * i)) & 7];
    }
}

/* Overlay replacement: decode the guest level 0 (BC3 or RGBA8) into dst
 * (w*h RGBA8) and alpha-blend the overlay over it. 0 if unsupported. */
static int tex_repl_compose(u8* dst, const u8* src, u32 w, u32 h, const rsx_tex_layout* tl,
                            const u8* ov, const u8* mode)
{
    if (tl->fmt == RSX_TEXFMT_BC3) {
        const u32 bw = (w + 3) / 4, bh = (h + 3) / 4; u8 px[16][4];
        for (u32 by = 0; by < bh; by++)
            for (u32 bx = 0; bx < bw; bx++) {
                bc3_block(src + (u64)by * tl->row_bytes + bx * 16u, px);
                for (int i = 0; i < 16; i++) {
                    const u32 x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x < w && y < h) memcpy(dst + ((u64)y * w + x) * 4, px[i], 4);
                }
            }
    } else if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(dst, w * 4, src, w, h, tl, 1);
    } else return 0;
    for (u64 i = 0, n = (u64)w * h; i < n; i++) {
        if (mode && mode[i]) { memcpy(dst + i * 4, ov + i * 4, 4); continue; }   /* RPO2 replace */
        const u32 oa = ov[i * 4 + 3];
        if (!oa) continue;
        u8* d = dst + i * 4;
        for (int k = 0; k < 3; k++) d[k] = (u8)((ov[i * 4 + k] * oa + d[k] * (255 - oa) + 127) / 255);
        d[3] = (u8)(oa + d[3] * (255 - oa) / 255);
    }
    return 1;
}

/* TEX_DUMPCS: write one decoded level 0 as a DDS (RGBA8 or raw BC). */
static void tex_dump_dds(u32 hash, u32 fmt, u32 w, u32 h, const u8* img, u32 pitch,
                         DXGI_FORMAT dxfmt, u32 rows)
{
    static u32 seen[8192]; static int nseen = 0;
    for (int i = 0; i < nseen; i++) if (seen[i] == hash) return;
    if (nseen >= 8192) return;
    /* Render targets and video frames get a new hash every frame: keep at
     * most 6 dumps of any one size and format. */
    { static u32 shp[1024], scnt[1024]; static int nshp = 0;
      const u32 k = (w * 2654435761u) ^ (h * 40503u) ^ ((fmt & 0xFF) << 24);
      int j = 0; while (j < nshp && shp[j] != k) j++;
      if (j == nshp) { if (nshp >= 1024) return; shp[nshp++] = k; scnt[j] = 0; }
      if (++scnt[j] > 6) return; }
    seen[nseen++] = hash;
    char dir[MAX_PATH], pn[MAX_PATH + 64];
    tex_repl_dir(dir, sizeof dir, "texdump");
    CreateDirectoryA(dir, NULL);
    snprintf(pn, sizeof pn, "%s\\%08X_%02X_%ux%u.dds", dir, hash, fmt & 0xFF, w, h);
    FILE* f = fopen(pn, "wb"); if (!f) return;
    u32 hd[32] = {0};
    const int bc = dxfmt == DXGI_FORMAT_BC1_UNORM || dxfmt == DXGI_FORMAT_BC2_UNORM
                || dxfmt == DXGI_FORMAT_BC3_UNORM;
    const u32 rowb = bc ? ((w + 3) / 4) * (dxfmt == DXGI_FORMAT_BC1_UNORM ? 8u : 16u) : w * 4u;
    hd[0] = 0x20534444u; hd[1] = 124; hd[2] = 0x1007 | (bc ? 0x80000 : 0x8);
    hd[3] = h; hd[4] = w; hd[5] = bc ? rowb * rows : rowb;
    hd[19] = 32;
    if (bc) { hd[20] = 4; hd[21] = dxfmt == DXGI_FORMAT_BC1_UNORM ? 0x31545844u
                                : dxfmt == DXGI_FORMAT_BC2_UNORM ? 0x33545844u : 0x35545844u; }
    else    { hd[20] = 0x41; hd[22] = 32; hd[23] = 0xFFu; hd[24] = 0xFF00u;
              hd[25] = 0xFF0000u; hd[26] = 0xFF000000u; }
    hd[27] = 0x1000;
    fwrite(hd, 4, 32, f);
    u8* line = (u8*)malloc(rowb);
    for (u32 y = 0; line && y < rows; y++) {
        const u8* s = img + (u64)y * pitch;
        if (bc || dxfmt == DXGI_FORMAT_R8G8B8A8_UNORM) memcpy(line, s, rowb);
        else for (u32 x = 0; x < w; x++) {   /* R8 / R8G8: make it viewable */
            const int two = dxfmt == DXGI_FORMAT_R8G8_UNORM;
            u8 a = s[two ? x * 2 : x], b = two ? s[x * 2 + 1] : a;
            line[x*4+0] = a; line[x*4+1] = b; line[x*4+2] = two ? 0 : a; line[x*4+3] = 255;
        }
        if (line) fwrite(line, 1, rowb, f);
    }
    free(line); fclose(f);
}

static int vp_upload_tex_slot_scan(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips);

/* 3D (volume) textures: a small cache of TEXTURE3D resources, one mip, decoded
 * from the RSX swizzle (x/y/z address bits interleaved from bit 0, each axis
 * dropping out once its size is used up) or the linear z*w*h+y*w+x layout. */
#define VOL_SLOTS 16
static struct { ID3D12Resource* res; u32 off, w, h, d, fmt, csum, ep; } s_vol[VOL_SLOTS];
static u32 s_vol_next;
static u32 s_fpm_epoch;   /* defined with the PSO memo below */
/* VOL_MEMO=1: a volume is checksummed once per render_frame, not on every
 * bind (each particle draw rebinds it; a dense hash of up to 256 KB each). */
static int vol_memo_on(void) { static int v = -1; if (v < 0) { const char* e = getenv("VOL_MEMO"); v = !(e && e[0] == '0'); } return v; }
static ID3D12Resource* vp_upload_vol(u32 off, u32 w, u32 h, u32 d, u32 fmt)
{
    extern uint8_t* vm_base;
    const u32 bf = fmt & 0x9F, bpp = (bf == 0x85) ? 4u : 1u;
    const int dxt = (bf == 0x86 || bf == 0x87 || bf == 0x88);
    const u32 bsz = (bf == 0x86) ? 8u : 16u;
    if (!w || !h || !d || w > 512 || h > 512 || d > 512) return NULL;
    if (dxt && ((w | h) & 3u)) return NULL;
    const u32 bytes = dxt ? (w / 4u) * (h / 4u) * d * bsz : w * h * d * bpp;
    int si = -1;
    for (int i = 0; i < VOL_SLOTS; i++)
        if (s_vol[i].res && s_vol[i].off == off && s_vol[i].w == w && s_vol[i].h == h &&
            s_vol[i].d == d && s_vol[i].fmt == fmt) { si = i; break; }
    if (si >= 0 && vol_memo_on() && s_vol[si].ep == s_fpm_epoch) return s_vol[si].res;
    const u32 cs = tex_csum(vm_base + off, bytes, 1);
    if (si >= 0 && s_vol[si].csum == cs) { s_vol[si].ep = s_fpm_epoch; return s_vol[si].res; }
    const DXGI_FORMAT df = (bf == 0x86) ? DXGI_FORMAT_BC1_UNORM : (bf == 0x87) ? DXGI_FORMAT_BC2_UNORM :
                           (bf == 0x88) ? DXGI_FORMAT_BC3_UNORM :
                           (bf == 0x85) ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8_UNORM;
    int fresh = 0;
    if (si < 0) {
        si = (int)(s_vol_next++ % VOL_SLOTS);
        if (s_vol[si].res) { defer_release(s_vol[si].res); s_vol[si].res = NULL; }
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = (UINT16)d;
        td.MipLevels = 1; td.Format = df; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                &IID_ID3D12Resource, (void**)&s_vol[si].res))) { s_vol[si].res = NULL; return NULL; }
        fresh = 1;
    }
    const u32 rows = dxt ? h / 4u : h;   /* rows per slice in the upload buffer */
    const u32 pitch = ((dxt ? (w / 4u) * bsz : w * bpp) + 255u) & ~255u;
    ID3D12Resource* up = NULL;
    {
        D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (u64)pitch * rows * d;
        bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&up))) return fresh ? NULL : s_vol[si].res;
    }
    u8* mp = NULL; D3D12_RANGE nr = {0, 0};
    if (FAILED(up->lpVtbl->Map(up, 0, &nr, (void**)&mp)) || !mp) { defer_release(up); return NULL; }
    const u8* src = vm_base + off;
    const int lin = (fmt & 0x20) != 0;
    const u32 mx = w > h ? (w > d ? w : d) : (h > d ? h : d);
    /* VOL_RAWDUMP=<n>: write the guest bytes of the first n distinct volumes
     * (vraw_<off>_<w>x<h>x<d>_<fmt>.bin) to check their block layout offline. */
    { static int rn = -1; static u32 rseen[256]; static int rns = 0;
      if (rn < 0) { const char* e = getenv("VOL_RAWDUMP"); rn = e ? atoi(e) : 0; }
      if (rn > 0 && rns < 256) { const u32 k = off ^ (d << 24) ^ fmt; int f = 0;
          for (int i = 0; i < rns; i++) if (rseen[i] == k) f = 1;
          if (!f) { rseen[rns++] = k; rn--; char fn[96];
              snprintf(fn, sizeof fn, "vraw_%08X_%ux%ux%u_%02X.bin", off, w, h, d, fmt);
              FILE* vf = fopen(fn, "wb"); if (vf) { fwrite(src, 1, bytes, vf); fclose(vf); }
              fprintf(stderr, "[VOLRAW] %s%c", fn, 10); } } }
    if (dxt) {
        /* RSX DXT volume, NVIDIA VTC layout: slices go in groups of four; in
         * a group the 4x4 blocks are row-major with the four slices innermost,
         * block (bx,by,z) at ((z/4 * bh + by) * bw + bx) * 4 + z%4. Slices past
         * the last full group are plain (row-major, one after another; no
         * such volume seen yet). The old formula, stride d instead of 4, is
         * the same only for d == 4 (the water spray): MotorStorm's 16-slice
         * flipbooks (embers, fire, dust, leaves, debris) drew as 4x4 grids of
         * block fragments. TEX3D_VTC=0 restores the old formula. */
        const u32 bw = w / 4u, bh = h / 4u;
        static int vtc = -1;
        if (vtc < 0) { const char* e = getenv("TEX3D_VTC"); vtc = e ? atoi(e) : 1; }
        const u32 full = vtc ? (d & ~3u) : d, gs = vtc ? 4u : d;
        for (u32 z = 0; z < d; z++)
            for (u32 by = 0; by < bh; by++)
                for (u32 bx = 0; bx < bw; bx++) {
                    const u64 si_ = z < full
                        ? (((u64)(z / gs) * bh + by) * bw + bx) * gs + z % gs
                        : (u64)full * bw * bh + ((u64)(z - full) * bh + by) * bw + bx;
                    memcpy(mp + ((u64)z * bh + by) * pitch + (u64)bx * bsz, src + si_ * bsz, bsz);
                }
    } else
    for (u32 z = 0; z < d; z++)
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                u32 o;
                if (lin) o = (z * h + y) * w + x;
                else {
                    o = 0; u32 b = 0;
                    for (u32 i = 0; (1u << i) < mx; i++) {
                        if ((1u << i) < w) o |= ((x >> i) & 1u) << b++;
                        if ((1u << i) < h) o |= ((y >> i) & 1u) << b++;
                        if ((1u << i) < d) o |= ((z >> i) & 1u) << b++;
                    }
                }
                u8* dp = mp + ((u64)z * h + y) * pitch + (u64)x * bpp;
                const u8* sp = src + (u64)o * bpp;
                if (bpp == 1) dp[0] = sp[0];
                else { dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3]; }   /* raw bytes; the SRV mapping does the crossbar */
            }
    { static int dn = -1; if (dn < 0) { const char* e = getenv("VOL_DUMP"); dn = e ? atoi(e) : 0; }
      /* VOL_DUMP=<n>: write the first n decoded volumes as raw w*h*d*bpp bytes. */
      if (dn > 0) { dn--; char fn[96]; snprintf(fn, sizeof fn, "vol_%08X_%ux%ux%u_%02X.raw", off, w, h, d, fmt);
          FILE* vf = fopen(fn, "wb");
          if (vf) { for (u32 z = 0; z < d; z++) for (u32 y = 0; y < rows; y++)
                        fwrite(mp + ((u64)z * rows + y) * pitch, 1, dxt ? (w / 4u) * bsz : w * bpp, vf);
                    fclose(vf); } } }
    up->lpVtbl->Unmap(up, 0, NULL);
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = s_vol[si].res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (!fresh) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, sl = {0};
    dst.pResource = s_vol[si].res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    sl.pResource = up; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Offset = 0;
    sl.PlacedFootprint.Footprint.Format = df;
    sl.PlacedFootprint.Footprint.Width = w;
    sl.PlacedFootprint.Footprint.Height = h;
    sl.PlacedFootprint.Footprint.Depth = d;
    sl.PlacedFootprint.Footprint.RowPitch = pitch;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &sl, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    defer_release(up);
    s_vol[si].off = off; s_vol[si].w = w; s_vol[si].h = h; s_vol[si].d = d;
    s_vol[si].fmt = fmt; s_vol[si].csum = cs; s_vol[si].ep = s_fpm_epoch;
    { static int _n = 0; if (_n++ < 4)
        fprintf(stderr, "[TEX3D] upload off=0x%08X %ux%ux%u fmt=0x%02X %s%c",
                off, w, h, d, fmt, dxt ? "dxt" : lin ? "linear" : "swizzled", 10); }
    return s_vol[si].res;
}
/* ~1M lookups per heavy window, each a linear scan of VP_TEX_SLOTS plus layout
 * and mip-chain setup. A texture already bound this frame is found here from a
 * small hash instead. TEX_HASH=0 always scans. */
static int vp_upload_tex_slot(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips)
{
    static struct { u32 off, w, h, fmt; int cube, slot; } memo[4096];
    static int on = -1;
    if (on < 0) { const char* e = getenv("TEX_HASH"); on = e ? atoi(e) : 1; }
    if (!on) return vp_upload_tex_slot_scan(off, w, h, fmt, cube, mips);
    const u32 hi = ((off >> 4) ^ (off >> 17) ^ (w * 31u) ^ (h * 131u) ^ (fmt * 977u) ^ (u32)cube) & 4095u;
    const int ms = memo[hi].slot - 1;   /* 0 = empty */
    if (ms >= 0 && memo[hi].off == off && memo[hi].w == w && memo[hi].h == h &&
        memo[hi].fmt == fmt && memo[hi].cube == cube) {
        VPTexSlot* c = &s_d3d.vp_tex[ms];
        if (c->res && c->used && c->key == off && c->w == w && c->h == h &&
            c->fmt == fmt && c->cube == cube && !(c->rcand && c->rvar != tex_repl_key())) {
            c->last_frame = s_d3d.frame_count;
            return ms;
        }
    }
    s_tx_nscan++;
    const int r = vp_upload_tex_slot_scan(off, w, h, fmt, cube, mips);
    if (r >= 0 && r < VP_TEX_SLOTS) {
        memo[hi].off = off; memo[hi].w = w; memo[hi].h = h;
        memo[hi].fmt = fmt; memo[hi].cube = cube; memo[hi].slot = r + 1;
    }
    return r;
}

static int vp_upload_tex_slot_scan(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips)
{
    /* TEX_BUDGET=<n>: cap texture uploads per frame. Off by default -- it was
     * tried against the TDR and does not help, because PERF shows the upload
     * path costing 0.01s for 775 calls. Kept because it is the right lever if a
     * title ever does hit an upload-bound frame. */
    { static int budget = -1;
      if (budget < 0) { const char* e = getenv("TEX_BUDGET"); budget = e ? atoi(e) : 0; }
      if (budget > 0) {
          static u64 last_frame = ~0ull; static int used = 0;
          if (last_frame != (u64)s_d3d.frame_count) { last_frame = (u64)s_d3d.frame_count; used = 0; }
          if (++used > budget) return -1;   /* try again next frame */
      } }
    extern uint8_t* vm_base;

    if (!off || !w || !h || !vm_base || !s_d3d.srv_heap) return -1;
    /* TEX_RAWDUMP=<hex guest address>[,<bytes>]: write that texture's source
     * bytes to texraw_<addr>_f<frame>.bin each time it is (re)uploaded, to
     * compare guest memory against a reference emulator. */
    { static u32 want = 1, nb = 0x100000; static int n = 0;
      if (want == 1) { const char* e = getenv("TEX_RAWDUMP"); char* q = NULL;
          want = e ? (u32)strtoul(e, &q, 16) : 0;
          if (q && *q == ',') nb = (u32)strtoul(q + 1, NULL, 0); }
      if (want && off == want && n < 4) { n++;
          char fn[64]; snprintf(fn, sizeof fn, "texraw_%08X_f%u.bin", off, (unsigned)s_d3d.frame_count);
          FILE* f = fopen(fn, "wb");
          if (f) { fwrite(vm_base + off, 1, nb, f); fclose(f); }
          fprintf(stderr, "[TEXRAW] %s %ux%u fmt=0x%02X mips=%u%c", fn, w, h, fmt, mips, 10); } }
    { static int pk = -1; static int pn = 0;
      if (pk < 0) pk = getenv("TEX_PEEK") ? 1 : 0;
      if (pk && w == 4 && h == 1 && (fmt & 0x9F) == 0x9A && pn < 400 && s_d3d.frame_count >= 2900) { pn++;
          fprintf(stderr, "[TEXPEEK-UP] f=%llu ea=0x%08X", (unsigned long long)s_d3d.frame_count, off);
          for (int i = 0; i < 16; i++) { const u8* b = vm_base + off + i * 2;
              fprintf(stderr, " %04X", (b[0] << 8) | b[1]); }
          fprintf(stderr, "%c", 10); } }
    /* Format classes (base = fmt & 0x9F). The LBP loading screen uses:
     * 0x85 A8R8G8B8 (swizzled UI art), 0x8B G8B8 (the 1024x2048 linear FONT
     * atlas -- without it no text renders at all), 0x86/87/88 DXT1/23/45
     * (512x512 detail/LUT layers bound at t1/t3 on every draw). */
    /* Format class, row sizes and swizzling are RSX semantics: rsx_texture_
     * layout.c owns them so the Metal backend can read a guest texture without
     * re-deriving any of it. Only the DXGI mapping below is ours. */
    rsx_tex_layout tl;
    rsx_texture_layout(fmt, w, h, &tl);
    int argb = (tl.fmt == RSX_TEXFMT_R8G8B8A8);
    int dxt  = tl.compressed;
    /* Compressed rows are counted in blocks, so keep bpp at 1 for the byte
     * arithmetic the diagnostics below do. */
    u32 bpp = tl.compressed ? 1u : tl.bytes_per_texel;
    /* The DECODED image's format, which is not always the guest's: the packed
     * 16-bit colour formats arrive here unpacked to RGBA8, and DEPTH24_D8 as a
     * float. rsx_texture_layout.h says which class each format byte lands in. */
    DXGI_FORMAT dxfmt = (tl.fmt == RSX_TEXFMT_R8G8B8A8) ? DXGI_FORMAT_R8G8B8A8_UNORM
                      : (tl.fmt == RSX_TEXFMT_R8G8)     ? DXGI_FORMAT_R8G8_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC1)      ? DXGI_FORMAT_BC1_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC2)      ? DXGI_FORMAT_BC2_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC3)      ? DXGI_FORMAT_BC3_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16)      ? DXGI_FORMAT_R16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16)   ? DXGI_FORMAT_R16G16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16F)  ? DXGI_FORMAT_R16G16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R16G16B16A16F) ? DXGI_FORMAT_R16G16B16A16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32F)     ? DXGI_FORMAT_R32_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32G32B32A32F) ? DXGI_FORMAT_R32G32B32A32_FLOAT
                      : DXGI_FORMAT_R8_UNORM;
    /* DXT data is stored as linear 4x4 block rows (compressed formats are
     * never Morton-swizzled on RSX). Row of blocks = (w/4)*blocksize. */
    u32 blkrow  = dxt ? tl.row_bytes : 0;
    u32 blkrows = dxt ? tl.rows      : 0;
    /* The guest's mip pyramid sits right after level 0 in each face. Uploading
     * level 0 alone left minified sand/water aliasing into speckle (the race
     * grain); upload the whole chain. TEX_MIPS=0 restores level 0 only. */
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    u32 nlv = rsx_texture_mip_chain(fmt, w, h, mips, 0, lv);
    { static int tex_mips = -1;
      if (tex_mips < 0) { const char* e = getenv("TEX_MIPS"); tex_mips = e ? atoi(e) : 1; }
      if (!tex_mips || nlv < 1) nlv = 1; }
    const u32 key_off = off;         /* lookup key: the offset as bound */
    /* Sparse checksum of a texture's source bytes -- enough to notice an
     * animated surface changing, cheap enough to run on every bind. */
    /* (portable helper tex_csum() -- see above; a statement-expression macro
     * here was a GCC/Clang extension MSVC rejects.) */
    #define TEX_CSUM(base, nbytes) tex_csum((base), (nbytes), bpp == 1 && !dxt)
    int slot = -1, freeslot = -1;
    /* Lookup hint: the slot this offset was last found in. A race frame binds
     * ~20k textures across 1024 slots; scanning from slot 0 every time cost
     * 10-18 ms on the busy frames. The hint is checked first with the full
     * match test, so a stale hint only costs the normal scan. */
    static u16 s_tex_hint[4096];
    const u32 _hk = ((key_off >> 4) ^ (key_off >> 16) ^ w ^ (h << 3)) & 4095u;
    for (int _k = -1; _k < VP_TEX_SLOTS; _k++) {
        const int i = _k < 0 ? (int)s_tex_hint[_hk] : _k;
        VPTexSlot* c = &s_d3d.vp_tex[i];
        if (c->res && c->key == key_off && c->w == w && c->h == h && c->fmt == fmt
            && c->cube == cube
            /* Per-device art: each device's version has its own slot, so two players' button
             * prompts live side by side and changing device uploads nothing again. */
            && !(c->rcand && c->rvar != tex_repl_key())) {
            s_tex_hint[_hk] = (u16)i;
            c->last_frame = s_d3d.frame_count;
            if (c->used) return i;                /* already bound this frame */
            { static int nocache = -1;            /* TEX_NOCACHE=1: always re-upload */
              if (nocache < 0) { const char* e = getenv("TEX_NOCACHE");
                                 nocache = e ? atoi(e) : 0; }
              if (nocache) { slot = i; break; } }
            /* Held from an earlier frame: re-upload only if the guest bytes
             * changed. Most of this scene's textures are static, and converting
             * every one of them every frame was ~70% of the frame's CPU time. */
            u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
            /* TEX_CSUM_EVERY=N (default 4): a texture unchanged for 8 checks in
             * a row is re-checked only every Nth frame (staggered by slot), so
             * a static one costs a quarter of the scans. Any change puts it
             * back on every-frame checks. 1 = check every frame. A texture that
             * is not bound every frame can miss its turn each time: the menu
             * video swaps two sets of planes, so one plane stuck for good after
             * a race (stripes). So it is also checked once N frames have passed
             * since its last check. */
            { static int every = -1;
              if (every < 0) { const char* e = getenv("TEX_CSUM_EVERY"); every = e ? atoi(e) : 4; if (every < 1) every = 1; }
              if (every > 1 && c->stable >= 8 && ((s_d3d.frame_count + (u32)i) % (u32)every) != 0
                  && (u64)s_d3d.frame_count - c->checked < (u64)every
                  && !(c->rcand && c->rvar != tex_repl_key())) {
                  c->used = 1; return i; } }
            const double _ct = perf_on() ? perf_now() : 0.0;
            c->checked = (u64)s_d3d.frame_count;
            u32 cs = TEX_CSUM(vm_base + c->off, nb);
            if (perf_on()) { s_tx_cst += perf_now() - _ct; s_tx_ncs++; s_tx_csb += (bpp == 1 && !dxt) ? nb : 4096; }
            /* A texture with per-device art is redone when the device changes. */
            if (cs == c->csum && !(c->rcand && c->rvar != tex_repl_key())) {
                if (c->stable < 0xFFFFu) c->stable++;
                c->used = 1; return i; }
            c->stable = 0;
            slot = i; break;                      /* stale: fall through and redo */
        }
        /* A new texture takes an empty slot, else the one used least
         * recently. Taking the first slot not used this frame evicted
         * textures the next frame needed again. */
        if (_k < 0) continue;                     /* hint missed: do the full scan */
        if (!c->used && (freeslot < 0 ||
                         (s_d3d.vp_tex[freeslot].res &&
                          (!c->res || c->last_frame < s_d3d.vp_tex[freeslot].last_frame))))
            freeslot = i;
    }
    /* TEX_OFF_BIAS=1: sample the image one whole level-0 BELOW the bound offset.
     * Measured on the Rubber Ducky demo: at the bind offset every texture reads
     * as all-zero, while [off - w*h*bpp, off) holds the image (3800-4160 of 4298
     * sampled bytes non-zero, for four different textures at three sizes). So
     * the offset the guest programs points PAST level 0 rather than at it. */
    /* TEX_OFF_BIAS: 1 = one level-0 below the bound offset, 2 = one full MIP
     * CHAIN above it. The measured upload-to-bind deltas on the Rubber Ducky
     * demo are 0x2AAB00 for a 2MB level 0 and 0x555580 for a 4MB one -- both
     * exactly the mipmap pyramid total (L0 * 4/3), which is what the guest
     * reserves per texture. */
    { static int bias = -1;
      if (bias < 0) { const char* e = getenv("TEX_OFF_BIAS"); bias = e ? atoi(e) : 0; }
      if (bias == 1) { u32 sz = w * h * bpp; if (off > sz) off -= sz; }
      else if (bias >= 2) {
          u32 chain = 0;
          for (u32 mw = w, mh = h; mw && mh; mw >>= 1, mh >>= 1) {
              chain += mw * mh * bpp;
              if (mw == 1 && mh == 1) break;
          }
          /* bias 3: only shift when the bound offset really is empty, so a
           * texture that IS bound correctly keeps its own data. Applying the
           * chain unconditionally fixes the mis-bound majority but breaks any
           * correctly-bound minority, which shows up as objects going black. */
          int shift = 1;
          if (bias >= 3) {
              u32 nz = 0, sz = w * h * bpp;
              for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
              shift = (nz == 0);
          }
          if (shift) off += chain;
      } }
    /* TEX_REMAP=1: if the bound offset holds nothing, look the image up by size
     * in the VRAM upload registry (cellGcmSys). For a title whose upload address
     * and SET_TEXTURE_OFFSET disagree this puts the real bytes under the sampler
     * without guessing a delta. */
    { static int remap = -1;
      if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
      if (remap) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
        if (!nz) {
            extern u32 rsx_find_vram_upload(u32);
            u32 alt = rsx_find_vram_upload(sz);
            if (alt) {
                static int _n = 0;
                if (PS3_LOG_FIRST(_n, 8)) fprintf(stderr, "[TEXREMAP] 0x%08X (%ux%u, %u bytes) -> 0x%08X%c",
                                      off, w, h, sz, alt, 10);
                off = alt;
            }
        } } }
    /* A stale cache entry (slot >= 0) re-uses its own slot; otherwise take a
     * free one. Without this the stale path fell through to freeslot and either
     * duplicated the texture into a second slot or bailed when none was free. */
    if (slot < 0 && freeslot < 0) {               /* out of slots this frame */
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 4)) fprintf(stderr, "[TEXSLOTS] out of %d texture slots (off=0x%08X %ux%u fmt=0x%02X)%c",
                                          VP_TEX_SLOTS, off, w, h, fmt, 10);
        return -1;
    }
    /* A plane of a film picture? See rsx_film_put (cellGcmSys.c). */
    extern int rsx_film_plane(u32 ea, u32 len); extern const u8* rsx_film_src(int i, u32* seq);
    extern int rsx_film_torn(int i, const u8* src, u32 seq);
    extern void rsx_film_log(int i, const u8* src, u32 seq, u32 w, u32 h, u64 frame);
    const int film_i = (bpp == 1 && !dxt && !cube && nlv == 1 && w >= 256 && h >= 128) ? rsx_film_plane(off, w * h) : -1;
    u32 film_seq = 0; const u8* film_src = film_i >= 0 ? rsx_film_src(film_i, &film_seq) : NULL;
    /* TEX_SRCDBG=<N>: is the guest memory this slot uploads FROM actually
     * populated? An empty source and a broken sampler both render flat. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("TEX_SRCDBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap) { n++;
        u32 nz = 0, tot = 0;
        for (u32 i = 0; i < w * h * bpp && i < 0x40000u; i += 61) { tot++; if (vm_base[off + i]) nz++; }
        /* Several of this title's textures are bound at EXACTLY the end address
         * of an upload, so also sample the block immediately BELOW the bind
         * offset: if that holds the image, the bind is one whole texture high. */
        u32 nzb = 0, totb = 0;
        { u32 sz = w * h * bpp; u32 base = (off > sz) ? off - sz : 0;
          for (u32 i = 0; i < sz && i < 0x40000u; i += 61) { totb++; if (vm_base[base + i]) nzb++; } }
        long nearest = 0; u32 found = 0;
        if (!nz) {   /* empty: where IS the data? scan out from the bind offset */
            for (long d = 0x1000; d <= 0x1000000 && !found; d += 0x1000) {
                for (int s = 0; s < 2 && !found; s++) {
                    long a = (long)off + (s ? -d : d);
                    if (a < 0x1000) continue;
                    u32 c = 0;
                    for (u32 i = 0; i < 0x1000u; i += 61) if (vm_base[a + i]) c++;
                    if (c > 8) { nearest = (s ? -d : d); found = c; }
                }
            }
        }
        fprintf(stderr, "[TEXSRC] off=0x%08X %ux%u fmt=0x%02X bpp=%u nonzero=%u/%u"
                        "%s%+ld (page nonzero=%u)\n",
                off, w, h, fmt, bpp, nz, tot,
                nz ? "" : "  nearest data at ", nz ? 0L : nearest, found);
        fprintf(stderr, "[TEXSRC]    block BELOW bind (off-%u): nonzero=%u/%u%c",
                w * h * bpp, nzb, totb, 10);
        /* Walk DOWN in 4KB steps to the first populated page whose predecessor
         * is empty: that is where this texture's data actually begins, and the
         * delta from the bound offset is the rule we are missing. */
        { u32 step = 0x1000, prev_pop = 0; long start_delta = 0;
          for (long d = 0; d >= -(long)(w * h * bpp) * 2; d -= step) {
              u32 a = (u32)((long)off + d); u32 pop = 0;
              if (a < 0x1000) break;
              for (u32 i = 0; i < step; i += 53) if (vm_base[a + i]) pop++;
              if (!pop && prev_pop) { start_delta = d + step; break; }
              prev_pop = pop;
          }
          fprintf(stderr, "[TEXSRC]    data starts at off%+ld (level0=%u bytes)%c",
                  start_delta, w * h * bpp, 10); } } }
    if (slot < 0) slot = freeslot;
    if (slot < 0) return -1;
    VPTexSlot* t = &s_d3d.vp_tex[slot];
    t->last_frame = s_d3d.frame_count;
    u32 _rhash = 0; int _rcand = 0;
    const double _u0 = perf_on() ? perf_now() : 0.0;
    const TexRepl* _rp = NULL;
    if (!cube)
        _rp = tex_repl_find(vm_base + off, dxt ? (blkrow * blkrows) : (w * h * bpp),
                            w, h, fmt, &_rhash, &_rcand);
    if (perf_on()) s_tu_repl += perf_now() - _u0;
    u8* _rpx = NULL;   /* composed overlay image */
    if (_rp && _rp->ov) {
        _rpx = (u8*)malloc((size_t)w * h * 4);
        if (!_rpx || !tex_repl_compose(_rpx, vm_base + off, w, h, &tl, _rp->px, _rp->mode)) {
            free(_rpx); _rpx = NULL; _rp = NULL;
        }
    }
    /* Bindings: the port may draw this device's prompt for the button the
     * player moved (rsx_host_repl_edit). */
    static TexRepl s_edited;
    if (_rcand && !cube && rsx_host_repl_edit) {
        const u32 ew = _rp ? _rp->rw : w, eh = _rp ? _rp->rh : h;
        const int var = tex_repl_variant();
        if (rsx_host_repl_edit(_rhash, ew, eh, var, NULL)) {
            u8* img = _rpx;
            if (!img) {
                img = (u8*)malloc((size_t)ew * eh * 4);
                if (img && _rp) memcpy(img, _rp->px, (size_t)ew * eh * 4);
                else if (img) {                    /* the game's own image */
                    u8* zero = (u8*)calloc((size_t)w * h, 4);
                    if (!zero || !tex_repl_compose(img, vm_base + off, w, h, &tl, zero, NULL)) { free(img); img = NULL; }
                    free(zero);
                }
            }
            if (img && rsx_host_repl_edit(_rhash, ew, eh, var, img)) {
                s_edited.hash = _rhash; s_edited.w = w; s_edited.h = h; s_edited.fmt = fmt & 0xFF;
                s_edited.var = var; s_edited.ov = 0; s_edited.rw = ew; s_edited.rh = eh; s_edited.px = img;
                _rp = &s_edited; _rpx = img;
            } else if (img != _rpx) free(img);
        }
    }
    if (_rp) {   /* upload the replacement instead: RGBA8, its own size, 1 level */
        int fr = 0;
        if (!t->res && t->up) { defer_release(t->up); t->up = NULL; }
        if (t->res && !(t->isrepl && t->rw == _rp->rw && t->rh == _rp->rh)) {
            defer_release(t->res); t->res = NULL;
            if (t->up) { defer_release(t->up); t->up = NULL; }
        }
        const u32 rpitch = (_rp->rw * 4u + 255u) & ~255u;
        const u64 rbytes = (u64)rpitch * _rp->rh;
        if (!t->res) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = {0};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = _rp->rw; td.Height = _rp->rh; td.DepthOrArraySize = 1;
            td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1; td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&t->res)))
                { free(_rpx); return -1; }
            fr = 1;
        }
        ID3D12Resource* ur = NULL; u64 ub = 0; u8* um = NULL;
        const u32 rfi = s_nw_on ? s_ring_k : s_d3d.frame_index % FRAME_COUNT;
        const u64 rat = (s_d3d.tex_ring_used[rfi] + 511u) & ~(u64)511u;
        if (s_d3d.tex_ring_ptr && rat + rbytes <= TEX_RING_PART) {
            ur = s_d3d.tex_ring; ub = (u64)rfi * TEX_RING_PART + rat;
            s_d3d.tex_ring_used[rfi] = rat + rbytes; um = s_d3d.tex_ring_ptr + ub;
        } else if (burst_tex_on() && (um = burst_alloc(rbytes, &ub)) != NULL) {
            ur = s_bp;
        } else {
            /* pipe: the previous job's copy from t->up may still be in flight */
            if (t->up && t_is_worker && pipe_on()) { defer_release(t->up); t->up = NULL; }
            if (!t->up) {
                D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC bd = {0};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = rbytes;
                bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                        s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                        &IID_ID3D12Resource, (void**)&t->up)))
                    { free(_rpx); return -1; }
            }
            D3D12_RANGE nr0 = {0, 0}; void* mp = NULL;
            if (FAILED(t->up->lpVtbl->Map(t->up, 0, &nr0, &mp)) || !mp) { free(_rpx); return -1; }
            ur = t->up; um = (u8*)mp;
        }
        { const u8* sp = _rpx ? _rpx : _rp->px;
          for (u32 y = 0; y < _rp->rh; y++)
              memcpy(um + (u64)y * rpitch, sp + (u64)y * _rp->rw * 4u, (size_t)_rp->rw * 4u); }
        free(_rpx); _rpx = NULL;
        if (ur == t->up) t->up->lpVtbl->Unmap(t->up, 0, NULL);
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (!fr) {
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
            s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION rd = {0}, rs = {0};
        rd.pResource = t->res; rd.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        rs.pResource = ur; rs.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        rs.PlacedFootprint.Offset = ub;
        rs.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rs.PlacedFootprint.Footprint.Width = _rp->rw;
        rs.PlacedFootprint.Footprint.Height = _rp->rh;
        rs.PlacedFootprint.Footprint.Depth = 1;
        rs.PlacedFootprint.Footprint.RowPitch = rpitch;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &rd, 0, 0, 0, &rs, NULL);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
        t->off = off; t->key = key_off; t->w = w; t->h = h; t->fmt = fmt;
        t->cube = cube; t->mips = nlv; t->used = 1;
        t->isrepl = 1; t->rw = _rp->rw; t->rh = _rp->rh;
        t->rcand = 1; t->rvar = tex_repl_key();
        { u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
          t->csum = TEX_CSUM(vm_base + off, nb); t->stable = 0; t->checked = (u64)s_d3d.frame_count; }
        { static int _n = 0; if (_n++ < 32)
            fprintf(stderr, "[TEXREPL] %08X_%02X_%ux%u -> %s (%ux%u)\n", _rhash, fmt & 0xFF,
                    w, h, s_repl_vars[_rp->var], _rp->rw, _rp->rh); }
        return slot;
    }
    /* The upload buffer's rows hold the DECODED image, so they are sized from
     * dst_row_bytes -- w * bpp is the source row, which is narrower for any
     * format rsx_texture_decode unpacks. */
    u32 pitch = (tl.dst_row_bytes + 255) & ~255u;
    int fresh = 0;

    /* Also recreate when the CUBE-ness changes: a slot holding a 2D texture of
     * the same dimensions would otherwise be reused with 1 array slice while the
     * cube path copies 6 subresources and writes a 6x upload buffer -- which
     * crashes. */
    if (t->res && (t->w != w || t->h != h || t->fmt != fmt || t->cube != cube
                   || t->mips != nlv || t->isrepl)) {
        defer_release(t->res); t->res = NULL;
        if (t->up) { defer_release(t->up); t->up = NULL; }
    }
    const double _u2 = perf_on() ? perf_now() : 0.0;
    if (!t->res) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h;
        td.DepthOrArraySize = cube ? 6 : 1;   /* cube = 6 array slices */
        td.MipLevels = (UINT16)nlv;
        td.Format = dxfmt; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        /* Textures come from placed 128 MB heaps first (TEX_PLACED, tp_create):
         * committed creates cost ~0.36 ms each and hitched race start (128+ new
         * in one frame). TEX_NOZERO (default 1) only affects the committed
         * fallback; on its own it did not measurably cut that cost. */
        static int nz = -1;
        if (nz < 0) { const char* e = getenv("TEX_NOZERO"); nz = e ? atoi(e) : 1; }
        HRESULT chr = tp_create(&td, D3D12_RESOURCE_STATE_COPY_DEST, &t->res);
        if (FAILED(chr) && nz) chr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &td,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                &IID_ID3D12Resource, (void**)&t->res);
        if (FAILED(chr)) { nz = 0; t->res = NULL;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                &IID_ID3D12Resource, (void**)&t->res)))
            return -1; }
        fresh = 1;
    }
    const double _u3 = perf_on() ? perf_now() : 0.0;
    if (perf_on()) { s_tu_cr += _u3 - _u2; s_tu_n++; }
    /* Stage the decoded image in the ring, or in the slot's own upload
     * buffer when the ring is full or could not be made. */
    /* Levels 1.. follow the level-0 slices, each face's copy at its own
     * 512-aligned placement with a 256-aligned row pitch. */
    u64 mip_at[RSX_MAX_TEXTURE_LEVELS][6];
    u64 up_bytes = (u64)pitch * (dxt ? blkrows : h) * (cube ? 6 : 1);
    for (u32 m = 1; m < nlv; m++)
        for (u32 f = 0; f < (cube ? 6u : 1u); f++) {
            up_bytes = (up_bytes + 511u) & ~(u64)511u;
            mip_at[m][f] = up_bytes;
            up_bytes += (u64)((lv[m].tl.dst_row_bytes + 255) & ~255u) * lv[m].tl.rows;
        }
    const u32 fi = s_nw_on ? s_ring_k : s_d3d.frame_index;
    if (!s_d3d.tex_ring) {
        D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (u64)TEX_RING_PART * FRAME_COUNT;
        bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* rp = NULL; D3D12_RANGE nr0 = {0, 0};
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.tex_ring))) {
            if (SUCCEEDED(s_d3d.tex_ring->lpVtbl->Map(s_d3d.tex_ring, 0, &nr0, &rp)) && rp)
                s_d3d.tex_ring_ptr = (u8*)rp;
            else { srvc_forget(s_d3d.tex_ring); s_d3d.tex_ring->lpVtbl->Release(s_d3d.tex_ring); s_d3d.tex_ring = NULL; }
        }
    }
    ID3D12Resource* up_res = NULL;
    u64 up_base = 0;
    u8* up_pool = NULL;
    const u64 ring_at = (s_d3d.tex_ring_used[fi] + 511u) & ~(u64)511u;   /* placement alignment */
    if (s_d3d.tex_ring_ptr && ring_at + up_bytes <= TEX_RING_PART) {
        up_res = s_d3d.tex_ring;
        up_base = (u64)fi * TEX_RING_PART + ring_at;
        s_d3d.tex_ring_used[fi] = ring_at + up_bytes;
    } else if (burst_tex_on() && (up_pool = burst_alloc(up_bytes, &up_base)) != NULL) {
        up_res = s_bp;
        s_tu_bp_n++; s_tu_bp_b += up_bytes;
    } else {
        const double _fb0 = perf_on() ? perf_now() : 0.0;
        if (t->up && t_is_worker && pipe_on()) { defer_release(t->up); t->up = NULL; }
        if (!t->up) {
            D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = up_bytes;
            bd.Height = 1; bd.DepthOrArraySize = 1;
            bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                    &IID_ID3D12Resource, (void**)&t->up)))
                return -1;
        }
        up_res = t->up;
        if (perf_on()) { s_tu_fb_n++; s_tu_fb_t += perf_now() - _fb0; }
    }
    rdoc_name((ID3D12Object*)t->res, "gtex 0x%08X fmt %02X %ux%u%s", off, fmt, w, h, cube ? " cube" : "");

    void* mapped = NULL; D3D12_RANGE nr = {0,0};
    if (up_pool) mapped = up_pool;
    else if (up_res == s_d3d.tex_ring) mapped = s_d3d.tex_ring_ptr + up_base;
    else if (FAILED(t->up->lpVtbl->Map(t->up, 0, &nr, &mapped)) || !mapped) return -1;
    { static int _tp=0; if (env_str("RTT_DUMP", &s_env_rtt_dump) && PS3_LOG_FIRST(_tp, 6)) {
        const u8* sp = vm_base + off;
        fprintf(stderr, "[TEXUP] off=0x%X fmt=0x%X row0:", off, fmt);
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[_b]);
        fprintf(stderr, "  row240:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+_b]);
        fprintf(stderr, "  mid:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+320*bpp+_b]);
        fprintf(stderr, "%s", "\n");
    } }
    /* Swizzled (LN bit 0x20 clear): texels live in Morton/Z-order, not rows.
     * Uploading them as linear rows produced the diagonal-stripe garbage on
     * LBP's loading screen (every texture there is 0x85 swizzled). POT dims
     * only -- the hardware requires that for swizzled textures anyway. */
    int swz = tl.swizzled;
    /* Cube textures store their 6 faces consecutively. Convert each into its own
     * slice of the upload buffer; the conversion below is unchanged and simply
     * runs once per face with off/mapped rebased. */
    const u32 _face_rows  = dxt ? blkrows : h;
    /* The face stride is NOT one mip-0 image: RSX stores each cube face as its
     * own complete mip pyramid, so face f starts a whole pyramid (128-byte
     * aligned) in. Assuming mip-0-sized strides made face 1 land inside face 0's
     * mip chain -- which is exactly what the dumps showed, every face after the
     * first a progressively smaller copy of the first. */
    u32 _face_bytes = dxt ? (blkrow * blkrows) : (w * h * bpp);
    if (cube) {
        u32 total = 0;
        for (u32 lw = w, lh = h, l = 0; l < (mips ? mips : 1u); l++) {
            total += dxt ? (((lw + 3) / 4) * (bpp == 8 ? 16u : 8u) * ((lh + 3) / 4))
                         : (lw * lh * bpp);
            if (lw > 1) lw >>= 1;
            if (lh > 1) lh >>= 1;
        }
        _face_bytes = (total + 127u) & ~127u;
    }
    const u32 _nfaces     = cube ? 6u : 1u;
    int _unrot = 0;   /* level 0 was un-rotated (dxt5_is_rotated) */
    const u32 _off0 = off; u8* const _map0 = (u8*)mapped;
    for (u32 _f = 0; _f < _nfaces; _f++) {
    off    = _off0 + _f * _face_bytes;
    if (cube && getenv("CUBEDBG")) { u32 _s=0; const u8* _p = vm_base + off;
        for (u32 _i = 0; _i < _face_bytes; _i += 97) _s = _s*131 + _p[_i];
        fprintf(stderr, "[CUBEFACE] f=%u off=0x%X bytes=%u bpp=%u swz=%d csum=%08X%c",
                _f, off, _face_bytes, bpp, swz, _s, 10); }
    mapped = _map0 + (u64)_f * pitch * _face_rows;
    /* Pixel conversion -- deswizzle, channel order, block copy -- is RSX
     * semantics and lives in rsx_texture_layout.c, so a second backend gets
     * it by calling this rather than porting the loops again. */
    rsx_texture_decode(mapped, pitch, film_src ? film_src : vm_base + off, w, h, &tl,
                       rsx_texture_argb_is_rgba());
    if (film_i >= 0 && rsx_film_torn(film_i, film_src, film_seq)) {
        film_src = rsx_film_src(film_i, &film_seq);
        rsx_texture_decode(mapped, pitch, film_src, w, h, &tl, rsx_texture_argb_is_rgba()); }
    /* BC3 and BC2 are tested by default: the water-spray sheets are BC2
     * 64x64 (C8446C80 / C8ABB900, scores 0.19 / 0.33) and drew as square
     * tiles while only BC3 was tested. DXTROT_BC2=0 drops BC2; DXTROT_ALL=1
     * also tests BC1 (no BC1 texture scored as rotated in a race). */
    s_dxt_kind = tl.fmt == RSX_TEXFMT_BC1 ? 1 : tl.fmt == RSX_TEXFMT_BC2 ? 2 : 3;
    { static int all = -1, bc2 = -1;
      if (all < 0) { const char* e = getenv("DXTROT_ALL"); all = e && e[0] == '1';
                     e = getenv("DXTROT_BC2"); bc2 = e ? atoi(e) : 1; }
      if (!all && !(tl.fmt == RSX_TEXFMT_BC3 || (bc2 && tl.fmt == RSX_TEXFMT_BC2))) s_dxt_kind = 0; }
    if (!cube && s_dxt_kind && (tl.fmt == RSX_TEXFMT_BC1 || tl.fmt == RSX_TEXFMT_BC2 || tl.fmt == RSX_TEXFMT_BC3)
        && s_dxt_unrot_on()
        && dxt5_is_rotated(vm_base + off, (w + 3) / 4, (h + 3) / 4)) {
        dxt5_unrotate(mapped, pitch, vm_base + off, (w + 3) / 4, (h + 3) / 4);
        _unrot = 1;
        if (getenv("DXTROT_LOG"))
            fprintf(stderr, "[DXTROT] off=%08X %ux%u un-rotated\n", (unsigned)off, w, h);
    }
    /* TEX_DXTDUMP=1: write the guest bytes of large DXT uploads (raw blocks,
     * no header) so they can be decoded offline. */
    /* TEX_DXTDUMP_OFF=<hex>[,...]: only those guest offsets (any size). */
    char dko_[16]; snprintf(dko_, sizeof dko_, "%08X", off);
    if (dxt && getenv("TEX_DXTDUMP") &&
        (getenv("TEX_DXTDUMP_OFF") ? strstr(getenv("TEX_DXTDUMP_OFF"), dko_) != NULL :
         (w >= 1024 || (getenv("TEX_DXTDUMP_SMALL") && (fmt & 0xFF) == 0x88 && w <= 256)))) { static int _dd = 0; if (_dd < 60) { _dd++;
        char pn[128];
        snprintf(pn, sizeof(pn), "dxt_%08X_%ux%u_f%02X_%d.bin", off, w, h, fmt & 0xFF, _dd);
        FILE* f = fopen(pn, "wb");
        if (f) { fwrite(vm_base + off, 1, (size_t)blkrow * blkrows, f); fclose(f);
                 fprintf(stderr, "[TEX_DXTDUMP] %s%c", pn, 10); } } }

    /* The diagnostics below only apply to the linear 8-bit case (Bink video
     * planes); they used to sit inside that branch of the conversion. */
    if (!tl.compressed && tl.bytes_per_texel == 1 && !tl.swizzled) {
        /* MOVIE_FIND=1: when a 640x360 movie plane uploads ZERO, scan a wide
         * guest window for the REAL frame (a 640-wide region with content) so
         * we learn where the video decode actually wrote vs where the texture
         * points -- ends the frame-buffer-address guessing. */
        if (getenv("MOVIE_FIND") && w == 640 && h == 360) {
            extern uint8_t* vm_base;
            const u8* here = vm_base + off;
            u32 hz = 0; for (u32 i=0;i<w*h;i+=137) if (here[i]) { hz=1; break; }
            static int _mf = 0;
            if (!hz && PS3_LOG_FIRST(_mf, 3)) {
                fprintf(stderr, "[movie-find] bound plane ea=0x%X is ZERO; full scan...\n", off);
                /* Scan FULL VRAM + main heap in 0x8000 steps for a 640x360
                 * content block -- NO early cap (the previous found<6 stopped in
                 * the low-VRAM display buffers before ever reaching the movie
                 * region ~0x40E80000). Report the near-plane hits explicitly so
                 * ring-desync (frame present at a DIFFERENT slot) is separable
                 * from decode-never-ran (region entirely zero). */
                struct { u32 lo, hi; const char* tag; } rng[] = {
                    {0x40000000u, 0x41000000u, "VRAM"}, {0x00100000u, 0x10000000u, "MAIN"},
                    {0x48000000u, 0x4A000000u, "BINK"} };  /* Bink working set (handle ~0x4849E760, SPU I/O 0x4847/0x4945) */
                u32 plane_lo = (off > 0x400000u) ? off - 0x400000u : 0;
                u32 plane_hi = off + 0x400000u;
                int found = 0, nearc = 0;
                for (int r = 0; r < (int)(sizeof(rng)/sizeof(rng[0])); r++) {
                    u32 best_a = 0, best_nz = 0; u32 best_span = 0;
                    for (u32 a = rng[r].lo; a + w*h < rng[r].hi; a += 0x8000) {
                        const u8* p = vm_base + a;
                        u32 nz = 0; u8 mn2 = 255, mx2 = 0;
                        for (u32 i = 0; i < w*h; i += 257) { u8 v = p[i]; if (v) nz++; if (v<mn2) mn2=v; if (v>mx2) mx2=v; }
                        u32 span = mx2 - mn2;
                        if (nz > best_nz) { best_nz = nz; best_a = a; best_span = span; }
                        if (nz > 400 && span > 60) {  /* looks like image content */
                            int isnear = (a >= plane_lo && a <= plane_hi);
                            if (isnear) nearc++;
                            if (found < 40)
                                fprintf(stderr, "[movie-find]   CONTENT @0x%08X (%s) nz=%u span=%u%s\n",
                                        a, rng[r].tag, nz, span, isnear ? " <== NEAR bound plane" : "");
                            found++;
                        }
                    }
                    /* Always report the densest block in this range even below the
                     * content threshold -- the MM intro fades in from black, so the
                     * real first frames are low-span and would otherwise be invisible. */
                    fprintf(stderr, "[movie-find]   %s best @0x%08X nz=%u span=%u%s\n",
                            rng[r].tag, best_a, best_nz, best_span,
                            (best_a >= plane_lo && best_a <= plane_hi) ? " <== NEAR bound plane" : "");
                    /* Dump the densest block as a 640x360 grayscale BMP so the
                     * "is this the decoded movie frame" question is answered by
                     * eye. One dump per range per process. */
                    if (best_nz > 400 && best_span > 40) {
                        static int _bd[4] = {0,0,0,0};
                        if (r < 4 && !_bd[r]) { _bd[r] = 1;
                            const u8* sp = vm_base + best_a;
                            char pn[128];
                            snprintf(pn, sizeof(pn), "binkscan_%s_%08X.bmp", rng[r].tag, best_a);
                            FILE* f = fopen(pn, "wb");
                            if (f) {
                                u32 rowb = w*3, rowp = (rowb+3)&~3u, fsz = 54 + rowp*h;
                                u8 hd[54] = {'B','M'};
                                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                                hd[10]=54; hd[14]=40;
                                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                                hd[26]=1; hd[28]=24;
                                fwrite(hd,1,54,f);
                                for (int y=(int)h-1; y>=0; y--) {
                                    const u8* srow = sp + (u64)y*w;
                                    for (u32 x=0;x<w;x++){ u8 px[3]; px[0]=px[1]=px[2]=srow[x]; fwrite(px,1,3,f); }
                                    { u8 z[3]={0,0,0}; fwrite(z,1,rowp-rowb,f); }
                                }
                                fclose(f);
                                fprintf(stderr, "[movie-find]   dumped %s\n", pn);
                            }
                        }
                    }
                }
                fprintf(stderr, "[movie-find]   total=%d near-plane=%d (window 0x%X..0x%X)\n",
                        found, nearc, plane_lo, plane_hi);
                if (!found) fprintf(stderr, "[movie-find]   no 640x360 content block (>thresh) found anywhere\n");
            }
        }
        /* TEX_SAVE=1: also dump wide B8 uploads (Bink video planes are B8 --
         * the Y plane IS the movie frame in grayscale) + a content stat, so
         * "is the decoder producing pixels" is answerable by looking at a BMP. */
        if (getenv("TEX_SAVE") && w >= 256) {
            static int _bs = 0;
            const u8* sp = vm_base + off;
            u32 nz = 0; u8 mn = 255, mx = 0;
            for (u32 i = 0; i < w * h; i += 17) {
                u8 v = sp[i]; if (v) nz++; if (v < mn) mn = v; if (v > mx) mx = v;
            }
            fprintf(stderr, "[TEXB8] off=0x%X %ux%u nz=%u/%u min=%u max=%u\n",
                    off, w, h, nz, (w * h) / 17, mn, mx);
            if (_bs < 8 && mx > mn) { _bs++;
                char pn[128];
                snprintf(pn, sizeof(pn), "texb8_%08X_%ux%u_%d.bmp", off, w, h, _bs);
                FILE* f = fopen(pn, "wb");
                if (f) {
                    u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                    u32 fsz = 54 + rowp * h;
                    u8 hd[54] = {'B','M'};
                    hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                    hd[10]=54; hd[14]=40;
                    hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                    hd[26]=1; hd[28]=24;
                    fwrite(hd, 1, 54, f);
                    for (int y = (int)h - 1; y >= 0; y--) {
                        const u8* srow = sp + (u64)y * w;
                        for (u32 x = 0; x < w; x++) {
                            u8 px[3]; px[0]=px[1]=px[2]=srow[x];
                            fwrite(px, 1, 3, f);
                        }
                        { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                    }
                    fclose(f);
                    fprintf(stderr, "[TEX_SAVE] %s\n", pn);
                }
            }
        }
    }
    /* TEX_SAVE=1: dump the first few converted ARGB uploads as BMPs (rgb +
     * alpha channel separately) -- ground-truth for "is the guest texture
     * wrong or is the sampling wrong" questions (wave's hue palette). */
    if (argb && _f + 1 == _nfaces && getenv("TEX_SAVE")) { static int _ts = 0; if (_ts < 8) { _ts++;
        /* For a cube, write every face: the point of the dump is to check the
         * assumed 6-face layout against the game's cubemap art. */
        for (u32 _face = 0; _face < _nfaces; _face++)
        for (int pass = 0; pass < 2; pass++) {
            char pn[128];
            if (_nfaces > 1)
                snprintf(pn, sizeof(pn), "cube_%08X_%ux%u_f%u_%s.bmp", _off0, w, h,
                         _face, pass ? "a" : "rgb");
            else
                snprintf(pn, sizeof(pn), "tex_%08X_%ux%u_%s.bmp", off, w, h,
                     pass ? "a" : "rgb");
            FILE* f = fopen(pn, "wb");
            if (f) {
                u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                u32 fsz = 54 + rowp * h;
                u8 hd[54] = {'B','M'};
                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                hd[10]=54; hd[14]=40;
                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                hd[26]=1; hd[28]=24;
                fwrite(hd, 1, 54, f);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = _map0 + (u64)_face * pitch * _face_rows
                                     + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        u8 px[3];
                        if (pass) { px[0]=px[1]=px[2]=srow[x*4+3]; }
                        else { px[0]=srow[x*4+2]; px[1]=srow[x*4+1]; px[2]=srow[x*4+0]; }
                        fwrite(px, 1, 3, f);
                    }
                    { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                }
                fclose(f);
                fprintf(stderr, "[TEX_SAVE] %s\n", pn);
            }
        }
    } }
    /* TEX_AVGDBG=1: one line per distinct bound texture offset with its average
     * source colour. duck.tga is overwhelmingly yellow (avg ~243,191,23), so this
     * says whether the duck's image is bound at all -- and if it is, the duck is
     * being drawn somewhere and the question is where, not whether. */
    { static int avgd = -1;
      if (avgd < 0) { const char* e = getenv("TEX_AVGDBG"); avgd = e ? atoi(e) : 0; }
      if (avgd && !dxt && bpp == 4) {
        static u32 seen[64]; static int nseen = 0;
        int known = 0;
        for (int i2 = 0; i2 < nseen; i2++) if (seen[i2] == off) { known = 1; break; }
        if (!known && nseen < 64) {
            seen[nseen++] = off;
            /* Report the source as R,G,B,A -- the layout TEX_RGBA uploads (PSGL
             * writes GL_RGBA/UNSIGNED_INT_8_8_8_8, so bytes land R,G,B,A). Alpha
             * matters as much as colour here: a blended surface whose alpha is a
             * flat 255 renders opaque no matter how correct the blend state is. */
            u64 sr = 0, sg = 0, sb = 0, sa = 0; u32 cnt = 0, amin = 255, amax = 0;
            for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
                const u8* q = vm_base + off + i2;
                sr += q[0]; sg += q[1]; sb += q[2]; sa += q[3]; cnt++;
                if (q[3] < amin) amin = q[3];
                if (q[3] > amax) amax = q[3];
            }
            if (cnt) fprintf(stderr, "[TEXAVG] raw=0x%08X %4ux%-4u fmt=0x%02X"
                                     " avgRGBA=(%3u,%3u,%3u,%3u) alpha[%u..%u]%c",
                             key_off, w, h, fmt, (u32)(sr/cnt), (u32)(sg/cnt),
                             (u32)(sb/cnt), (u32)(sa/cnt), amin, amax, 10);
        }
      } }
    /* Content-identify the duck's texture so filters can say "duck". */
    if (!dxt && bpp == 4 && w == 512 && h == 512 && s_duck_raw != key_off) {
        u64 ar = 0, ag = 0, ab = 0; u32 n = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 211) {
            const u8* q = vm_base + off + i2;
            ar += q[0]; ag += q[1]; ab += q[2]; n++;
        }
        if (n && ar/n > 200 && ag/n > 140 && ab/n < 90) {
            s_duck_off = key_off;
            { static u32 last = 0; if (last != key_off) { last = key_off;
                fprintf(stderr, "[DUCKTEX] resolved=0x%08X identified by content%c", key_off, 10); } }
        }
    }
    /* TEX_HILITE=1: paint the duck's texture pure red. duck.tga is overwhelmingly
     * yellow (avg 243,191,23); with the R,G,B,A source order that is bytes
     * s[0] high, s[1] mid, s[2] low. Flooding it with an unmistakable colour
     * answers "where on screen is the duck drawn" directly, which neither the
     * vertex data nor a pixel count can. Diagnostic only. */
    { static int hil = -1;
      if (hil < 0) { const char* e = getenv("TEX_HILITE"); hil = e ? atoi(e) : 0; }
      if (hil && !dxt && bpp == 4 && w == 512 && h == 512) {
        u64 sr = 0, sg = 0, sb = 0; u32 cnt = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
            const u8* q = vm_base + off + i2;
            sr += q[0]; sg += q[1]; sb += q[2]; cnt++;
        }
        if (cnt) {
            u32 ar = (u32)(sr/cnt), ag = (u32)(sg/cnt), ab = (u32)(sb/cnt);
            if (ar > 200 && ag > 140 && ab < 90) {
                for (u32 y = 0; y < h; y++) {
                    u8* drow = (u8*)mapped + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                        drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                    }
                }
                { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
                    fprintf(stderr, "[TEXHILITE] duck texture off=0x%08X avg=(%u,%u,%u) -> red%c",
                            off, ar, ag, ab, 10); }
            }
        }
      } }
    /* TEX_MARKEMPTY=1: paint any texture whose guest source is entirely zero a
     * flat magenta instead of uploading the empty bytes. An unresolved texture
     * and a legitimately black surface are indistinguishable on screen, so this
     * says WHICH geometry is missing its image -- diagnostic only. */
    { static int mark = -1;
      if (mark < 0) { const char* e = getenv("TEX_MARKEMPTY"); mark = e ? atoi(e) : 0; }
      if (mark && !dxt) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i2 = 0; i2 < sz && i2 < 0x40000u; i2 += 61) if (vm_base[off + i2]) nz++;
        if (!nz) {
            for (u32 y = 0; y < h; y++) {
                u8* drow = (u8*)mapped + (u64)y * pitch;
                for (u32 x = 0; x < w; x++) {
                    /* Pure RED. Magenta collided with this title's wall tint,
                     * so the marker was indistinguishable from real geometry. */
                    drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                    drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                }
            }
            { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
                fprintf(stderr, "[TEXEMPTY] off=0x%08X %ux%u fmt=0x%02X -> magenta%c",
                        off, w, h, fmt, 10); }
        }
      } }
    }   /* end per-face conversion */
    off = _off0; mapped = _map0;
    { static int dcs = -1;
      if (dcs < 0) { const char* e = getenv("TEX_DUMPCS"); dcs = e ? atoi(e) : 0; }
      if (dcs && !cube) {
          if (!_rhash) _rhash = tex_csum(vm_base + off, dxt ? (blkrow * blkrows) : (w * h * bpp), 1) | 1u;
          tex_dump_dds(_rhash, fmt, w, h, _map0, pitch, dxfmt, dxt ? blkrows : h);
      } }
    for (u32 m = 1; m < nlv; m++)
        for (u32 _f = 0; _f < _nfaces; _f++)
            rsx_texture_decode(_map0 + mip_at[m][_f], (lv[m].tl.dst_row_bytes + 255) & ~255u,
                               vm_base + _off0 + _f * _face_bytes + lv[m].offset,
                               lv[m].w, lv[m].h, &lv[m].tl, rsx_texture_argb_is_rgba());
    /* Mips of an un-rotated level 0 are rotated the same way. Small levels
     * are too few blocks to score, so they follow level 0. */
    if (_unrot)
        for (u32 m = 1; m < nlv; m++) {
            u32 bw = (lv[m].w + 3) / 4, bh = (lv[m].h + 3) / 4, N = bw * bh;
            if (N < 4 || (N & (N - 1))) continue;
            const u8* src = vm_base + _off0 + lv[m].offset;
            if (N >= 64 && !dxt5_is_rotated(src, bw, bh)) continue;
            dxt5_unrotate(_map0 + mip_at[m][0], (lv[m].tl.dst_row_bytes + 255) & ~255u, src, bw, bh);
        }
    if (up_res == t->up) t->up->lpVtbl->Unmap(t->up, 0, NULL);
    const double _u4 = perf_on() ? perf_now() : 0.0;
    if (perf_on()) { s_tu_dec += _u4 - _u3; s_tu_b += up_bytes; }

    if (!fresh) {   /* reused resource: PSR -> COPY_DEST first */
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = t->res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = up_res; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format   = dxfmt;
    src.PlacedFootprint.Footprint.Width    = w;
    src.PlacedFootprint.Footprint.Height   = h;
    src.PlacedFootprint.Footprint.Depth    = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    for (u32 _f = 0; _f < _nfaces; _f++) {
        dst.SubresourceIndex        = _f * nlv;   /* cube face = array slice */
        src.PlacedFootprint.Offset  = up_base + (u64)_f * pitch * _face_rows;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
    }
    for (u32 m = 1; m < nlv; m++) {
        /* A block-compressed footprint is whole blocks even below 4x4. */
        src.PlacedFootprint.Footprint.Width    = dxt ? ((lv[m].w + 3) & ~3u) : lv[m].w;
        src.PlacedFootprint.Footprint.Height   = dxt ? ((lv[m].h + 3) & ~3u) : lv[m].h;
        src.PlacedFootprint.Footprint.RowPitch = (lv[m].tl.dst_row_bytes + 255) & ~255u;
        for (u32 _f = 0; _f < _nfaces; _f++) {
            dst.SubresourceIndex       = m + _f * nlv;
            src.PlacedFootprint.Offset = up_base + mip_at[m][_f];
            s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        }
    }
    {
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    t->off = off; t->key = key_off; t->w = w; t->h = h; t->fmt = fmt;
    t->cube = cube; t->mips = nlv; t->used = 1;
    t->isrepl = 0; t->rcand = _rcand; t->rvar = _rcand ? tex_repl_key() : 0;
    { u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
      t->csum = TEX_CSUM(vm_base + off, nb); t->stable = 0; t->checked = (u64)s_d3d.frame_count; }
    #undef TEX_CSUM
    if (film_i >= 0) { if (film_src != vm_base + off) t->csum ^= 1u;   /* guest memory holds another picture: look again next frame */
        rsx_film_log(film_i, film_src, film_seq, w, h, (u64)s_d3d.frame_count); }
    if (perf_on()) s_tu_tail += perf_now() - _u4;
    return slot;
}

/* ---------------------------------------------------------------------------
 * Render-to-texture: offscreen RT pool.
 *
 * Draws/clears targeting a non-display surface (SET_SURFACE_COLOR_xOFFSET
 * not registered via cellGcmSetDisplayBuffer) render into a pooled RGBA8
 * texture keyed by the surface's resolved vm offset; a later draw binding a
 * texture at that offset samples the RT directly instead of guest memory.
 * RGBA8 for every RT (even half-float guest surfaces) keeps the existing
 * PSO/RTV formats -- values clamp to [0,1], which demosaic's RGB data fits.
 * -----------------------------------------------------------------------*/

/* Snapshot the VP constant bank + viewport epilogue for one draw into its
 * vp_cb slot. Runs at record time so every draw keeps the constants that
 * were live when the guest issued it. */
void rsx_host_hud_scale(float* sx, float* sy);   /* below, with the host overlays */
static volatile LONG s_msh_rframe;   /* frames as recorded, see "HUD placement" below */
/* Are the 2D draws the race HUD (driving), whose pieces go to the screen edges, or a
 * menu (front end, pause, results), which stays together? One answer per frame, so a
 * screen is never placed half one way and half the other. HUD_MENU_PIN=1: always pin
 * (before GitHub issue 36). */
volatile unsigned long long rsx_split_view_ms;   /* when the game last set up a split-screen view (src/main.cpp) */
volatile int rsx_split_view_layout;              /* 2: halves, 4: quarters */
/* 0: together, 1: each draw to its edge, 2: a split-screen race, by player (ms_hud_place) */
static int hud_pin_edges(void)
{
    extern int (*volatile cellPad_host_ui_state)(void);   /* cellPad_ui.h: 0 = driving */
    static int old = -1, pin = 1; static LONG fr = -1;
    if (old < 0) { const char* e = getenv("HUD_MENU_PIN"); old = e && *e == '1'; }
    if (old) return 1;
    if (fr != s_msh_rframe) { fr = s_msh_rframe; pin = !cellPad_host_ui_state || cellPad_host_ui_state() == 0;
        if (pin && rsx_split_view_ms && GetTickCount64() - rsx_split_view_ms < 1000) pin = 2; }
    return pin;
}
#include "../input/cellPad_ui.h"   /* MS_SPLIT_EXTRAS */
int rsx_multiscreen_layout(void);   /* rsx_multiscreen.inc, included further down */
static void ms_menu_expand(void);   /* rsx_multiscreen.inc */
int rsx_multiscreen_shared(int p);  /* rsx_multiscreen.inc */
float rsx_multiscreen_aspect(int p);
/* ---- 2P split screen on several monitors: HUD placement (vp_record_cb) ----
 * Each player's half (640x720) fills a 16:9 monitor, twice as wide, so each HUD
 * element is drawn half as wide and pinned to the edge of its half it sits nearer
 * (or kept centred in the middle), as the HUD is placed on a wide window.
 * The game builds one element (Lap/Pos with its bar) from several draws, and one
 * draw can hold several elements, so elements are found per frame over all its HUD
 * quads: quads that touch are one element. The layout hardly moves from frame to
 * frame, so each frame is placed with the elements found in the frame before; a
 * quad that is in none of them is placed on its own. Coordinates: x over the whole
 * frame, -1..1 (a half-viewport draw maps into its half). */
enum { MSH_Q = 2048 };
typedef struct { float x0, x1, y0, y1; int whole; } MsBox;   /* whole: drawn over the whole frame */
static MsBox s_msh_cur[MSH_Q], s_msh_el[MSH_Q];
static int s_msh_ncur, s_msh_nel;
static unsigned long long s_msh_frame = ~0ull;
/* Frames as recorded (render_frame, on the thread that records the HUD draws).
 * s_d3d.frame_count moves on the render thread, mid-way through recording the next
 * frame's HUD, which split one frame's elements in two and pulled a panel apart. */
/* s_msh_rframe is declared above hud_pin_edges. */
static SRWLOCK s_msh_lock = SRWLOCK_INIT;
static void msh_cluster(void)   /* s_msh_cur -> s_msh_el; caller holds the lock */
{
    static int par[MSH_Q], bar[MSH_Q];
    const int n = s_msh_ncur;
    for (int a = 0; a < n; a++) par[a] = a;
    /* A banner across a player's half ("WRONG WAY", "Player 1") is an element of its own
     * with what lies on it: it is near everything else, and joined to it the whole HUD
     * became one element as wide as the view, which then was not placed at all. */
    int nb = 0, bq[16];
    for (int a = 0; a < n && nb < 16; a++) {
        const MsBox* A = &s_msh_cur[a]; const float w = A->x1 - A->x0;
        if (!A->whole && w >= 0.75f && w < 1.8f && A->y1 - A->y0 < 0.6f) bq[nb++] = a;
    }
    for (int a = 0; a < n && nb; a++) {
        const MsBox* A = &s_msh_cur[a]; const float mx = 0.5f * (A->x0 + A->x1), my = 0.5f * (A->y0 + A->y1);
        bar[a] = 0;
        for (int k = 0; k < nb && !A->whole; k++) { const MsBox* W = &s_msh_cur[bq[k]];
            if (mx >= W->x0 && mx <= W->x1 && my >= W->y0 && my <= W->y1) { bar[a] = k + 1; break; } }
    }
    const float gx = 0.015f, gy = 0.03f;
    for (int a = 0; a < n; a++) for (int b = a + 1; b < n; b++) {
        const MsBox* A = &s_msh_cur[a]; const MsBox* B = &s_msh_cur[b];
        if (nb && bar[a] != bar[b]) continue;
        if (B->x0 > A->x1 + gx || A->x0 > B->x1 + gx || B->y0 > A->y1 + gy || A->y0 > B->y1 + gy) continue;
        /* Two players' elements can touch at the divider; only a draw over the whole
         * frame (a centred prompt) may join across it. */
        if ((A->x1 <= 0.0f) != (B->x1 <= 0.0f) && !(A->whole && B->whole)) continue;
        /* Nothing joins a draw across the whole frame (fades) or a line (the dividers,
         * drawn as four half lines from the centre): the 4-player "Press X to Skip" and
         * countdown touched the dividers and became one element as big as the frame,
         * which msh_cut leaves where it is. */
        if (A->x1 - A->x0 >= 1.8f || A->y1 - A->y0 >= 1.8f || B->x1 - B->x0 >= 1.8f || B->y1 - B->y0 >= 1.8f) continue;
        if (A->x1 - A->x0 < 0.01f || A->y1 - A->y0 < 0.01f || B->x1 - B->x0 < 0.01f || B->y1 - B->y0 < 0.01f) continue;
        int ra = a; while (par[ra] != ra) ra = par[ra];
        int rb = b; while (par[rb] != rb) rb = par[rb];
        if (ra != rb) { if (ra < rb) par[rb] = ra; else par[ra] = rb; }
    }
    int map[MSH_Q]; s_msh_nel = 0;
    for (int a = 0; a < n; a++) {
        int r = a; while (par[r] != r) r = par[r];
        if (r == a) { map[a] = s_msh_nel; s_msh_el[s_msh_nel++] = s_msh_cur[a]; }
    }
    for (int a = 0; a < n; a++) {
        int r = a; while (par[r] != r) r = par[r];
        MsBox* E = &s_msh_el[map[r]]; const MsBox* Q = &s_msh_cur[a];
        if (Q->x0 < E->x0) E->x0 = Q->x0; if (Q->x1 > E->x1) E->x1 = Q->x1;
        if (Q->y0 < E->y0) E->y0 = Q->y0; if (Q->y1 > E->y1) E->y1 = Q->y1;
    }
    s_msh_ncur = 0;
}
/* Offset (in the half's own -1..1) for an element spanning [mn, mx] of the whole frame. */
/* half: the half a player's own draw is in (-0.5/0.5), 0 for a draw over the whole frame. An
 * element of one player's can reach a little past the seam (player 2's "Reset To Track"
 * starts left of it), which is still that player's. */
static int msh_pin(float mn, float mx, float tall, float half, float* c, float* off)
{
    *c = half != 0.0f ? half : mx <= 0.01f ? -0.5f : mn >= -0.01f ? 0.5f : 2.0f;
    if (*c == 2.0f) return 0;                                    /* over both halves */
    const float umn = 2.0f * (mn - *c), umx = 2.0f * (mx - *c);
    /* A backdrop over the half: as tall as it too, or right across it. A banner that nearly
     * is (WRONG WAY: -0.96..0.90) keeps its shape like the rest. */
    if (umn <= -0.9f && umx >= 0.9f && (tall >= 1.8f || (umn <= -0.99f && umx >= 0.99f))) return 0;
    const float dl = umn + 1.0f, dr = 1.0f - umx;
    *off = fabsf(dl - dr) < 0.15f ? 0.0f : dl < dr ? -0.5f : 0.5f;
    return 1;
}
/* An element drawn over the whole frame that a divider cuts (the cutscenes' centred
 * "Press RT to Skip"): moved whole into player 1's part, the same place and size
 * there, so player 1's monitor shows it as on one screen. Things over nearly the
 * whole frame (fades, the dividers, backdrops) stay. layout 2: halves, 4: quarters. */
static int msh_cut(int layout, const MsBox* E)
{
    if (E->x1 - E->x0 >= 1.8f || E->y1 - E->y0 >= 1.8f) return 0;
    if (E->x1 - E->x0 < 0.01f || E->y1 - E->y0 < 0.01f) return 0;   /* a divider */
    const int cx = E->x0 < -0.01f && E->x1 > 0.01f;
    const int cy = layout == 4 && E->y0 < -0.01f && E->y1 > 0.01f;
    return cx || cy;
}
/* one > 0: all views share one window wider than the frame (its shape / 2); hy: the
 * middle of a quarter's viewport in y, 0 for a full-height one. */
/* The results page in split screen: its title and button bar lie over the whole frame (repeated
 * in every view, ms_menu_expand), each player's banner in its half. Set when a draw of the
 * first kind is seen; the banner is then kept together, about the middle of the view. */
static unsigned long long s_ms_results_at;
static int ms_results_on(void) { return s_ms_results_at && (unsigned long long)s_msh_rframe - s_ms_results_at < 3; }
/* Results page: the players' "Race Over, You finished .." banners are drawn over the whole
 * frame, each in its player's part of it, in the same draws as the title and buttons. A
 * player's screen shows that player's banner only, in the middle: a draw with banner pieces
 * gets a copy of its vertices per view, in which the others' pieces are folded to a point.
 * A banner's art is a picture as large as the frame, moved to its place: that tells whose it is
 * and how far to move it back. Text goes by the part its middle lies in, and only while the
 * frame before had two banners or more. */
typedef struct { float cx[4], cy[4]; int big[4]; } MsBanners;
static void ms_results_split(D3D12DrawRecord* dr, u8* vb, u32 vst, int layout)
{
    const u32 nq = dr->vertex_count / 4, bytes = dr->vertex_count * vst;
    if (dr->vertex_count % 4 || !nq || nq > MSH_Q) return;
    static signed char own[MSH_Q];
    static MsBanners cur, prev; static LONG at = -1;
    if (at != s_msh_rframe) {
        if (at + 1 == s_msh_rframe) prev = cur; else memset(&prev, 0, sizeof prev);
        at = s_msh_rframe; memset(&cur, 0, sizeof cur);
    }
    const int split = prev.big[0] + prev.big[1] + prev.big[2] + prev.big[3] >= 2;
    static int lg = -1; if (lg < 0) lg = getenv("MS_HUD_LOG") ? 1 : 0;
    int any = 0;
    for (u32 q = 0; q < nq; q++) {
        MsBox b = { 1e30f, -1e30f, 1e30f, -1e30f };
        for (u32 v = q * 4; v < q * 4 + 4; v++) {
            const float* f = (const float*)(vb + (u64)v * vst);
            const float w = f[3] != 0.0f ? f[3] : 1.0f, x = f[0] / w, y = f[1] / w;
            if (x < b.x0) b.x0 = x; if (x > b.x1) b.x1 = x; if (y < b.y0) b.y0 = y; if (y > b.y1) b.y1 = y;
        }
        const float xc = 0.5f * (b.x0 + b.x1), yc = 0.5f * (b.y0 + b.y1), bw = b.x1 - b.x0, bh = b.y1 - b.y0;
        if (lg && at % 60 == 0) fprintf(stderr, "[msres] f=%ld vc=%u q=%u x %.3f..%.3f y %.3f..%.3f split=%d\n", (long)at, dr->vertex_count, q, b.x0, b.x1, b.y0, b.y1, split);
        own[q] = -1;
        const int o = (xc > 0.0f) + (layout == 4 && yc < 0.0f ? 2 : 0);
        if (bw > 1.2f && bh > 1.2f && bw < 2.2f && fabsf(xc) > 0.2f) { cur.big[o] = 1; cur.cx[o] = xc; cur.cy[o] = yc; }
        else if (yc > 0.68f || yc < -0.68f || bw > 1.2f || bh > 1.2f) continue;   /* the title, the buttons, a fade */
        if (split) { own[q] = (signed char)o; any = 1; }
    }
    const int nv = layout == 4 ? 4 : 2;
    if (!any || (u64)t_batch->vp_vb_offset + (u64)bytes * (u32)(nv - 1) > VP_VB_BYTES) return;
    u8* const base = (u8*)s_d3d.vp_vb_mapped + (u64)t_batch->vp_parity * VP_VB_BYTES;
    for (int p = nv; p-- > 0;) {                                     /* view 0 last, in place */
        u8* to = vb;
        dr->mdvb[p] = dr->vb_byte_offset;
        if (p) { dr->mdvb[p] = t_batch->vp_vb_offset; to = base + t_batch->vp_vb_offset; t_batch->vp_vb_offset += bytes; memcpy(to, vb, bytes); }
        const float dx = prev.big[p] ? -prev.cx[p] : 0.0f, dy = prev.big[p] ? 0.08f - prev.cy[p] : 0.0f;
        for (u32 q = 0; q < nq; q++) {
            if (own[q] < 0) continue;
            for (u32 v = q * 4; v < q * 4 + 4; v++) {
                float* f = (float*)(to + (u64)v * vst);
                const float w = f[3] != 0.0f ? f[3] : 1.0f;
                if (own[q] == p) { f[0] += dx * w; f[1] += dy * w; }
                else { f[0] = f[1] = -2.0f * w; }
            }
        }
    }
    dr->mdup = 1;
}
static void ms_hud_place(u8* vb, u32 vst, u32 nv, float hc, int vp_half, int layout, float one, float hy)
{
    if (nv % 4 || !nv) return;
    const u32 nq = nv / 4;
    AcquireSRWLockExclusive(&s_msh_lock);
    if (s_msh_frame != (unsigned long long)s_msh_rframe) { s_msh_frame = (unsigned long long)s_msh_rframe; msh_cluster(); }
    for (u32 q = 0; q < nq; q++) {
        MsBox b = { 1e30f, -1e30f, 1e30f, -1e30f };
        for (u32 v = q * 4; v < q * 4 + 4; v++) {
            const float* p = (const float*)(vb + (u64)v * vst);
            const float w = p[3] != 0.0f ? p[3] : 1.0f;
            float x = p[0] / w, y = p[1] / w;
            if (vp_half) x = hc + x * 0.5f;
            if (hy != 0.0f) y = hy + y * 0.5f;
            if (x < b.x0) b.x0 = x; if (x > b.x1) b.x1 = x;
            if (y < b.y0) b.y0 = y; if (y > b.y1) b.y1 = y;
        }
        b.whole = !vp_half;
        { static int tl = -1; if (tl < 0) tl = getenv("MS_THIN_LOG") ? 300 : 0;   /* dev: thin quads (divider lines) */
          if (tl > 0 && (b.x1 - b.x0 < 0.02f || b.y1 - b.y0 < 0.02f)) { tl--;
              fprintf(stderr, "[msthin] f=%llu half=%d hc=%.2f box x %.4f..%.4f y %.4f..%.4f\n", (unsigned long long)s_d3d.frame_count, vp_half, hc, b.x0, b.x1, b.y0, b.y1); } }
        if (s_msh_ncur < MSH_Q) s_msh_cur[s_msh_ncur++] = b;
        /* The element from the frame before that holds this quad's centre. */
        const float mxq = 0.5f * (b.x0 + b.x1), myq = 0.5f * (b.y0 + b.y1);
        float mn = b.x0, mx = b.x1, ea = 1e30f;
        MsBox first;
        const MsBox* el = NULL;      /* the smallest one: a banner or fade can lie over others */
        for (int e = 0; e < s_msh_nel; e++) {
            const MsBox* E = &s_msh_el[e];
            if (E->x1 - E->x0 < 0.01f || E->y1 - E->y0 < 0.01f) continue;   /* a divider line, not a home for text */
            if (mxq >= E->x0 && mxq <= E->x1 && myq >= E->y0 && myq <= E->y1 &&
                b.x1 - b.x0 <= E->x1 - E->x0 + 0.02f) {
                const float ar = (E->x1 - E->x0) * (E->y1 - E->y0);
                if (ar < ea) { ea = ar; mn = E->x0; mx = E->x1; el = E; } }
        }
        /* Its first frame: no element yet, so the text goes with the bar it lies on, drawn
         * just before it (each letter placed alone was spread across the view for a frame). */
        if (!el) for (int e = 0; e < s_msh_ncur - 1; e++) {
            const MsBox* E = &s_msh_cur[e];
            if (E->whole != b.whole || E->x1 - E->x0 < 0.01f || E->y1 - E->y0 < 0.01f || E->y1 - E->y0 >= 1.8f || E->x1 - E->x0 >= 1.8f) continue;
            if (mxq >= E->x0 && mxq <= E->x1 && myq >= E->y0 && myq <= E->y1 && b.x1 - b.x0 <= E->x1 - E->x0 &&
                (!el || (E->x1 - E->x0) * (E->y1 - E->y0) > (first.x1 - first.x0) * (first.y1 - first.y0))) { first = *E; el = &first; mn = E->x0; mx = E->x1; }
        }
        /* A divider line (the quad's own box: its centre can fall inside a bigger element,
         * the countdown's full-frame fade, which would move it into player 1's view)
         * stays on the seam between the views. */
        if (!vp_half && ((b.x1 - b.x0 < 0.01f && b.y1 - b.y0 > 0.5f) || (b.y1 - b.y0 < 0.01f && b.x1 - b.x0 > 0.5f))) continue;
        /* One window: what lies across the middle keeps its shape about the middle. */
        if (one > 0.0f && !vp_half && mn < -0.01f && mx > 0.01f) {
            if (mx - mn >= 1.8f) continue;                          /* a fade or backdrop */
            const float f = 0.5f * (float)s_d3d.width / (float)s_d3d.height / one;
            for (u32 v = q * 4; v < q * 4 + 4; v++) ((float*)(vb + (u64)v * vst))[0] *= f;
            continue;
        }
        if (one <= 0.0f && !vp_half && msh_cut(layout, el ? el : &b)) {
            /* Into player 1's part: x -1..1 -> -1..0; with quarters also y -1..1 -> 0..1.
             * A wide one (4 players' "Press X to Skip", across the middle between the
             * views) goes to the bottom of player 1's view, off its "Player 1" banner;
             * a small one (the countdown) stays in the middle. */
            const MsBox* E = el ? el : &b;
            const float dy = layout == 4 && E->x1 - E->x0 > 0.5f ? 0.06f - (0.5f + 0.5f * E->y0) : 0.0f;
            for (u32 v = q * 4; v < q * 4 + 4; v++) {
                float* p = (float*)(vb + (u64)v * vst);
                const float w = p[3] != 0.0f ? p[3] : 1.0f;
                p[0] = (-0.5f + 0.5f * (p[0] / w)) * w;
                if (layout == 4) p[1] = (0.5f + 0.5f * (p[1] / w) + dy) * w;
            }
            continue;
        }
        if (layout != 2 && one <= 0.0f) continue;                                  /* quarters are 16:9 already */
        /* A divider (a line down the middle, drawn during the countdown) stays on the
         * seam no screen shows; pinned to a half it showed down player 1's view. */
        { const MsBox* E = el ? el : &b;
          if ((E->x1 - E->x0 < 0.01f && E->y1 - E->y0 > 0.5f) || (E->y1 - E->y0 < 0.01f && E->x1 - E->x0 > 0.5f)) continue; }
        float c, off;
        if (vp_half && one <= 0.0f && ms_results_on()) {
            if (b.x1 - b.x0 >= 0.98f) continue;                      /* a backdrop over the view */
            c = hc; off = 0.0f;
        }
        else if (!msh_pin(mn, mx, el ? el->y1 - el->y0 : b.y1 - b.y0, vp_half ? hc : 0.0f, &c, &off)) continue;
        /* The half (8:9 of the frame) fills a monitor of shape S (rsx_multiscreen_aspect):
         * an element keeps its shape at width x own / S in the half's own x (0.5 on
         * 16:9). On a screen narrower than the half itself it keeps its width and is
         * squeezed in height instead, about the edge it sits near or the middle. */
        const float own = 0.5f * (float)s_d3d.width / (float)(s_d3d.height ? s_d3d.height : 1);
        const float S = one > 0.0f ? one : rsx_multiscreen_aspect(c > 0.0f ? 1 : 0);
        float fx = S > 0.0f ? own / S : 0.5f, fy = 1.0f;
        if (fx > 1.0f) { fy = 1.0f / fx; fx = 1.0f; }
        const float offs = off * (1.0f - fx) * 2.0f;                 /* toward its edge, as on 16:9 */
        float ya = 0.0f;
        if (fy < 1.0f) {
            float y0 = 1e30f, y1 = -1e30f;
            for (u32 v = q * 4; v < q * 4 + 4; v++) {
                const float* p = (const float*)(vb + (u64)v * vst);
                const float w = p[3] != 0.0f ? p[3] : 1.0f, y = p[1] / w;
                if (y < y0) y0 = y; if (y > y1) y1 = y;
            }
            const float yc = 0.5f * (y0 + y1);
            ya = yc > 0.33f ? 1.0f : yc < -0.33f ? -1.0f : 0.0f;
        }
        for (u32 v = q * 4; v < q * 4 + 4; v++) {
            float* p = (float*)(vb + (u64)v * vst);
            const float w = p[3] != 0.0f ? p[3] : 1.0f;
            float x = p[0] / w;
            if (vp_half) x = hc + x * 0.5f;                       /* into whole-frame x */
            const float u = 2.0f * (x - c);                         /* the half's own x */
            float x2 = c + (fx * u + offs) * 0.5f;
            if (vp_half) x2 = (x2 - hc) * 2.0f;                     /* back to the draw's own x */
            p[0] = x2 * w;
            if (fy < 1.0f) p[1] = (ya + (p[1] / w - ya) * fy) * w;
        }
    }
    ReleaseSRWLockExclusive(&s_msh_lock);
}

static void vp_record_cb(u32 slot, int vs_idx, const D3D12DrawRecord* dr)
{
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!s_d3d.vp_cb_mapped || !st || slot >= MAX_DRAWS) return;
    /* FP texcoord scale (b1): 1/size for UNnormalized textures (fmt bit
     * 0x40 -- wave samples everything in texel space), 1.0 otherwise. */
    if (s_d3d.vp_fpcb_mapped) {
        float* ts = (float*)((char*)s_d3d.vp_fpcb_mapped
            + ((u64)t_batch->vp_parity * MAX_DRAWS + slot) * VP_FPCB_STRIDE);
        for (int _u = 0; _u < 4; _u++) {
            float sx = 1.0f, sy = 1.0f;
            if (dr && dr->tex[_u].set && (dr->tex[_u].fmt & 0x40) &&
                dr->tex[_u].w && dr->tex[_u].h) {
                sx = 1.0f / (float)dr->tex[_u].w;
                sy = 1.0f / (float)dr->tex[_u].h;
            }
            ts[_u*4+0] = sx; ts[_u*4+1] = sy; ts[_u*4+2] = 1.0f; ts[_u*4+3] = 1.0f;   /* zw = unit _u+4 */
        }
        /* rsx_alphatest (b1[4]): x=enable, y=ref/255, z=func-0x200. D3D12
         * has no fixed alpha test; guest FPs discard on it dynamically
         * (wave's colour wheel is a disc via alpha test -- without it the
         * palette drew as an opaque square). */
        if (dr && !env_on("NO_ALPHATEST", &s_env_noalphatest)) {
            { static int _at = 0;
              if (((dr->alpha_ctl >> 16) & 1u) && PS3_LOG_FIRST(_at, 4))
                  printf("[ALPHATEST] enable func=%u ref=%u\n",
                         (dr->alpha_ctl >> 8) & 0xFFu, dr->alpha_ctl & 0xFFu); }
            ts[16] = (float)((dr->alpha_ctl >> 16) & 1u);
            ts[17] = (float)(dr->alpha_ctl & 0xFFu) / 255.0f;
            ts[18] = (float)((dr->alpha_ctl >> 8) & 0x07u);
            ts[19] = 0.0f;
        } else {
            ts[16] = 0.0f; ts[17] = 0.0f; ts[18] = 7.0f; ts[19] = 0.0f;
        }
        /* FP_OPID: the unused rsx_alphatest.w carries the draw's op index. */
        { static int _op = -1; if (_op < 0) _op = getenv("FP_OPID") ? 1 : 0;
          if (_op) ts[19] = (float)slot; }

        float fp_alpha[4];
        /* fp_alpha: WPOS window convention, as rsx_draw_engine.c fills it.
         * y = window height when the origin is BOTTOM (0 = top), z = -0.5 for
         * INTEGER pixel centres. WPOS_FLIP=0 leaves it 0 (the old behaviour). */
        { static int wf = -1; if (wf < 0) { const char* e = getenv("WPOS_FLIP"); wf = e ? atoi(e) : 1; }
          const u32 win = dr ? dr->shader_window : 0;
          fp_alpha[0] = 0.0f;
          /* The register's height goes stale: MotorStorm leaves 360 from a 640x360
           * pass when the 1273x716 decal draws, and the decal's own UV constants
           * assume 716. Flip against the draw's target height instead. */
          const float wh = (dr && dr->rt_h) ? (float)dr->rt_h
                         : (dr && dr->vp_h) ? (float)(dr->vp_y + dr->vp_h)
                         : (float)(win & 0xFFFu);
          fp_alpha[1] = (wf && ((win >> 12) & 0xFu)) ? wh : 0.0f;
          fp_alpha[2] = (wf && ((win >> 16) & 0xFu)) ? -0.5f : 0.0f;
          /* w: translucent draw (blend on, depth test on, depth write off), the
           * particles. They keep their real shadow term, as on the console (dust
           * is dark in shade); PART_SHADOW=0 makes it lit (see fp_shadow_helper). */
          { static int ps = -1; if (ps < 0) { const char* e = getenv("PART_SHADOW"); ps = e ? atoi(e) : 1; }
            /* Particles only: straight-alpha colour source (SRC_ALPHA). Premultiplied
       * ground decal layers (src ONE, key 0x01261185) must keep their shadows,
       * else they show as pale patches (Kanaloa Bay sign). The particles also
       * stencil-test; straight-alpha ground layers (zs 0x0D, no stencil) must
       * keep their shadows too. PART_SHADOW_ST=0 drops the stencil check. */
      static int pst = -1; if (pst < 0) { const char* e = getenv("PART_SHADOW_ST"); pst = e ? atoi(e) : 1; }
      fp_alpha[3] = (!ps && dr && dr->blend && (dr->zs_key & 1u) && !(dr->zs_key & 2u)
                 && (!pst || (dr->zs_key & 0x20u))
                 && ((dr->blend_key >> 1) & 31u) == (u32)D3D12_BLEND_SRC_ALPHA) ? 1.0f : 0.0f;
            { static int lg = -1; if (lg < 0) { const char* e = getenv("PART_SHADOW_LOG"); lg = e ? atoi(e) : 0; }
              static u32 seen[256]; static int nseen = 0;
              if (lg && dr && dr->blend && (dr->zs_key & 1u) && !(dr->zs_key & 2u) && nseen < 256) {
                  const u32 id = dr->fp_addr ^ (dr->blend_key * 2654435761u) ^ ((u32)dr->vs_idx << 24);
                  int f = 0; for (int i = 0; i < nseen; i++) if (seen[i] == id) { f = 1; break; }
                  if (!f) { seen[nseen++] = id;
                      printf("[PARTSH] fp=%08X vs=%d blend_key=%08X zs=%08X rt=%08X %ux%u\n",
                             dr->fp_addr, dr->vs_idx, dr->blend_key, dr->zs_key, dr->rt_off, dr->rt_w, dr->rt_h); } } } } }

        /* Preserve the original layout for cached shaders with up to 64
         * constants. Extraction below replaces this copy for larger shaders. */
        memcpy(ts + VP_FPCB_BASE_ALPHA, fp_alpha, sizeof fp_alpha);
        memcpy(ts + VP_FPCB_ALPHA, fp_alpha, sizeof fp_alpha);

        /* fp_k[]: the program's inline fragment constants, re-read from the
         * guest ucode every draw. The decompiler emits fp_k[i] lookups instead
         * of baking these in as literals, so the compiled shader no longer
         * changes when the title re-patches them -- which is what forced the
         * pipeline cache to key on a hash of the ucode bytes. */
        if (dr && dr->fp_addr) {
            extern uint8_t* vm_base;
            extern u32 cellGcmResolveLocated(int, u32);
            u32 foff = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1,
                                             dr->fp_addr & ~0x3u);
            if (vm_base && foff != 0xFFFFFFFFu)
                rsx_fp_extract_consts(vm_base + foff, 65536, &ts[20], VP_FPCB_CONSTS);
            /* FPK_FP=<hex fp_addr>: that program's cascade constants k0..k2, k22
             * and unit 10's sampler state, per draw. */
            { static int ff = -1; static u32 fa = 0; static int n = 0;
              if (ff < 0) { const char* e = getenv("FPK_FP"); ff = e ? 1 : 0; if (e) fa = (u32)strtoul(e, 0, 16); }
              if (ff && dr->fp_addr == fa && n < 40 && s_d3d.frame_count >= 2900) { n++;
                  const float* k = &ts[20];
                  fprintf(stderr, "[FPKF] f=%llu k0=(%g %g %g %g) k1=(%g %g %g %g) k2=(%g %g %g %g) k22=(%g %g %g %g)"
                                  " u10 set=%u filt=0x%08X addr=0x%08X ctrl0=0x%08X%c",
                          (unsigned long long)s_d3d.frame_count,
                          k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9], k[10], k[11],
                          k[88], k[89], k[90], k[91],
                          (unsigned)dr->tex[10].set, dr->tex[10].filter, dr->tex[10].addr, dr->tex[10].ctrl0, 10); } }
            /* FPK_ALL=<hex fp>,<hex fp>: every inline constant of those programs, a few draws each. */
            { static int fa = -1; static u32 a[2]; static int n[2];
              if (fa < 0) { const char* e = getenv("FPK_ALL"); fa = e ? 1 : 0;
                            if (e) { char* p; a[0] = (u32)strtoul(e, &p, 16); a[1] = *p ? (u32)strtoul(p + 1, 0, 16) : 0; } }
              for (int j = 0; fa && j < 2; j++)
                if (dr->fp_addr == a[j] && n[j] < (getenv("FPK_N") ? atoi(getenv("FPK_N")) : 6) &&s_d3d.frame_count >= (u64)(getenv("FPK_FROM") ? atoi(getenv("FPK_FROM")) : 2900)) { n[j]++;
                    fprintf(stderr, "[FPKA] f=%llu fp=0x%08X", (unsigned long long)s_d3d.frame_count, a[j]);
                    for (int i = 0; i < VP_FPCB_CONSTS; i++) { const float* k = &ts[20 + i * 4];
                        if (k[0] || k[1] || k[2] || k[3]) fprintf(stderr, " k%d=(%g %g %g %g)", i, k[0], k[1], k[2], k[3]); }
                    for (int u = 0; u < 16; u++) if (dr->tex[u].set)
                        fprintf(stderr, " t%d=%08X/%08X/%08X/%08X", u, dr->tex[u].raw, dr->tex[u].filter, dr->tex[u].addr, dr->tex[u].ctrl0);
                    fprintf(stderr, "%c", 10); } }
            /* FPK_DBG=1: the fragment constants as the shader will see them.
             * A program whose only output is fp_k[0].xxxx renders black if
             * those constants never arrive, which looks identical from the
             * outside to geometry that never rasterised. */
            { static int fk = -1; if (fk < 0) fk = getenv("FPK_DBG") ? 1 : 0;
              static int n = 0;
              if (fk && n < 12 && dr->fp_addr != 0x00EC2B02u) { n++;
                  fprintf(stderr, "[FPK] tex0=0x%08X fp=0x%08X k0=(%g %g %g %g)"
                                  " k1=(%g %g %g %g)%c",
                          dr->tex[0].raw, dr->fp_addr,
                          ts[20], ts[21], ts[22], ts[23],
                          ts[24], ts[25], ts[26], ts[27], 10);
                  const u32 raw = dr->fp_addr & ~0x3u;
                  const u32 ea_main  = cellGcmResolveLocated(0, raw);
                  const u32 ea_local = cellGcmResolveLocated(1, raw);
                  fprintf(stderr, "[FPK]   ucode main@0x%08X:", ea_main);
                  for (int b = 0; b < 48; b++) fprintf(stderr, "%s%02X", (b%16)?" ":"  |", vm_base[ea_main + b]);
                  fputc(10, stderr); }
              /* distinct fragment programs seen -- if every draw shares one,
               * SET_SHADER_PROGRAM is not being tracked per draw. */
              if (fk) { static u32 seen[16]; static int ns = 0; int f = 0;
                  for (int q = 0; q < ns; q++) if (seen[q] == dr->fp_addr) f = 1;
                  if (!f && ns < 16) { seen[ns++] = dr->fp_addr;
                      fprintf(stderr, "[FPK] distinct fp #%d = 0x%08X%c", ns, dr->fp_addr, 10); } } }
        }
    }
    char* dst = (char*)s_d3d.vp_cb_mapped
        + ((u64)t_batch->vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE;
    static int sparse_cb = -1;
    if (sparse_cb < 0) {
        const char* e = getenv("VP_CB_USED");
        sparse_cb = e && e[0] == '1' && !getenv("VP_MVP") && !getenv("RSX_DBG_CB") &&
                    !getenv("FLOORDBG") && !getenv("FLOORDUMP");
    }
    const rsx_vp_copy_plan* cp = sparse_cb && vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n
        ? &s_d3d.vp_vs[vs_idx].constants : NULL;
    const unsigned cb_bytes = rsx_vp_copy_constants(dst, st->vertex_constants, cp);
    { static int check = -1; static unsigned long long checked, bad, bytes;
      if (check < 0) check = getenv("VP_CB_CHECK") ? 1 : 0;
      if (check) {
          int mismatch = 0;
          if (!cp || !cp->exact || cp->used >= 384) {
              mismatch = memcmp(dst, st->vertex_constants, 8192) != 0;
          } else for (unsigned i = 0; i < cp->count; i++) {
              const unsigned at = (unsigned)cp->ranges[i].first * 16u;
              if (memcmp(dst + at, (const char*)st->vertex_constants + at,
                         (unsigned)cp->ranges[i].count * 16u)) mismatch = 1;
          }
          checked++; bad += mismatch; bytes += cb_bytes;
          if (!(checked & 65535u))
              fprintf(stderr, "[vp-cb-check] %llu draws, %llu mismatches, %.1f mean bytes/draw\n",
                      checked, bad, (double)bytes / (double)checked);
      } }

    /* VP_MVP=<N>: the constant bank as the shader will see it, for the first N
     * draws. A snapshot taken from a stale rsx_state looks exactly like a broken
     * vertex program from the outside -- both give zero fragments. */
    { static int cap = -1, seen = 0;
      if (cap < 0) { const char* e = getenv("VP_MVP"); cap = e ? atoi(e) : 0; }
      if (cap && seen < cap) { seen++;
        const float* c = (const float*)dst;
        int last_nz = -1;
        for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++)
            if (c[i] > 1e-9f || c[i] < -1e-9f) last_nz = i / 4;
        fprintf(stderr, "[VPMVP] slot=%u lastNZ=c%d  c260=(%g %g %g %g) c467=(%g %g %g %g)\n",
                slot, last_nz,
                c[260*4+0], c[260*4+1], c[260*4+2], c[260*4+3],
                c[467*4+0], c[467*4+1], c[467*4+2], c[467*4+3]); } }
    /* RSX_DBG_CB=<hex tex0 offset>: the constants as they land in the per-draw
     * constant buffer for that texture's draws -- i.e. exactly what the shader
     * samples, not what the CPU-side rsx_state holds. Those two agreeing is an
     * assumption worth checking directly when a draw transforms to nothing. */
    const float* vpx_dbg = (const float*)(dst + RSX_MAX_VERTEX_CONSTANTS * 16);
    { static const char* dc = (const char*)1; static u32 wantc = 0; static int n = 0;
      if (dc == (const char*)1) { dc = getenv("RSX_DBG_CB");
                                  wantc = dc ? (u32)strtoul(dc, NULL, 16) : 0; }
      if (wantc && dr && dr->tex[0].raw == wantc && n < 40 && (++n % 4) == 1) {
          const float* c = (const float*)dst;
          fprintf(stderr, "[DUCKCB] slot=%u vs_idx=%d posscale=(%g %g %g) posoffset=(%g %g %g)%c",
                  slot, vs_idx, vpx_dbg[0], vpx_dbg[1], vpx_dbg[2],
                  vpx_dbg[4], vpx_dbg[5], vpx_dbg[6], 10);
          static const int rr[] = {33,256,257,258,259,464,465,466,467};
          for (int ri = 0; ri < 9; ri++) { int r = rr[ri];
              fprintf(stderr, "[DUCKCB]   c%d=(%g %g %g %g)%c", r,
                      c[r*4+0], c[r*4+1], c[r*4+2], c[r*4+3], 10); }
      } }
    /* VPC_FP=<hex fp_addr>: the same constants, for draws of one fragment
     * program (every 8th, 60 max). */
    { static const char* e = (const char*)1; static u32 want = 0; static int n = 0;
      if (e == (const char*)1) { e = getenv("VPC_FP"); want = e ? (u32)strtoul(e, NULL, 16) : 0; }
      if (want && dr && dr->fp_addr == want && n < 480 && (n++ % 8) == 0) {
          const float* c = (const float*)dst;
          static const int rr[] = {0,1,2,3,32,33,35,43,256,257,258,259,18,38,56,57,467};
          fprintf(stderr, "[VPC] draw %d slot=%u blend=%d bk=0x%X zs=0x%llX cmask=0x%X cull=0x%X alpha=0x%X rt=0x%X mrt=%X/%X/%X fmt=%u topo=%u vc=%u ic=%u ix=%d%c",
                  n, slot, dr->blend, dr->blend_key, (unsigned long long)dr->zs_key, dr->cmask, dr->cull,
                  dr->alpha_ctl, dr->rt_off, dr->rt_mrt[0], dr->rt_mrt[1], dr->rt_mrt[2], dr->rt_fmt,
                  dr->topology, dr->vertex_count, dr->index_count, dr->indexed, 10);
          for (int tu = 0; tu < NTEX; tu++) if (dr->tex[tu].set)
              fprintf(stderr, "[VPC]   tex%d off=0x%X %ux%u fmt=0x%X ctrl1=0x%X addr=0x%X filt=0x%X ctrl0=0x%X%c", tu,
                      dr->tex[tu].off, dr->tex[tu].w, dr->tex[tu].h, dr->tex[tu].fmt, dr->tex[tu].ctrl1,
                      dr->tex[tu].addr, dr->tex[tu].filter, dr->tex[tu].ctrl0, 10);
          for (int ri = 4; ri < 17; ri++) { int r = rr[ri];
              fprintf(stderr, "[VPC]   c%d=(%g %g %g %g)%c", r,
                      c[r*4+0], c[r*4+1], c[r*4+2], c[r*4+3], 10); }
          /* attribute formats + attr 8 value range over the first 256 vertices */
          for (int ai = 0; ai < 16; ai++) { const rsx_vertex_attrib* va = &st->vertex_attribs[ai];
              if (va->enabled && va->stride)
                  fprintf(stderr, "[VPC]   a%d type=%u size=%u stride=%u off=0x%X freq=%u%c", ai,
                          va->type, va->size, va->stride, va->offset, va->frequency, 10); }
          { float mn[4] = {1e30f,1e30f,1e30f,1e30f}, mx[4] = {-1e30f,-1e30f,-1e30f,-1e30f};
            u32 nv = dr->vertex_count ? dr->vertex_count : 256; if (nv > 256) nv = 256;
            for (u32 vi = 0; vi < nv; vi++) { float o4[4]; rsx_fetch_attrib(st, 8, vi, o4);
                for (int k = 0; k < 4; k++) { if (o4[k] < mn[k]) mn[k] = o4[k]; if (o4[k] > mx[k]) mx[k] = o4[k]; } }
            float s0[4], s1[4]; rsx_fetch_attrib(st, 8, 0, s0); rsx_fetch_attrib(st, 8, 1, s1);
            fprintf(stderr, "[VPC]   a8 min=(%g %g %g %g) max=(%g %g %g %g) v0=(%g %g %g %g) v1=(%g %g %g %g)%c",
                    mn[0],mn[1],mn[2],mn[3], mx[0],mx[1],mx[2],mx[3],
                    s0[0],s0[1],s0[2],s0[3], s1[0],s1[1],s1[2],s1[3], 10); }
      } }

    /* Viewport epilogue (see the render_frame notes this logic came from):
     * x/y identity, z lane remaps GL clip z when the guest programs one. */
    float* vpx = (float*)(dst + RSX_MAX_VERTEX_CONSTANTS * 16);
    const float* vs_ = st->viewport_scale;
    const float* vo_ = st->viewport_offset;
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if(gpu_normal_on() && vs_idx>=0) {
        u32 mask=0;
        for(unsigned i=0;i<16;i++) if(st->vertex_attribs[i].enabled && st->vertex_attribs[i].stride && st->vertex_attribs[i].type==6) mask |= 1u<<i;
        vpx[7]=(float)mask;
    }
    if (vs_[2] != 0.0f) { vpx[2] = vs_[2]; vpx[6] = vo_[2]; }
    else                { vpx[2] = 1.0f;   vpx[6] = 0.0f;   }
    /* 2D overlays on a window not shaped like the frame: blended draws into the
     * display buffer itself (rt 0, after the post-process composite, which is
     * not blended) are the HUD and the menus (found with HUD_DIAG in a race:
     * composite = vs 5 unblended, HUD = vs 7/70 blended, all at rt 0; the HUD's
     * VP passes attribute 0 straight through as the clip position). Each such
     * draw keeps its shape (rsx_host_hud_scale) and is pinned by where it sits:
     * wholly left of centre to the left edge, wholly right to the right edge,
     * across the middle stays centred; backgrounds and fades fill the window.
     * Menus (hud_pin_edges) are not pinned: all of it stays centred together.
     * On a narrower window the layer stays together in the middle. hud_place
     * does the same for the host layers. */
    if (dr && dr->rt_off == 0 && dr->rt_w == 0 && dr->blend) {
        float sx, sy; rsx_host_hud_scale(&sx, &sy);
        if (MS_SPLIT_EXTRAS && dr->vp_w && dr->vp_w * 2 <= s_d3d.width)      /* a draw in one player's view: that player's button prompts */
            ((D3D12DrawRecord*)dr)->pview = (u8)(1 + (dr->vp_x * 2 >= s_d3d.width ? 1 : 0)
                                                 + (dr->vp_h * 2 <= s_d3d.height && dr->vp_y * 2 >= s_d3d.height ? 2 : 0));
        /* Split screen on several monitors, two players (rsx_multiscreen.inc): each
         * player's half (640x720) fills a 16:9 monitor, twice as wide. A HUD element
         * wholly inside one half is drawn half as wide, so it keeps its shape on the
         * monitor, and pinned within its half the same way as above: left of the
         * half's centre to its left edge, right to its right edge, across stays
         * centred; one across the whole half (a backdrop) just stretches. Draws over
         * both halves (pause menu, the divider) are left alone. */
        const int ms_layout = rsx_multiscreen_layout(), ms_halves = ms_layout == 2;
        if (ms_layout >= 2) { sx = 1.0f; sy = 1.0f; }
        if (ms_layout >= 2 && dr->is_vp && (dr->vmask & 1u) && dr->vertex_count && !dr->gpu_vb && s_d3d.vp_vb_mapped) {
            /* Placed element by element (ms_hud_place): a player's HUD comes in several
             * draws, and one draw can hold several elements. Vertices are this draw's
             * own upload copy, not guest memory. */
            const u32 vst = dr->vstride ? dr->vstride : 256;
            u8* vb = (u8*)s_d3d.vp_vb_mapped + (u64)t_batch->vp_parity * VP_VB_BYTES + dr->vb_byte_offset;
            const int vp_half = dr->vp_w * 2 == s_d3d.width && dr->vp_h == s_d3d.height;
            /* Only draws over the whole frame or (2P) one half: positions in a quarter's
             * own viewport (4P) are already that player's and 16:9. */
            const int vp_whole = dr->vp_w == s_d3d.width && dr->vp_h == s_d3d.height;
            extern int (*volatile cellPad_host_ui_state)(void);   /* cellPad_ui.h: 2 = paused */
            const int ms_ui = cellPad_host_ui_state ? cellPad_host_ui_state() : 0;
            if (vp_whole && (ms_ui == 2 || ms_ui == 1)) {
                /* The pause menu or the results page (1: race over), drawn once over the whole frame: repeated whole in every
                 * player's view (ms_menu_expand). The divider lines stay on the seam. */
                float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
                for (u32 v = 0; v < dr->vertex_count; v++) {
                    const float* p = (const float*)(vb + (u64)v * vst);
                    const float w = p[3] != 0.0f ? p[3] : 1.0f, x = p[0] / w, y = p[1] / w;
                    if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
                }
                /* The divider: every quad a thin long line (3-4 players: four lines in one draw). */
                int lines = dr->vertex_count >= 4 && dr->vertex_count % 4 == 0;
                for (u32 q = 0; lines && q < dr->vertex_count; q += 4) {
                    float a0 = 1e30f, a1 = -1e30f, b0 = 1e30f, b1 = -1e30f;
                    for (u32 v = q; v < q + 4; v++) {
                        const float* p = (const float*)(vb + (u64)v * vst);
                        const float w = p[3] != 0.0f ? p[3] : 1.0f, x = p[0] / w, y = p[1] / w;
                        if (x < a0) a0 = x; if (x > a1) a1 = x; if (y < b0) b0 = y; if (y > b1) b1 = y;
                    }
                    lines = (a1 - a0 < 0.01f && b1 - b0 > 0.5f) || (b1 - b0 < 0.01f && a1 - a0 > 0.5f);
                }
                if (!lines)
                    ((D3D12DrawRecord*)dr)->mdup = x1 - x0 >= 1.9f && y1 - y0 >= 1.9f ? 2 : dr->vertex_count == 4 && x1 - x0 >= 1.9f ? 5
                                                  : dr->vertex_count != 4 || x1 - x0 > 1.9f ? 1 : x0 <= -0.97f ? 3 : x1 >= 0.97f ? 4 : 1;
                ((D3D12DrawRecord*)dr)->mdx0 = x0; ((D3D12DrawRecord*)dr)->mdx1 = x1;
                if (ms_ui == 1 && dr->mdup) { s_ms_results_at = (unsigned long long)s_msh_rframe; ms_results_split((D3D12DrawRecord*)dr, vb, vst, ms_layout); }
            }
            else if (vp_whole || (vp_half && ms_layout == 2))
                ms_hud_place(vb, vst, dr->vertex_count, vp_half ? (dr->vp_x == 0 ? -0.5f : 0.5f) : 0.0f, vp_half, ms_layout, 0.0f, 0.0f);
            /* A quarter shown at another shape than its own (16:9): over half a shared
             * screen (8:9) or on a 16:10 / ultrawide monitor (rsx_multiscreen_aspect).
             * The camera takes that shape; its flat HUD quads (w = 1) are squeezed to
             * keep theirs, each about the edge it sits near or the middle. */
            else if (ms_layout == 4 && dr->vp_w * 2 <= s_d3d.width && dr->vp_h * 2 <= s_d3d.height && dr->vp_h) {
                const float shown = rsx_multiscreen_aspect((dr->vp_x * 2 >= s_d3d.width ? 1 : 0) + (dr->vp_y * 2 >= s_d3d.height ? 2 : 0));
                const float own = (float)dr->vp_w / (float)dr->vp_h;
                const float k = shown > 0.0f ? shown / own : 1.0f;
                const int ax = k > 1.02f ? 0 : 1;        /* squeeze x (wider screen) or y (narrower) */
                const float f = ax ? k : 1.0f / k;
                if (k < 0.98f || k > 1.02f) {
                    const u32 nv = dr->vertex_count & ~3u;
                    for (u32 q = 0; q < nv; q += 4) {
                        float c0 = 1e30f, c1 = -1e30f; int flat = 1;
                        for (u32 v = q; v < q + 4; v++) {
                            const float* p = (const float*)(vb + (u64)v * vst);
                            if (fabsf(p[3] - 1.0f) > 1e-4f) { flat = 0; break; }
                            if (p[ax] < c0) c0 = p[ax]; if (p[ax] > c1) c1 = p[ax];
                        }
                        if (!flat) continue;
                        const float c = 0.5f * (c0 + c1), a = c > 0.33f ? 1.0f : c < -0.33f ? -1.0f : 0.0f;
                        for (u32 v = q; v < q + 4; v++) { float* p = (float*)(vb + (u64)v * vst); p[ax] = a + (p[ax] - a) * f; }
                    }
                }
            }
        }
        /* Split screen in one window wider than the frame: the same placement, each
         * player's panels whole and at the edges of their own view. Pinned draw by draw,
         * "Lap" landed on "Pos". The pause menu is not driving and stays centred. */
        if (sx < 1.0f && ms_layout < 2 && hud_pin_edges() == 2 && dr->is_vp && (dr->vmask & 1u) &&
            dr->vertex_count && dr->vertex_count % 4 == 0 && !dr->gpu_vb && s_d3d.vp_vb_mapped) {
            const int hw = dr->vp_w * 2 == s_d3d.width, hh = dr->vp_h * 2 == s_d3d.height;
            if ((hw || dr->vp_w == s_d3d.width) && (hh || dr->vp_h == s_d3d.height)) {
                ms_hud_place((u8*)s_d3d.vp_vb_mapped + (u64)t_batch->vp_parity * VP_VB_BYTES + dr->vb_byte_offset,
                             dr->vstride ? dr->vstride : 256, dr->vertex_count,
                             hw ? (dr->vp_x == 0 ? -0.5f : 0.5f) : 0.0f, hw, rsx_split_view_layout,
                             0.5f * (float)s_d3d.width / (float)s_d3d.height / sx,
                             hh ? (dr->vp_y == 0 ? 0.5f : -0.5f) : 0.0f);
                sx = sy = 1.0f;
            }
        }
        if (sx < 1.0f || sy < 1.0f) {
            float mn[2] = { 1e30f, 1e30f }, mx[2] = { -1e30f, -1e30f };
            int known = 0;
            if (dr->is_vp && !dr->gpu_vb && s_d3d.vp_vb_mapped && (dr->vmask & 1u) && dr->vertex_count) {
                const u32 vst = dr->vstride ? dr->vstride : 256;
                const u8* vb = (const u8*)s_d3d.vp_vb_mapped + (u64)t_batch->vp_parity * VP_VB_BYTES + dr->vb_byte_offset;
                u32 nv = dr->vertex_count; if (nv > 4096) nv = 4096;
                for (u32 v = 0; v < nv; v++) {
                    const float* p = (const float*)(vb + (u64)v * vst);   /* attribute 0 = slot 0 */
                    const float w = p[3] != 0.0f ? p[3] : 1.0f;
                    for (int k = 0; k < 2; k++) { const float f = p[k] / w;
                        if (f < mn[k]) mn[k] = f; if (f > mx[k]) mx[k] = f; }
                }
                known = mn[0] <= mx[0];
            }
            float s[2] = { sx, sy }, off[2] = { 0.0f, 0.0f };
            /* Across (nearly) the whole screen in an axis: a background, a
             * fade or a full-width bar. The menus draw their backdrops a
             * little inside or outside the edges (a slow zoom), so 90%. */
            int full[2] = { known && mn[0] <= -0.9f && mx[0] >= 0.9f, known && mn[1] <= -0.9f && mx[1] >= 0.9f };
            /* The menus' video (a frame-sized A8R8G8B8 picture) on a wide window: the
             * wider the window, the narrower the game draws it (x 0.941 at 21:9, 0.890 at
             * 32:9, 0.881 at 48:9), so at 32:9 it missed the 90% and kept black bars. */
            if (known && s[0] < 1.0f && full[1] && dr->tex[0].set && (dr->tex[0].fmt & ~0x60u) == 0x85 &&
                dr->tex[0].w == s_d3d.width && dr->tex[0].h == s_d3d.height && mn[0] <= -0.8f && mx[0] >= 0.8f) full[0] = 1;
            /* On a taller window (squeezed up and down) two kinds of draw that
             * reach the edges are part of the menu, not a backdrop, and keep
             * with the labels drawn over them: a layer of menu art the frame's
             * size (DXT, the Wireless Controller Configuration strips; the
             * video backdrops are A8R8G8B8 and the fades tiny), and a panel
             * only tall, not wide (the Wireless Controller Options rows reach
             * 92% of the height while zooming in). */
            const u32 bfmt = dr->tex[0].fmt & ~0x60u;
            const int art_layer = dr->tex[0].set && dr->tex[0].w == s_d3d.width && dr->tex[0].h == s_d3d.height &&
                                  (bfmt == 0x86 || bfmt == 0x87 || bfmt == 0x88);
            const int tall_only = !full[0] && !(known && mn[1] <= -0.99f && mx[1] >= 0.99f);
            for (int k = 0; k < 2; k++) {
                if (s[k] >= 1.0f) continue;
                if (!known) continue;                                 /* centred */
                if (full[k] && !(k == 1 && (art_layer || tall_only))) {  /* spans the long axis */
                    /* Fills the screen both ways: keep its shape and fill
                     * the window, cropping the short axis (no bars). A bar
                     * only as long as the screen just gets longer. */
                    if (full[k ^ 1]) s[k ^ 1] = 1.0f / s[k];
                    s[k] = 1.0f;
                    /* The menus' video backdrop: the game itself reshapes it a little for
                     * the camera's aspect (x 0.941, y 1.070 at 21:9), which left black bars
                     * at the sides. Undo that, so it fills the window in its own shape. */
                    { const float hl = 0.5f * (mx[k] - mn[k]), hs = 0.5f * (mx[k ^ 1] - mn[k ^ 1]);
                      if (full[k ^ 1] && hl < 0.999f && hs > 1.001f) { s[k] = 1.0f / hl; s[k ^ 1] /= hs; } }
                    break;
                }
                /* Pinned to a side only across: menus stack their rows
                 * above and below the middle, and pinning those to the top
                 * and bottom pulls them apart, so a taller window keeps the
                 * 2D layer together in the middle. */
                if (k == 1) continue;
                /* The same goes for menus on a wider window: a box across the middle
                 * stayed while its text, wholly left of it, went to the left edge
                 * (GitHub issue 36). Only the race HUD is pulled apart. */
                if (hud_pin_edges() != 1) continue;
                if (mx[k] < -0.05f) off[k] = -(1.0f - s[k]);          /* left */
                else if (mn[k] > 0.05f) off[k] = 1.0f - s[k];         /* right */
            }
            vpx[0] *= s[0]; vpx[1] *= s[1];
            vpx[4] = vpx[4] * s[0] + off[0]; vpx[5] = vpx[5] * s[1] + off[1];
            /* A scissor tighter than the screen (the info line scrolling along
             * the bottom bar) must move with its draw, or the draw slides out
             * of it and is cut away. Same scale and offset, in guest pixels. */
            { const float W = (float)s_d3d.width, H = (float)s_d3d.height;
              const u32 sx1 = dr->sc_x + dr->sc_w, sy1 = dr->sc_y + dr->sc_h;
              if (W > 0.0f && H > 0.0f && (dr->sc_x > 0 || dr->sc_y > 0 || sx1 < s_d3d.width || sy1 < s_d3d.height)) {
                  float x0 = ((float)dr->sc_x / W * 2.0f - 1.0f) * s[0] + off[0], x1 = ((float)sx1 / W * 2.0f - 1.0f) * s[0] + off[0];
                  float y0 = (1.0f - (float)dr->sc_y / H * 2.0f) * s[1] + off[1], y1 = (1.0f - (float)sy1 / H * 2.0f) * s[1] + off[1];
                  float px0 = (x0 + 1.0f) * 0.5f * W, px1 = (x1 + 1.0f) * 0.5f * W;
                  float py0 = (1.0f - y0) * 0.5f * H, py1 = (1.0f - y1) * 0.5f * H;
                  if (px0 < 0.0f) px0 = 0.0f; if (py0 < 0.0f) py0 = 0.0f;
                  if (px1 > W) px1 = W; if (py1 > H) py1 = H;
                  D3D12DrawRecord* drw = (D3D12DrawRecord*)dr;
                  drw->sc_x = (u32)(px0 + 0.5f); drw->sc_y = (u32)(py0 + 0.5f);
                  drw->sc_w = px1 > px0 ? (u32)(px1 - px0 + 0.5f) : 0; drw->sc_h = py1 > py0 ? (u32)(py1 - py0 + 0.5f) : 0; } }
            static int logn = -1; if (logn < 0) logn = getenv("HUD_PLACE_LOG") ? 800 : 0;
            static u32 seen[1024]; static int nseen = 0; int fresh = 0;
            if (logn > 0) { const u32 k = (u32)vs_idx * 2654435761u ^ (u32)(int)(mn[0] * 50) * 40503u ^ (u32)(int)(mx[0] * 50) * 69069u
                                        ^ (u32)(int)(mn[1] * 50) * 1103515245u ^ (u32)(int)(mx[1] * 50) * 22695477u ^ dr->fp_addr;
                fresh = 1; for (int q = 0; q < nseen; q++) if (seen[q] == k) { fresh = 0; break; }
                if (fresh && nseen < 1024) seen[nseen++] = k; }
            { static int fo = -1; if (fo < 0) { const char* e = getenv("HUD_PLACE_LOG"); fo = e && !strcmp(e, "full"); }
              if (fo && !(full[0] || full[1])) fresh = 0; }
            if (fresh && logn-- > 0) fprintf(stderr, "[HUDPLACE] f=%llu slot=%u vs=%d fp=%08X fmt=%X vc=%u gvb=%d vm=%X t0=%ux%u known=%d x=(%.3f %.3f) y=(%.3f %.3f) s=(%.3f %.3f) off=(%.3f %.3f)%c",
                                        (unsigned long long)s_d3d.frame_count, slot, vs_idx, dr->fp_addr, dr->tex[0].set ? dr->tex[0].fmt : 0, dr->vertex_count, dr->gpu_vb, dr->vmask, dr->tex[0].set ? dr->tex[0].w : 0, dr->tex[0].set ? dr->tex[0].h : 0, known, mn[0], mx[0], mn[1], mx[1], s[0], s[1], off[0], off[1], 10);
        }
    }
    /* HUD_DIAG=<frame>: every draw of that frame, to tell 2D overlay draws apart. */
    { static long long want = -2;
      if (want == -2) { const char* e = getenv("HUD_DIAG"); want = e ? atoll(e) : -1; }
      if (want >= 0 && dr && (long long)s_d3d.frame_count >= want && (long long)s_d3d.frame_count < want + 2) {
          const float* c = st->vertex_constants[0];
          fprintf(stderr, "[HUDDIAG] f=%llu slot=%u vs=%d fp=%08X rt=%08X %ux%u blend=%d bk=%08X zs=%llX topo=%u vc=%u ic=%u"
                          " vps=(%g %g) vpo=(%g %g) c0=(%g %g %g %g) c1=(%g %g %g %g) c3=(%g %g %g %g) t0=%ux%u@%X%c",
                  (unsigned long long)s_d3d.frame_count, slot, vs_idx, dr->fp_addr, dr->rt_off, dr->rt_w, dr->rt_h,
                  dr->blend, dr->blend_key, (unsigned long long)dr->zs_key, dr->topology, dr->vertex_count, dr->index_count,
                  vs_[0], vs_[1], vo_[0], vo_[1], c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[12], c[13], c[14], c[15],
                  dr->tex[0].set ? dr->tex[0].w : 0, dr->tex[0].set ? dr->tex[0].h : 0, dr->tex[0].set ? dr->tex[0].off : 0, 10);
          if (dr->rt_off == 0) {
              const rsx_vertex_attrib* va = &st->vertex_attribs[0];
              float mn[4] = {1e30f,1e30f,1e30f,1e30f}, mx[4] = {-1e30f,-1e30f,-1e30f,-1e30f};
              u32 nv = dr->vertex_count ? dr->vertex_count : 64; if (nv > 256) nv = 256;
              for (u32 vi = 0; vi < nv; vi++) { float o4[4]; rsx_fetch_attrib(st, 0, vi, o4);
                  for (int k = 0; k < 4; k++) { if (o4[k] < mn[k]) mn[k] = o4[k]; if (o4[k] > mx[k]) mx[k] = o4[k]; } }
              fprintf(stderr, "[HUDDIAG]   a0 type=%u size=%u stride=%u min=(%g %g %g %g) max=(%g %g %g %g)%c",
                      va->type, va->size, va->stride, mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2], mx[3], 10);
              for (int r = 0; r < 8; r++)
                  fprintf(stderr, "[HUDDIAG]   c%d=(%g %g %g %g)%c", r, c[r*4], c[r*4+1], c[r*4+2], c[r*4+3], 10);
          }
      } }
    /* DBG_ZOOM=<k> with DBG_CENTER="cx,cy": a debug camera applied in CLIP space,
     * not a framebuffer crop -- the geometry is re-rasterized at full resolution.
     * The shader epilogue already computes
     *     pos.xyz = _p.xyz * vp_posscale + _p.w * vp_posoffset
     * so recentring NDC point c and magnifying by k is exactly
     *     pos.xy = _p.xy * k + _p.w * (-c * k).
     * Rubber Ducky frames its ducks near the bottom edge of the viewport and its
     * camera only moves from the analog sticks, so without this there is no way
     * to look at the subject of the demo. It changes the view, nothing else:
     * same draws, same transform, same textures. */
    { static int z = -1; static float k = 1.0f, cx = 0.0f, cy = 0.0f;
      if (z < 0) { const char* e = getenv("DBG_ZOOM");
                   k = e ? (float)atof(e) : 1.0f;
                   z = (e && k > 0.0f) ? 1 : 0;
                   const char* ce = getenv("DBG_CENTER");
                   if (ce) { double a = 0, b = 0; sscanf(ce, "%lf,%lf", &a, &b);
                             cx = (float)a; cy = (float)b; } }
      if (z) { float ux = cx, uy = cy;
               static int lock = -1;
               if (lock < 0) { const char* le = getenv("DBG_LOCK"); lock = le ? atoi(le) : 0; }
               if (lock && s_lock_valid) { ux = s_lock_x; uy = s_lock_y; }
               vpx[0] = k; vpx[1] = k; vpx[4] = -ux * k; vpx[5] = -uy * k; } }

    /* Garbage-projection fallback (vkcube; see the original comment). */
    int uses_c03 = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n)
                       ? s_d3d.vp_vs[vs_idx].uses_c03 : s_d3d.vp_uses_c03;
    float* c = (float*)dst;
    /* Upload heaps are write-combined: never read the value back just copied. */
    float c00 = st->vertex_constants[0][0];
    /* Garbage = non-finite, ~zero or huge. A negative c00 is a real MVP (a
     * mirrored axis): MotorStorm PR's scene VP has c00 = -0.60048, and the old
     * (0,8) test swapped it for the fallback and broke the scene. "Huge" was
     * 8, but the post-race replay's telephoto shots zoom the scene VP past
     * that (|c00| ~13 at a ~9 degree FOV): every scene draw got the fixed
     * projection, all geometry was clipped and the last image stayed on
     * screen for up to a second (the replay-camera freeze). */
    int garbage = !(isfinite(c00) && fabsf(c00) > 1e-6f && fabsf(c00) < 1.0e6f);
    if (env_on("VP_NOFIXPROJ", &s_env_vp_nofixproj)) garbage = 0;
    if ((garbage && uses_c03) || env_on("VP_FIXPROJ", &s_env_vp_fixproj)) {
        { static int _fb = 0; if (PS3_LOG_FIRST(_fb, 6))
            printf("[VPFB] fallback proj on draw slot %u (c00=%g vs_idx=%d)\n",
                   slot, c00, vs_idx); }
        for (int _i = 0; _i < 16; _i++) c[_i] = 0.0f;
        c[0]=1.358f; c[5]=2.414f; c[11]=1.0f;
        c[10]=1.0f/99.0f; c[14]=-1.0f/99.0f;
        vpx[2] = 1.0f; vpx[6] = 0.0f;
    }
    /* FLOORDBG=<fp hex>[,<fp hex>...]: everything a draw needs to be projected on
     * the CPU -- record args, viewport, attribute layout, the full non-zero
     * constant bank as uploaded, and the converted vertices as they sit in vp_vb.
     * First 3 draws per fp; vertex bbox over the whole draw. */
    { static int init = 0; static u32 want[8]; static int nw = 0, cnt[8];
      if (!init) { init = 1; const char* e = getenv("FLOORDBG");
          while (e && *e && nw < 8) { char* q; want[nw++] = (u32)strtoul(e, &q, 16);
              e = (*q == ',') ? q + 1 : NULL; } }
      /* FLOORDBG=all: one line per distinct (fp, vs, attr0 offset, vc) -- a scene
       * inventory with the a0 bbox as uploaded, to find big flat geometry. */
      { static int all = -1, nlog = 0; static u32 seen[4096][3]; static int ns = 0;
        if (all < 0) { const char* e = getenv("FLOORDBG"); all = (e && !strcmp(e, "all")) ? 1 : 0; }
        if (all && dr && s_d3d.vp_vb_mapped && nlog < 3000) {
          const rsx_vertex_attrib* a0 = &st->vertex_attribs[0];
          u32 k0 = dr->fp_addr, k1 = a0->offset ^ ((u32)vs_idx << 24), k2 = dr->vertex_count ^ (dr->rt_off << 4);
          int dup = 0; for (int i = 0; i < ns; i++) if (seen[i][0] == k0 && seen[i][1] == k1 && seen[i][2] == k2) { dup = 1; break; }
          if (!dup && ns < 4096) { seen[ns][0] = k0; seen[ns][1] = k1; seen[ns][2] = k2; ns++; nlog++;
            const float* vb = (const float*)((const u8*)s_d3d.vp_vb_mapped
                + (u64)t_batch->vp_parity * MAX_VERTICES * 256 + dr->vb_byte_offset);
            float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
            u32 nv = dr->vertex_count; if (nv > 65536) nv = 65536;
            for (u32 v = 0; v < nv; v++) for (int k = 0; k < 3; k++) { float f = vb[v * 64 + k];
                if (f < mn[k]) mn[k] = f; if (f > mx[k]) mx[k] = f; }
            fprintf(stderr, "[FLOORALL] fp=%08X vs=%d rt=%08X zs=%X cull=%X cm=%X idx=%d ic=%u vc=%u a0=t%u s%u st%u @%08X tex0=%08X c4=(%.3g %.3g %.3g %.3g) bb=(%.3g %.3g %.3g)-(%.3g %.3g %.3g)%c",
                dr->fp_addr, vs_idx, dr->rt_off, dr->zs_key, dr->cull, dr->cmask, dr->indexed, dr->index_count,
                dr->vertex_count, a0->type, a0->size, a0->stride, a0->offset, dr->tex[0].raw,
                c[16], c[17], c[18], c[19], mn[0], mn[1], mn[2], mx[0], mx[1], mx[2], 10); } } }
      int wi = -1;
      for (int i = 0; i < nw && dr; i++) if (dr->fp_addr == want[i]) wi = i;
      if (wi >= 0) { extern int g_seq_arm; if (!g_seq_arm) { g_seq_arm = 1;
          fprintf(stderr, "[SEQ2] armed at fp=%08X slot=%u%c", dr->fp_addr, slot, 10); } }
      { extern int g_seq_arm; static u32 lastfp = 0;
        if (g_seq_arm && dr && dr->fp_addr != lastfp) { lastfp = dr->fp_addr;
          static int nd = 0; if (nd++ < 1500)
            fprintf(stderr, "[SEQ2] draw fp=%08X vs=%d c256=(%.4f %.4f %.4f %.4f) c259=(%.4f %.4f %.4f %.4f) c0=(%.4f %.4f %.4f %.4f) c3=(%.4f %.4f %.4f %.4f)%c", dr->fp_addr, vs_idx,
                c[1024], c[1025], c[1026], c[1027], c[1036], c[1037], c[1038], c[1039], c[0], c[1], c[2], c[3], c[12], c[13], c[14], c[15], 10); } }
      { static int late = -1; if (late < 0) late = getenv("FLOORLATE") ? 1 : 0;
        if (late && c[0] > 0.0f) wi = -1; }   /* skip the load-frame pure-projection draws */
      /* FLOORBOX=x0,x1,z0,z1: only draws whose a0 bbox overlaps that x/z box count;
       * FLOORALLV=1: dump every vertex (a0, a3) and every index of matched draws. */
      static int allv = -1; if (allv < 0) allv = getenv("FLOORALLV") ? 1 : 0;
      { static int hb = -1; static float bx[4];
        if (hb < 0) { const char* e = getenv("FLOORBOX");
          hb = (e && sscanf(e, "%f,%f,%f,%f", &bx[0], &bx[1], &bx[2], &bx[3]) == 4) ? 1 : 0; }
        if (hb && wi >= 0 && s_d3d.vp_vb_mapped) {
          const float* vb = (const float*)((const u8*)s_d3d.vp_vb_mapped
              + (u64)t_batch->vp_parity * MAX_VERTICES * 256 + dr->vb_byte_offset);
          float x0 = 1e30f, x1 = -1e30f, z0 = 1e30f, z1 = -1e30f;
          u32 nv = dr->vertex_count; if (nv > 65536) nv = 65536;
          for (u32 v = 0; v < nv; v++) { float x = vb[v * 64], z = vb[v * 64 + 2];
              if (x < x0) x0 = x; if (x > x1) x1 = x; if (z < z0) z0 = z; if (z > z1) z1 = z; }
          if (x1 < bx[0] || x0 > bx[1] || z1 < bx[2] || z0 > bx[3]) wi = -1; } }
      if (wi >= 0 && cnt[wi] < 3) { cnt[wi]++;
        fprintf(stderr, "[FLOOR] ==== fp=%08X #%d slot=%u vs=%d idx=%d ibf=%u ic=%u vc=%u vbo=%u cull=%X zs=%X cmask=%X rt=%08X %ux%u vp=(%u %u %u %u)%c",
            dr->fp_addr, cnt[wi], slot, vs_idx, dr->indexed, dr->ib_first, dr->index_count,
            dr->vertex_count, dr->vb_byte_offset, dr->cull, dr->zs_key, dr->cmask, dr->rt_off,
            dr->rt_w, dr->rt_h, dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10);
        fprintf(stderr, "[FLOOR] vscale=(%g %g %g %g) voff=(%g %g %g %g) vpx=(%g %g %g %g | %g %g %g %g) br=%08X in=%08X out=%08X tex0=%08X%c",
            vs_[0], vs_[1], vs_[2], vs_[3], vo_[0], vo_[1], vo_[2], vo_[3],
            vpx[0], vpx[1], vpx[2], vpx[3], vpx[4], vpx[5], vpx[6], vpx[7],
            st->transform_branch_bits, st->vertex_attrib_input_mask,
            st->vertex_attrib_output_mask, dr->tex[0].raw, 10);
        for (int a = 0; a < 16; a++) { const rsx_vertex_attrib* va = &st->vertex_attribs[a];
            if (va->enabled) fprintf(stderr, "[FLOOR] attr%d type=%u size=%u stride=%u off=%08X freq=%u reg=(%g %g %g %g)%c",
                a, va->type, va->size, va->stride, va->offset, va->frequency,
                st->vertex_data4f[a][0], st->vertex_data4f[a][1], st->vertex_data4f[a][2], st->vertex_data4f[a][3], 10); }
        for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) { const float* k = c + r * 4;
            if (k[0] != 0.0f || k[1] != 0.0f || k[2] != 0.0f || k[3] != 0.0f)
                fprintf(stderr, "[FLOOR] c%d=(%.6g %.6g %.6g %.6g)%c", r, k[0], k[1], k[2], k[3], 10); }
        if (s_d3d.vp_vb_mapped) {
            const float* vb = (const float*)((const u8*)s_d3d.vp_vb_mapped
                + (u64)t_batch->vp_parity * MAX_VERTICES * 256 + dr->vb_byte_offset);
            float mn[4] = { 1e30f, 1e30f, 1e30f, 1e30f }, mx[4] = { -1e30f, -1e30f, -1e30f, -1e30f };
            u32 nv = dr->vertex_count; if (nv > 65536) nv = 65536;
            for (u32 v = 0; v < nv; v++) { const float* s = vb + v * 64;
                for (int k = 0; k < 4; k++) { if (s[k] < mn[k]) mn[k] = s[k]; if (s[k] > mx[k]) mx[k] = s[k]; }
                if (allv) fprintf(stderr, "[FLOORV] %u %g %g %g %g a3=%g %g %g %g%c", v, s[0], s[1], s[2], s[3], s[12], s[13], s[14], s[15], 10);
                else if (v < 10) { fprintf(stderr, "[FLOOR] v%u", v);
                    for (int a = 0; a < 16; a++) if (st->vertex_attribs[a].enabled || a == 0)
                        fprintf(stderr, " a%d=(%g %g %g %g)", a, s[a*4], s[a*4+1], s[a*4+2], s[a*4+3]);
                    fputc(10, stderr); } }
            fprintf(stderr, "[FLOOR] a0 bbox min=(%g %g %g %g) max=(%g %g %g %g) over %u verts%c",
                mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2], mx[3], nv, 10);
            { const char* dd = getenv("FLOORDUMP"); if (dd) { char fn[512];
                snprintf(fn, sizeof fn, "%s/fd_%08X_%d.bin", dd, dr->fp_addr, cnt[wi]);
                FILE* f = fopen(fn, "wb"); if (f) { u32 hdr[4] = { nv, (u32)vs_idx, dr->cull, dr->topology };
                  fwrite(hdr, 4, 4, f); fwrite(c, 4, RSX_MAX_VERTEX_CONSTANTS * 4, f);
                  fwrite(st->vertex_data4f, 4, 64, f); fwrite(vb, 4, (size_t)nv * 64, f); fclose(f); } } }
            /* GUESTDUMP=<dir>: on the 3rd matched draw, write every committed guest page
             * below 0x60000000 as {u64 ea, u64 size, bytes} records to guest.bin. */
            { const char* gd = getenv("GUESTDUMP"); if (gd && cnt[wi] == 3) { char fn[512];
                extern uint8_t* vm_base; snprintf(fn, sizeof fn, "%s/guest.bin", gd);
                FILE* f = fopen(fn, "wb"); u64 ea = 0, tot = 0;
                while (f && ea < 0x60000000ull) { MEMORY_BASIC_INFORMATION mi;
                  if (!VirtualQuery(vm_base + ea, &mi, sizeof mi)) break;
                  u64 end = (u64)((u8*)mi.BaseAddress - vm_base) + mi.RegionSize; if (end > 0x60000000ull) end = 0x60000000ull;
                  if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    u64 hdr[2] = { ea, end - ea }; fwrite(hdr, 8, 2, f); fwrite(vm_base + ea, 1, (size_t)(end - ea), f); tot += end - ea; }
                  ea = end; }
                if (f) fclose(f); fprintf(stderr, "[GUESTDUMP] %llu bytes -> %s%c", (unsigned long long)tot, fn, 10); } }
            /* CPU clip: world = a0 * c256..259 (w from attr0 or its register), clip = world * c0..c3. */
            { u32 behind = 0, inside = 0, offs = 0, zout = 0;
              float wv = st->vertex_data4f[0][3];
              fprintf(stderr, "[FLOOR] c32=(%g %g %g %g)%c", c[128], c[129], c[130], c[131], 10);
              float nmn[2] = { 1e30f, 1e30f }, nmx[2] = { -1e30f, -1e30f };
              u32 tri_in = 0, tri_straddle = 0, tri_behind = 0, wneg_lo = 0;
              for (u32 v = 0; v < nv; v++) { const float* s = vb + v * 64; float p[4], w4[4], cl[4];
                p[0] = s[0]; p[1] = s[1]; p[2] = s[2];
                p[3] = (st->vertex_attribs[0].size >= 4) ? s[3] : wv;
                for (int k = 0; k < 4; k++) w4[k] = p[0]*c[1024+k] + p[1]*c[1028+k] + p[2]*c[1032+k] + p[3]*c[1036+k]; for (int k = 0; k < 3; k++) w4[k] -= c[128+k];
                for (int k = 0; k < 4; k++) cl[k] = w4[0]*c[k] + w4[1]*c[4+k] + w4[2]*c[8+k] + c[12+k];
                if (cl[3] <= 0.0f) behind++;
                else if (fabsf(cl[0]) <= cl[3] && fabsf(cl[1]) <= cl[3]) {
                    inside++; if (cl[2] < -cl[3] || cl[2] > cl[3]) zout++;
                    for (int k = 0; k < 2; k++) { float n = cl[k] / cl[3];
                        if (n < nmn[k]) nmn[k] = n; if (n > nmx[k]) nmx[k] = n; } }
                else offs++;
                if (cl[3] <= 0.0f && v < 64) wneg_lo++;
                if (v < 6) fprintf(stderr, "[FLOOR] clip v%u=(%g %g %g %g) ndc=(%.3f %.3f %.3f)%c", v,
                    cl[0], cl[1], cl[2], cl[3], cl[0]/cl[3], cl[1]/cl[3], cl[2]/cl[3], 10); }
              fprintf(stderr, "[FLOOR] clipstats behind=%u inside=%u (zout=%u) offscreen=%u of %u; posscale=(%g %g %g) posoff=(%g %g %g) prim=%u%c",
                  behind, inside, zout, offs, nv, vs_[0], vs_[1], vs_[2], vo_[0], vo_[1], vo_[2], dr->topology, 10);
              /* per-triangle w classes (list order, or via the index buffer when indexed) */
              { const u32* ib = (dr->indexed && s_d3d.vp_ib_mapped)
                    ? (const u32*)s_d3d.vp_ib_mapped + (u64)t_batch->vp_parity * VP_MAX_INDICES + dr->ib_first : NULL;
                u32 n = ib ? dr->index_count : nv;
                enum { GW = 64, GH = 24 }; static char grid[GH][GW + 1]; memset(grid, '.', sizeof grid);
                for (u32 t = 0; t + 2 < n; t += 3) { int pos = 0; float tc[3][4];
                  for (int j = 0; j < 3; j++) { u32 vi = ib ? ib[t + j] : t + j; if (vi >= nv) vi = 0;
                    const float* s = vb + vi * 64; float p[4], w4[4];
                    p[0] = s[0]; p[1] = s[1]; p[2] = s[2]; p[3] = (st->vertex_attribs[0].size >= 4) ? s[3] : wv;
                    for (int k = 0; k < 4; k++) w4[k] = p[0]*c[1024+k] + p[1]*c[1028+k] + p[2]*c[1032+k] + p[3]*c[1036+k]; for (int k = 0; k < 3; k++) w4[k] -= c[128+k];
                    for (int k = 0; k < 4; k++) tc[j][k] = w4[0]*c[k] + w4[1]*c[4+k] + w4[2]*c[8+k] + c[12+k];
                    if (tc[j][3] > 0.0f) pos++; }
                  if (pos == 3) tri_in++; else if (pos == 0) tri_behind++; else tri_straddle++;
                  /* clip against z >= -w (D3D z' >= 0), project, mark covered grid cells */
                  float pg[8][4]; int np = 0;
                  for (int j = 0; j < 3; j++) { const float* a = tc[j]; const float* b = tc[(j + 1) % 3];
                    float da = a[2] + a[3], db = b[2] + b[3];
                    if (da >= 0) { memcpy(pg[np++], a, 16); }
                    if ((da >= 0) != (db >= 0)) { float u = da / (da - db);
                      for (int k = 0; k < 4; k++) pg[np][k] = a[k] + u * (b[k] - a[k]); np++; } }
                  if (np < 3) continue;
                  float nx[8], ny[8]; for (int j = 0; j < np; j++) { nx[j] = pg[j][0] / pg[j][3]; ny[j] = pg[j][1] / pg[j][3]; }
                  for (int gy = 0; gy < GH; gy++) for (int gx = 0; gx < GW; gx++) {
                    float px = (gx + 0.5f) / GW * 2.0f - 1.0f, py = 1.0f - (gy + 0.5f) / GH * 2.0f;
                    int sp = 0, sn = 0;
                    for (int j = 0; j < np; j++) { int k = (j + 1) % np;
                      float e = (nx[k] - nx[j]) * (py - ny[j]) - (ny[k] - ny[j]) * (px - nx[j]);
                      if (e >= 0) sp++; if (e <= 0) sn++; }
                    if (sp == np || sn == np) grid[gy][gx] = (pos == 3) ? '#' : 'S'; } }
                for (int gy = 0; gy < GH; gy++) { grid[gy][GW] = 0; fprintf(stderr, "[FLOOR] grid %s%c", grid[gy], 10); }
                fprintf(stderr, "[FLOOR] tris front=%u straddle=%u behind=%u (n=%u idx=%d) inside-ndc x=[%.3f %.3f] y=[%.3f %.3f] wneg_first64=%u%c",
                    tri_in, tri_straddle, tri_behind, n, dr->indexed, nmn[0], nmx[0], nmn[1], nmx[1], wneg_lo, 10); } }
        }
        if (dr->indexed && s_d3d.vp_ib_mapped) {
            const u32* ib = (const u32*)s_d3d.vp_ib_mapped + (u64)t_batch->vp_parity * VP_MAX_INDICES + dr->ib_first;
            fprintf(stderr, "[FLOOR] idx:");
            for (u32 i = 0; i < dr->index_count && (allv || i < 24); i++) fprintf(stderr, " %u", ib[i]);
            fputc(10, stderr);
        } } }
}

/* The SET_SHADER_CONTROL bits a guest FP's translation depends on. */
#define FP_CTRL_BITS (CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS | CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT)
static u32 rec_fp_ctrl(void)
{
    const rsx_state* st = s_d3d.current_rsx_state;
    return st ? (st->shader_control & FP_CTRL_BITS) : CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
}

/* The draw's depth surface (none when the surface format has no depth), and
 * whether it is a depth-only pass: colour target NONE with a depth surface. */
static void rec_zeta(D3D12DrawRecord* dr)
{
    const rsx_state* st = s_d3d.current_rsx_state;
    dr->zeta_off = 0;
    dr->no_color = 0;
    if (!st || !((st->surface_format >> 5) & 7u)) return;
    dr->zeta_off = st->surface_zeta_offset;
    dr->no_color = st->color_target == 0 && dr->zeta_off != 0;
}

/* Which offscreen surface (if any) does the current RSX state render to?
 * Returns 0 for a display buffer (backbuffer), else the surface's RAW RSX
 * offset. RTs are keyed by raw offset -- a texture bound at the same raw
 * offset is the same buffer (surface and texture registers share the offset
 * space; location bits differ but one title doesn't alias local vs main at
 * one offset), which sidesteps guessing the surface's context DMA location. */
static void rtwb_note_pitch(u32 off, u32 pitch, u32 loc);
static u32 current_rt_off(u32* out_w, u32* out_h, u32 out_mrt[3])
{
    extern int cellGcmOffsetIsDisplay(u32 offset);
    const rsx_state* st = s_d3d.current_rsx_state;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_mrt) out_mrt[0] = out_mrt[1] = out_mrt[2] = 0;
    if (!st) return 0;
    /* SET_SURFACE_COLOR_TARGET: 1 = A, 2 = B, 0x13 = MRT1 (A+B),
     * 0x17 = MRT2 (A+B+C), 0x1F = MRT3 (A+B+C+D). */
    int sel = (st->color_target == 2) ? 1 : 0;
    u32 raw = st->surface_color_offset[sel];
    if (out_mrt) {
        if (st->color_target >= 0x13) out_mrt[0] = st->surface_color_offset[1];
        if (st->color_target >= 0x17) out_mrt[1] = st->surface_color_offset[2];
        if (st->color_target >= 0x1F) out_mrt[2] = st->surface_color_offset[3];
    }
    { static int _rs = -1; if (_rs < 0) _rs = getenv("RT_SEQDBG") ? 1 : 0;
      static u32 _last = 0; static int _n2 = 0;
      if (_rs && st->surface_color_offset[0] != _last && _n2 < 400000) {
          _last = st->surface_color_offset[0]; _n2++;
          fprintf(stderr, "[RTSEQ] #%d -> 0x%X%c", _n2, _last, 10); } }
    { static int _ro = -1; if (_ro < 0) _ro = getenv("RT_OFFDBG") ? 1 : 0;
      static u32 _seen[32]; static int _ns = 0;
      if (_ro) { u32 _k = st->surface_color_offset[0] ^ (st->color_target << 24)
                        ^ (st->surface_clip_w << 8) ^ st->surface_format;
        int _f = 0; for (int _i = 0; _i < _ns; _i++) if (_seen[_i] == _k) _f = 1;
        if (!_f && _ns < 32) { _seen[_ns++] = _k;
        fprintf(stderr, "[RTOFF] fmt=0x%X tgt=0x%X off[0]=0x%X off[1]=0x%X zeta=0x%X clip=%ux%u disp=%d -> 0x%X\n",
                st->surface_format, st->color_target, st->surface_color_offset[0], st->surface_color_offset[1],
                st->surface_zeta_offset, st->surface_clip_w, st->surface_clip_h,
                cellGcmOffsetIsDisplay(raw), cellGcmOffsetIsDisplay(raw) ? 0 : raw); } } }
    rtwb_note_pitch(raw, st->surface_color_pitch[sel], st->surface_color_dma[sel]);
    if (out_mrt) for (int _m = 0; _m < 3; _m++)   /* C/D DMA untracked: assume A's */
        if (out_mrt[_m]) rtwb_note_pitch(out_mrt[_m], st->surface_color_pitch[_m + 1],
                                         st->surface_color_dma[_m == 0 ? 1 : 0]);
    if (cellGcmOffsetIsDisplay(raw)) return 0;
    /* RT_DISPLAY_BY_SIZE=1: also treat a single-target surface whose clip
     * exactly matches the display resolution as the backbuffer.
     *
     * cellGcmSetDisplayBuffer only registers the buffers the FLIP may point at;
     * a guest is free to render into a different surface of the same size and
     * flip to it later (PSGL does). Matching offsets alone then classifies every
     * draw as offscreen, has_display stays 0, and render_frame() -- which is
     * what draws ALL recorded geometry -- is never called. The backbuffer shows
     * only the clear, which looks exactly like "nothing rasterizes". */
    { static int _bs = -1; if (_bs < 0) _bs = getenv("RT_DISPLAY_BY_SIZE") ? 1 : 0;
      if (_bs && st->color_target < 0x13 &&
          st->surface_clip_w == s_d3d.width && st->surface_clip_h == s_d3d.height)
          return 0; }
    /* Surface clip dims when sane; else the window size. Any size works --
     * passes draw normalized full-surface quads -- this only picks resolution. */
    u32 w = st->surface_clip_w, h = st->surface_clip_h;
    /* No lower bound beyond 1: luminance reductions render to 20x11 and 10x5;
     * falling back to the window size made the next pass sample a mostly
     * empty 1280x720 texture (luminance ~0, exposure pinned at its cap ->
     * white race intro) and kept them out of RT_WRITEBACK. */
    if (w < 1 || w > 2048 || h < 1 || h > 2048) { w = 0; h = 0; }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return raw;
}

/* RSX surface colour format (SET_SURFACE_FORMAT bits [4:0]) -> DXGI. Float
 * targets matter: wave's water height maps store SIGNED values (F_W16..),
 * demosaic's differential planes likewise -- RGBA8 clamps them to zero. */
static DXGI_FORMAT rsx_surface_dxgi(u32 fmt)
{
    switch (fmt & 0x1F) {
    case 0x0B: return DXGI_FORMAT_R16G16B16A16_FLOAT; /* F_W16Z16Y16X16 */
    case 0x0C: return DXGI_FORMAT_R32G32B32A32_FLOAT; /* F_W32Z32Y32X32 */
    case 0x0D: return DXGI_FORMAT_R32_FLOAT;          /* F_X32          */
    default:   return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

static u32 s_fsub_ep;
static int off_rt_find(u32 off)
{
    if (!off) return -1;
    /* The answer of last time: a slot is checked, "none" holds until the RT set changes
     * (s_fsub_ep, moved on before and after a slot is filled). */
    static u64 memo[1024];               /* off, 24 bits of the epoch, slot + 1 */
    u64* const m = &memo[((off >> 4) * 0x9E3779B1u) >> 22];
    const u64 v = __atomic_load_n(m, __ATOMIC_RELAXED), key = (u64)off << 32 | (u64)(s_fsub_ep & 0xFFFFFFu) << 8;
    if ((u32)(v >> 32) == off) {
        const int i = (int)(v & 0xFF) - 1;
        if (i >= 0 && s_d3d.off_rt[i].res && s_d3d.off_rt[i].off == off) { s_d3d.off_rt[i].last_frame = s_d3d.frame_count; return i; }
        if (v == key) return -1;
    }
    for (int i = 0; i < MAX_OFF_RTS; i++)
        if (s_d3d.off_rt[i].res && s_d3d.off_rt[i].off == off) {
            s_d3d.off_rt[i].last_frame = s_d3d.frame_count;   /* sampled/bound */
            __atomic_store_n(m, key | (u64)(i + 1), __ATOMIC_RELAXED);
            return i;
        }
    __atomic_store_n(m, key, __ATOMIC_RELAXED);
    return -1;
}

/* SURFACE_FORMAT antialias (bits 12-15): samples across a pixel. Centered 1
 * sample is 1; diagonal (2) and both squares (4) are two across. */
static u32 rsx_aa_x(u32 surface_format)
{
    const u32 a = (surface_format >> 12) & 0xFu;
    return (a >= 3 && a <= 5) ? 2u : 1u;
}

static u32 dxgi_px_bytes(u32 f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT: return 4;
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_B5G6R5_UNORM: return 2;
    case DXGI_FORMAT_R8_UNORM: return 1;
    default: return 0;
    }
}

static u32 rtwb_pitch_of(u32 off);
/* The RT that holds `off` past its start (see s_subcp): its slot, the column
 * in *x and the row in *y. -1 when none, or when `off` is an RT's start. A
 * first-row offset always counts (2-player split: player 2's column). A lower
 * row (4-player split: players 3 and 4) needs the surface's pitch and must be
 * a quadrant (below). */
static int off_rt_find_sub_scan(u32 off, u32 tw, u32 th, u32* x, u32* y);
/* Lookups memoised per batch (s_fsub_ep moves on at each pre-pass, the only place the RT
 * set changes before the SRV loop): the 4-player race asks ~50k times a frame, mostly
 * for the same few hundred textures, and the scan was most of the SRV time.
 * FSUB_CACHE=0 scans every time. */
static u32 s_fsub_ep = 1;
static int off_rt_find_sub(u32 off, u32 tw, u32 th, u32* x, u32* y)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("FSUB_CACHE"); en = !(e && e[0] == '0'); }
    if (!en || !off) return off_rt_find_sub_scan(off, tw, th, x, y);
    static struct { u32 off, tw, th, ep, x, y; int r; } c[4096];
    const u32 k = ((off >> 4) * 0x9E3779B1u ^ tw * 0x85EBCA6Bu ^ th * 0xC2B2AE35u) >> 20;
    if (c[k].ep == s_fsub_ep && c[k].off == off && c[k].tw == tw && c[k].th == th) {
        if (c[k].r >= 0) { s_d3d.off_rt[c[k].r].last_frame = s_d3d.frame_count; *x = c[k].x; *y = c[k].y; }
        return c[k].r;
    }
    u32 cx = 0, cy = 0;
    const int r = off_rt_find_sub_scan(off, tw, th, &cx, &cy);
    c[k].off = off; c[k].tw = tw; c[k].th = th; c[k].ep = s_fsub_ep; c[k].r = r; c[k].x = cx; c[k].y = cy;
    if (r >= 0) { *x = cx; *y = cy; }
    return r;
}
static int off_rt_find_sub_scan(u32 off, u32 tw, u32 th, u32* x, u32* y)
{
    if (!off) return -1;
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        const OffRT* r = &s_d3d.off_rt[i];
        if (!r->res || off <= r->off) continue;
        const u32 aa = r->aa_x ? r->aa_x : 1u;
        const u32 bpp = dxgi_px_bytes(r->dxgi) * aa, d = off - r->off;
        if (!bpp) continue;
        u32 cx, cy = 0;
        if (d < r->w * bpp) {
            if (d % bpp) continue;
            cx = d / bpp;
            /* It must fit in the RT. The loading screen's 1024x1024 icon atlas
             * is uploaded 0x180 past the start of the menu video's 1280x720 RT
             * (GitHub #27): while that RT was still alive the icon showed a
             * slice of the old video. */
            { const u32 pw = (tw + aa - 1) / aa;
              if (tw && th && (th > r->h || cx + pw > r->w)) {
                  static int _n = 0; if (PS3_LOG_FIRST(_n, 16))
                      fprintf(stderr, "[SUBRT] not a region: tex 0x%08X %ux%u at x=%u of rt 0x%08X %ux%u%c",
                              off, tw, th, cx, r->off, r->w, r->h, 10);
                  continue; } }
        } else {
            const u32 pitch = rtwb_pitch_of(r->off);
            if (pitch < r->w * bpp) continue;
            cy = d / pitch; const u32 dx = d % pitch;
            if (cy >= r->h || dx % bpp || dx / bpp >= r->w) continue;
            cx = dx / bpp;
            /* Only a 4-way split quadrant: from the middle row, at the left
             * edge or the middle column, at least a quarter of the RT across
             * and down (the game draws each view at 594x334 in a 640x360
             * quadrant), and inside it. Lookup tables and sprites that merely
             * lie in the RT's memory range matched a looser test and greyed
             * every view. */
            const u32 pw = (tw + aa - 1) / aa;
            if (!tw || !th || cy * 2 != r->h || (cx != 0 && cx * 2 != r->w) ||
                pw * 4 < r->w || th * 4 < r->h || cx + pw > r->w || cy + th > r->h) continue;
        }
        s_d3d.off_rt[i].last_frame = s_d3d.frame_count;
        *x = cx; *y = cy;
        return i;
    }
    return -1;
}

/* Ensure an RT resource exists for this surface; (re)creates the RTV at
 * rt_rtv_heap[i] and the SRV at srv_heap[RT_SRV_BASE+i]. */
/* POST_1X=addr,addr,...: offscreen RTs at these RSX offsets are created at 1x
 * while the scene stays at RSX_RES_SCALE -- cheap full-screen post passes for
 * weaker GPUs. */
static int post1x_match(u32 off)
{
    static int n = -1; static u32 a[64];
    if (n < 0) { n = 0; const char* e = getenv("POST_1X");
        while (e && *e && n < 64) { char* q; u32 v = (u32)strtoul(e, &q, 16);
            if (q == e) break; a[n++] = v; e = (*q == ',') ? q + 1 : q; } }
    for (int i = 0; i < n; i++) if (a[i] == off) return 1;
    return 0;
}
#define RTS(slot) (s_d3d.off_rt[slot].sc ? s_d3d.off_rt[slot].sc : RS2)   /* in halves */
/* [rthitch] (PERF): what off_rt_get / off_ds_get built in one slow job. */
typedef struct { u32 off, w, h, fmt, sc, ds, how; float cr, up, sd; } RtHitch;   /* how: 1 clear, 2 pool, 3 own buffer */
static RtHitch s_rth[24];
static int s_rth_n = 0;
/* Fill an upload image for a new w x h render target from big-endian guest
 * texels, repeating each texel sr x sr times. Each row is converted and
 * widened in cached scratch memory and then copied out: the upload heap is
 * write-combined, so reading it back is very slow (an in-place upscale once
 * took 1.3-1.7 s for a 2048x2048 target -- the Kanaloa Bay freezes). */
static int rt_seed_fill(u8* mp, u32 pitch, const u8* sp, u32 w, u32 h, u32 sr,
                        u32 bpp, u32 gbpp, int rgba8, int half4)
{
    /* sr is in halves (5 = 2.5x): the target is RSZ2(w, sr) x RSZ2(h, sr). Treating
     * it as a whole factor wrote sr rows (and columns) per guest pixel, past the
     * upload's end at every scale above 1x: a crash once a scale change remade
     * every target over guest data that was not blank. */
    const u32 W2 = RSZ2(w, sr);
    const size_t rb = (size_t)w * bpp, wb = (size_t)W2 * bpp;
    u8* const buf = (u8*)malloc(rb + wb);
    if (!buf) return 0;
    u8* restrict const one = buf;
    u8* restrict const wide = buf + rb;
    for (u32 y = 0; y < h; y++) {
        const u8* restrict const srow = sp + (u64)y * w * gbpp;
        if (gbpp == 1) {            /* B8 reads back as (b,b,b,b) */
            for (u32 x = 0; x < w; x++) {
                const u32 v = srow[x] * 0x01010101u;
                memcpy(one + (size_t)x * 4, &v, 4);
            }
        } else if (gbpp == 2) {     /* G8B8: bytes G,B -> R,G (B,A mirror them) */
            for (u32 x = 0; x < w; x++) {
                const u32 g = srow[(size_t)x * 2], b = srow[(size_t)x * 2 + 1];
                const u32 v = g | b << 8 | b << 16 | g << 24;
                memcpy(one + (size_t)x * 4, &v, 4);
            }
        } else if (rgba8) {         /* guest A8R8G8B8 (bytes A,R,G,B) -> R,G,B,A */
            for (u32 x = 0; x < w; x++) {
                u32 v; memcpy(&v, srow + (size_t)x * 4, 4);
                v = v >> 8 | v << 24;
                memcpy(one + (size_t)x * 4, &v, 4);
            }
        } else if (half4) {         /* u16 halves, BE */
            for (u32 x = 0; x < w * 4; x++) {
                u16 v; memcpy(&v, srow + (size_t)x * 2, 2);
                v = (u16)(v >> 8 | v << 8);
                memcpy(one + (size_t)x * 2, &v, 2);
            }
        } else {                    /* u32 floats, BE */
            const u32 nw = (w * bpp) / 4;
            for (u32 x = 0; x < nw; x++) {
                u32 v; memcpy(&v, srow + (size_t)x * 4, 4);
                v = v >> 24 | (v >> 8 & 0xFF00u) | (v << 8 & 0xFF0000u) | v << 24;
                memcpy(one + (size_t)x * 4, &v, 4);
            }
        }
        const u8* out = one;
        if (sr > 2) {
            out = wide;
            for (u32 X = 0; X < W2; X++) {
                u32 x = (u32)(((u64)X * 2) / sr); if (x >= w) x = w - 1;
                memcpy(wide + (size_t)X * bpp, one + (size_t)x * bpp, bpp);
            }
        }
        const u32 y0 = RSZ2(y, sr), y1 = RSZ2(y + 1, sr);   /* the host rows of guest row y */
        for (u32 Y = y0; Y < y1; Y++)
            memcpy(mp + (u64)Y * pitch, out, wb);
    }
    free(buf);
    return 1;
}
static int off_rt_get(u32 off, u32 w, u32 h, u32 rsx_fmt)
{
    if (!off || !s_d3d.rt_rtv_heap || !s_d3d.srv_heap) return -1;
    if (!w) w = s_d3d.width;
    if (!h) h = s_d3d.height;
    DXGI_FORMAT want_fmt = rsx_surface_dxgi(rsx_fmt);
    /* RT_FORCE_RGBA8=1: allocate every offscreen target as R8G8B8A8 rather than
     * its native format. A title whose final composite reads a half-float
     * surface cannot be shown with a plain CopyTextureRegion, and giving it an
     * 8-bit target costs HDR precision but makes the composite a same-format
     * copy. A stopgap for looking at the frame, not a rendering fix. */
    { static int f8 = -1;
      if (f8 < 0) { const char* e = getenv("RT_FORCE_RGBA8"); f8 = e ? atoi(e) : 0; }
      if (f8) want_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; }
    int slot = off_rt_find(off);
    if (slot >= 0) {
        OffRT* r = &s_d3d.off_rt[slot];
        if (r->w == w && r->h == h && r->dxgi == (u32)want_fmt) { r->used = 1; r->last_frame = s_d3d.frame_count; return slot; }
        s_fsub_ep++;   /* off_rt_find_sub memo */
        /* The frame in flight still references this resource -- releasing it here
         * is "was deleted prior to closing the command list" (D3D12 message 921),
         * and every draw recorded against it silently lands nowhere while the
         * replacement reads back empty. wait_for_gpu does not cover the list
         * still being recorded, so the release is deferred instead. */
        defer_release(r->res); r->res = NULL;   /* dims/format changed */
        if (r->up) { defer_release(r->up); r->up = NULL; }
    } else {
        s_fsub_ep++;   /* off_rt_find_sub memo: a new RT */
        for (int i = 0; i < MAX_OFF_RTS; i++)
            if (!s_d3d.off_rt[i].res) { slot = i; break; }
        if (slot < 0) {   /* evict the least recently touched entry; `used` is
                           * per flush, so it alone let a later flush evict an
                           * RT an earlier flush of the same frame had written */
            u64 best = ~0ull;
            for (int i = 0; i < MAX_OFF_RTS; i++) {
                const OffRT* c = &s_d3d.off_rt[i];
                if (c->used || c->last_frame == s_d3d.frame_count) continue;
                if (c->last_frame < best) { best = c->last_frame; slot = i; }
            }
            if (slot < 0)   /* all touched this frame: fall back to per-flush */
                for (int i = 0; i < MAX_OFF_RTS; i++)
                    if (!s_d3d.off_rt[i].used) { slot = i; break; }
            if (slot < 0) return -1;
            /* same hazard as above: the frame may still use it */
            defer_release(s_d3d.off_rt[slot].res);
            s_d3d.off_rt[slot].res = NULL;
            if (s_d3d.off_rt[slot].up) {
                defer_release(s_d3d.off_rt[slot].up);
                s_d3d.off_rt[slot].up = NULL;
            }
        }
    }
    OffRT* r = &s_d3d.off_rt[slot];
    const int rth_on = perf_on();
    RtHitch rth = {0};
    double rth_t = rth_on ? perf_now() : 0.0;
#define RTH_LAP(f) do { if (rth_on) { const double _n = perf_now(); rth.f += (float)((_n - rth_t) * 1e3); rth_t = _n; } } while (0)
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    r->sc = post1x_match(off) ? 2u : RS2;
    td.Width = RSZ2(w, r->sc); td.Height = RSZ2(h, r->sc); td.DepthOrArraySize = 1; td.MipLevels = 1;
    /* RGBA8 targets are TYPELESS so an sRGB RTV can alias them (see
     * dr_srgb_rtv); every other view names want_fmt explicitly. */
    td.Format = (want_fmt == DXGI_FORMAT_R8G8B8A8_UNORM && srgb_rtv_on())
              ? DXGI_FORMAT_R8G8B8A8_TYPELESS : want_fmt;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = want_fmt;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, &cv,
            &IID_ID3D12Resource, (void**)&r->res)))
        return -1;
    RTH_LAP(cr);
    r->off = off; r->w = w; r->h = h; r->dxgi = (u32)want_fmt;
    s_fsub_ep++;             /* off_rt_find: there is one at off now */
    s_rt_wgen[slot]++;   /* a new resource (or surface) in this slot: its s_subcp copy is stale */
    static int lnew = -1; if (lnew < 0) lnew = getenv("SUBCP_LOG_NEW") ? 1 : 0;
    if (subcp_log_on() || lnew)
        fprintf(stderr, "[SUBCP] f=%u NEW slot=%d off=%08X %ux%u tid=%lu%c", s_d3d.frame_count, slot, off, w, h, GetCurrentThreadId(), 10);
    r->st = D3D12_RESOURCE_STATE_COPY_DEST;
    r->used = 1;
    r->last_frame = s_d3d.frame_count;
    rdoc_name((ID3D12Object*)r->res, "rt 0x%08X %ux%u rsxfmt %02X", off, w, h, rsx_fmt);

    int zclear = 0;
    /* Populate the new RT from guest memory: titles CPU-initialise their
     * render-target buffers (wave fills the height fields with texels of
     * (0,0,0, 1.0f) -- the .w is 'inverse of mass'; from an all-zero GPU
     * resource the water simulation can never boot). Guest data is
     * big-endian and tightly packed. */
    {
        extern uint8_t* vm_base;
        extern u32 cellGcmResolveOffset(u32);
        u32 bpp = (want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u :
                  (want_fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16u :
                  (want_fmt == DXGI_FORMAT_R32_FLOAT) ? 4u : 4u;
        /* Seed the whole RS-scaled resource: copying only w x h filled the
         * top-left quadrant at RS=2 and left the rest black. Water reflections
         * sample the never-drawn band of the 640x480 reflection RT, and that
         * half-width edge showed as a hard vertical seam. RT_SEED_SCALE=0
         * restores the 1x copy. */
        static int sscale = -1;
        if (sscale < 0) { const char* e = getenv("RT_SEED_SCALE"); sscale = e ? atoi(e) : 1; }
        const u32 sr = sscale ? r->sc : 2u;   /* halves */
        u32 pitch = (RSZ2(w, sr) * bpp + 255) & ~255u;
        u32 src = cellGcmResolveOffset(off);
        if (vm_base && src != 0xFFFFFFFFu) {
            const u8* sp = vm_base + src;
            /* B8 (9) and G8B8 (0xA) surfaces also land in an RGBA8
             * resource, but guest memory holds 1 / 2 bytes per pixel.
             * Reading them at 4 filled MotorStorm's 2048x2048 B8 ground
             * atlas (0x06690000) with 4 shrunken copies plus whatever
             * lies past it -- the pale patches by the Kanaloa sign.
             * RT_SEED_B8=0 restores the old 4-byte read. */
            static int sb8 = -1, szero = -1;
            if (sb8 < 0) { const char* e = getenv("RT_SEED_B8"); sb8 = e ? atoi(e) : 1; }
            if (szero < 0) { const char* e = getenv("RT_SEED_ZERO"); szero = e ? atoi(e) : 1; }
            const u32 cf = rsx_fmt & 0x1F;
            const u32 gbpp = (sb8 && want_fmt == DXGI_FORMAT_R8G8B8A8_UNORM)
                           ? (cf == 9 ? 1u : cf == 0xA ? 2u : 4u) : bpp;
            /* All-zero source: clear the target on the GPU (below, once it has
             * an RTV) for the same texels without an upload. RT_SEED_ZERO=0
             * reverts. */
            zclear = szero && !sp[0]
                  && !memcmp(sp, sp + 1, (size_t)((u64)w * h * gbpp - 1));
            const u64 ubytes = (u64)pitch * RSZ2(h, sr);
            ID3D12Resource* ub = NULL; u64 uat = 0; u8* mp = NULL;
            if (zclear) {
                rth.how = 1;
            } else if ((mp = burst_alloc(ubytes, &uat)) != NULL) {
                ub = s_bp; rth.how = 2;
            } else {
                D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC bd = {0};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = ubytes; bd.Height = 1; bd.DepthOrArraySize = 1;
                bd.MipLevels = 1; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                void* m0 = NULL; D3D12_RANGE nr = {0,0};
                if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(
                        s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                        &IID_ID3D12Resource, (void**)&r->up))
                    && SUCCEEDED(r->up->lpVtbl->Map(r->up, 0, &nr, &m0)) && m0) {
                    ub = r->up; mp = (u8*)m0; rth.how = 3;
                }
            }
            RTH_LAP(up);   /* includes the zero scan */
            if (mp) {
                const int filled = rt_seed_fill(mp, pitch, sp, w, h, sr, bpp, gbpp,
                                                want_fmt == DXGI_FORMAT_R8G8B8A8_UNORM,
                                                want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
                if (ub != s_bp) ub->lpVtbl->Unmap(ub, 0, NULL);
                D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                cdst.pResource = r->res;
                cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                csrc.pResource = ub;
                csrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                csrc.PlacedFootprint.Offset             = uat;
                csrc.PlacedFootprint.Footprint.Format   = want_fmt;
                csrc.PlacedFootprint.Footprint.Width    = RSZ2(w, sr);
                csrc.PlacedFootprint.Footprint.Height   = RSZ2(h, sr);
                csrc.PlacedFootprint.Footprint.Depth    = 1;
                csrc.PlacedFootprint.Footprint.RowPitch = pitch;
                if (filled)   /* else the pool still holds an older upload */
                    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);
            }
            RTH_LAP(sd);
        }
        {
            D3D12_RESOURCE_BARRIER b = {0};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = r->res;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter  = zclear ? D3D12_RESOURCE_STATE_RENDER_TARGET
                                              : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
            r->st = b.Transition.StateAfter;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    { D3D12_RENDER_TARGET_VIEW_DESC rv = {0};
      rv.Format = want_fmt; rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
      s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, r->res, &rv, rh);
      if (zclear) {   /* matches the optimized clear value above */
          const float z[4] = {0};
          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, z, 0, NULL);
          D3D12_RESOURCE_BARRIER b = {0};
          b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
          b.Transition.pResource   = r->res;
          b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
          b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
          b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
          s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
          r->st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
      }
      if (td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
          rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
          rh.ptr += (u64)MAX_OFF_RTS * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
              s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
          s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, r->res, &rv, rh);
      } }

    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = want_fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE sh;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
    sh.ptr += (u64)(RT_SRV_BASE + slot) * s_d3d.srv_inc;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, r->res, &sv, sh);

    if (rth_on && s_rth_n < (int)(sizeof s_rth / sizeof s_rth[0])) {
        rth.off = off; rth.w = w; rth.h = h; rth.fmt = rsx_fmt; rth.sc = r->sc;
        s_rth[s_rth_n++] = rth;
    }
#undef RTH_LAP
    static int _log = 0;
    if (PS3_LOG_FIRST(_log, 8))
        printf("[D3D12] offscreen RT %d: off=0x%X %ux%u (render-to-texture)\n",
               slot, off, w, h);
    return slot;
}

static D3D12_CPU_DESCRIPTOR_HANDLE off_rt_rtv(int slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return rh;
}

/* Per-draw window slots known to already hold the plain null SRV (2D, RGBA8,
 * default mapping). Most of a draw's 16 units are unset, and rewriting those
 * nulls every draw of every frame was most of the prepass SRV time. Only nulls
 * are remembered: a real view's resource can be freed and its address reused.
 * SRV_NULL_CACHE=0 disables. (s_srv_null is defined next to SRV_HEAP_SIZE.) */

static void srv_create(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* res, DXGI_FORMAT fmt, UINT mapping, int cube)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = mapping;
    /* -1 = every level the resource has (guest textures carry their mip
     * chain; render targets have one level). A null view needs a real count. */
    sv.Texture2D.MipLevels = res ? (UINT)-1 : 1;
    if (cube == 2) {   /* volume: must match the Texture3D declaration */
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sv.Texture3D.MipLevels = res ? (UINT)-1 : 1;
        sv.Texture3D.MostDetailedMip = 0;
        sv.Texture3D.ResourceMinLODClamp = 0.0f;
    } else if (cube) {   /* must match the TextureCube declaration in the HLSL */
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = res ? (UINT)-1 : 1;
        sv.TextureCube.MostDetailedMip = 0;
        sv.TextureCube.ResourceMinLODClamp = 0.0f;
    }
    double _cw = perf_on() ? perf_now() : 0.0;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, res, &sv, h);
    if (perf_on()) { s_perf_srvw += perf_now() - _cw; s_perf_nsrvw++; }
}
/* SRV_STAGE (default 1, =0 off): the draws' texture windows move by a draw or two every frame, so
 * thousands of slots a frame got a view that other slots already held, each made anew by the
 * driver. Each distinct view is made once in a CPU-only heap and copied from there. Entries carry
 * the release generation of their resource like s_srvc (needs SRVC_GEN). */
#define SRV_STG_N 4096u
static int srv_stage_copy(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* res, DXGI_FORMAT fmt, UINT mapping, int cube)
{
    static int on = -1;
    static ID3D12DescriptorHeap* heap; static ID3D12Device* dev; static D3D12_CPU_DESCRIPTOR_HANDLE base;
    static struct { void* res; u32 fmt, map, cube, gen; } e[SRV_STG_N];
    if (on < 0) { const char* v = getenv("SRV_STAGE"); on = !(v && v[0] == '0') && srvc_gen_on(); }
    if (!on) return 0;
    if (dev != s_d3d.device) {
        dev = s_d3d.device; heap = NULL; memset(e, 0, sizeof e);
        D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = SRV_STG_N;
        if (FAILED(dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&heap))) { heap = NULL; on = 0; return 0; }
        heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &base);
    }
    const u32 gen = res ? s_srvc_relgen[srvc_bucket(res)] : 0;
    const u32 k = ((u32)((uintptr_t)res >> 6) * 0x9E3779B1u ^ (u32)fmt * 0x85EBCA6Bu ^ mapping * 0xC2B2AE35u ^ (u32)cube << 20) >> 20;
    D3D12_CPU_DESCRIPTOR_HANDLE c = base; c.ptr += (u64)k * s_d3d.srv_inc;
    if (!(e[k].fmt == (u32)fmt && e[k].res == res && e[k].map == mapping && e[k].cube == (u32)cube && e[k].gen == gen)) {
        srv_create(c, res, fmt, mapping, cube);
        e[k].res = res; e[k].fmt = (u32)fmt; e[k].map = mapping; e[k].cube = (u32)cube; e[k].gen = gen;
    }
    dev->lpVtbl->CopyDescriptorsSimple(dev, 1, h, c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return 1;
}

/* Write a texture SRV (or a null SRV when res == NULL) at an absolute SRV
 * heap slot. Used to fill per-draw t0-t3 descriptor windows. */
static void srv_write_ex(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt,
                         UINT mapping, int cube)
{
    static int nc = -1;
    if (nc < 0) { const char* e = getenv("SRV_NULL_CACHE"); nc = e ? atoi(e) : 1; }
    s_perf_nsrvc++;
    const int plain_null = !res && !cube && fmt == DXGI_FORMAT_R8G8B8A8_UNORM &&
                           mapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    static int sc = -1;
    if (sc < 0) { const char* e = getenv("SRV_CACHE"); sc = e ? atoi(e) : 1; }
    if (sc && res && heap_slot >= DRAW_SRV_BASE0 && heap_slot < SRV_HEAP_SIZE &&
        s_srvc[heap_slot].res == res && s_srvc[heap_slot].fmt == (u32)fmt &&
        s_srvc[heap_slot].map == mapping && s_srvc[heap_slot].cube == (u32)cube &&
        (!srvc_gen_on() || s_srvc[heap_slot].gen == s_srvc_relgen[srvc_bucket(res)])) return;
    if (heap_slot < SRV_HEAP_SIZE) {
        if (nc && plain_null && s_srv_null[heap_slot]) return;
        s_srv_null[heap_slot] = (uint8_t)plain_null;
        s_srvc[heap_slot].res = res; s_srvc[heap_slot].fmt = (u32)fmt;
        s_srvc[heap_slot].map = mapping; s_srvc[heap_slot].cube = (u32)cube;
        s_srvc[heap_slot].gen = res ? s_srvc_relgen[srvc_bucket(res)] : 0;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &h);
    h.ptr += (u64)heap_slot * s_d3d.srv_inc;
    if (heap_slot >= DRAW_SRV_BASE0 && srv_stage_copy(h, res, fmt, mapping, cube)) return;
    srv_create(h, res, fmt, mapping, cube);
}

static void srv_write(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt, UINT mapping)
{
    srv_write_ex(heap_slot, res, fmt, mapping, 0);
}

static void off_rt_transition(int slot, D3D12_RESOURCE_STATES to)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (r->st == to) return;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = r->res;
    b.Transition.StateBefore = r->st;
    b.Transition.StateAfter  = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    s_cnt_bar++;
    r->st = to;
}

static void snap_take(const D3D12DrawRecord* dr)
{
    for (int u = 0; u < NTEX; u++) {
        const int rt = dr->tex_rt[u];
        if (rt < 0 || rt >= MAX_OFF_RTS || !s_d3d.off_rt[rt].res) continue;
        OffRT* r = &s_d3d.off_rt[rt];
        if (s_snap[u].res && (s_snap[u].w != r->w || s_snap[u].h != r->h || s_snap[u].dxgi != r->dxgi)) {
            srvc_forget(s_snap[u].res);
            defer_release(s_snap[u].res); s_snap[u].res = NULL;
        }
        if (!s_snap[u].res) {
            D3D12_RESOURCE_DESC rd; r->res->lpVtbl->GetDesc(r->res, &rd);
            rd.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                    D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&s_snap[u].res))) { s_snap[u].res = NULL; continue; }
        }
        s_snap[u].off = r->off; s_snap[u].w = r->w; s_snap[u].h = r->h; s_snap[u].dxgi = r->dxgi;
        off_rt_transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
        s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list, s_snap[u].res, r->res); s_cnt_cp++; s_cnt_cpk[0]++;
    }
}

static int off_ds_find(u32 off)
{
    if (!off) return -1;
    for (int i = 0; i < MAX_OFF_DS; i++)
        if (s_d3d.off_ds[i].res && s_d3d.off_ds[i].off == off) return i;
    return -1;
}

/* An offset can be both a colour RT and a depth surface (the guest reuses the
 * memory). Which one does draw d read? The most recent earlier write to it this
 * frame decides: 1 = depth, 0 = colour, -1 = none this frame. Reading a colour
 * RT as depth runs ds_convert into that same RT and paints it depth-1.0 yellow. */
static int tex_last_write_is_depth_scan(u32 d, u32 raw)
{
    for (u32 k = d; k-- > 0;) {
        const D3D12DrawRecord* r = &t_batch->draws[k];
        if (!r->is_vp) continue;
        const int col = !r->no_color && (r->rt_off == raw || r->rt_mrt[0] == raw ||
                                         r->rt_mrt[1] == raw || r->rt_mrt[2] == raw);
        if (r->is_clear) {
            if (col && (r->clear_mask & 0xF0u)) return 0;
            if (r->zeta_off == raw && (r->clear_mask & 0x03u)) return 1;
            continue;
        }
        if (col) return 0;
        if (r->zeta_off == raw) return 1;
    }
    return -1;
}

/* The scan above is O(draws) and runs per bound depth texture per draw, so a
 * race frame (~5000 draws, shadow map sampled by most of them) spent ~40 ms in
 * it, twice. Instead, the first query for an offset each frame walks the draws
 * forward once and keeps the answer for every draw. tlw_reset() at the start of
 * the RT pre-pass drops the tables. TLW_CACHE=0 uses the scan. */
#define TLW_MAX 8
static u32 s_tlw_raw[TLW_MAX];
static int s_tlw_n = 0;
static signed char s_tlw_hist[TLW_MAX][MAX_DRAWS];
static void tlw_reset(void) { s_tlw_n = 0; }
static int tex_last_write_is_depth(u32 d, u32 raw)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("TLW_CACHE"); on = e ? atoi(e) : 1; }
    const u32 n = t_batch->draw_count < MAX_DRAWS ? t_batch->draw_count : MAX_DRAWS;
    if (!on || d >= n) return tex_last_write_is_depth_scan(d, raw);
    int t = -1;
    for (int i = 0; i < s_tlw_n; i++) if (s_tlw_raw[i] == raw) { t = i; break; }
    if (t < 0) {
        if (s_tlw_n >= TLW_MAX) return tex_last_write_is_depth_scan(d, raw);
        t = s_tlw_n++;
        s_tlw_raw[t] = raw;
        signed char st = -1;
        for (u32 k = 0; k < n; k++) {
            s_tlw_hist[t][k] = st;          /* state before draw k */
            const D3D12DrawRecord* r = &t_batch->draws[k];
            if (!r->is_vp) continue;
            const int col = !r->no_color && (r->rt_off == raw || r->rt_mrt[0] == raw ||
                                             r->rt_mrt[1] == raw || r->rt_mrt[2] == raw);
            if (r->is_clear) {
                if (col && (r->clear_mask & 0xF0u)) st = 0;
                else if (r->zeta_off == raw && (r->clear_mask & 0x03u)) st = 1;
                continue;
            }
            if (col) st = 0;
            else if (r->zeta_off == raw) st = 1;
        }
    }
    return s_tlw_hist[t][d];
}

static D3D12_CPU_DESCRIPTOR_HANDLE off_ds_dsv(int i)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.ds_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.ds_heap, &h);
    h.ptr += (u64)i * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return h;
}

static void off_ds_transition(int i, D3D12_RESOURCE_STATES to)
{
    OffDS* z = &s_d3d.off_ds[i];
    if (z->st == to) return;
    D3D12_RESOURCE_BARRIER br = {0};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource   = z->res;
    br.Transition.StateBefore = z->st;
    br.Transition.StateAfter  = to;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &br);
    s_cnt_bar++;
    z->st = to;
}

/* The depth surface at this zeta offset, made on first use at the size of the
 * pass that binds it. A larger pass on the same offset grows it (contents
 * lost); a smaller one uses it as it is, so passes of two sizes sharing one
 * depth surface do not recreate it every frame. With the pool full, an entry
 * no pass bound this frame makes way. */
/* Depth surfaces the guest samples at a larger size than it renders them with
 * its surface clip. MotorStorm's Ultra shadows (gfx_shadows 3, shadowMapScale
 * 2) scale the cascade viewports and the shadow texture to 2048x4096 but keep
 * the 1024x2048 surface clip; on the RSX those viewports would overflow the
 * surface (GitHub #15). The size a depth-compare fetch asks for is noted here,
 * and the next frames' depth surface at that offset is made that size. */
/* The reverse, `exact`: split-screen races sample a smaller shadow map than the
 * clip (shadowMapScale: 819x1638 with 2 players, 512x1024 with 4, of the
 * 1024x2048 surface), and their cascade passes draw only into that corner. A
 * surface kept at the clip size made the normalized lookups land too far (1.25x
 * and 2x), so shadows showed only where that happened to match, in blocks. Then
 * the surface is made exactly the sampled size. */
static struct { u32 off, w, h; int exact; } s_ds_big[4];
static void ds_big_note_ex(u32 off, u32 w, u32 h, int exact)
{
    if (!off || w > 4096 || h > 4096 || !w || !h) return;
    int i = 0;
    for (; i < 4 && s_ds_big[i].off && s_ds_big[i].off != off; i++) {}
    if (i == 4) return;
    if (s_ds_big[i].w != w || s_ds_big[i].h != h || s_ds_big[i].exact != exact)
        fprintf(stderr, "[dsbig] depth 0x%08X sampled at %ux%u: rendered at that size from now on%s%c",
                off, w, h, exact ? " (not its clip's)" : "", 10);
    s_ds_big[i].off = off; s_ds_big[i].w = w; s_ds_big[i].h = h; s_ds_big[i].exact = exact;
}
static void ds_big_note(u32 off, u32 w, u32 h) { ds_big_note_ex(off, w, h, 0); }
static int ds_big_exact(u32 off)
{
    for (int i = 0; i < 4 && s_ds_big[i].off; i++) if (s_ds_big[i].off == off) return s_ds_big[i].exact;
    return 0;
}
static void ds_big_size(u32 off, u32* w, u32* h)
{
    for (int i = 0; i < 4 && s_ds_big[i].off; i++)
        if (s_ds_big[i].off == off) {
            if (s_ds_big[i].exact) { *w = s_ds_big[i].w; *h = s_ds_big[i].h; return; }
            if (s_ds_big[i].w > *w) *w = s_ds_big[i].w;
            if (s_ds_big[i].h > *h) *h = s_ds_big[i].h;
            return;
        }
}

static int off_ds_get(u32 off, u32 w, u32 h)
{
    if (!off || !w || !h) return off_ds_find(off);
    int i = off_ds_find(off);
    if (i >= 0) {
        OffDS* z = &s_d3d.off_ds[i];
        z->last_frame = s_d3d.frame_count;
        const int exact = ds_big_exact(off);
        if (exact ? (w == z->w && h == z->h) : (w <= z->w && h <= z->h)) return i;
        if (!exact) { if (z->w > w) w = z->w; if (z->h > h) h = z->h; }
    } else {
        for (i = 0; i < MAX_OFF_DS && s_d3d.off_ds[i].res; i++) {}
        if (i >= MAX_OFF_DS) {
            for (i = 0; i < MAX_OFF_DS && s_d3d.off_ds[i].last_frame == s_d3d.frame_count; i++) {}
            if (i >= MAX_OFF_DS) return -1;
        }
    }
    if (s_d3d.off_ds[i].res) {
        /* The open command list may still reference it (see off_rt_get). */
        defer_release(s_d3d.off_ds[i].res);
        s_d3d.off_ds[i].res = NULL;
    }
    if (!s_d3d.ds_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hd.NumDescriptors = MAX_OFF_DS;
        if (FAILED(s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.ds_heap)))
            return -1;
    }
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = RSZ(w); td.Height = RSZ(h); td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R24G8_TYPELESS; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    cv.DepthStencil.Depth = 1.0f;
    OffDS* z = &s_d3d.off_ds[i];
    const double rth_t = perf_on() ? perf_now() : 0.0;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
            &IID_ID3D12Resource, (void**)&z->res)))
        return -1;
    if (perf_on() && s_rth_n < (int)(sizeof s_rth / sizeof s_rth[0])) {
        RtHitch t = {0};
        t.off = off; t.w = w; t.h = h; t.sc = RS2; t.ds = 1;
        t.cr = (float)((perf_now() - rth_t) * 1e3);
        s_rth[s_rth_n++] = t;
    }
    z->off = off; z->w = w; z->h = h;
    z->st = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    z->cleared = 0; z->gen = 0; z->conv_gen = 0xFFFFFFFFu; z->conv_rt = -1;
    z->last_frame = s_d3d.frame_count;
    D3D12_DEPTH_STENCIL_VIEW_DESC dv = {0};
    dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    s_d3d.device->lpVtbl->CreateDepthStencilView(s_d3d.device, z->res, &dv, off_ds_dsv(i));
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE sh;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
    sh.ptr += (u64)(DS_SRV_BASE + i * 2) * s_d3d.srv_inc;
    sv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, z->res, &sv, sh);
    sh.ptr += s_d3d.srv_inc;
    sv.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    sv.Texture2D.PlaneSlice = 1;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, z->res, &sv, sh);
    return i;
}

/* Pipeline for the colour copy of a depth surface: what a guest sampling the
 * surface as A8R8G8B8 reads. The D24S8 word sits big-endian in memory, depth in
 * the top 24 bits, so the bytes are A = depth[23:16], R = depth[15:8],
 * G = depth[7:0], B = stencil. */
static int dsconv_init(void)
{
    if (s_d3d.dsconv_pso) return 1;
    static int failed = 0;
    if (failed) return 0;
    failed = 1;
    static const char vs[] =
        "float4 main(uint id : SV_VertexID) : SV_Position {\n"
        "    float2 p = float2((id << 1) & 2, id & 2);\n"
        "    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
        "}\n";
    static const char ps[] =
        "Texture2D<float> dz : register(t0);\n"
        "Texture2D<uint2> dst : register(t1);\n"
        "float4 main(float4 pos : SV_Position) : SV_Target {\n"
        "    int3 p = int3(pos.xy, 0);\n"
        "    uint d = (uint)round(saturate(dz.Load(p)) * 16777215.0);\n"
        "    uint s = dst.Load(p).y;\n"
        "    return float4((d >> 8) & 255u, d & 255u, s & 255u, d >> 16) / 255.0;\n"
        "}\n";
    ID3DBlob *vb = NULL, *pb = NULL, *err = NULL;
    if (FAILED(D3DCompile(vs, sizeof vs - 1, "dsconv_vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &err)) ||
        FAILED(D3DCompile(ps, sizeof ps - 1, "dsconv_ps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &err))) {
        printf("[D3D12] depth copy shader: %s%c", err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?", 10);
        return 0;
    }
    D3D12_DESCRIPTOR_RANGE rg = {0};
    rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rg.NumDescriptors = 2;
    D3D12_ROOT_PARAMETER rp = {0};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable.NumDescriptorRanges = 1;
    rp.DescriptorTable.pDescriptorRanges = &rg;
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 1; rd.pParameters = &rp;
    ID3DBlob* sig = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0, sig->lpVtbl->GetBufferPointer(sig),
               sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&s_d3d.dsconv_rs)))
        return 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.dsconv_rs;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb);
    pd.VS.BytecodeLength  = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
    pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    if (FAILED(s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
            s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.dsconv_pso)))
        return 0;
    failed = 0;
    return 1;
}

/* Refresh the colour copy (offscreen RT `rt`) of depth surface `i`. Leaves
 * the guest path's root signature, heaps and targets unbound. */
static void ds_convert(int i, int rt)
{
    if (rt < 0 || !dsconv_init()) return;
    if (rt < MAX_OFF_RTS) s_rt_wgen[rt]++;          /* rewrites the RT: s_subcp copies are stale */
    ID3D12GraphicsCommandList* cl = s_d3d.cmd_list;
    OffRT* r = &s_d3d.off_rt[rt];
    off_ds_transition(i, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    off_rt_transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = off_rt_rtv(rt);
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rh, FALSE, NULL);
    D3D12_VIEWPORT vp = {0, 0, (float)RSZ2(r->w, RTS(rt)), (float)RSZ2(r->h, RTS(rt)), 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)RSZ2(r->w, RTS(rt)), (LONG)RSZ2(r->h, RTS(rt))};
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_d3d.dsconv_rs);
    cl->lpVtbl->SetPipelineState(cl, s_d3d.dsconv_pso);
    ID3D12DescriptorHeap* hp[] = { s_d3d.srv_heap };
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, hp);
    D3D12_GPU_DESCRIPTOR_HANDLE gh;
    s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
    gh.ptr += (u64)(DS_SRV_BASE + i * 2) * s_d3d.srv_inc;
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, gh);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->DrawInstanced(cl, 3, 1, 0, 0);
    off_ds_transition(i, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    s_d3d.off_ds[i].conv_gen = s_d3d.off_ds[i].gen;
    s_d3d.off_ds[i].conv_rt = rt;
}

/* Set by the present entry point: 1 = this batch ends with a swapchain
 * Present, 0 = execute the recorded draws only. An OFFSCREEN-only batch (a
 * render-to-texture pass) must still run -- it is what fills the texture a
 * later batch samples -- but presenting it would show a half-built frame. */
static int s_present_this_frame = 1;
static int s_bb_keep = 0;   /* next render_frame continues a split frame */
static u32 s_perf_why[4];       /* VB flush cause: vp_vb, vb, ib, draws (PERF) */
static u32 s_perf_npresent = 0;
static u64 s_perf_prim[2][16];  /* guest verts by [indexed][primitive] (PRIMHIST) */ /* real swapchain Presents (PERF) */
static u32 s_vbflush_n = 0;  /* mid-frame flushes so far (RSX_CAP_FLUSH) */

/* Resolve a DRAW_*_TEX value: a hex raw offset, or the literal "duck" for the
 * content-identified duck texture. */
static u32 draw_filter_tex(const char* e)
{
    if (!e) return 0;
    if (e[0] == 'd' && e[1] == 'u') return s_duck_raw;
    return (u32)strtoul(e, NULL, 16);
}

/* Copy the current backbuffer into s_screen_copy. Called mid-frame the moment
 * the reduced-viewport passes finish -- this title renders its reflection into
 * the TOP-LEFT REGION of the render target and the main scene then overwrites
 * it, so a snapshot taken at end of frame contains the scene, not the
 * reflection. Also called at end of frame as a fallback for frames with no
 * reduced-viewport pass. */
static void screen_copy_capture(u32 fi)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
    if (!en || !s_d3d.device) return;
            if (!s_screen_copy) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td = {0};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = RSZ(s_d3d.width); td.Height = RSZ(s_d3d.height);
                td.DepthOrArraySize = 1; td.MipLevels = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                        s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                        &IID_ID3D12Resource, (void**)&s_screen_copy)))
                    s_screen_copy = NULL;
            }
            if (s_screen_copy) {
                D3D12_RESOURCE_BARRIER bb[2] = {0};
                bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bb[0].Transition.pResource   = s_d3d.render_targets[fi];
                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bb[1] = bb[0];
                bb[1].Transition.pResource   = s_screen_copy;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list,
                    s_screen_copy, s_d3d.render_targets[fi]);

                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                /* SCREENCOPY_DUMP=1: stage the captured image into the readback
                 * buffer so it can be written out and LOOKED AT. Claiming a
                 * capture happened is not the same as showing what is in it. */
                { static int sd = -1;
                  if (sd < 0) { const char* e = getenv("SCREENCOPY_DUMP"); sd = e ? atoi(e) : 0; }
                  if (sd && s_d3d.readback_buf) {
                      D3D12_RESOURCE_BARRIER t = {0};
                      t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                      t.Transition.pResource   = s_screen_copy;
                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);

                      D3D12_TEXTURE_COPY_LOCATION cd = {0}, cs = {0};
                      cd.pResource = s_d3d.readback_buf;
                      cd.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                      cd.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
                      cd.PlacedFootprint.Footprint.Width    = s_d3d.width;
                      cd.PlacedFootprint.Footprint.Height   = s_d3d.height;
                      cd.PlacedFootprint.Footprint.Depth    = 1;
                      cd.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
                      cs.pResource = s_screen_copy;
                      cs.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                      D3D12_BOX scbx = { 0, 0, 0, s_d3d.width, s_d3d.height, 1 };
                      s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cd, 0, 0, 0, &cs, &scbx);

                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);
                      s_sc_dump_pending = 1;
                  } }
            }

}

/* rsx_topology -> D3D_PRIMITIVE_TOPOLOGY. Spelled out rather than relying on
 * the two enums happening to agree: the draw record carries the neutral value
 * so a second backend can read it, and this is the one place it becomes a D3D
 * one. */
static D3D12_PRIMITIVE_TOPOLOGY topo_to_d3d(u32 t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case RSX_TOPOLOGY_LINES:          return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case RSX_TOPOLOGY_LINE_STRIP:     return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case RSX_TOPOLOGY_TRIANGLES:      return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    default:                          return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
}

/* GCM_GUEST_FB=<off>,<w>,<h>,<pitch> -- present the guest display buffer.
 *
 * A title that composites its final image with the RSX 2D engine assembles it
 * in GUEST memory: nv3089_blit is a CPU copy and never touches D3D12, and the
 * draw pass below only runs when a recorded draw targets the display surface,
 * which for such a title never happens. The frame is finished, in the wrong
 * memory, and the swapchain shows only the clear. Copy it across.
 *
 * Off unless the offset and geometry are given, so nothing else changes. */
/* GPU-side composite of an offscreen RT onto the backbuffer.
 *
 * A title that finishes its frame with the RSX 2D engine blits a rendered
 * surface into the display buffer. That surface lives in guest RAM, which the
 * D3D12 path never writes -- the scene is on the GPU -- so the CPU copy in
 * nv3089_blit faithfully moves zeros. The backend already holds the same
 * surface as a texture, so do the composite here instead. Triggered from
 * cellGcmSys under GCM_COMPOSITE_RT. */
static u32 s_composite_src = 0;
static int s_last_drawn_slot = -1;
static u32 s_last_drawn_off  = 0;

void rsx_d3d12_composite_from_offscreen(u32 raw_off) { s_composite_src = raw_off; }

#include "rsx_multiscreen.inc"

/* Resolution scale changed live (rsx_res_scale2_split: the split-screen pop-up
 * raising it for the other monitors, or back), or an extra monitor's window was
 * made at the old scale. Between frames with the GPU idle: the swap chains and
 * every surface sized by the scale are made again at the new size. The game
 * redraws its surfaces every frame; a render target is seeded from guest memory
 * again, as when it was first made. Fragment programs bake the scale in, so
 * their pipelines are rebuilt (vp_gen; the HLSL differs, so the disk cache keeps
 * both). */
static void res_scale_apply(void)
{
    if (!s_d3d.swap_chain) return;
    const unsigned want = rsx_res_scale2_wanted();
    const int change = want && want != RS2;
    int misfit = 0;
    for (int i = 0; i < s_ms.n; i++) if (s_ms.bw[i] != RSZ2(s_d3d.width, change ? want : RS2)) misfit = 1;
    if (!change && !misfit) return;
    wait_for_gpu();
    const unsigned was = RS2;
    if (change) {
        rsx_res_scale2_set(want);
        for (u32 i = 0; i < FRAME_COUNT; i++)
            if (s_d3d.render_targets[i]) { s_d3d.render_targets[i]->lpVtbl->Release(s_d3d.render_targets[i]); s_d3d.render_targets[i] = NULL; }
        HRESULT hr = s_d3d.swap_chain->lpVtbl->ResizeBuffers(s_d3d.swap_chain, FRAME_COUNT,
            RSZ(s_d3d.width), RSZ(s_d3d.height), DXGI_FORMAT_UNKNOWN,
            s_d3d.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        if (FAILED(hr)) {
            fprintf(stderr, "[resscale] swap chain resize failed (0x%08lX): staying at x%g%c", hr, was * 0.5, 10);
            rsx_res_scale2_set(was);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE rtv;
        s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv);
        for (u32 i = 0; i < FRAME_COUNT; i++) {
            s_d3d.swap_chain->lpVtbl->GetBuffer(s_d3d.swap_chain, i, &IID_ID3D12Resource, (void**)&s_d3d.render_targets[i]);
            s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, s_d3d.render_targets[i], NULL, rtv);
            rtv.ptr += s_d3d.rtv_descriptor_size;
        }
        s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
        if (s_ms.src_w) { s_ms.src_w = RSZ(s_d3d.width); s_ms.src_h = RSZ(s_d3d.height); }   /* the resize showed the whole buffer */
    }
    if (RS2 != was) {
        /* The shared depth buffer (RSZ(2048) square, see the device setup). */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC dd = {0};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = RSZ(2048); dd.Height = RSZ(2048); dd.DepthOrArraySize = 1; dd.MipLevels = 1;
        dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dd.SampleDesc.Count = 1;
        dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE dc = {0}; dc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dc.DepthStencil.Depth = 1.0f;
        ID3D12Resource* db = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &dd,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc, &IID_ID3D12Resource, (void**)&db))) {
            defer_release(s_d3d.depth_buffer);
            s_d3d.depth_buffer = db;
            D3D12_DEPTH_STENCIL_VIEW_DESC dv = {0};
            dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            D3D12_CPU_DESCRIPTOR_HANDLE dh;
            s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dh);
            s_d3d.device->lpVtbl->CreateDepthStencilView(s_d3d.device, db, &dv, dh);
        }
        if (s_screen_copy) { defer_release(s_screen_copy); s_screen_copy = NULL; }
        for (int i = 0; i < SUBVP_SLOTS; i++) if (s_subvp[i].res) { defer_release(s_subvp[i].res); s_subvp[i].res = NULL; }
        for (int i = 0; i < MAX_OFF_RTS; i++) {
            OffRT* r = &s_d3d.off_rt[i];
            if (r->res) defer_release(r->res);
            if (r->up) defer_release(r->up);
            memset(r, 0, sizeof *r);
            s_rt_wgen[i]++;
        }
        for (int i = 0; i < MAX_OFF_DS; i++) {
            OffDS* z = &s_d3d.off_ds[i];
            if (z->res) defer_release(z->res);
            memset(z, 0, sizeof *z);
            z->conv_rt = -1;
        }
        s_fsub_ep++;
        s_d3d.vp_gen++;                      /* fragment pipelines: rebuilt at the new scale */
        if (s_ms.tmp) { defer_release(s_ms.tmp); s_ms.tmp_w = RSZ(s_d3d.width); s_ms.tmp = ms_tex(s_ms.tmp_w, RSZ(s_d3d.height / 2)); }
    }
    /* Extra monitors' windows: their buffers hold the whole frame at the scale. */
    for (int i = 0; i < s_ms.n; i++) {
        if (s_ms.bw[i] == RSZ(s_d3d.width) && s_ms.bh[i] == RSZ(s_d3d.height)) continue;
        for (u32 b = 0; b < FRAME_COUNT; b++)
            if (s_ms.buf[i][b]) { s_ms.buf[i][b]->lpVtbl->Release(s_ms.buf[i][b]); s_ms.buf[i][b] = NULL; }
        if (SUCCEEDED(s_ms.sc[i]->lpVtbl->ResizeBuffers(s_ms.sc[i], FRAME_COUNT, RSZ(s_d3d.width), RSZ(s_d3d.height),
                                                       DXGI_FORMAT_UNKNOWN, 0))) {
            s_ms.bw[i] = RSZ(s_d3d.width); s_ms.bh[i] = RSZ(s_d3d.height);
        }
        for (u32 b = 0; b < FRAME_COUNT; b++)
            s_ms.sc[i]->lpVtbl->GetBuffer(s_ms.sc[i], b, &IID_ID3D12Resource, (void**)&s_ms.buf[i][b]);
        s_ms.xs_w[i] = s_ms.bw[i]; s_ms.xs_h[i] = s_ms.bh[i];   /* the resize showed the whole buffer */
    }
    if (RS2 != was) fprintf(stderr, "[resscale] x%g -> x%g: swap chains and surfaces remade%c", was * 0.5, RS2 * 0.5, 10);
}

static void composite_present(u32 fi)
{
    u32 want;
    if (t_is_worker) { want = t_batch->composite_src; t_batch->composite_src = 0; }
    else { want = s_composite_src; s_composite_src = 0; }
    if (!want) return;
    /* want == 2 means "whatever this frame's draws targeted" -- the one thing
     * guaranteed to hold geometry, and immune to the offset collision above. */
    int i;
    if (want == 2u) { i = s_last_drawn_slot; want = s_last_drawn_off; }
    else            { i = off_rt_find(want); }
    if (i < 0 || !s_d3d.off_rt[i].res) return;
    OffRT* r = &s_d3d.off_rt[i];
    /* Same-format copy only; a half-float source would need a converting draw. */
    if (r->dxgi != DXGI_FORMAT_R8G8B8A8_UNORM) {
        static int w1 = 0;
        if (PS3_LOG_FIRST(w1, 2))
            fprintf(stderr, "[COMPOSITE] RT 0x%08X is dxgi=%u, not R8G8B8A8 -- needs a draw%c",
                    want, r->dxgi, 10);
        return;
    }
    u32 cw = r->w < s_d3d.width  ? r->w : s_d3d.width;
    u32 ch = r->h < s_d3d.height ? r->h : s_d3d.height;
    if (!cw || !ch) return;
    { static int n = 0;
      if (PS3_LOG_FIRST(n, 3)) fprintf(stderr, "[COMPOSITE] RT 0x%08X %ux%u -> backbuffer%c",
                           want, cw, ch, 10); }

    D3D12_RESOURCE_BARRIER b[2] = {0};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource   = r->res;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = r->st;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1] = b[0];
    b[1].Transition.pResource   = s_d3d.render_targets[fi];
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = r->res;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
    D3D12_BOX box = {0};
    box.left = 0; box.top = 0; box.front = 0;
    box.right = RSZ2(cw, r->sc ? r->sc : RS2); box.bottom = RSZ2(ch, r->sc ? r->sc : RS2); box.back = 1;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, &box);

    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter  = r->st;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);
}


/* A host menu over the finished frame. Called with dst NULL for the image
 * size (0 = nothing to draw), then again to fill dst with RGBA8. */
int (*volatile rsx_host_overlay)(unsigned bw, unsigned bh, unsigned* w, unsigned* h,
                                 unsigned char* dst, unsigned pitch, unsigned cap) = NULL;
/* The game window's client size (the area DXGI stretches the picture to); 0 when
 * there is no window yet or it is minimised. */
int rsx_host_client_size(unsigned* w, unsigned* h)
{
    RECT r;
    if (!s_d3d.hwnd || IsIconic(s_d3d.hwnd) || !GetClientRect(s_d3d.hwnd, &r)) return 0;
    *w = (unsigned)(r.right - r.left); *h = (unsigned)(r.bottom - r.top);
    return *w && *h;
}
/* How much 2D overlays (HUD, mod gauges, menus) must be squeezed, about the
 * centre of the backbuffer, to keep their shape once the backbuffer is
 * stretched to the window: sx < 1 on a wider window, sy < 1 on a narrower one.
 * 1, 1 for a window of the backbuffer's own shape. */
void rsx_host_hud_scale(float* sx, float* sy)
{
    unsigned w, h;
    *sx = *sy = 1.0f;
    if (!s_d3d.width || !s_d3d.height || !rsx_host_client_size(&w, &h)) return;
    const float win = (float)w / (float)h, buf = (float)s_d3d.width / (float)s_d3d.height;
    if (fabsf(win / buf - 1.0f) < 0.01f) return;
    if (win > buf) *sx = buf / win; else *sy = win / buf;
}
void rsx_host_set_fullscreen(int on)
{
    if (s_d3d.hwnd) PostMessageA(s_d3d.hwnd, WM_APP_FULLSCREEN, (WPARAM)(on != 0), 0);
}
static void host_overlay_draw(u32 fi)
{
    if (!rsx_host_overlay) return;
    static struct { ID3D12Resource* up; u8* p; u32 size; } buf[8];
    const u32 bw = RSZ(s_d3d.width), bh = RSZ(s_d3d.height);
    unsigned w = 0, h = 0;
    if (!rsx_host_overlay(bw, bh, &w, &h, NULL, 0, 0) || !w || !h || w > bw || h > bh) return;
    const u32 pitch = (w * 4u + 255u) & ~255u, size = pitch * h;
    const u32 k = (s_nw_on ? s_ring_k : s_d3d.frame_index) % 8u;
    if (buf[k].size < size) {
        if (buf[k].up) defer_release(buf[k].up);
        buf[k].up = NULL; buf[k].p = NULL; buf[k].size = 0;
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = size; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&buf[k].up))) { buf[k].up = NULL; return; }
        D3D12_RANGE nr = {0, 0}; void* m = NULL;
        if (FAILED(buf[k].up->lpVtbl->Map(buf[k].up, 0, &nr, &m)) || !m) {
            defer_release(buf[k].up); buf[k].up = NULL; return; }
        buf[k].p = (u8*)m; buf[k].size = size;   /* stays mapped */
    }
    if (!rsx_host_overlay(bw, bh, &w, &h, buf[k].p, pitch, buf[k].size) || pitch * h > buf[k].size) return;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = s_d3d.render_targets[fi];
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = buf[k].up; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
    sl.PlacedFootprint.Footprint.Width    = w;
    sl.PlacedFootprint.Footprint.Height   = h;
    sl.PlacedFootprint.Footprint.Depth    = 1;
    sl.PlacedFootprint.Footprint.RowPitch = pitch;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, (bw - w) / 2, (bh - h) / 2, 0, &sl, NULL);
    s_ms_overlay = 1;   /* multiscreen: player 1's window shows the whole frame */
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
}

/* Host layers blended over the finished frame: the mod menu and mod gauges
 * (mod_loader.cpp). Unlike host windows they are part of the swapchain image,
 * so they show in fullscreen, in game capture and under Proton.
 * rsx_host_layers fills up to `max` layers for a bw x bh backbuffer and keeps
 * their pixels valid until rsx_host_layers_release. Pixels are premultiplied
 * B,G,R,A bytes, top-down, w*4 per row (a GDI 32-bit DIB). The texture is
 * stretched to the dw x dh rectangle at (x, y), with linear filtering; it is
 * uploaded again only when `gen` changes. */
typedef struct rsx_host_layer {
    int x, y, dw, dh;                 /* destination, backbuffer pixels */
    int w, h;                         /* texture size */
    const unsigned char* bgra;
    unsigned gen;
} rsx_host_layer;
int  (*volatile rsx_host_layers)(unsigned bw, unsigned bh, rsx_host_layer* out, int max) = NULL;
void (*volatile rsx_host_layers_release)(void) = NULL;
/* A second, independent provider (the trophy pop-up, src/trophy_popup.cpp): its
 * layers go after the first one's, in the slots left. */
int  (*volatile rsx_host_layers_extra)(unsigned bw, unsigned bh, rsx_host_layer* out, int max) = NULL;
void (*volatile rsx_host_layers_extra_release)(void) = NULL;

#define HL_MAX 4
#define HL_SRV_BASE (DS_SRV_BASE + 2 * MAX_OFF_DS)   /* 4 slots between the depth SRVs and DRAW_SRV_BASE0 */
static ID3D12RootSignature* s_hl_rs;
static ID3D12PipelineState* s_hl_pso;
static struct { ID3D12Resource* tex; int w, h; unsigned gen; int have;
                ID3D12Resource* up[8]; u8* upp[8]; u32 upsize[8]; } s_hl[HL_MAX];

static int hl_init(void)
{
    if (s_hl_pso) return 1;
    static int failed;
    if (failed) return 0;
    failed = 1;
    static const char vs[] =
        "cbuffer c : register(b0) { float4 r; float2 bb; };\n"
        "struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
        "O main(uint id : SV_VertexID) {\n"
        "    float2 t = float2(id & 1, id >> 1);\n"
        "    float2 px = r.xy + t * r.zw;\n"
        "    O o; o.p = float4(px / bb * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = t; return o;\n"
        "}\n";
    static const char ps[] =
        "Texture2D<float4> tx : register(t0);\n"
        "SamplerState sm : register(s0);\n"
        "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return tx.Sample(sm, uv); }\n";
    ID3DBlob *vb = NULL, *pb = NULL, *err = NULL;
    if (FAILED(D3DCompile(vs, sizeof vs - 1, "hl_vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &err)) ||
        FAILED(D3DCompile(ps, sizeof ps - 1, "hl_ps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &err))) {
        printf("[D3D12] host layer shader: %s%c", err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?", 10);
        return 0;
    }
    D3D12_DESCRIPTOR_RANGE rg = {0};
    rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp[2] = {0};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &rg;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.Num32BitValues = 6;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_STATIC_SAMPLER_DESC ss = {0};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 2; rd.pParameters = rp; rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
    ID3DBlob* sig = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0, sig->lpVtbl->GetBufferPointer(sig),
               sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&s_hl_rs)))
        return 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_hl_rs;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb); pd.VS.BytecodeLength = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb); pd.PS.BytecodeLength = pb->lpVtbl->GetBufferSize(pb);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
    b->BlendEnable = TRUE;                                   /* premultiplied alpha */
    b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOp = D3D12_BLEND_OP_ADD;
    b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    if (FAILED(s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_hl_pso)))
        return 0;
    failed = 0;
    return 1;
}

static void hl_transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER br = {0};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r; br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a; br.Transition.StateAfter = b;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &br);
}

/* New start of a span [p, p+d) of a screen `full` wide, scaled by s about
 * the edge it sits nearest: the left/top edge, the right/bottom edge, or the
 * centre when it crosses the middle (5% dead zone each side). */
static float hud_place(float p, float d, float full, float s)
{
    if (s >= 1.0f) return p;
    const float c = full * 0.5f, dz = full * 0.025f;
    if (p + d < c - dz) return p * s;                      /* left / top */
    if (p > c + dz)     return full - (full - p) * s;      /* right / bottom */
    return c + (p - c) * s;                                /* centred */
}

static void host_layers_draw(u32 fi)
{
    int  (*const hl_a)(unsigned, unsigned, rsx_host_layer*, int) = rsx_host_layers;
    int  (*const hl_b)(unsigned, unsigned, rsx_host_layer*, int) = rsx_host_layers_extra;
    void (*const hl_ra)(void) = rsx_host_layers_release;
    void (*const hl_rb)(void) = rsx_host_layers_extra_release;
    if ((!hl_a && !hl_b) || !s_present_this_frame) return;
    #define HL_RELEASE() do { if (hl_a && hl_ra) hl_ra(); if (hl_b && hl_rb) hl_rb(); } while (0)
    const u32 bw = RSZ(s_d3d.width), bh = RSZ(s_d3d.height);
    rsx_host_layer L[HL_MAX];
    int n = hl_a ? hl_a(bw, bh, L, HL_MAX) : 0;
    if (n < 0) n = 0;
    if (hl_b && n < HL_MAX) { const int m = hl_b(bw, bh, L + n, HL_MAX - n); if (m > 0) n += m; }
    if (n <= 0) { HL_RELEASE(); return; }
    if (!hl_init()) { HL_RELEASE(); return; }
    ID3D12GraphicsCommandList* cl = s_d3d.cmd_list;
    const u32 k = (s_nw_on ? s_ring_k : s_d3d.frame_index) % 8u;
    int ok[HL_MAX] = {0};
    for (int i = 0; i < n && i < HL_MAX; i++) {
        const rsx_host_layer* l = &L[i];
        if (!l->bgra || l->w <= 0 || l->h <= 0 || l->w > 4096 || l->h > 4096) continue;
        if (!s_hl[i].tex || s_hl[i].w != l->w || s_hl[i].h != l->h) {
            if (s_hl[i].tex) defer_release(s_hl[i].tex);
            s_hl[i].tex = NULL; s_hl[i].have = 0;
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = {0};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = (u64)l->w; td.Height = (u32)l->h;
            td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void**)&s_hl[i].tex))) {
                s_hl[i].tex = NULL; continue; }
            s_hl[i].w = l->w; s_hl[i].h = l->h;
            D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE sh;
            s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
            sh.ptr += (u64)(HL_SRV_BASE + i) * s_d3d.srv_inc;
            s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, s_hl[i].tex, &sv, sh);
        }
        if (!s_hl[i].have || s_hl[i].gen != l->gen) {
            const u32 pitch = ((u32)l->w * 4u + 255u) & ~255u, size = pitch * (u32)l->h;
            if (s_hl[i].upsize[k] < size) {
                if (s_hl[i].up[k]) defer_release(s_hl[i].up[k]);
                s_hl[i].up[k] = NULL; s_hl[i].upp[k] = NULL; s_hl[i].upsize[k] = 0;
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC bd = {0};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size; bd.Height = 1;
                bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&s_hl[i].up[k]))) {
                    s_hl[i].up[k] = NULL; continue; }
                D3D12_RANGE nr = {0, 0}; void* m = NULL;
                if (FAILED(s_hl[i].up[k]->lpVtbl->Map(s_hl[i].up[k], 0, &nr, &m)) || !m) {
                    defer_release(s_hl[i].up[k]); s_hl[i].up[k] = NULL; continue; }
                s_hl[i].upp[k] = (u8*)m; s_hl[i].upsize[k] = size;   /* stays mapped */
            }
            for (int y = 0; y < l->h; y++) memcpy(s_hl[i].upp[k] + (size_t)y * pitch, l->bgra + (size_t)y * l->w * 4, (size_t)l->w * 4);
            hl_transition(s_hl[i].tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
            dl.pResource = s_hl[i].tex; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.pResource = s_hl[i].up[k]; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            sl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sl.PlacedFootprint.Footprint.Width = (u32)l->w; sl.PlacedFootprint.Footprint.Height = (u32)l->h;
            sl.PlacedFootprint.Footprint.Depth = 1; sl.PlacedFootprint.Footprint.RowPitch = pitch;
            cl->lpVtbl->CopyTextureRegion(cl, &dl, 0, 0, 0, &sl, NULL);
            hl_transition(s_hl[i].tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            s_hl[i].gen = l->gen; s_hl[i].have = 1;
        }
        ok[i] = 1;
    }
    HL_RELEASE();
    #undef HL_RELEASE

    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv);
    rtv.ptr += fi * s_d3d.rtv_descriptor_size;
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    D3D12_VIEWPORT vp = {0, 0, (float)bw, (float)bh, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)bw, (LONG)bh};
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_hl_rs);
    cl->lpVtbl->SetPipelineState(cl, s_hl_pso);
    ID3D12DescriptorHeap* hp[] = { s_d3d.srv_heap };
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, hp);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    for (int i = 0; i < n && i < HL_MAX; i++) {
        if (!ok[i]) continue;
        D3D12_GPU_DESCRIPTOR_HANDLE gh;
        s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
        gh.ptr += (u64)(HL_SRV_BASE + i) * s_d3d.srv_inc;
        cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, gh);
        /* The frame is stretched to the window; on a wider (or narrower) window
         * than the backbuffer the layer keeps its shape (rsx_host_hud_scale)
         * and is pinned like the game's HUD draws (vp_record_cb): wholly left
         * of centre to the left edge, wholly right to the right edge, across
         * the middle (the mod menu) stays centred. */
        float sx, sy; rsx_host_hud_scale(&sx, &sy);
        /* Split screen on several monitors: this window shows only player 1's part of
         * the frame, stretched to fill it. Lay the layer out as for a whole frame and
         * fit that into player 1's part, so it is whole and in shape on the screen. */
        float rx = 0.0f, ry = 0.0f, rw = (float)bw, rh = (float)bh;
        if (s_ms.on && ms_shown() > 1 && !s_ms_overlay) {
            u32 x, y, w, h; ms_region(ms_shown(), 0, &x, &y, &w, &h);
            rx = (float)RSZ(x); ry = (float)RSZ(y); rw = (float)RSZ(w); rh = (float)RSZ(h);
            sx = sy = 1.0f;
        }
        const float fx = rw / (float)bw, fy = rh / (float)bh;
        const float cy = bh * 0.5f;   /* up and down: kept together in the middle, like the HUD */
        const float c[6] = { rx + hud_place((float)L[i].x, (float)L[i].dw, (float)bw, sx) * fx,
                             ry + (cy + ((float)L[i].y - cy) * sy) * fy,
                             (float)L[i].dw * sx * fx, (float)L[i].dh * sy * fy, (float)bw, (float)bh };
        cl->lpVtbl->SetGraphicsRoot32BitConstants(cl, 1, 6, c, 0);
        cl->lpVtbl->DrawInstanced(cl, 4, 1, 0, 0);
    }
}

static void guest_fb_present(u32 fi)
{
    static int inited = 0;
    static u32 off, gw, gh, gpitch, up_pitch;
    static ID3D12Resource* up = NULL;
    if (!inited) {
        inited = 1;
        const char* e = getenv("GCM_GUEST_FB");
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!e || sscanf(e, "%i,%u,%u,%u", &a, &b, &c, &d) != 4 || !b || !c) return;
        off = a; gw = b; gh = c; gpitch = d;
        up_pitch = (gw * 4u + 255u) & ~255u;      /* D3D12 wants 256-byte rows */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width  = (u64)up_pitch * gh; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&up)))
            up = NULL;
        fprintf(stderr, "[GUESTFB] presenting guest 0x%08X %ux%u pitch %u -> backbuffer%c",
                off, gw, gh, gpitch, 10);
    }
    if (!up) return;
    { extern u8* vm_base;
      if (!vm_base) return;
      /* RSX local memory is mapped at guest 0xC0000000. */
      const u8* srow = vm_base + 0xC0000000u + off;
      void* m = NULL; D3D12_RANGE nr = {0, 0};
      if (FAILED(up->lpVtbl->Map(up, 0, &nr, &m)) || !m) return;
      for (u32 y = 0; y < gh; y++) {
          const u8* s = srow + (size_t)y * gpitch;
          u8* dp = (u8*)m + (size_t)y * up_pitch;
          for (u32 x = 0; x < gw; x++) {   /* guest B,G,R,A -> backbuffer R,G,B,A */
              dp[x*4+0] = s[x*4+2]; dp[x*4+1] = s[x*4+1];
              dp[x*4+2] = s[x*4+0]; dp[x*4+3] = 0xFF;
          }
      }
      D3D12_RANGE wr = {0, (SIZE_T)up_pitch * gh};
      up->lpVtbl->Unmap(up, 0, &wr); }

    D3D12_RESOURCE_BARRIER gb = {0};
    gb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    gb.Transition.pResource   = s_d3d.render_targets[fi];
    gb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = up; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Offset = 0;
    sl.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
    sl.PlacedFootprint.Footprint.Width    = gw;
    sl.PlacedFootprint.Footprint.Height   = gh;
    sl.PlacedFootprint.Footprint.Depth    = 1;
    sl.PlacedFootprint.Footprint.RowPitch = up_pitch;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, NULL);

    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);
}

/* RT_WRITEBACK: copy small half-float render targets back into guest memory.
 * MotorStorm PR's auto-exposure reduces the scene to a few tiny FP16 targets
 * (80x45 .. 16x16) and the PPU/SPU then reads the result straight out of local
 * memory. Host RTs never reach guest memory, so it read zeros and the exposure
 * blew the race intro out to white. Each frame index has its own readback
 * buffers; a copy is written to the guest once its fence has passed (one or
 * two frames late, which auto-exposure does not notice).
 *   RT_WRITEBACK=0 off, =<N> max pixels per target (default 4096).
 * Tiny A8R8G8B8 targets go back too (RT_WRITEBACK8=<N> max pixels, default 64,
 * 0 off): the race renders an 8x8 one from the depth buffer that only the CPU
 * reads (sun/exposure probe); left at zero the race came out overbright. */
#define RTWB_MAX 16
typedef struct { ID3D12Resource* buf; u32 off, w, h, rp, gpitch, bpp, loc; u64 fence; int pending; } RtWb;
static RtWb s_rtwb[FRAME_COUNT][RTWB_MAX];
static u32 s_rtwb_off[64], s_rtwb_pitch[64], s_rtwb_loc[64], s_rtwb_n;
static u64 s_rtwb_logf;

static float rtwb_h2f(u16 h)
{
    const u32 s = (u32)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 0x3FF;
    u32 v;
    if (e == 0) { float f = m * (1.0f / 16777216.0f); return (h >> 15) ? -f : f; }
    if (e == 31) v = s | 0x7F800000u | (m << 13);
    else v = s | ((e + 112) << 23) | (m << 13);
    float f; memcpy(&f, &v, 4); return f;
}

/* Record-time pitch and context DMA of a colour target (OffRT keeps neither).
 * The DMA says which memory the guest sees it in: 0xFEED0001 is main memory,
 * where a target the CPU reads back (the race exposure probe) lives -- CPU
 * reads of RSX local memory are slow, so games put those in main. */
/* The guest pitch last recorded for the surface at `off`, 0 = unknown. */
static u32 rtwb_pitch_of(u32 off)
{
    for (u32 i = 0; i < s_rtwb_n; i++) if (s_rtwb_off[i] == off) return s_rtwb_pitch[i];
    return 0;
}

static void rtwb_note_pitch(u32 off, u32 pitch, u32 loc)
{
    /* Called for every recorded draw; the table fills to 64 surfaces, so a
     * linear scan per draw showed up at ~1% of the drain. A small direct-mapped
     * hint (verified against the table) makes the common hit O(1). */
    static u8 hint[16];
    if (!off) return;
    u32 h = ((off >> 12) ^ (off >> 20)) & 15;
    u32 c = hint[h];
    if (c < s_rtwb_n && s_rtwb_off[c] == off) { s_rtwb_pitch[c] = pitch; s_rtwb_loc[c] = loc; return; }
    for (u32 i = 0; i < s_rtwb_n; i++)
        if (s_rtwb_off[i] == off) { s_rtwb_pitch[i] = pitch; s_rtwb_loc[i] = loc; hint[h] = (u8)i; return; }
    u32 i = s_rtwb_n < 64 ? s_rtwb_n++ : (off >> 4) & 63;
    s_rtwb_off[i] = off; s_rtwb_pitch[i] = pitch; s_rtwb_loc[i] = loc; hint[h] = (u8)i;
}

static void rt_writeback(u32 fi)
{
    static int maxpx = -1;
    static int maxpx8 = -1;
    if (maxpx < 0) { const char* e = getenv("RT_WRITEBACK"); maxpx = e ? atoi(e) : 4096; }
    if (maxpx8 < 0) { const char* e = getenv("RT_WRITEBACK8"); maxpx8 = e ? atoi(e) : 64; }
    if (maxpx <= 0 && maxpx8 <= 0) return;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    const u64 done = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
    /* 0. Exposure-spike hold. MotorStorm's auto-exposure: the scene is
     * reduced to a 10x5 FP16 luminance target, a pass turns that into a
     * 16x16 FP16 target whose .r is the exposure for this frame, and the CPU
     * reads both back and smooths. On the post-race replay's shot changes the
     * luminance reads ~0 for 10-60 frames and the exposure jumps from its
     * usual 0.5-2.7 to 10-35; the CPU snaps to it at a cut, so the next shot
     * held still and blown out white for seconds ("race-done cinematic
     * freezing"). When the luminance target is all dark (every pixel < 0.06)
     * or the exposure target's mean .r is above 8, the FP16 copies are not
     * landed and the CPU keeps the last good exposure. Only once a good set has landed
     * (at boot the guest would keep zeros). Capped at 300 frames
     * (10 s) in a row so a scene that really is that dark still adapts; race
     * caves and tunnels never trip it.
     * RTWB_HOLD_DARK=0 off. */
    int hold = 0;
    static int s_rtwb_good = 0;   /* a non-held FP16 set has reached the guest */
    { static int on = -1; static u32 held = 0;
      if (on < 0) { const char* e = getenv("RTWB_HOLD_DARK"); on = !(e && e[0] == '0'); }
      if (on) {
        for (int k = 0; k < RTWB_MAX; k++) {
            RtWb* b = &s_rtwb[fi][k];
            if (!b->pending || b->bpp != 8 || b->w * b->h > 256) continue;
            if (done < b->fence) break;
            void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)b->rp * b->h};
            if (FAILED(b->buf->lpVtbl->Map(b->buf, 0, &rr, &mp)) || !mp) continue;
            float mx = 0.0f; double sr = 0.0;
            for (u32 y = 0; y < b->h; y++) {
                const u16* q = (const u16*)((const u8*)mp + (size_t)y * b->rp);
                for (u32 x = 0; x < b->w; x++) {
                    sr += rtwb_h2f(q[x * 4]);
                    for (int c = 0; c < 3; c++) { float f = rtwb_h2f(q[x * 4 + c]); if (f > mx) mx = f; } }
            }
            D3D12_RANGE wr = {0, 0}; b->buf->lpVtbl->Unmap(b->buf, 0, &wr);
            if (b->w * b->h <= 64) { if (mx < 0.06f) hold = 1; }
            else if (b->w == 16 && b->h == 16) { if (sr / 256.0 > 8.0) hold = 1; }
        }
        if (!s_rtwb_good) hold = 0;   /* nothing good to keep yet: never hold zeros */
        if (hold && held >= 300) { hold = 0; static int n = 0; if (PS3_LOG_FIRST(n, 8)) printf("[RTWB] exposure hold released after 300 frames%c", 10); }
        held = hold ? held + 1 : 0;
        if (hold) { static int n = 0; if (PS3_LOG_FIRST(n, 8)) printf("[RTWB] exposure spike: readback held%c", 10); }
      } }
    /* 1. Land last time's copies for this frame index in guest memory. */
    int logged = 0;
    for (int k = 0; k < RTWB_MAX; k++) {
        RtWb* b = &s_rtwb[fi][k];
        if (!b->pending) continue;
        if (done < b->fence) return;   /* still in flight: no new copies either */
        if (hold && b->bpp == 8) { b->pending = 0; continue; }
        if (b->bpp == 8) s_rtwb_good = 1;
        void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)b->rp * b->h};
        if (vm_base && SUCCEEDED(b->buf->lpVtbl->Map(b->buf, 0, &rr, &mp)) && mp) {
            u8* g = vm_base + cellGcmResolveLocated(b->loc != 0xFEED0001u, b->off);
            { static u32 _seen[32]; static int _ns = 0; int _f = 0;
              for (int _i = 0; _i < _ns; _i++) if (_seen[_i] == b->off) _f = 1;
              if (!_f && _ns < 32) { _seen[_ns++] = b->off;
                  printf("[RTWB] land 0x%08X %ux%u bpp=%u dma=0x%08X -> %s 0x%08X%c", b->off, b->w, b->h,
                         b->bpp, b->loc, b->loc == 0xFEED0001u ? "main" : "local", (u32)(g - vm_base), 10); } }
            for (u32 y = 0; y < b->h; y++) {
                const u8* s = (const u8*)mp + (size_t)y * b->rp;
                u8* d = g + (size_t)y * b->gpitch;
                if (b->bpp == 8)
                    for (u32 x = 0; x < b->w * 8; x += 2) { d[x] = s[x + 1]; d[x + 1] = s[x]; }
                else   /* host R,G,B,A -> guest A8R8G8B8 bytes A,R,G,B */
                    for (u32 x = 0; x < b->w * 4; x += 4) {
                        d[x] = s[x + 3]; d[x + 1] = s[x]; d[x + 2] = s[x + 1]; d[x + 3] = s[x + 2]; }
            }
            static int log_rtwb = -1;
            if (env_on("RTWB_LOG", &log_rtwb)) {
                { static int _n = 0;
                  if (_n < 8 || (b->bpp == 4 && _n < 12)) { _n++;
                      const u8* s = (const u8*)mp;
                      printf("[RTWB] 0x%08X %ux%u pitch=%u first=%02X%02X %02X%02X %02X%02X %02X%02X\n",
                             b->off, b->w, b->h, b->gpitch, s[1], s[0], s[3], s[2], s[5], s[4], s[7], s[6]); } }
                /* Every ~2 s: mean/max RGBA of each FP16 target the CPU reads back
                 * (auto-exposure diagnosis -- what the exposure code sees). */
                static int every = -1;
                if (every < 0) { const char* e = getenv("RTWB_LOG_EVERY"); every = e ? atoi(e) : 120; if (every < 1) every = 1; }
                if (b->bpp == 8 && s_d3d.frame_count - s_rtwb_logf >= (u64)every) {
                    double sum[4] = {0}; float mx[4] = {0};
                    for (u32 y = 0; y < b->h; y++) {
                        const u16* p = (const u16*)((const u8*)mp + (size_t)y * b->rp);
                        for (u32 x = 0; x < b->w * 4; x++) {
                            float f = rtwb_h2f(p[x]); sum[x & 3] += f; if (f > mx[x & 3]) mx[x & 3] = f; }
                    }
                    const double n = (double)b->w * b->h;
                    printf("[RTWB] f=%llu 0x%08X %ux%u mean=%.3f %.3f %.3f %.3f max=%.3f %.3f %.3f %.3f\n",
                           (unsigned long long)s_d3d.frame_count, b->off, b->w, b->h,
                           sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, mx[0], mx[1], mx[2], mx[3]);
                    logged = 1;
                }
            }
            D3D12_RANGE wr = {0, 0};
            b->buf->lpVtbl->Unmap(b->buf, 0, &wr);
        }
        b->pending = 0;
    }
    if (logged) s_rtwb_logf = s_d3d.frame_count;
    /* 2. Queue this frame's small FP16 targets. */
    int k = 0;
    for (int i = 0; i < MAX_OFF_RTS && k < RTWB_MAX; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (!r->res || r->last_frame != s_d3d.frame_count) continue;
        u32 bpp;
        if (r->dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT && r->w * r->h <= (u32)maxpx) bpp = 8;
        else if (r->dxgi == DXGI_FORMAT_R8G8B8A8_UNORM && r->w * r->h <= (u32)maxpx8) bpp = 4;
        else continue;
        u32 gpitch = r->w * bpp, loc = 0;
        for (u32 j = 0; j < s_rtwb_n; j++)
            if (s_rtwb_off[j] == r->off) { if (s_rtwb_pitch[j] >= gpitch) gpitch = s_rtwb_pitch[j]; loc = s_rtwb_loc[j]; break; }
        RtWb* b = &s_rtwb[fi][k];
        u32 rp = (r->w * bpp + 255) & ~255u;
        if (!b->buf || (u64)rp * r->h > (u64)b->rp * b->h) {
            if (b->buf) defer_release(b->buf);
            b->buf = NULL;
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd = {0};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = (u64)rp * r->h; rd.Height = 1; rd.DepthOrArraySize = 1;
            rd.MipLevels = 1; rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&b->buf))) { b->buf = NULL; continue; }
        }
        D3D12_RESOURCE_STATES was = r->st;
        off_rt_transition(i, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
        cdst.pResource = b->buf;
        cdst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        cdst.PlacedFootprint.Footprint.Format   = (DXGI_FORMAT)r->dxgi;
        cdst.PlacedFootprint.Footprint.Width    = r->w;
        cdst.PlacedFootprint.Footprint.Height   = r->h;
        cdst.PlacedFootprint.Footprint.Depth    = 1;
        cdst.PlacedFootprint.Footprint.RowPitch = rp;
        csrc.pResource = r->res;
        csrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        { D3D12_BOX wbx = { 0, 0, 0, r->w, r->h, 1 };   /* top-left crop at RSX_RES_SCALE>1 */
          s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, &wbx); }
        off_rt_transition(i, was);
        b->off = r->off; b->w = r->w; b->h = r->h; b->rp = rp; b->gpitch = gpitch; b->bpp = bpp; b->loc = loc;
        b->fence = s_d3d.fence_values[fi];   /* what this frame's submission signals */
        b->pending = 1;
        k++;
    }
}


/* ZPASS reports: the guest brackets draws with SET_ZPASS_PIXEL_COUNT_ENABLE and
 * reads the passing-sample count back with GET_REPORT. The ops replay in draw
 * order as D3D12 occlusion queries (one per enabled stretch); render_frame
 * resolves them after the next GPU wait and writes {time, count, 0} to the guest. */
#define ZQ_MAX 4096
typedef struct { u32 kind, idx, ea; } ZqEv;   /* kind 0 = stretch idx, 1 = clear, 2 = get */
static ID3D12QueryHeap* s_zq_heap;
static ID3D12Resource*  s_zq_rb;
/* Two halves (one per batch parity) so RSX_PIPE_TEST can record job N+1's
 * queries while job N's are still in flight; non-pipe always uses half 0. */
#define ZQ_HALF (ZQ_MAX / 2)
static ZqEv s_zq_evs[2][ZQ_HALF];
static u32  s_zq_ns[2], s_zq_nevs[2];
static u32  s_zq_p;
#define s_zq_ev  s_zq_evs[s_zq_p]
#define s_zq_n   s_zq_ns[s_zq_p]
#define s_zq_nev s_zq_nevs[s_zq_p]
#define ZQ_BASE  (s_zq_p * ZQ_HALF)
static u32  s_zq_open, s_zq_en;
static u64  s_zq_count;
static int  s_zq_seen;   /* a query has resolved: before that, leave guest reports alone */

static void zq_begin(void)
{
    if (s_zq_open || s_zq_n >= ZQ_HALF) return;
    if (!s_zq_heap) {
        D3D12_QUERY_HEAP_DESC qd = {0};
        qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION; qd.Count = ZQ_MAX;
        s_d3d.device->lpVtbl->CreateQueryHeap(s_d3d.device, &qd, &IID_ID3D12QueryHeap, (void**)&s_zq_heap);
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = ZQ_MAX * 8;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_zq_rb);
        if (!s_zq_heap || !s_zq_rb) { fprintf(stderr, "[REPORT] query heap creation failed%c", 10); return; }
    }
    if (!s_zq_rb) return;
    s_d3d.cmd_list->lpVtbl->BeginQuery(s_d3d.cmd_list, s_zq_heap, D3D12_QUERY_TYPE_OCCLUSION, ZQ_BASE + s_zq_n);
    s_zq_open = 1;
}

static void zq_push(u32 kind, u32 idx, u32 ea)
{
    if (s_zq_nev >= ZQ_HALF) return;
    s_zq_ev[s_zq_nev].kind = kind; s_zq_ev[s_zq_nev].idx = idx; s_zq_ev[s_zq_nev].ea = ea;
    s_zq_nev++;
}

static void zq_end(void)
{
    if (!s_zq_open) return;
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_zq_heap, D3D12_QUERY_TYPE_OCCLUSION, ZQ_BASE + s_zq_n);
    zq_push(0, s_zq_n++, 0);
    s_zq_open = 0;
}

static void zq_op(const D3D12DrawRecord* dr)
{
    if (dr->query_op == 1) {
        s_zq_en = dr->query_a & 1u;
        if (s_zq_en) zq_begin(); else zq_end();
        return;
    }
    /* clear / get split the open stretch so the count lands on the right side */
    zq_end();
    zq_push(dr->query_op == 2 ? 1 : 2, 0, dr->query_ea);
    if (s_zq_en) zq_begin();
}

/* After the GPU wait: replay the event log against the running counter. */
static void zq_resolve(void)
{
    if (!s_zq_nev) { s_zq_n = 0; return; }
    extern uint8_t* vm_base;
    extern unsigned long long ps3_ms_now(void);
    if (!vm_base) { s_zq_n = 0; s_zq_nev = 0; return; }
#define ZQ_W32(a, v) do { u32 _v = (v); u8* _p = vm_base + (u32)(a);         _p[0] = (u8)(_v >> 24); _p[1] = (u8)(_v >> 16); _p[2] = (u8)(_v >> 8); _p[3] = (u8)_v; } while (0)
    const u64* q = NULL; D3D12_RANGE rr = { (SIZE_T)ZQ_BASE * 8, (SIZE_T)(ZQ_BASE + s_zq_n) * 8 };
    if (s_zq_n && s_zq_rb) {
        s_zq_rb->lpVtbl->Map(s_zq_rb, 0, &rr, (void**)&q);
        if (q) q += ZQ_BASE;
    }
    unsigned long long ts = ps3_ms_now() * 1000000ull;
    for (u32 i = 0; i < s_zq_nev; i++) {
        const ZqEv* e = &s_zq_ev[i];
        if (e->kind == 0) { if (q) { s_zq_count += q[e->idx]; s_zq_seen = 1; } }
        else if (e->kind == 1) s_zq_count = 0;
        else if (e->ea && s_zq_seen) {
            u32 v = s_zq_count > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)s_zq_count;
            ZQ_W32(e->ea, (u32)(ts >> 32)); ZQ_W32(e->ea + 4, (u32)ts);
            ZQ_W32(e->ea + 8, v); ZQ_W32(e->ea + 12, 0);
            static u64 _n = 0;
            if (_n < 40 || (_n % 600) == 0)
                fprintf(stderr, "[REPORT] #%llu ea=0x%08X count=%u (queries=%u events=%u, %ux%u)%c",
                        (unsigned long long)_n, e->ea, v, s_zq_n, s_zq_nev, s_d3d.width, s_d3d.height, 10);
            _n++;
        }
    }
    if (q) { D3D12_RANGE wr = { 0, 0 }; s_zq_rb->lpVtbl->Unmap(s_zq_rb, 0, &wr); }
    s_zq_n = 0; s_zq_nev = 0;
}

static void d3d12_report(void* ud, u32 op, u32 a, u32 b)
{
    (void)ud;
    { static int on = -1;
      if (on < 0) { const char* e = getenv("ZPASS_REPORT"); on = !(e && e[0] == '0'); }
      if (!on) return; }
    /* Other passes treat these records as real clears, so add none until the
     * guest actually enables ZPASS counting. */
    { static int used;
      if (op == 0 && a) used = 1;
      if (!used) return; }
    if (t_batch->draw_count >= MAX_DRAWS) return;
    u32 rt_w = 0, rt_h = 0, mrt[3] = {0, 0, 0};
    u32 rt = current_rt_off(&rt_w, &rt_h, mrt);
    D3D12DrawRecord* dr = &t_batch->draws[t_batch->draw_count++];
    memset(dr, 0, sizeof(*dr)); dr->tex = s_tex_none.t;
    dr->is_vp = 1; dr->is_clear = 1; dr->gpu_vb = 0; dr->tex_slot = -1;
    dr->rt_off = rt; memcpy(dr->rt_mrt, mrt, sizeof(mrt));
    rec_zeta(dr);
    dr->rt_w = rt_w; dr->rt_h = rt_h;
    dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
    dr->query_op = (int)op + 1; dr->query_a = a; dr->query_ea = b;
}

static D3D12_RESOURCE_STATES s_gf_state = D3D12_RESOURCE_STATE_COMMON;
static void render_frame_impl(void)
{
    if (++s_fpm_epoch == 0) s_fpm_epoch = 1;
    double _rf0 = perf_on() ? perf_now() : 0.0;
    const double _tur0 = s_tu_repl, _tuc0 = s_tu_cr, _tud0 = s_tu_dec, _tut0 = s_tu_tail; const int _tun0 = s_tu_n; const u64 _tub0 = s_tu_b;
    const int _tupn0 = s_tu_bp_n, _tufn0 = s_tu_fb_n; const u64 _tupb0 = s_tu_bp_b; const double _tuft0 = s_tu_fb_t;
    /* [rfhitch]: one slow job's phase split (the per-second PERF sums hide it). */
    const double _hw0 = s_perf_wait, _he0 = s_perf_early, _hp0 = s_perf_pre, _hs0 = s_perf_srv,
                 _hg0 = s_perf_gpu, _ht0 = s_perf_tex, _hc0 = s_tx_cst, _hk0 = s_perf_pso,
                 _hsw0 = s_perf_srvw, _hsf0 = s_perf_self, _hsb0 = s_perf_sub;
    const double _pmh0 = s_pm_hlsl, _pmb0 = s_pm_bc, _pmp0 = s_pm_pipe;
    const int _hm0 = s_perf_pso_miss, _hn0 = s_perf_ntex, _hcs0 = s_tx_ncs;
    const u64 _hcb0 = s_tx_csb;
    u32 fi = s_d3d.frame_index;

    /* Drain the GPU before touching shared upload resources (vp_vb vertices,
     * vp_cb constants, per-frame texture staging): the previous frame's draws
     * may still be reading them, and overwriting mid-flight tears geometry
     * (gcm/cube: triangles mixing stale and new vertices -> missing/sliver
     * polygons). These workloads are a few draws/frame, so full serialisation
     * costs little. */
    /* RSX_PIPE_TEST: the drain already waited for the job that last used this
     * batch's parity half, and move_to_next_frame covers fi's allocator/ring. */
    /* (option A: keep this wait; pipe only skips the end-of-job wait) */
    s_nw_on = t_is_worker && rf_nowait();
    s_ring_k = s_nw_on ? (u32)(t_batch->vp_parity & 1) : 0u;
    s_srv_par = s_ring_k;
    if (s_nw_on) s_srv_hi = SRV_HEAP_SIZE;
    ID3D12CommandAllocator* rf_alloc = s_d3d.cmd_allocators[fi];
    if (s_nw_on) {
        static ID3D12CommandAllocator* s_pa[2];
        if (!s_pa[s_ring_k] && FAILED(s_d3d.device->lpVtbl->CreateCommandAllocator(s_d3d.device,
                D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_pa[s_ring_k])))
            s_pa[s_ring_k] = NULL;
        if (s_pa[s_ring_k]) rf_alloc = s_pa[s_ring_k];
        else s_nw_on = 0, s_ring_k = 0, s_srv_par = 0;
    }
    if (!s_nw_on) { double _w = perf_on() ? perf_now() : 0.0;
      wait_for_gpu();
      if (perf_on()) s_perf_wait += perf_now() - _w; } DB_STAGE(2);
    s_zq_p = (t_is_worker && pipe_on()) ? (u32)(t_batch->vp_parity & 1) : 0u;
    double _ea0 = perf_on() ? perf_now() : 0.0;
    zq_resolve();
    rdoc_frame_begin(t_batch->draw_count);

    /* Compile the real vertex program once its microcode is captured, and keep
     * the constant bank uploaded for the VS. */
    /* The base VP pipeline gates the ENTIRE vertex-program draw pass below
     * (`if (s_d3d.vp_ready ...)`). The old trigger also required the microcode
     * size to differ from the last compile, so a title whose first captured
     * program has the same byte count as vp_compiled_bytes never built the base
     * pipeline -- and then every is_vp draw record was silently dropped: draws
     * recorded, constants uploaded, per-draw VS compiled and cached, and not one
     * of them submitted. While !vp_ready there is nothing to be stale against,
     * so only the "have microcode" test belongs here. */
    if (s_d3d.current_rsx_state && !s_d3d.vp_ready &&
        s_d3d.current_rsx_state->vp_ucode_bytes >= 16)
        compile_vp();
    /* Per-draw VP constants are snapshotted at record time (vp_record_cb). */

    /* Lazily create the readback buffer the first time a dump is requested. */
    if (s_d3d.dump_frames_left > 0 && !s_d3d.readback_buf) {
        s_d3d.readback_pitch = (s_d3d.width * 4 + 255) & ~255u;
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (u64)s_d3d.readback_pitch * s_d3d.height;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.readback_buf);
    }

    /* Reset command allocator and list */
    rf_alloc->lpVtbl->Reset(rf_alloc);
    s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, rf_alloc, NULL);
    dred_begin_list(s_d3d.cmd_list, (unsigned long long)s_d3d.frame_count);
    gtime_begin(s_d3d.device, s_d3d.cmd_list);
    const double _ea1 = perf_on() ? perf_now() : 0.0;
    s_d3d.tex_ring_used[s_nw_on ? s_ring_k : fi] = 0;   /* this part's copies are done */
    burst_begin_job();

    /* Upload the bound font atlas into an R8_UNORM texture and create its SRV.
     * The atlas is a linear 8-bit coverage map, so a straight row copy (no
     * deswizzle) suffices. It is a DYNAMIC glyph cache -- the game rasterizes
     * new glyphs into it over time -- so re-upload whenever it is dirty (set on
     * every bind), not just once. Uploading only on first bind left every glyph
     * added after frame 1 sampling stale texels -> torn text. The backend is
     * synchronous (wait_for_gpu each frame), so recreating the resource per
     * dirty frame is safe. */
    if (s_d3d.tex_bound && (!s_d3d.tex_ready || s_d3d.tex_dirty) && s_d3d.srv_heap && s_d3d.pipeline_state_tex) {
        extern uint8_t* vm_base;
        u32 w = s_d3d.tex_w, h = s_d3d.tex_h;
        u32 pitch = (w + 255) & ~255u;   /* D3D12 requires 256-byte row pitch */
        /* ATLAS_REUSE=1: a B8 texture bound last marks this "atlas" dirty on
         * every bind, so in a race it was recreated every frame: two committed
         * resources made and released (driver + kernel time on the render
         * thread) and an SRV-cache scan, ~10% of the render thread. Same size:
         * keep the texture and refill it from a per-parity upload buffer. */
        static int atlas_reuse = -1;
        if (atlas_reuse < 0) { const char* e = getenv("ATLAS_REUSE"); atlas_reuse = !(e && e[0] == '0'); }
        static u32 s_atlas_w, s_atlas_h;
        if (atlas_reuse && s_d3d.tex_ready && s_d3d.tex_resource && vm_base &&
            s_atlas_w == w && s_atlas_h == h) {
            static ID3D12Resource* s_atlas_up[2]; static u64 s_atlas_up_sz[2];
            const u32 k = s_nw_on ? (s_ring_k & 1u) : 0u;
            const u64 need = (u64)pitch * h;
            if (s_atlas_up[k] && s_atlas_up_sz[k] < need) { defer_release(s_atlas_up[k]); s_atlas_up[k] = NULL; }
            if (!s_atlas_up[k]) {
                D3D12_HEAP_PROPERTIES hp_up = {0}; hp_up.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC ud = {0};
                ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                ud.Width = need; ud.Height = 1; ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                ud.SampleDesc.Count = 1; ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp_up,
                        D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                        &IID_ID3D12Resource, (void**)&s_atlas_up[k]))) s_atlas_up[k] = NULL;
                else s_atlas_up_sz[k] = need;
            }
            void* mapped = NULL;
            D3D12_RANGE nr = {0, 0};
            if (s_atlas_up[k] && SUCCEEDED(s_atlas_up[k]->lpVtbl->Map(s_atlas_up[k], 0, &nr, &mapped)) && mapped) {
                const u8* srcbase = vm_base + s_d3d.tex_src_offset;
                for (u32 y = 0; y < h; y++)
                    memcpy((u8*)mapped + (u64)y * pitch, srcbase + (u64)y * w, w);
                s_atlas_up[k]->lpVtbl->Unmap(s_atlas_up[k], 0, NULL);
                D3D12_RESOURCE_BARRIER tb = {0};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition.pResource   = s_d3d.tex_resource;
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                tb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);
                D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
                dst.pResource = s_d3d.tex_resource;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.pResource = s_atlas_up[k];
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8_UNORM;
                src.PlacedFootprint.Footprint.Width    = w;
                src.PlacedFootprint.Footprint.Height   = h;
                src.PlacedFootprint.Footprint.Depth    = 1;
                src.PlacedFootprint.Footprint.RowPitch = pitch;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                tb.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);
                s_d3d.tex_dirty = 0;
            }
            goto atlas_done;
        }
        s_atlas_w = w; s_atlas_h = h;

        if (s_d3d.tex_resource) { srvc_forget(s_d3d.tex_resource); defer_release(s_d3d.tex_resource); s_d3d.tex_resource = NULL; }
        if (s_d3d.tex_upload)   { defer_release(s_d3d.tex_upload);    s_d3d.tex_upload = NULL; }

        D3D12_HEAP_PROPERTIES hp_def = {0}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        HRESULT thr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp_def, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.tex_resource);

        D3D12_HEAP_PROPERTIES hp_up = {0}; hp_up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC ud = {0};
        ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ud.Width = (u64)pitch * h; ud.Height = 1; ud.DepthOrArraySize = 1; ud.MipLevels = 1;
        ud.SampleDesc.Count = 1; ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(thr))
            thr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp_up, D3D12_HEAP_FLAG_NONE, &ud,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.tex_upload);

        if (SUCCEEDED(thr) && vm_base) {
            void* mapped = NULL;
            D3D12_RANGE nr = {0, 0};
            if (SUCCEEDED(s_d3d.tex_upload->lpVtbl->Map(s_d3d.tex_upload, 0, &nr, &mapped)) && mapped) {
                const u8* srcbase = vm_base + s_d3d.tex_src_offset;
                for (u32 y = 0; y < h; y++)
                    memcpy((u8*)mapped + (u64)y * pitch, srcbase + (u64)y * w, w);
                s_d3d.tex_upload->lpVtbl->Unmap(s_d3d.tex_upload, 0, NULL);

                D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
                dst.pResource = s_d3d.tex_resource;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = 0;
                src.pResource = s_d3d.tex_upload;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Offset = 0;
                src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8_UNORM;
                src.PlacedFootprint.Footprint.Width    = w;
                src.PlacedFootprint.Footprint.Height   = h;
                src.PlacedFootprint.Footprint.Depth    = 1;
                src.PlacedFootprint.Footprint.RowPitch = pitch;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);

                D3D12_RESOURCE_BARRIER tb = {0};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition.pResource   = s_d3d.tex_resource;
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                tb.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);

                D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
                sv.Format = DXGI_FORMAT_R8_UNORM;
                sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE sh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
                s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, s_d3d.tex_resource, &sv, sh);

                s_d3d.tex_ready = 1;
                s_d3d.tex_dirty = 0;   /* content now in sync with guest atlas */
                { static int _au = 0; if (PS3_LOG_FIRST(_au, 3))
                    printf("[D3D12] atlas uploaded (%ux%u R8) -> textured\n", w, h); }
            }
        }
    atlas_done:;
    }

    /* Frames with no ops (init/boot presents) don't count against the cap --
     * PNG-decode-heavy titles burn hundreds of empty presents before the first
     * real draw. */
    if (env_str("RTT_DUMP", &s_env_rtt_dump) && t_batch->draw_count > 0) { static int _f=0; int _cap = atoi(s_env_rtt_dump); if (_cap < 2) _cap = 14; if (PS3_LOG_FIRST(_f, _cap)) {
        fprintf(stderr, "[RTT] frame %d: %u ops\n", _f, t_batch->draw_count);
        for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &t_batch->draws[_d];
            fprintf(stderr, "[RTT]  op%02u %s rt=0x%X mrt=0x%X/0x%X/0x%X t0=0x%X fp=0x%X n=%u cmask=%X vp=%u,%u %ux%u blend=%d\n",
                _d, r->is_clear?"CLR ":(r->is_vp?"draw":"leg "), r->rt_off,
                r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                r->tex[0].raw, r->fp_addr, r->vertex_count,
                r->cmask, r->vp_x, r->vp_y, r->vp_w, r->vp_h, r->blend);
        }
    } }

    /* Debug: RTT_PASS=N shows pass N's output directly on screen (drops later
     * ops, retargets pass N to the backbuffer). */
    { const char* rp = env_str("RTT_PASS", &s_env_rtt_pass);
      if (rp) {
        int keep = atoi(rp), seen = 0; u32 cut = t_batch->draw_count;
        int viewrt = getenv("RTT_VIEWRT") != NULL;
        for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &t_batch->draws[_d];
            if (r->is_clear || !r->is_vp) continue;
            if (seen == keep) {
                /* Alone: retarget op N to the backbuffer. With RTT_VIEWRT:
                 * keep op N intact and pull the display composite forward so
                 * the chosen RT is shown as of this point in the chain. */
                if (!viewrt) { r->rt_off = 0; r->rt_mrt[0] = r->rt_mrt[1] = r->rt_mrt[2] = 0; }
                cut = _d + 1;
                break;
            }
            seen++;
        }
        if (viewrt) {
            for (u32 _j = cut; _j < t_batch->draw_count && _j < MAX_DRAWS; _j++) {
                D3D12DrawRecord* r = &t_batch->draws[_j];
                if (r->is_vp && !r->is_clear && r->rt_off == 0) {
                    if (cut < MAX_DRAWS) t_batch->draws[cut++] = *r;
                    break;
                }
            }
        }
        t_batch->draw_count = (cut < t_batch->draw_count) ? cut : t_batch->draw_count;
      } }

    /* DRAW_LIMIT=<N>: keep only the first N recorded ops this frame. The duck's
     * draws are ops 00..~03 of every frame, so a small limit shows the ducks
     * alone -- separating "the ducks never rasterize" from "later geometry is
     * painted over them". Diagnostic only. */
    { static int lim = -1;
      if (lim < 0) { const char* e = getenv("DRAW_LIMIT"); lim = e ? atoi(e) : 0; }
      if (lim > 0 && t_batch->draw_count > (u32)lim) t_batch->draw_count = (u32)lim; }

    /* DRAW_SKIP_TEX=<hex raw offset>: drop every op binding that texture on
     * unit 0. The ducks sit behind the water's slab geometry, so removing the
     * occluder is the way to see whether the duck itself renders. Diagnostic. */
    { static const char* sk = (const char*)1; static u32 want = 0;
      if (sk == (const char*)1) sk = getenv("DRAW_SKIP_TEX");
      want = draw_filter_tex(sk);
      if (want) {
        u32 keep = 0;
        for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++) {
            if (!t_batch->draws[_d].is_clear && t_batch->draws[_d].tex[0].raw == want) continue;
            if (keep != _d) t_batch->draws[keep] = t_batch->draws[_d];
            keep++;
        }
        t_batch->draw_count = keep;
      } }

    /* DRAW_KEEP_TEX=<hex raw offset>: the inverse -- keep only the ops binding
     * that texture (plus clears). Isolates one object from everything drawn over
     * it, which is what finally shows the duck on its own. Diagnostic. */
    { static const char* kp = (const char*)1; static u32 want = 0;
      if (kp == (const char*)1) kp = getenv("DRAW_KEEP_TEX");
      want = draw_filter_tex(kp);
      /* DRAW_KEEP_NOCLEAR=1: also drop the clears. Keeping them preserves their
       * ORIGINAL position in the batch, so a clear that originally ran after the
       * kept draws still runs after them -- and wipes the very geometry being
       * isolated. That makes an object that renders fine look like it renders
       * nothing. */
      static int noclr = -1;
      if (noclr < 0) { const char* e = getenv("DRAW_KEEP_NOCLEAR"); noclr = e ? atoi(e) : 0; }
      /* DRAW_KEEP_BLEND=0|1: further restrict DRAW_KEEP_TEX to draws with that
       * blend flag. A mesh drawn twice -- once opaque, once blended -- is two
       * different passes (body vs reflection shell) that a texture filter alone
       * cannot separate. */
      static int kblend = -2;
      if (kblend == -2) { const char* e = getenv("DRAW_KEEP_BLEND");
                          kblend = e ? atoi(e) : -1; }
      if (want) {
        /* Emit the CLEARS FIRST, then the kept draws. Preserving the original
         * order means a clear that ran after them still runs after them and
         * wipes the isolated geometry; dropping the clears entirely (noclr)
         * leaves stale DEPTH that rejects most of its fragments. Neither shows
         * the object properly -- clear, then draw, does. */
        static D3D12DrawRecord kept[MAX_DRAWS];
        u32 nk = 0;
        if (!noclr)
            for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++)
                if (t_batch->draws[_d].is_clear && nk < MAX_DRAWS) kept[nk++] = t_batch->draws[_d];
        for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++)
            if (!t_batch->draws[_d].is_clear && t_batch->draws[_d].tex[0].raw == want
                && (kblend < 0 || t_batch->draws[_d].blend == kblend)
                && nk < MAX_DRAWS)
                kept[nk++] = t_batch->draws[_d];
        for (u32 _k = 0; _k < nk; _k++) t_batch->draws[_k] = kept[_k];
        t_batch->draw_count = nk;
      } }

    /* DRAW_LAST_TEX=<hex raw offset>: move the ops binding that texture to the
     * END of the batch so nothing is drawn over them. The duck's draws are ops
     * 00..03 of every frame and the tub wall is drawn afterwards across the same
     * screen area, so anything that defeats the depth sort hides the duck
     * completely. Reordering separates "occluded" from "not rendered". */
    { static const char* lt = (const char*)1; static u32 want = 0;
      if (lt == (const char*)1) lt = getenv("DRAW_LAST_TEX");
      want = draw_filter_tex(lt);
      if (want && t_batch->draw_count > 1) {
        static D3D12DrawRecord moved[MAX_DRAWS];
        u32 nm = 0, keep = 0;
        for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++) {
            if (!t_batch->draws[_d].is_clear && t_batch->draws[_d].tex[0].raw == want) {
                if (nm < MAX_DRAWS) moved[nm++] = t_batch->draws[_d];
                continue;
            }
            if (keep != _d) t_batch->draws[keep] = t_batch->draws[_d];
            keep++;
        }
        for (u32 _m = 0; _m < nm && keep < MAX_DRAWS; _m++)
            t_batch->draws[keep++] = moved[_m];
        t_batch->draw_count = keep;
      } }

    /* Render-to-texture pre-pass: make sure an offscreen RT resource exists for
     * every non-display surface targeted this frame (so draws binding it as a
     * texture can resolve to it below, whatever the op order). Depth surfaces
     * too, and the colour copy of each one a draw samples: both settle their
     * size here, before any draw's SRV window points at them. */
    const double _ea2 = perf_on() ? perf_now() : 0.0;
    s_rth_n = 0;
    s_fsub_ep++;   /* off_rt_find_sub memo: the RT set may change below */
    for (int _i = 0; _i < MAX_OFF_RTS; _i++) s_d3d.off_rt[_i].used = 0;
    tlw_reset();
    ms_menu_expand();
    for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++) {
        D3D12DrawRecord* dr = &t_batch->draws[_d];
        if (dr->is_vp && dr->rt_off) {
            /* A depth-only pass into a grown depth surface (ds_big_note): its
             * colour slot at the same offset takes the grown size too, the size
             * the depth's colour copy uses. Two sizes re-created both every
             * frame (10-25 ms each, Ultra shadows ran at 37 fps). */
            u32 cw = dr->rt_w, ch = dr->rt_h;
            if (dr->no_color && cw && ch) ds_big_size(dr->rt_off, &cw, &ch);
            const int k = off_rt_get(dr->rt_off, cw, ch, dr->rt_fmt);
            if (k >= 0) s_d3d.off_rt[k].aa_x = rsx_aa_x(dr->rt_fmt);
        }
        for (int _m = 0; _m < 3; _m++)
            if (dr->is_vp && dr->rt_mrt[_m]) {
                const int k = off_rt_get(dr->rt_mrt[_m], dr->rt_w, dr->rt_h, dr->rt_fmt);
                if (k >= 0) s_d3d.off_rt[k].aa_x = rsx_aa_x(dr->rt_fmt);
            }
        /* Only records that test/write depth or stencil (or clear it) get an
         * OffDS slot.  Blit/mip passes bind a zeta offset with depth off; they
         * used to fill all MAX_OFF_DS slots before the main scene depth, which
         * then fell back to the shared DSV (re-cleared on target switches) and
         * grass/water drew through closer geometry.  DS_ALLSLOTS=1: old way. */
        { static int alls = -1; if (alls < 0) alls = getenv("DS_ALLSLOTS") ? 1 : 0;
          const int uses_ds = dr->is_clear ? (dr->clear_mask & 3u) != 0
                                           : ((dr->zs_key & 0x23u) != 0 || dr->no_color);
          if (dr->is_vp && dr->zeta_off && (dr->rt_off || dr->no_color) && (alls || uses_ds))
          { u32 zw = dr->rt_w, zh = dr->rt_h;
            if (zw && zh) ds_big_size(dr->zeta_off, &zw, &zh);
            const int k = off_ds_get(dr->zeta_off, zw, zh);
            if (k >= 0) { s_d3d.off_ds[k].aa_x = rsx_aa_x(dr->rt_fmt);
                          s_d3d.off_ds[k].clip_w = dr->rt_w; s_d3d.off_ds[k].clip_h = dr->rt_h; } } }
        for (int _u = 0; _u < NTEX; _u++) dr->tex_ds[_u] = dr->tex_shz[_u] = -1;   /* set below for draws */
    }
    const double _ea3 = perf_on() ? perf_now() : 0.0;
    /* EARLY_MEMO=1: the colour copy of a depth surface is the same call for
     * every draw that samples it (the shadow map: most race draws), so once
     * made this frame it is skipped. off_ds sizes do not change in this loop,
     * and an entry used this frame is never evicted by a later off_rt_get. */
    static int early_memo = -1;
    if (early_memo < 0) { const char* e = getenv("EARLY_MEMO"); early_memo = !(e && e[0] == '0'); }
    u32 _emd[8]; int _emn = 0;
    const DrawTex* _enone = NULL;        /* last state seen that reads no depth surface */
    for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++) {
        const D3D12DrawRecord* dr = &t_batch->draws[_d];
        if (!dr->is_vp || dr->is_clear || (early_memo && dr->tex == _enone)) continue;
        int _any = 0;
        for (int _u = 0; _u < NTEX; _u++) {
            if (early_memo && dr->tex[_u].set) {
                const u32 _r = dr->tex[_u].raw; int _f = 0;
                for (int _k = 0; _k < _emn; _k++) if (_emd[_k] == _r) { _f = 1; break; }
                if (_f) continue;
            }
            const int ds = dr->tex[_u].set ? off_ds_find(dr->tex[_u].raw) : -1;
            if (ds < 0) continue;
            _any = 1;
            if (tex_last_write_is_depth(_d, dr->tex[_u].raw) == 0) continue;
            s_d3d.off_ds[ds].last_frame = s_d3d.frame_count;
            { const int k = off_rt_get(dr->tex[_u].raw, s_d3d.off_ds[ds].w, s_d3d.off_ds[ds].h, 0x08u);
              /* the colour copy is read as the depth is: at its sample grid */
              if (k >= 0) s_d3d.off_rt[k].aa_x = s_d3d.off_ds[ds].aa_x; }
            if (early_memo && _emn < 8) _emd[_emn++] = dr->tex[_u].raw;
        }
        if (!_any) _enone = dr->tex;
    }

    /* Per-frame VP textures + guest-FP pipelines: for each VP draw, upload the
     * texture it had bound at submit time into a slot (plasma animates, so
     * contents re-upload every frame) and pre-build its FP PSO.
     * A texture whose offset matches an offscreen RT samples the RT directly
     * (tex_slot 1000+idx) -- no guest-memory upload. */
    double _pre0 = perf_on() ? perf_now() : 0.0;
    if (perf_on()) s_perf_early += _pre0 - _ea0; DB_STAGE(3);
    for (int _i = 0; _i < VP_TEX_SLOTS; _i++) s_d3d.vp_tex[_i].used = 0;
    /* SRV_REUSE (default on): consecutive draws with identical texture state,
     * FP and targets bind the previous draw's SRV window instead of resolving
     * all 16 units again (~10 set units a draw, the bulk of the prepass at
     * 5000 draws). SRV_REUSE=0 = old path. */
    static int srv_reuse = -1;
    if (srv_reuse < 0) { const char* e = getenv("SRV_REUSE"); srv_reuse = e ? atoi(e) : 1; }
    u32 _rp = ~0u;   /* last draw that went through the SRV fill */
    s_fsub_ep++;     /* off_rt_find_sub memo: RT formats and AA settled above */
    static int srv_wide = -1;
    if (srv_wide < 0) { const char* e = getenv("SRV_REUSE_WIDE"); srv_wide = e ? atoi(e) : 0; }
    enum { SRVW_TAB = 512 };
    static struct { u32 h, d, ep; } _wtab[SRVW_TAB];
    static u32 _tep = 0;                 /* target-run epoch; never reset, so stale entries miss */
    u32 _trt = ~0u, _tz = ~0u, _tm0 = ~0u, _tm1 = ~0u, _tm2 = ~0u, _tnc = ~0u;
    _tep++;
    sl_warm_render(t_batch->draw_count);
    paj_hold();     /* the frame's vertex shaders: a draw without one never asks for its pixel shader */
    s_pso_defer = pso_par_on();
    for (u32 _d = 0; _d < t_batch->draw_count && _d < MAX_DRAWS; _d++) {
        D3D12DrawRecord* dr = &t_batch->draws[_d];
        dr->srv_win = _d;
        if (dr->rt_off != _trt || dr->zeta_off != _tz || dr->rt_mrt[0] != _tm0 ||
            dr->rt_mrt[1] != _tm1 || dr->rt_mrt[2] != _tm2 || (u32)dr->no_color != _tnc) {
            _trt = dr->rt_off; _tz = dr->zeta_off; _tm0 = dr->rt_mrt[0];
            _tm1 = dr->rt_mrt[1]; _tm2 = dr->rt_mrt[2]; _tnc = (u32)dr->no_color;
            _tep++;
        }
        if (!dr->is_vp || dr->is_clear) continue;
        /* Debug: RTT_VIEWRT=<hex raw offset> makes display draws sample that
         * offscreen RT at t0 (the composite blit then shows it fullscreen). */
        { static const char* vr = (const char*)1;     /* hoisted: this runs per DRAW */
          if (vr == (const char*)1) vr = getenv("RTT_VIEWRT");
          if (vr && dr->rt_off == 0) {
              dr->tex[0].raw = (u32)strtoul(vr, NULL, 16);
              dr->tex[0].off = 0;
              dr->tex[0].set = 1;
          } }
        /* SCREENTEX=1: report draws that sample a DISPLAY-SIZED texture. On RSX
         * a title renders a reflection/refraction into a surface and then
         * samples it; our backend renders into a D3D backbuffer, so the guest
         * memory that sampler reads is never written and the texture comes back
         * empty. Finding which geometry does it is the first step to feeding it
         * the rendered image instead. */
        /* EMPTYTEX=1: which geometry binds a texture whose source is all zero.
         * An unresolved texture renders untextured, so this names the surfaces
         * affected instead of leaving it to guesswork. */
        { static int ed = -1;
          if (ed < 0) { const char* e = getenv("EMPTYTEX"); ed = e ? atoi(e) : 0; }
          extern uint8_t* vm_base;
          if (ed && vm_base) for (int _u = 0; _u < NTEX; _u++) {
              if (!dr->tex[_u].set || !dr->tex[_u].off) continue;
              u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
              for (u32 i2 = 0; i2 < sz && i2 < 0x20000u; i2 += 997)
                  if (vm_base[dr->tex[_u].off + i2]) { nz = 1; break; }
              if (!nz) {
                  static u32 seen[24]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 24) { seen[ns++] = dr->fp_addr;
                      /* Scan a window around the resolved address: if the pass
                       * that fills this surface ran but landed elsewhere, the
                       * data is nearby; if the whole window is zero it was never
                       * produced. */
                      /* Same offset through BOTH context DMAs: a texture the
                       * guest put in main memory but that we resolve as LOCAL
                       * reads as untouched VRAM, i.e. all zeros. */
                      { extern u32 cellGcmResolveLocated(int, u32);
                        u32 la = cellGcmResolveLocated(1, dr->tex[_u].raw);
                        u32 ma = cellGcmResolveLocated(0, dr->tex[_u].raw);
                        u32 ln = 0, mn = 0;
                        for (u32 i4 = 0; i4 < 0x20000u; i4 += 997) {
                            if (vm_base[la + i4]) ln++;
                            if (vm_base[ma + i4]) mn++;
                        }
                        fprintf(stderr, "[TEXLOC] raw=0x%08X LOCAL@0x%08X nz=%u  MAIN@0x%08X nz=%u%c",
                                dr->tex[_u].raw, la, ln, ma, mn, 10); }
                      { u32 base = dr->tex[_u].off & ~0xFFFFFu;
                        for (u32 w = 0; w < 0x400000u; w += 0x100000u) {
                            u32 nzc = 0;
                            for (u32 i3 = 0; i3 < 0x100000u; i3 += 1021)
                                if (vm_base[base + w + i3]) nzc++;
                            fprintf(stderr, "[EMPTYSCAN] 0x%08X..+1MB nonzero %u/1027%c",
                                    base + w, nzc, 10);
                        } }
                      fprintf(stderr, "[EMPTYTEX] fp=0x%X unit=%d raw=0x%08X res=0x%08X %ux%u"
                                      " fmt=0x%02X verts=%u vp=%u,%u %ux%u%c",
                              dr->fp_addr, _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                              dr->tex[_u].h, dr->tex[_u].fmt, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              }
          } }
        { static int sd = -1;
          if (sd < 0) { const char* e = getenv("SCREENTEX"); sd = e ? atoi(e) : 0; }
          if (sd) for (int _u = 0; _u < NTEX; _u++)
              if (dr->tex[_u].set && dr->tex[_u].w == s_d3d.width &&
                  dr->tex[_u].h == s_d3d.height) {
                  static u32 seen[16]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 16) { seen[ns++] = dr->fp_addr;
                      fprintf(stderr, "[SCREENTEX] unit=%d raw=0x%08X %ux%u fmt=0x%02X"
                                      " fp=0x%X verts=%u vp=%u,%u %ux%u%c",
                              _u, dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h,
                              dr->tex[_u].fmt, dr->fp_addr, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              } }
        /* Fill this draw's t0-t3 SRV window (DRAW_SRV_BASE + d*4): each unit
         * resolves to an offscreen RT (sampled directly), an uploaded guest
         * texture, or a null SRV. */
        double _sv0 = perf_on() ? perf_now() : 0.0;
        rsx_fp_shadow_desc _shd[16];
        const u32 _shk = (dr->is_vp && dr->fp_addr) ? dr_shadow(dr, _shd) : 0;
        const u32 srv_used = dr_sampler_mask(dr);
        if (perf_on()) s_perf_x[0] += perf_now() - _sv0;
        dr->srv_used = srv_used;
        int _reuse = 0;
        /* SRV_REUSE_WIDE (default on): also reuse the window of an EARLIER
         * draw in the same target run (same colour/depth targets since it),
         * found through a small hash on FP + sampler mask + bound offsets.
         * The adjacent-only test caught ~20% of race draws; passes interleave
         * a handful of materials, so most repeats are not adjacent. Inside
         * one target run nothing can write a sampled surface that is not a
         * current target, which the check below excludes, so what each unit
         * resolves to cannot have changed since the candidate. */
        u32 _wh = 0, _cand = ~0u;
        if (srv_wide && srv_reuse) {
            u32 h = dr->fp_addr * 0x9E3779B1u ^ srv_used ^ ((u32)dr->pview << 28);
            for (int _u = 0; _u < NTEX; _u++)
                if (srv_used & (1u << _u)) h = (h ^ dr->tex[_u].raw ^ (dr->tex[_u].fmt << 24)) * 0x01000193u;
            _wh = h;
            const u32 b = (h ^ (h >> 15)) & (SRVW_TAB - 1);
            if (_wtab[b].h == h && _wtab[b].ep == _tep) _cand = _wtab[b].d;
        }
        for (int _tk = 0; _tk < 2 && !_reuse && srv_reuse && _d > 0; _tk++) {
            const u32 _pi = _tk == 0 ? (_rp == _d - 1 ? _rp : ~0u)
                                      : (_cand != _rp ? _cand : ~0u);
            if (_pi == ~0u) continue;
            const D3D12DrawRecord* P = &t_batch->draws[_pi];
            if (P->fp_addr == dr->fp_addr && P->srv_used == srv_used && P->rt_off == dr->rt_off &&
                P->rt_mrt[0] == dr->rt_mrt[0] && P->rt_mrt[1] == dr->rt_mrt[1] &&
                P->rt_mrt[2] == dr->rt_mrt[2] && P->zeta_off == dr->zeta_off &&
                P->no_color == dr->no_color && P->pview == dr->pview &&
                (P->tex == dr->tex || memcmp(P->tex, dr->tex, sizeof s_tex_none.t) == 0)) {
                /* P's own writes would change what a unit resolves to
                 * (depth-vs-colour history, self sampling): no reuse then. */
                _reuse = 1;
                for (int _u = 0; _u < NTEX && _reuse; _u++) {
                    const u32 r = dr->tex[_u].raw;
                    if (!dr->tex[_u].set || !r) continue;
                    if (r == P->rt_off || r == P->zeta_off || r == P->rt_mrt[0] ||
                        r == P->rt_mrt[1] || r == P->rt_mrt[2]) _reuse = 0;
                }
                if (_reuse) {
                    memcpy(dr->tex_rt, P->tex_rt, sizeof dr->tex_rt);
                    memcpy(dr->tex_ds, P->tex_ds, sizeof dr->tex_ds);
                    memcpy(dr->tex_shz, P->tex_shz, sizeof dr->tex_shz);
                    dr->self_cp = P->self_cp;
                    dr->sub_cp = P->sub_cp;
                    memcpy(dr->sub_rt, P->sub_rt, sizeof dr->sub_rt);
                    memcpy(dr->sub_x, P->sub_x, sizeof dr->sub_x);
                    memcpy(dr->sub_y, P->sub_y, sizeof dr->sub_y);
                    dr->srv_win = P->srv_win;
                    s_perf_nreuse++;
                    if (_tk) s_perf_nwide++;
                }
            }
        }
        if (srv_wide && srv_reuse) {
            const u32 b = (_wh ^ (_wh >> 15)) & (SRVW_TAB - 1);
            if (!_reuse) { _wtab[b].h = _wh; _wtab[b].d = _d; _wtab[b].ep = _tep; }
        }
        _rp = _d;
        if (!_reuse) {
        const u32 vol_mask = dr_vol_mask(dr);
        dr->sub_cp = 0;
        for (int _u = 0; _u < NTEX; _u++) {
            u32 wslot = DRAW_SRV_BASE + _d * NTEX + (u32)_u;
            dr->tex_rt[_u] = -1;
            if (!(srv_used & (1u << _u))) {
                dr->tex_ds[_u] = -1; dr->tex_shz[_u] = -1;
                srv_write(wslot, NULL, DXGI_FORMAT_R8G8B8A8_UNORM,
                          D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                continue;
            }
            if (vol_mask & (1u << _u)) {
                const u32 _vf = dr->tex[_u].fmt & 0x9F;
                ID3D12Resource* vr = vp_upload_vol(dr->tex[_u].off, dr->tex[_u].w, dr->tex[_u].h,
                                                   dr->tex[_u].vdepth, dr->tex[_u].fmt);
                srv_write_ex(wslot, vr,
                             _vf == 0x86 ? DXGI_FORMAT_BC1_UNORM : _vf == 0x87 ? DXGI_FORMAT_BC2_UNORM :
                             _vf == 0x88 ? DXGI_FORMAT_BC3_UNORM :
                             _vf == 0x85 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8_UNORM,
                             _vf == 0x81 ? 0x1000 : rsx_remap_to_d3d(dr->tex[_u].ctrl1, _vf), 2);
                continue;
            }
            /* A depth-compare unit reads the depth buffer itself (R24 in .r):
             * the FP does the comparison (dr_shadow). */
            if (_shk && _u < 16 && _shd[_u].enabled == 1) {
                const int zds = off_ds_find(dr->tex[_u].raw);
                /* The shadow atlas (twice as tall as wide) sampled at another size than its
                 * surface clip: see s_ds_big. Against the clip, not the surface as it is now,
                 * so going from one player count to another follows. DS_SMALL=0: only the
                 * larger ones (Ultra shadows). */
                if (zds >= 0) {
                    static int en = -1; if (en < 0) { const char* e = getenv("DS_SMALL"); en = !(e && e[0] == '0'); }
                    const u32 tw = dr->tex[_u].w, th = dr->tex[_u].h;
                    const u32 zcw = s_d3d.off_ds[zds].clip_w, zch = s_d3d.off_ds[zds].clip_h;
                    if (zcw && tw == 2 * zcw && th == 2 * zch) ds_big_note(dr->tex[_u].raw, tw, th);
                    else if (en && zcw && zch == 2 * zcw && th == 2 * tw && tw >= 64) {
                        if (tw != zcw) ds_big_note_ex(dr->tex[_u].raw, tw, th, 1);
                        else if (ds_big_exact(dr->tex[_u].raw)) ds_big_note(dr->tex[_u].raw, tw, th);
                    }
                }
                { static int sl = -1; static u32 seen[64]; static int ns = 0;
                  if (sl < 0) { const char* e = getenv("SHADOWLOG"); sl = e ? atoi(e) : 0; }
                  int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == (dr->fp_addr ^ ((u32)_u << 28) ^ (zds >= 0))) known = 1;
                  if (sl && !known && ns < 64) { seen[ns++] = dr->fp_addr ^ ((u32)_u << 28) ^ (zds >= 0);
                      fprintf(stderr, "[SHADOWLOG] fp=0x%X unit=%d raw=0x%08X %ux%u fmt=0x%02X func=%u lin=%u un=%u zds=%d dsw=%u dsh=%u filt=0x%08X%c",
                              dr->fp_addr, _u, dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h, dr->tex[_u].fmt,
                              _shd[_u].func, _shd[_u].linear, _shd[_u].unnormalized, zds,
                              zds >= 0 ? (unsigned)s_d3d.off_ds[zds].w : 0u, zds >= 0 ? (unsigned)s_d3d.off_ds[zds].h : 0u,
                              dr->tex[_u].filter, 10); } }
                if (zds >= 0) {
                    dr->tex_shz[_u] = zds;
                    srv_write(wslot, s_d3d.off_ds[zds].res, DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
            }
            /* A depth surface read as a texture: its colour copy (made in the
             * RT pre-pass), refreshed from the depth buffer just before this
             * draw (ds_convert). */
            /* Debug: DBG_TEX_NULL=<fp hex>[:unit] binds a null SRV (reads 0)
             * on that unit (default 4) for that FP. */
            { static int tn = -1; static u32 tfp = 0; static int tu = 4;
              if (tn < 0) { const char* e = getenv("DBG_TEX_NULL"); tn = 0;
                  if (e) { char* q; tfp = (u32)strtoul(e, &q, 16); if (*q == ':') tu = atoi(q + 1); tn = 1; } }
              if (tn && _u == tu && dr->fp_addr == tfp) {
                  dr->tex_ds[_u] = -1; dr->tex_shz[_u] = -1;
                  srv_write(wslot, NULL, DXGI_FORMAT_R8G8B8A8_UNORM,
                            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                  continue;
              } }
            if (dr->tex[_u].set) {
                /* off_ds_find first: the back-scan is O(draws) per unit, so
                 * running it for every bound texture made this loop O(draws^2). */
                double _x2 = perf_on() ? perf_now() : 0.0;
                int ds = off_ds_find(dr->tex[_u].raw);
                if (ds >= 0 && tex_last_write_is_depth(_d, dr->tex[_u].raw) == 0) ds = -1;
                const int crt = ds >= 0 ? off_rt_find(dr->tex[_u].raw) : -1;
                if (perf_on()) s_perf_x[2] += perf_now() - _x2;
                if (crt >= 0) {
                    dr->tex_rt[_u] = crt;
                    dr->tex_ds[_u] = ds;
                    srv_write(wslot, s_d3d.off_rt[crt].res, (DXGI_FORMAT)s_d3d.off_rt[crt].dxgi,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
            }
            /* A region of an RT, from a column in (s_subcp). SUB_RT=0 off. */
            { static int en = -1;
              if (en < 0) { const char* e = getenv("SUB_RT"); en = !(e && e[0] == '0'); }
              u32 sx = 0, sy = 0;
              double _x1 = perf_on() ? perf_now() : 0.0;
              /* Never a DXT texture: RSX cannot render into one (#27). */
              const u32 _sf = dr->tex[_u].fmt & 0x9F;
              const int sk = (en && dr->tex[_u].set && (_sf < 0x86 || _sf > 0x88) &&
                              off_rt_find(dr->tex[_u].raw) < 0)
                           ? off_rt_find_sub(dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h, &sx, &sy) : -1;
              if (perf_on()) s_perf_x[1] += perf_now() - _x1;
              if (sk >= 0) {
                  OffRT* r = &s_d3d.off_rt[sk];
                  if (s_subcp[sk].res && (s_subcp[sk].w != r->w || s_subcp[sk].h != r->h ||
                                          s_subcp[sk].dxgi != r->dxgi)) {
                      defer_release_obj(s_subcp[sk].res); s_subcp[sk].res = NULL;
                  }
                  if (!s_subcp[sk].res) {
                      D3D12_RESOURCE_DESC rd; r->res->lpVtbl->GetDesc(r->res, &rd);
                      rd.Flags = D3D12_RESOURCE_FLAG_NONE;
                      D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                      if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                              D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                              &IID_ID3D12Resource, (void**)&s_subcp[sk].res))) s_subcp[sk].res = NULL;
                      else {
                          s_subcp[sk].w = r->w; s_subcp[sk].h = r->h; s_subcp[sk].dxgi = r->dxgi;
                          s_subcp[sk].st = D3D12_RESOURCE_STATE_COPY_DEST;
                          s_subcp[sk].kv = 0;
                          fprintf(stderr, "[SUBRT] region copy for rt slot %d off=0x%08X %ux%u from x=%u (fp=0x%X unit %d)%c",
                                  sk, r->off, r->w, r->h, sx, dr->fp_addr, _u, 10);
                      }
                  }
                  if (s_subcp[sk].res) {
                      srv_write(wslot, s_subcp[sk].res, (DXGI_FORMAT)r->dxgi,
                                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                      dr->sub_cp |= 1u << _u; dr->sub_rt[_u] = (s8)sk; dr->sub_x[_u] = (u16)sx; dr->sub_y[_u] = (u16)sy;
                      /* A depth buffer read from a column in (player 2's depth):
                       * refresh its colour copy first, as for a whole one. */
                      { const int zd = off_ds_find(r->off);
                        if (zd >= 0 && tex_last_write_is_depth(_d, r->off) != 0) {
                            dr->tex_ds[_u] = zd; dr->tex_rt[_u] = sk;
                        } }
                      continue;
                  }
              } }
            /* Display-sized sampler source -> the rendered frame. Not for
             * single-channel B8 (0x81): a 1280x720 B8 is a video luma plane
             * (MotorStorm's Bink intro), never a frame buffer. */
            /* Nor for a surface that IS one of our offscreen RTs (the Bink
             * frame is drawn into 0x053A6D00 and composited from there):
             * sample the RT itself. SCREEN_PREFER_RT=0 restores the old order. */
            { static int pr = -1;
              if (pr < 0) { const char* e = getenv("SCREEN_PREFER_RT"); pr = e ? atoi(e) : 1; }
              if (pr && dr->tex[_u].set && dr->tex[_u].w == s_d3d.width &&
                  dr->tex[_u].h == s_d3d.height &&
                  ((dr->tex[_u].fmt & 0x9F) < 0x86 || (dr->tex[_u].fmt & 0x9F) > 0x88)) {   /* DXT: never an RT (#27) */
                  int rt = off_rt_find(dr->tex[_u].raw);
                  if (rt >= 0) {
                      dr->tex_rt[_u] = rt;
                      srv_write(wslot, s_d3d.off_rt[rt].res, (DXGI_FORMAT)s_d3d.off_rt[rt].dxgi,
                                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                      continue;
                  }
              } }
            /* Nor for DXT (0x86-0x88): RSX cannot render into a compressed
             * surface, so a display-sized DXT is a real image (the post-intro
             * loading-screen backdrop is a 1280x720 DXT5) and must be uploaded. */
            if (dr->tex[_u].set && s_screen_copy &&
                (dr->tex[_u].fmt & 0x9F) != 0x81 &&
                ((dr->tex[_u].fmt & 0x9F) < 0x86 || (dr->tex[_u].fmt & 0x9F) > 0x88) &&
                dr->tex[_u].w == s_d3d.width && dr->tex[_u].h == s_d3d.height) {
                static int en = -1;
                if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
                if (en) {
                    { static int _n = 0; if (PS3_LOG_FIRST(_n, 3))
                        fprintf(stderr, "[SCREENTEX] bound frame copy at unit %d for"
                                        " fp=0x%X (%ux%u)%c", _u, dr->fp_addr,
                                dr->tex[_u].w, dr->tex[_u].h, 10); }
                    srv_write(wslot, s_screen_copy, DXGI_FORMAT_R8G8B8A8_UNORM,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
            }
            /* A sampler whose guest buffer was never written, at the size of a
             * reduced-viewport pass we captured: that pass IS its producer. */
            if (dr->tex[_u].set && dr->tex[_u].off && s_subvp_n) {
                double _sb = perf_on() ? perf_now() : 0.0;
                int hit = -1;
                for (int i = 0; i < s_subvp_n; i++)
                    if (s_subvp[i].res && s_subvp[i].w == dr->tex[_u].w &&
                        s_subvp[i].h == dr->tex[_u].h) { hit = i; break; }
                if (hit >= 0) {
                    extern uint8_t* vm_base;
                    u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
                    for (u32 i5 = 0; i5 < sz && i5 < 0x20000u; i5 += 997)
                        if (vm_base[dr->tex[_u].off + i5]) { nz = 1; break; }
                    if (perf_on()) s_perf_sub += perf_now() - _sb;
                    if (!nz) {
                        { static int _n = 0; if (getenv("SUBVP_DBG") && PS3_LOG_FIRST(_n, 8))
                            fprintf(stderr, "[SUBVP] unit %d fp=0x%X <- captured %ux%u%c",
                                    _u, dr->fp_addr, dr->tex[_u].w, dr->tex[_u].h, 10); }
                        srv_write(wslot, s_subvp[hit].res, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                        continue;
                    }
                }
            }
            if (dr->tex[_u].set) {
                double _x3 = perf_on() ? perf_now() : 0.0;
                /* A DXT texture is never an RT (RSX cannot render into one):
                 * the game has reused that RT's memory for a new texture. The
                 * loading screen's icon atlas lands where the menu video's RT
                 * was; binding the stale RT showed a slice of the old video
                 * in place of the icon (GitHub #27). */
                const u32 _xf = dr->tex[_u].fmt & 0x9F;
                int rt = (_xf >= 0x86 && _xf <= 0x88) ? -1 : off_rt_find(dr->tex[_u].raw);
                if (perf_on()) s_perf_x[3] += perf_now() - _x3;
                if (rt < 0 && _xf >= 0x86 && _xf <= 0x88) {
                    static int _n = 0;
                    if (PS3_LOG_FIRST(_n, 16) && off_rt_find(dr->tex[_u].raw) >= 0)
                        fprintf(stderr, "[RTDXT] DXT texture 0x%08X %ux%u at a live RT: uploaded, not the RT (fp=0x%X unit %d)%c",
                                dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h, dr->fp_addr, _u, 10);
                }
                if (rt >= 0) {
                    dr->tex_rt[_u] = rt;
                    srv_write(wslot, s_d3d.off_rt[rt].res, (DXGI_FORMAT)s_d3d.off_rt[rt].dxgi,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
                u32 _bf = dr->tex[_u].fmt & 0x9F;
                /* TEX_F16=0: a W16Z16Y16X16 half-float texture that is not one
                 * of our RTs stays unbound (reads 0). MotorStorm's terrain FP
                 * reads its shadow-cascade scale/offset from a CPU-written 4x1
                 * FP16 texture; at 0 every shadow lookup hit one point and the
                 * race lit as if in full sun. */
                static int f16 = -1;
                if (f16 < 0) { const char* e = getenv("TEX_F16"); f16 = e ? atoi(e) : 1; }
                if (dr->tex[_u].off &&
                    (_bf == 0x81 || _bf == 0x85 || _bf == 0x8B ||
                     (_bf >= 0x86 && _bf <= 0x88) || (f16 && _bf == 0x9A) ||
                     /* X16 / Y16X16 / X32F / Y16X16F lookup tables. The ground FP
                      * reads its fog ramp (X16 256x1, t11) and a lighting LUT
                      * (Y16X16F 32x512, t12) from these; unbound, both read 0 and
                      * the race-start ground rendered black. */
                     _bf == 0x94 || _bf == 0x95 || _bf == 0x9C || _bf == 0x9F)) {
                    double _tt = perf_on() ? perf_now() : 0.0;
                    int _cube = dr->tex[_u].cube && (dr_cube_mask(dr) & (1u << _u));
                    /* PART_TEXLOG=<fp list>: log unit 0 of those programs once
                     * per offset and dump its DXT5 base level to ptex_*.bin.
                     * Diagnostic (particle textures). */
                    /* TEX_ENVCACHE=0: look PART_TEXLOG up on every bind again
                     * (old path). getenv + snprintf here ran ~28k times a
                     * frame in heavy race scenes. */
                    static int envc_ = -1; static const char* plc_ = NULL;
                    if (envc_ < 0) { const char* e = getenv("TEX_ENVCACHE"); envc_ = e ? atoi(e) : 1;
                                     plc_ = getenv("PART_TEXLOG"); }
                    { const char* pl_ = envc_ ? plc_ : getenv("PART_TEXLOG");
                      char pk_[16] = {0};
                      if (pl_ && _u == 0) snprintf(pk_, sizeof pk_, "%08X", dr->fp_addr);
                      /* PART_TEXLOG=* : every translucent draw (blend on, depth write off). */
                      if (pl_ && _u == 0 && (strstr(pl_, pk_) || (pl_[0] == '*' && dr->blend && !(dr->zs_key & 2u)))) {
                        static u32 pseen_[512]; static int pn_ = 0; int pf_ = 0;
                        const u32 pkey_ = dr->tex[0].off ^ ((u32)(s_d3d.frame_count / 1500u) << 28);   /* re-dump every 1500 frames */
                        for (int i = 0; i < pn_; i++) if (pseen_[i] == pkey_) pf_ = 1;
                        if (!pf_ && pn_ < 512) { pseen_[pn_++] = pkey_;
                          extern uint8_t* vm_base;
                          fprintf(stderr, "[PTEX] fp=0x%08X off=0x%08X raw=0x%08X %ux%u fmt=0x%X mips=%u addr=0x%X filt=0x%X c0=0x%X c1=0x%X at=0x%X blend=%d bkey=0x%X%c",
                                  dr->fp_addr, dr->tex[0].off, dr->tex[0].raw, dr->tex[0].w, dr->tex[0].h,
                                  dr->tex[0].fmt, dr->tex[0].mips, dr->tex[0].addr, dr->tex[0].filter,
                                  dr->tex[0].ctrl0, dr->tex[0].ctrl1, dr->alpha_ctl, (int)dr->blend, dr->blend_key, 10);
                          if (((dr->tex[0].fmt & 0x9F) == 0x86 || (dr->tex[0].fmt & 0x9F) == 0x87 || (dr->tex[0].fmt & 0x9F) == 0x88) && vm_base) {
                            char fn_[96]; snprintf(fn_, sizeof fn_, "ptex_%08X_%ux%u_f%u.bin",
                                                   dr->tex[0].off, dr->tex[0].w, dr->tex[0].h, (unsigned)s_d3d.frame_count);
                            FILE* f_ = fopen(fn_, "wb");
                            if (f_) { fwrite(vm_base + dr->tex[0].off, 1, (size_t)dr->tex[0].w * dr->tex[0].h / ((dr->tex[0].fmt & 0x9F) == 0x86 ? 2u : 1u), f_);   /* DXT level 0 */ fclose(f_); } } } } }
                    s_tex_view = dr->pview;
                    int ts = vp_upload_tex_slot(dr->tex[_u].off, dr->tex[_u].w,
                                                dr->tex[_u].h, dr->tex[_u].fmt,
                                                _cube, dr->tex[_u].mips);
                    s_tex_view = 0;
                    if (perf_on()) { s_perf_tex += perf_now() - _tt; s_perf_ntex++;
                        s_perf_texbytes += (u64)dr->tex[_u].w * dr->tex[_u].h * 4u; }
                    /* Both forms of the offset are in hand here; the filters
                     * compare the BOUND one. */
                    if (s_duck_off && dr->tex[_u].off == s_duck_off)
                        s_duck_raw = dr->tex[_u].raw;
                    if (ts >= 0) {
                        DXGI_FORMAT sf =
                            (_bf == 0x85) ? DXGI_FORMAT_R8G8B8A8_UNORM :
                            (_bf == 0x8B) ? DXGI_FORMAT_R8G8_UNORM :
                            (_bf == 0x86) ? DXGI_FORMAT_BC1_UNORM :
                            (_bf == 0x87) ? DXGI_FORMAT_BC2_UNORM :
                            (_bf == 0x88) ? DXGI_FORMAT_BC3_UNORM :
                            (_bf == 0x9A) ? DXGI_FORMAT_R16G16B16A16_FLOAT :
                            (_bf == 0x94) ? DXGI_FORMAT_R16_UNORM :
                            (_bf == 0x95) ? DXGI_FORMAT_R16G16_UNORM :
                            (_bf == 0x9C) ? DXGI_FORMAT_R32_FLOAT :
                            (_bf == 0x9F) ? DXGI_FORMAT_R16G16_FLOAT :
                                            DXGI_FORMAT_R8_UNORM;
                        int _lut = (_bf == 0x9A || _bf == 0x9C || _bf == 0x9F);   /* float formats: no crossbar table */
                        if (s_d3d.vp_tex[ts].isrepl) { sf = DXGI_FORMAT_R8G8B8A8_UNORM; _lut = 1; }   /* textures\ replacement */
                        /* TEX_9F_SWAP=1: present a Y16X16F texture's halves swapped
                         * (diagnostic: which half is X). */
                        static int swap9f = -1;
                        if (swap9f < 0) { const char* e = getenv("TEX_9F_SWAP"); swap9f = (e && e[0] == '1') ? 1 : 0; }
                        srv_write_ex(wslot, s_d3d.vp_tex[ts].res, sf,
                                  (_bf == 0x81 && !s_d3d.vp_tex[ts].isrepl) ? 0x1000
                                : (swap9f && _bf == 0x9F && !s_d3d.vp_tex[ts].isrepl && dr->tex[_u].w == 32 && dr->tex[_u].h == 512)
                                    ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 0, 4, 5)
                                : _lut ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                                                : rsx_remap_to_d3d(dr->tex[_u].ctrl1, _bf),
                                  _cube);
                        continue;
                    }
                }
            }
            /* TEX_BINDDBG=<N>: a unit that ends up with a NULL SRV. The draw is
             * still recorded, lit and transformed -- it just samples nothing,
             * which renders as a solid black object. */
            { static int cap = -1, n = 0;
              if (cap < 0) { const char* e = getenv("TEX_BINDDBG"); cap = e ? atoi(e) : 0; }
              if (cap && n < cap && dr->tex[_u].set) { n++;
                fprintf(stderr, "[TEXBIND] null SRV unit=%d raw=0x%X off=0x%X %ux%u fmt=0x%02X%c",
                        _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                        dr->tex[_u].h, dr->tex[_u].fmt, 10); } }
            srv_write(wslot, NULL, DXGI_FORMAT_R8G8B8A8_UNORM,
                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        }
        /* A unit reading the draw's own colour target: point it at s_selfcp,
         * refreshed from the target right before the draw in replay. */
        dr->self_cp = 0;
        double _sf0 = perf_on() ? perf_now() : 0.0;
        { static int sc = -1;
          if (sc < 0) { const char* e = getenv("SELF_RT_COPY"); sc = e ? atoi(e) : 1; }
          if (sc && dr->is_vp && !dr->is_clear && !dr->no_color && dr->rt_off) {
            const int own = off_rt_find(dr->rt_off);
            int ownm[3];
            for (int _m = 0; _m < 3; _m++) ownm[_m] = dr->rt_mrt[_m] ? off_rt_find(dr->rt_mrt[_m]) : -1;
            const u32 used = fpuse_get(dr->fp_addr);
            for (int _u = 0; _u < NTEX && _u < 32; _u++) {
                const int rt = dr->tex_rt[_u];
                if (rt < 0 || dr->tex_ds[_u] >= 0 || !(used & (1u << _u))) continue;
                if (rt != own && rt != ownm[0] && rt != ownm[1] && rt != ownm[2]) continue;
                OffRT* r = &s_d3d.off_rt[rt];
                if (!r->res) continue;
                if (s_selfcp[rt].res && (s_selfcp[rt].w != r->w || s_selfcp[rt].h != r->h ||
                                         s_selfcp[rt].dxgi != r->dxgi)) {
                    defer_release_obj(s_selfcp[rt].res); s_selfcp[rt].res = NULL;
                }
                if (!s_selfcp[rt].res) {
                    D3D12_RESOURCE_DESC rd; r->res->lpVtbl->GetDesc(r->res, &rd);
                    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
                    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                            D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                            &IID_ID3D12Resource, (void**)&s_selfcp[rt].res))) { s_selfcp[rt].res = NULL; continue; }
                    s_selfcp[rt].w = r->w; s_selfcp[rt].h = r->h; s_selfcp[rt].dxgi = r->dxgi;
                    s_selfcp[rt].st = D3D12_RESOURCE_STATE_COPY_DEST;
                    fprintf(stderr, "[SELFCP] copy for rt slot %d off=0x%08X %ux%u (fp=0x%X unit %d)%c",
                            rt, r->off, r->w, r->h, dr->fp_addr, _u, 10);
                }
                srv_write(DRAW_SRV_BASE + _d * NTEX + (u32)_u, s_selfcp[rt].res, (DXGI_FORMAT)r->dxgi,
                          D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                dr->self_cp |= 1u << _u;
            }
          } }
        if (perf_on()) s_perf_self += perf_now() - _sf0;
        } /* !_reuse */
        if (perf_on()) s_perf_srv += perf_now() - _sv0;
        double _ps0 = perf_on() ? perf_now() : 0.0;
        rsx_fp_shadow_desc _sd2[16];
        const rsx_fp_shadow_desc* _sd = _shd;
        u32 _sk = _shk;   /* computed above for is_vp draws */
        if (!dr->is_vp && dr->fp_addr) { _sk = dr_shadow(dr, _sd2); _sd = _sd2; }
        u8 _gm[16];
        dr_gamma(dr, _gm);
        s_srgb_next = dr_srgb(dr) && !dr_srgb_rtv(dr);
        s_at_next = dr_alpha_test_key(dr);
        if (dr->fp_addr) vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key,
                                       dr_num_rts(dr), dr_rt_format(dr),
                                       dr->fp_ctrl, dr->cmask, dr->cull, dr_cube_mask(dr) | (dr_vol_mask(dr) << 16),
                                       dr->zs_key, _sk, _sd, _gm);
        if (perf_on()) s_perf_pso += perf_now() - _ps0;
    }
    s_pso_defer = 0;
    { const double _pf0 = perf_now(); pso_defer_flush(); if (perf_on()) s_perf_pso += perf_now() - _pf0; }

    /* Transition render target to RENDER_TARGET state */
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = s_d3d.render_targets[fi];
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

    /* Get RTV handle for current frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);
    rtv_handle.ptr += fi * s_d3d.rtv_descriptor_size;

    /* Get DSV handle (single depth buffer shared across frames) */
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
    s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);

    if (perf_on()) s_perf_pre += perf_now() - _pre0;
    /* Set render target + depth */
    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);

    /* Clear color and depth -- unless this batch continues a guest frame
     * that vb_flush_if_full() split; then the backbuffer already holds it. */
    if (!(t_is_worker ? t_batch->bb_keep : s_bb_keep)) {
    s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
        s_d3d.cmd_list, rtv_handle, s_d3d.clear_color, 0, NULL);
    s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(
        s_d3d.cmd_list, dsv_handle,
        D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
        1.0f, 0, 0, NULL);
    }
    if (!t_is_worker) s_bb_keep = 0;

    /* Set viewport and scissor */
    D3D12_VIEWPORT viewport = {0, 0, (float)RSZ(s_d3d.width), (float)RSZ(s_d3d.height), 0.0f, 1.0f};
    D3D12_RECT scissor = {0, 0, (LONG)RSZ(s_d3d.width), (LONG)RSZ(s_d3d.height)};
    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &viewport);
    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &scissor);

    /* Bind pipeline state and push MVP if anything to draw */
    if (s_d3d.pipeline_ready && t_batch->draw_count > 0) {
        s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.root_signature);
        { D3D12_VERTEX_BUFFER_VIEW _vbv = s_d3d.vb_view;
          _vbv.BufferLocation += (u64)(t_batch->vp_parity & 1) * MAX_VERTICES * VERTEX_STRIDE;
          s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &_vbv); }

        /* Make the atlas SRV heap current and bind its table (t0) for textured
         * draws. Safe to set even if no draw is textured. */
        if (s_d3d.tex_ready && s_d3d.srv_heap) {
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap };
            s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
        }

        /* Push the MVP matrix from RSX vertex constants slots 0..3.
         * If the game hasn't written any constants (e.g. placeholder data
         * already in clip space), fall back to identity. */
        float mvp[16];
        const rsx_state* st = s_d3d.current_rsx_state;
        int have_mvp = 0;
        if (st) {
            for (u32 r = 0; r < 4; r++) {
                for (u32 c = 0; c < 4; c++) {
                    float v = st->vertex_constants[r][c];
                    mvp[r * 4 + c] = v;
                    if (v != 0.0f) have_mvp = 1;
                }
            }
        }
        if (!have_mvp) {
            memset(mvp, 0, sizeof(mvp));
            mvp[0] = mvp[5] = mvp[10] = mvp[15] = 1.0f; /* identity */
        }
        s_d3d.cmd_list->lpVtbl->SetGraphicsRoot32BitConstants(
            s_d3d.cmd_list, 0 /*root param 0*/, 16, mvp, 0);

        /* D3D12_IQ=1: dump exactly what the GPU is about to see -- the MVP root
         * constants and the first uploaded host vertices. The legacy path draws
         * with no validation errors yet produces zero pixels, so the geometry
         * must be degenerate/off-screen post-VS. */
        { static int _vd = -1;
          if (_vd < 0) { const char* e = getenv("D3D12_IQ"); _vd = e ? 1 : 0; }
          static int _n = 0;
          if (_vd && _n < 3) {
            _n++;
            fprintf(stderr, "[D3D12-DBG] have_mvp=%d draw_count=%u vb_offset=%u\n",
                    have_mvp, t_batch->draw_count, t_batch->vb_offset);
            fprintf(stderr, "[D3D12-DBG] mvp rows: [%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]"
                            "[%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]\n",
                    mvp[0],mvp[1],mvp[2],mvp[3], mvp[4],mvp[5],mvp[6],mvp[7],
                    mvp[8],mvp[9],mvp[10],mvp[11], mvp[12],mvp[13],mvp[14],mvp[15]);
            if (s_d3d.vb_mapped) {
                /* host vertex = 9 floats (pos3 + col4 + uv2), VERTEX_STRIDE=36 */
                const float* bv = (const float*)s_d3d.vb_mapped;
                for (int k = 0; k < 3; k++) {
                    const float* v = bv + k * 9;
                    fprintf(stderr, "[D3D12-DBG]  hostvert[%d] pos=(%.3f,%.3f,%.3f) col=(%.2f,%.2f,%.2f,%.2f)\n",
                            k, v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
                }
            }
            for (u32 d = 0; d < t_batch->draw_count && d < 3; d++) {
                const D3D12DrawRecord* dr = &t_batch->draws[d];
                fprintf(stderr, "[D3D12-DBG]  draw[%u] is_vp=%d is_clear=%d topo=%u cnt=%u vbofs=%u startv=%u rt=%u\n",
                        d, dr->is_vp, dr->is_clear, dr->topology, dr->vertex_count,
                        dr->vb_byte_offset, dr->vb_byte_offset / VERTEX_STRIDE, dr->rt_off);
            }
            fflush(stderr);
          } }

        /* Replay each recorded draw with its own primitive topology and
         * the matching PSO class (triangle / line / point). The PSO class
         * must match the topology or D3D12 rejects the draw. */
        u32 last_topo = 0xFFFFFFFFu;
        ID3D12PipelineState* last_pso = NULL;
        u32 draws = t_batch->draw_count;
        if (draws > MAX_DRAWS) draws = MAX_DRAWS;
        for (u32 d = 0; d < draws; d++) {
            const D3D12DrawRecord* dr = &t_batch->draws[d];
            if (dr->is_vp) continue; /* drawn by the VP pass below */

            /* Select PSO: textured triangles (dbgfont) use the atlas PSO;
             * otherwise pick by topology class. */
            ID3D12PipelineState* target_pso = s_d3d.pipeline_state; /* default triangle */
            if (dr->textured && s_d3d.tex_ready && s_d3d.pipeline_state_tex) {
                target_pso = s_d3d.pipeline_state_tex;
            } else if (dr->topology == RSX_TOPOLOGY_POINTS) {
                target_pso = s_d3d.pipeline_state_points
                             ? s_d3d.pipeline_state_points : s_d3d.pipeline_state;
            } else if (dr->topology == RSX_TOPOLOGY_LINES ||
                       dr->topology == RSX_TOPOLOGY_LINE_STRIP) {
                target_pso = s_d3d.pipeline_state_lines
                             ? s_d3d.pipeline_state_lines : s_d3d.pipeline_state;
            }
            if (target_pso != last_pso) {
                s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, target_pso);
                last_pso = target_pso;
            }
            if (dr->topology != last_topo) {
                s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, topo_to_d3d(dr->topology));
                last_topo = dr->topology;
            }
            u32 start_vert = dr->vb_byte_offset / VERTEX_STRIDE;
            s_d3d.cmd_list->lpVtbl->DrawInstanced(
                s_d3d.cmd_list, dr->vertex_count, 1, start_vert, 0);
        }
    }

    /* VP pass: real decompiled vertex program + atlas alpha-test PS. Feeds raw
     * float4 attrib0 from vp_vb and the vp_c[] constant bank. */
    if (s_d3d.vp_ready && t_batch->draw_count > 0) {
        int any = 0;
        for (u32 d = 0; d < t_batch->draw_count && d < MAX_DRAWS; d++)
            if (t_batch->draws[d].is_vp) { any = 1; break; }
        /* Textured geometry (dbgfont atlas) uses the sampling PS; untextured 3D
         * (vkcube) uses the colour-only PS. Fall back to whichever exists. */
        ID3D12PipelineState* vpso =
            (s_d3d.tex_ready && s_d3d.pipeline_state_vp) ? s_d3d.pipeline_state_vp
                                                         : s_d3d.pipeline_state_vp_color;
        if (!vpso) vpso = s_d3d.pipeline_state_vp;
        { static int cap = -1, n = 0;
          if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
          if (cap && n < cap) { n++;
            u32 nvp = 0, nclr = 0;
            for (u32 d2 = 0; d2 < t_batch->draw_count && d2 < MAX_DRAWS; d2++) {
                if (t_batch->draws[d2].is_vp)    nvp++;
                if (t_batch->draws[d2].is_clear) nclr++;
            }
            fprintf(stderr, "[VPPASS] records=%u is_vp=%u clears=%u any=%d vpso=%p rootsig=%p\n",
                    t_batch->draw_count, nvp, nclr, any,
                    (void*)vpso, (void*)s_d3d.vp_root_sig); } }
        if (s_d3d.gf_ready && t_batch->gf_verts) {
            ID3D12GraphicsCommandList* cl = s_d3d.cmd_list;
            const u32 gpar = t_batch->vp_parity, gn = t_batch->gf_verts;
            D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b);
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = s_d3d.gf_vb;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            if (s_gf_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                b.Transition.StateBefore = s_gf_state; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                cl->lpVtbl->ResourceBarrier(cl, 1, &b);
            }
            cl->lpVtbl->SetComputeRootSignature(cl, s_d3d.gf_root);
            cl->lpVtbl->SetPipelineState(cl, s_d3d.gf_pso);
            cl->lpVtbl->SetComputeRoot32BitConstant(cl, 0, gn, 0);
            cl->lpVtbl->SetComputeRoot32BitConstant(cl, 0, t_batch->gf_jobs, 1);
            cl->lpVtbl->SetComputeRootShaderResourceView(cl, 1, s_d3d.gf_stage->lpVtbl->GetGPUVirtualAddress(s_d3d.gf_stage) + (u64)gpar * GF_STAGE_BYTES);
            cl->lpVtbl->SetComputeRootShaderResourceView(cl, 2, s_d3d.gf_gi->lpVtbl->GetGPUVirtualAddress(s_d3d.gf_gi) + (u64)gpar * GF_GI_MAX * 4);
            cl->lpVtbl->SetComputeRootShaderResourceView(cl, 3, s_d3d.gf_jobs->lpVtbl->GetGPUVirtualAddress(s_d3d.gf_jobs) + (u64)gpar * GF_JOBS_MAX * GF_JOB_BYTES);
            cl->lpVtbl->SetComputeRootUnorderedAccessView(cl, 4, s_d3d.gf_vb->lpVtbl->GetGPUVirtualAddress(s_d3d.gf_vb) + (u64)gpar * GF_VB_BYTES);
            cl->lpVtbl->Dispatch(cl, (gn + 63) / 64, 1, 1);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
            cl->lpVtbl->ResourceBarrier(cl, 1, &b);
            s_gf_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
            { static u32 nf; static unsigned long long sv, sj, ss;
              sv += gn; sj += t_batch->gf_jobs; ss += t_batch->gf_stage;
              if ((++nf & 511) == 1) {
                  fprintf(stderr, "[GPUFETCH] frames=%u avg verts=%llu jobs=%llu stage=%lluKB | dedup reused %lluMB copied %lluMB\n",
                          nf, sv / nf, sj / nf, ss / nf >> 10, s_gf_dd[0] >> 20, s_gf_dd[1] >> 20);
                  fprintf(stderr, "[GPUFETCH] calls %llu ok %llu | abort cap %llu ix %llu rng %llu sparse %llu stg %llu | cpu-tris %llu | verts gf %llu\n", s_gfc[0], s_gfc[1], s_gfc[2], s_gfc[3], s_gfc[4], s_gfc[5], s_gfc[6], s_gfc[7], s_gfc[9]); } }
        }
        if (any && vpso) {
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.vp_root_sig);
            s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, vpso);
            s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb));
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap, s_d3d.samp_heap };
            s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, s_d3d.samp_heap ? 2 : 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
            int samp_bound[NTEX]; for (int _s = 0; _s < NTEX; _s++) samp_bound[_s] = -1;
            D3D12_VERTEX_BUFFER_VIEW vbv;
            const u64 vb_gpu0 = s_d3d.vp_vb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_vb)
                              + t_batch->vp_parity * VP_VB_BYTES;
            const u64 gf_vb0 = s_d3d.gf_vb ? s_d3d.gf_vb->lpVtbl->GetGPUVirtualAddress(s_d3d.gf_vb) + (u64)t_batch->vp_parity * GF_VB_BYTES : 0;
            vbv.BufferLocation = vb_gpu0;
            vbv.SizeInBytes    = (UINT)VP_VB_BYTES;
            vbv.StrideInBytes  = 256;   /* 16 float4 attrib slots */
            s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
            u64 vb_last = vb_gpu0; u32 vs_last = 256;
            D3D12_GPU_DESCRIPTOR_HANDLE gh_base;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh_base);
            s_nstep = 0;
            int cur_rt = -1;                       /* target A: -1 = backbuffer */
            int ib_bound = 0;                      /* vp_ib bound for indexed records */
            float vp_last_w = 0, vp_last_h = 0;    /* for DRAWARGS */
            float dvp_x = 0, dvp_y = 0, dvp_w = 0, dvp_h = 0;  /* per-draw, for DRAWARGS */
            int cur_m[3] = {-1, -1, -1};           /* MRT B/C/D: -1 = unbound   */
            int cur_z = -1, cur_nc = 0, force_rebind = 0;   /* OffDS bound (-1 = shared buffer) */
            int cur_srgb = 0;                      /* off-screen RTVs bound as sRGB views */
            D3D12_CPU_DESCRIPTOR_HANDLE cur_dsv = dsv_handle;
            double _rec0 = perf_on() ? perf_now() : 0.0;
            /* Consecutive draws mostly share PSO, stencil ref and viewport;
             * re-setting them cost ~5 us a draw at 5000 draws. Anything that
             * may change command-list state drops the cache. STATE_DEDUP=0 off. */
            static int dedup = -1;
            if (dedup < 0) { const char* e = getenv("STATE_DEDUP"); dedup = e ? atoi(e) : 1; }
            ID3D12PipelineState* last_pso = NULL;
            int last_sref = -1, last_dvp_ok = 0;
            D3D12_VIEWPORT last_dvp = {0}; D3D12_RECT last_dsc = {0};
            u64 last_srv_gh = 0;   /* SRV table bound last (SRV_REUSE windows repeat) */
#define REC_INVALIDATE() do { last_pso = NULL; last_sref = -1; last_dvp_ok = 0; last_srv_gh = 0; } while (0)
            int seen_small_vp = 0, captured = 0;
            if (s_zq_en) zq_begin();   /* a stretch left open by the previous batch */
            for (u32 d = 0; d < t_batch->draw_count && d < MAX_DRAWS; d++) {
                const D3D12DrawRecord* dr = &t_batch->draws[d];
                if (!dr->is_vp) continue;
                /* RSX_SPLIT=<N>: submit the list every N draws so the GPU
                 * starts on the early draws while the CPU still encodes the
                 * rest (one list per frame left the GPU idle for the whole
                 * ~10 ms encode). Same allocator, no reset; all cached list
                 * state is dropped and re-issued. Off under GTIME. */
                { static int split = -1; static u32 since = 0;
                  if (split < 0) { const char* e = getenv("RSX_SPLIT"); split = e ? atoi(e) : 0; }
                  if (split > 0 && !s_gt_live && ++since >= (u32)split) {
                      since = 0;
                      const int zq_was = s_zq_open;
                      zq_end();
                      s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
                      { ID3D12CommandList* sl[] = {(ID3D12CommandList*)s_d3d.cmd_list};
                        s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, sl); }
                      s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, rf_alloc, NULL);
                      s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.vp_root_sig);
                      s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                      { ID3D12DescriptorHeap* hp3[] = { s_d3d.srv_heap, s_d3d.samp_heap };
                        s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, s_d3d.samp_heap ? 2 : 1, hp3); }
                      for (int _s = 0; _s < NTEX; _s++) samp_bound[_s] = -1;
                      vb_last = ~0ull; ib_bound = 0; force_rebind = 1;
                      REC_INVALIDATE();
                      if (zq_was) zq_begin();
                  } }
                /* A draw may sample the depth surface it also depth-tests
                 * against (the vehicle shadow decals do: z write off, depth
                 * read back to place the blob). Skipping the copy then left
                 * a stale one, and the decal boxes showed. The copy is a
                 * separate texture, so refresh it; force_rebind restores the
                 * DSV. DSCONV_BOUND=0 restores the skip. */
                static int conv_bound = -1;
                if (conv_bound < 0) { const char* e = getenv("DSCONV_BOUND"); conv_bound = e ? atoi(e) : 1; }
                /* Most scene programs leave unit 13 bound to the depth buffer
                 * they write but never sample it: converting for those cost a
                 * full-screen pass per draw. Only convert units the fragment
                 * program reads. DSCONV_USED=0 converts every bound unit. */
                static int conv_used = -1;
                if (conv_used < 0) { const char* e = getenv("DSCONV_USED"); conv_used = e ? atoi(e) : 1; }
                const u32 fpused = conv_used ? fpuse_get(dr->fp_addr) : 0xFFFFFFFFu;
                static int force_dec = -1;
                /* Shadow decal fp 0x022C20C1 samples scene depth; the gen-based freshness check misses some
                 * depth writes, so it read stale depth -> hard-edged flat sand patches. Always re-convert for
                 * this fp (cost not measurable). DECAL_FORCECONV=0 restores the gen check. */
                if (force_dec < 0) { const char* e = getenv("DECAL_FORCECONV"); force_dec = e ? atoi(e) : 1; }
                /* Water fp 0x07200641 (and its refraction pass 0x070B0701) samples the depth buffer it
                 * is bound to (0x00ED0000, unit 4) to fade the shoreline; with the gen check it read a
                 * stale copy -> raised pale slab in the shallows by the first race's water-hazard sign.
                 * WATER_FORCECONV=0 restores the gen check for these fps. */
                static int force_wat = -1;
                if (force_wat < 0) { const char* e = getenv("WATER_FORCECONV"); force_wat = e ? atoi(e) : 1; }
                /* Motion-blur velocity fp 0x0074CE81 reads scene depth once per
                 * player. In split-screen player 1's read a stale depth-1.0 copy:
                 * zero velocity, then the blur buffer differed per half.
                 * MBLUR_FORCECONV=0 restores the gen check for it. */
                static int force_mb = -1;
                if (force_mb < 0) { const char* e = getenv("MBLUR_FORCECONV"); force_mb = e ? atoi(e) : 1; }
                const int force_this = (force_dec == 1 && dr->fp_addr == 0x022C20C1u) ||
                    (force_mb == 1 && dr->fp_addr == 0x0074CE81u) ||
                    (force_wat == 1 && (dr->fp_addr == 0x07200641u || dr->fp_addr == 0x070B0701u));
                for (int _u = 0; _u < NTEX; _u++) {
                    const int ds = dr->tex_ds[_u];
                    if (ds < 0 || (_u < 32 && !(fpused & (1u << _u))) || (ds == cur_z && !conv_bound) ||
                        (!force_this && s_d3d.off_ds[ds].conv_gen == s_d3d.off_ds[ds].gen &&
                         s_d3d.off_ds[ds].conv_rt == dr->tex_rt[_u]))
                        continue;
                    { static int dbg = -2; static unsigned nlog = 0;
                      if (dbg == -2) { const char* e = getenv("DSCONV_DBG"); dbg = e ? atoi(e) : -1; }
                      if (dbg >= 0 && s_cnt_cp >= dbg * 1000 && nlog < 400) { nlog++;
                          fprintf(stderr, "[DSCONV] d=%u fp=%08X ds=%d curz=%d u=%d rt=%d zs=%llx rt_off=%08X blend=%d%c",
                                  d, dr->fp_addr, ds, cur_z, _u, dr->tex_rt[_u],
                                  (unsigned long long)dr->zs_key, dr->rt_off, dr->blend, 10); } }
                    ds_convert(ds, dr->tex_rt[_u]); s_cnt_cp += 1000;
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.vp_root_sig);
                    { ID3D12DescriptorHeap* hp2[] = { s_d3d.srv_heap, s_d3d.samp_heap };
                      s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, s_d3d.samp_heap ? 2 : 1, hp2); }
                    for (int _s = 0; _s < NTEX; _s++) samp_bound[_s] = -1;
                    force_rebind = 1;
                    REC_INVALIDATE();
                }
                if ((int)d == snap_op_get()) snap_take(dr);
                /* Debug: RSX_CAP_SNAP_FP=<fp hex> snaps the inputs of that FP's
                 * first draw each frame (after ds_convert), like SNAP_OP. */
                { static int sf = -1; static u32 sfp = 0; static u32 last_d = 0; static int took = 0;
                  if (sf < 0) { const char* e = getenv("RSX_CAP_SNAP_FP"); sf = e ? 1 : 0; if (e) sfp = (u32)strtoul(e, NULL, 16); }
                  if (sf) { if (d < last_d) took = 0; last_d = d;
                      if (!took && !dr->is_clear && dr->fp_addr == sfp) { took = 1; snap_take(dr);
                          static unsigned nl = 0; if (nl++ < 4000) fprintf(stderr, "[SNAPFP] d=%u fp=%08X\n", d, dr->fp_addr);
                          /* Plain (non-RT) texture state + raw guest bytes, once per offset.
                           * SNAPFP_TEX_DIR=<dir> enables the raw dump. */
                          { static unsigned nt = 0; extern uint8_t* vm_base;
                            static u32 dumped[64]; static int nd = 0;
                            const char* tdir = getenv("SNAPFP_TEX_DIR");
                            for (int _u = 0; _u < NTEX; _u++) {
                              if (!dr->tex[_u].set) continue;
                              if (nt++ < 400) fprintf(stderr,
                                  "[SNAPTEX] d=%u u=%d off=%08X raw=%08X %ux%u fmt=%02X mips=%u cube=%d vd=%u rt=%d ctrl0=%08X ctrl1=%08X addr=%08X filt=%08X\n",
                                  d, _u, dr->tex[_u].off, dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h,
                                  dr->tex[_u].fmt, dr->tex[_u].mips, dr->tex[_u].cube, dr->tex[_u].vdepth,
                                  dr->tex_rt[_u], dr->tex[_u].ctrl0, dr->tex[_u].ctrl1, dr->tex[_u].addr, dr->tex[_u].filter);
                              if (!tdir || !vm_base || dr->tex_rt[_u] >= 0 || !dr->tex[_u].off) continue;
                              int seen = 0; for (int k = 0; k < nd; k++) if (dumped[k] == dr->tex[_u].off) seen = 1;
                              if (seen || nd >= 64) continue;
                              dumped[nd++] = dr->tex[_u].off;
                              u32 sz = dr->tex[_u].w * dr->tex[_u].h * 16u; if (sz > (8u << 20)) sz = 8u << 20;
                              char pn[512]; CreateDirectoryA(tdir, NULL);
                              snprintf(pn, sizeof pn, "%s\\t%d_%08X_%ux%u_f%02X_c1%08X.bin", tdir, _u,
                                       dr->tex[_u].off, dr->tex[_u].w, dr->tex[_u].h, dr->tex[_u].fmt, dr->tex[_u].ctrl1);
                              FILE* f = fopen(pn, "wb"); if (f) { fwrite(vm_base + dr->tex[_u].off, 1, sz, f); fclose(f); }
                            } } } } }
                /* The reduced-viewport passes (this title's reflection, drawn
                 * into a region of the same target) finish here -- snapshot
                 * before the full-screen scene overwrites them. */
                if (!dr->is_clear) {
                    if (dr->vp_w && dr->vp_w < s_d3d.width) {
                        seen_small_vp = 1;
                        subvp_note(dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h);
                    }
                    else if (seen_small_vp && !captured &&
                             dr->vp_w == s_d3d.width && dr->rt_off == 0) {
                        captured = 1;
                        screen_copy_capture(fi);
                        subvp_capture(fi);
                        REC_INVALIDATE();
                        s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                            s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);
                    }
                }
                /* Render-to-texture: retarget when this op's surfaces differ.
                 * A pass with a depth surface binds its OffDS; one without
                 * shares a single depth buffer, cleared per switch. */
                int want  = (dr->rt_off && !dr->no_color) ? off_rt_find(dr->rt_off) : -1;
                /* Remember where geometry actually went: off_rt_find() matches
                 * on offset alone and slots share offsets at different sizes,
                 * so the composite cannot just look the source up by address. */
                if (want >= 0) { s_last_drawn_slot = want; s_last_drawn_off = dr->rt_off; }
                int wantm[3];
                for (int _m = 0; _m < 3; _m++)
                    wantm[_m] = (dr->rt_mrt[_m] && !dr->no_color) ? off_rt_find(dr->rt_mrt[_m]) : -1;
                if (want >= 0 && want < MAX_OFF_RTS) s_rt_wgen[want]++;
                for (int _m = 0; _m < 3; _m++) if (wantm[_m] >= 0 && wantm[_m] < MAX_OFF_RTS) s_rt_wgen[wantm[_m]]++;
                if (subcp_log_on() && want >= 0 && s_subcp[want].res)
                    fprintf(stderr, "[SUBCP] f=%u d=%d WRITE rt=%d off=%08X gen=%u fp=%08X clr=%d%c", s_d3d.frame_count, d, want,
                            dr->rt_off, s_rt_wgen[want], dr->fp_addr, dr->is_clear, 10);
                /* The draw's own depth surface, or the shared buffer for a pass
                 * without one (and for display targets, as before). */
                const int wantz = (dr->zeta_off && (want >= 0 || dr->no_color))
                                ? off_ds_find(dr->zeta_off) : -1;
                if (want != cur_rt || wantm[0] != cur_m[0] ||
                    wantm[1] != cur_m[1] || wantm[2] != cur_m[2] ||
                    wantz != cur_z || dr->no_color != cur_nc || force_rebind ||
                    (want >= 0 && dr_srgb_rtv(dr) != cur_srgb)) {
                    const int srgbv = want >= 0 && dr_srgb_rtv(dr);
                    double _rt0 = perf_on() ? perf_now() : 0.0;
                    REC_INVALIDATE();
                    D3D12_CPU_DESCRIPTOR_HANDLE rh[4];
                    UINT nrt = 1;
                    rh[0] = rtv_handle;
                    D3D12_VIEWPORT vp = {0, 0, (float)RSZ(s_d3d.width), (float)RSZ(s_d3d.height), 0.0f, 1.0f};
                    if (want >= 0) {
                        off_rt_transition(want, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        rh[0] = off_rt_rtv(srgbv ? want + MAX_OFF_RTS : want);
                        vp.Width  = (float)RSZ2(s_d3d.off_rt[want].w, RTS(want));
                        vp.Height = (float)RSZ2(s_d3d.off_rt[want].h, RTS(want));
                    }
                    for (int _m = 0; _m < 3 && wantm[_m] >= 0; _m++) {
                        off_rt_transition(wantm[_m], D3D12_RESOURCE_STATE_RENDER_TARGET);
                        rh[nrt++] = off_rt_rtv(srgbv ? wantm[_m] + MAX_OFF_RTS : wantm[_m]);
                    }
                    cur_srgb = srgbv;
                    cur_dsv = dsv_handle;
                    if (wantz >= 0) {
                        off_ds_transition(wantz, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                        cur_dsv = off_ds_dsv(wantz);
                        if (dr->no_color) {
                            vp.Width  = (float)RSZ(s_d3d.off_ds[wantz].w);
                            vp.Height = (float)RSZ(s_d3d.off_ds[wantz].h);
                        }
                    }
                    D3D12_RECT sc = {0, 0, (LONG)vp.Width, (LONG)vp.Height};
                    vp_last_w = vp.Width; vp_last_h = vp.Height;
                    s_cnt_rtb++;
                    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, dr->no_color ? 0 : nrt,
                                                               dr->no_color ? NULL : rh, FALSE, &cur_dsv);
                    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
                    if (wantz >= 0) {
                        /* A depth surface keeps its contents across passes; the
                         * guest clears it when it wants it cleared. */
                        if (!s_d3d.off_ds[wantz].cleared) {
                            s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, cur_dsv,
                                D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL);
                            s_d3d.off_ds[wantz].cleared = 1;
                            s_d3d.off_ds[wantz].gen++;
                        }
                    } else if (!force_rebind) {
                        s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, dsv_handle,
                            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL);
                    }
                    cur_z = wantz; cur_nc = dr->no_color; force_rebind = 0;
                    /* REFL_CLEAR (default on, =0 reverts): a surface whose zeta
                     * offset is its own colour offset has no depth buffer of its
                     * own (MotorStorm's 640x480 water reflection at 0x07B78D80).
                     * The guest never clears it and its sky dome is a hemisphere,
                     * so the rows past the reflected horizon keep whatever earlier
                     * frames left there (other cameras, vehicles), and the water's
                     * distorted lookup pulls that in as a pale hard-edged strip.
                     * Clear it once per frame on its first bind. */
                    { static int rc = -1; static float rcc[4] = {0, 0, 0, 0};
                      if (rc < 0) { const char* e = getenv("REFL_CLEAR"); rc = e ? atoi(e) : 1;
                                    const char* c = getenv("REFL_CLEAR_RGBA");
                                    if (c) sscanf(c, "%f,%f,%f,%f", &rcc[0], &rcc[1], &rcc[2], &rcc[3]); }
                      if (rc && want >= 0 && dr->zeta_off && dr->zeta_off == dr->rt_off &&
                          s_d3d.off_rt[want].self_clr_frame != (u64)s_d3d.frame_count + 1u) {
                          s_d3d.off_rt[want].self_clr_frame = (u64)s_d3d.frame_count + 1u;
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                              s_d3d.cmd_list, off_rt_rtv(want), rcc, 0, NULL);
                      } }
                    /* RT_CLEARDBG=2: magenta-clear the surface the DRAWS bind,
                     * at the moment they bind it. The guest's own clears may go
                     * to a different surface entirely (they do here: clears to
                     * 0xAB0000, draws to 0x1BE0000), so clearing on the clear
                     * path tests the wrong target. Anything not magenta
                     * afterwards was rasterised. */
                    { static int cd2 = -1;
                      if (cd2 < 0) { const char* e = getenv("RT_CLEARDBG"); cd2 = e ? atoi(e) : 0; }
                      static int cdo_i = 0; static u32 cdo = 0;
                      if (!cdo_i) { cdo_i = 1; const char* e = getenv("RT_CLEARDBG_OFF");
                                    cdo = e ? (u32)strtoul(e, NULL, 16) : 0; }
                      if (cd2 >= 2 && want >= 0 && (!cdo || s_d3d.off_rt[want].off == cdo)) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                              s_d3d.cmd_list, off_rt_rtv(want), mag, 0, NULL);
                      } }
                    /* RT_FRAMECLR=<hex off> (debug, default off): clear that colour
                     * surface once per frame on its first bind, to RT_FRAMECLR_RGBA
                     * (default magenta). Tests whether regions of the main target
                     * are never filled and keep last frame's contents (the dark
                     * rectangle on the Kanaloa Bay water). Reuses self_clr_frame. */
                    { static int fc_i = 0; static u32 fco = 0; static float fcc[4] = {1, 0, 1, 1};
                      if (!fc_i) { fc_i = 1; const char* e = getenv("RT_FRAMECLR");
                                   fco = e ? (u32)strtoul(e, NULL, 16) : 0;
                                   const char* c = getenv("RT_FRAMECLR_RGBA");
                                   if (c) sscanf(c, "%f,%f,%f,%f", &fcc[0], &fcc[1], &fcc[2], &fcc[3]); }
                      if (fco && want >= 0 && s_d3d.off_rt[want].off == fco &&
                          s_d3d.off_rt[want].self_clr_frame != (u64)s_d3d.frame_count + 1u) {
                          s_d3d.off_rt[want].self_clr_frame = (u64)s_d3d.frame_count + 1u;
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                              s_d3d.cmd_list, off_rt_rtv(want), fcc, 0, NULL);
                          { static int _n = 0;
                            if (PS3_LOG_FIRST(_n, 3)) fprintf(stderr, "[FRAMECLR] rt=%d off=0x%08X frame=%llu%c",
                                                  want, fco, (unsigned long long)s_d3d.frame_count, 10); }
                      } }
                    /* VP_TESTTRI=1: our own triangle, through the game's exact
                     * pipeline -- same vpso, same root signature, same vertex
                     * buffer, same RTV just bound. Written at vertex 1000 so it
                     * cannot collide with the guest's data. Pair with
                     * VP_BYPASS=1 so the shader is a trivial passthrough.
                     *
                     * If this renders, the GPU does read vp_vb and the fault is
                     * in the guest draws' own state. If it does not, nothing
                     * this backend draws reaches a render target at all. */
                    { static int tt = -1;
                      if (tt < 0) { const char* e = getenv("VP_TESTTRI"); tt = e ? atoi(e) : 0; }
                      if (tt && want >= 0 && s_d3d.vp_vb_mapped) {
                          float* vtx = (float*)((char*)s_d3d.vp_vb_mapped
                              + (u64)t_batch->vp_parity * MAX_VERTICES * 256u
                              + (u64)1000 * 256u);
                          static const float tri[3][4] = {
                              {-2.0f, -2.0f, 0.0f, 1.0f},
                              { 2.0f, -2.0f, 0.0f, 1.0f},
                              { 0.0f,  2.0f, 0.0f, 1.0f} };
                          for (int _v = 0; _v < 3; _v++) {
                              float* dstv = vtx + (size_t)_v * (256u / 4u);
                              dstv[0] = tri[_v][0]; dstv[1] = tri[_v][1];
                              dstv[2] = tri[_v][2]; dstv[3] = tri[_v][3];
                          }
                          s_d3d.cmd_list->lpVtbl->DrawInstanced(s_d3d.cmd_list, 3, 1, 1000, 0);
                          { static int _n = 0;
                            if (PS3_LOG_FIRST(_n, 3)) fprintf(stderr, "[TESTTRI] issued on rt=%d off=0x%08X%c",
                                                  want, s_d3d.off_rt[want].off, 10); }
                      } }
                    cur_rt = want;
                    for (int _m = 0; _m < 3; _m++) cur_m[_m] = wantm[_m];
                    /* Rendering colour into a depth surface's colour copy
                     * overwrites it: the next sampling draw must convert again. */
                    if (!dr->no_color)
                        for (int _z = 0; _z < MAX_OFF_DS; _z++) {
                            const int cr = s_d3d.off_ds[_z].conv_rt;
                            if (cr >= 0 && (cr == want || cr == wantm[0] || cr == wantm[1] || cr == wantm[2])) {
                                s_d3d.off_ds[_z].conv_gen = 0xFFFFFFFFu; s_d3d.off_ds[_z].conv_rt = -1;
                            }
                        }
                    if (perf_on()) s_perf_rtgt += perf_now() - _rt0;
                }
                if (dr->query_op) { zq_op(dr); REC_INVALIDATE(); continue; }
                if (dr->is_clear) {
                    D3D12_CPU_DESCRIPTOR_HANDLE rh =
                        (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                    /* RT_CLEARDBG=1: clear offscreen targets to magenta rather
                     * than the guest colour. "0.000% nonzero" cannot tell an
                     * untouched surface from one written black, and that
                     * ambiguity invalidates every read of an offscreen target.
                     * If the surface comes back magenta the clears land and the
                     * draws are writing black; if it stays black, nothing
                     * reaches it at all. */
                    /* Depth/stencil part: one depth buffer serves every
                     * target, and it is reset whenever the pass switches
                     * targets; a clear inside a pass has to land here. */
                    if (dr->clear_mask & 0x3u) {
                        D3D12_CLEAR_FLAGS zf = (D3D12_CLEAR_FLAGS)
                            (((dr->clear_mask & 0x1u) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                             ((dr->clear_mask & 0x2u) ? D3D12_CLEAR_FLAG_STENCIL : 0));
                        /* CLEAR_SCISSOR (default on, =0 reverts): clear only the
                         * guest scissor. MotorStorm packs three shadow cascades
                         * into one 1024x2048 depth map and clears each strip
                         * before drawing it; a whole-surface clear wiped the
                         * near cascades, so nothing near the camera cast a
                         * shadow. */
                        static int _cs = -1;
                        if (_cs < 0) { const char* e = getenv("CLEAR_SCISSOR"); _cs = (e && e[0] == '0') ? 0 : 1; }
                        D3D12_RECT _cr; UINT _nr = 0;
                        if (_cs && cur_z >= 0) {
                            const u32 zw = s_d3d.off_ds[cur_z].w, zh = s_d3d.off_ds[cur_z].h;
                            u32 x1 = dr->sc_x + dr->sc_w, y1 = dr->sc_y + dr->sc_h;
                            if (x1 > zw) x1 = zw;
                            if (y1 > zh) y1 = zh;
                            /* Only full-width bands of the 1024x2048 cascade
                             * atlas. The post-race cameras clear the scene
                             * depth under smaller scissors; honouring those
                             * left old depth that hid the sky, and the
                             * uncleared scene target showed old frames as flat
                             * "torn paper" shapes. Other partial clears are
                             * done whole and logged. */
                            const int _part = dr->sc_x > 0 || dr->sc_y > 0 || x1 < zw || y1 < zh;
                            /* 4096: Ultra shadows. Exact: a split-screen atlas (s_ds_big), its
                             * two square cascades each cleared under its own scissor. */
                            const int _atlas = (zw == 1024 && zh == 2048) || (zw == 2048 && zh == 4096) ||
                                               (zh == 2 * zw && ds_big_exact(dr->zeta_off));

                            if (_part && !_atlas) {
                                static int _lo = 0; if (PS3_LOG_FIRST(_lo, 24))
                                    fprintf(stderr, "[CLEARSC] full clear z=0x%08X %ux%u (scissor %u,%u..%u,%u)%c",
                                            dr->zeta_off, zw, zh, dr->sc_x, dr->sc_y, x1, y1, 10);
                            }
                            /* Any band or square of the atlas: 2-player races draw two 818x818
                             * cascades in its corner (shadowMapScale 0.8), each cleared under
                             * its own scissor; clearing the second one whole wiped the near one,
                             * so only far hills kept shadows. */
                            if (_part && _atlas && x1 > dr->sc_x && y1 > dr->sc_y) {
                                _cr.left = (LONG)RSZ(dr->sc_x); _cr.top = (LONG)RSZ(dr->sc_y);
                                _cr.right = (LONG)RSZ(x1); _cr.bottom = (LONG)RSZ(y1);
                                _nr = 1;
                                { static int _l = 0; if (PS3_LOG_FIRST(_l, 8))
                                    fprintf(stderr, "[CLEARSC] z=0x%08X %ux%u clear %u,%u..%u,%u%c", dr->zeta_off, zw, zh,
                                            dr->sc_x, dr->sc_y, x1, y1, 10); }
                            }
                        }
                        if (_nr != 0xFFFFFFFFu)
                            s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, cur_dsv,
                                zf, dr->clear_z, dr->clear_s, _nr, _nr ? &_cr : NULL);
                        if (cur_z >= 0) { s_d3d.off_ds[cur_z].cleared = 1; s_d3d.off_ds[cur_z].gen++; }
                    }
                    if (!(dr->clear_mask & 0xF0u) || dr->no_color)
                        continue;
                    { static int cd = -1;
                      if (cd < 0) { const char* e = getenv("RT_CLEARDBG"); cd = e ? atoi(e) : 0; }
                      if (cd && cur_rt >= 0) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, mag, 0, NULL);
                      } else
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, dr->cc, 0, NULL); }
                    for (int _m = 0; _m < 3; _m++)
                        if (cur_m[_m] >= 0) {
                            D3D12_CPU_DESCRIPTOR_HANDLE rhm = off_rt_rtv(cur_m[_m]);
                            s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rhm, dr->cc, 0, NULL);
                        }
                    continue;
                }
                /* Per-draw pipeline: prefer the guest's own compiled FP; fall
                 * back to the hardcoded atlas/colour PS pair. */
                double _ps0 = perf_on() ? perf_now() : 0.0;
                rsx_fp_shadow_desc _sd[16];
                const u32 _sk = dr->fp_addr ? dr_shadow(dr, _sd) : 0;
        u8 _gm[16];
        dr_gamma(dr, _gm);
        s_srgb_next = dr_srgb(dr) && !dr_srgb_rtv(dr);
        s_at_next = dr_alpha_test_key(dr);
                ID3D12PipelineState* dpso =
                    dr->fp_addr ? vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key,
                                                dr_num_rts(dr), dr_rt_format(dr),
                                                dr->fp_ctrl, dr->cmask, dr->cull,
                                                dr_cube_mask(dr) | (dr_vol_mask(dr) << 16), dr->zs_key, _sk, _sd, _gm) : NULL;
                if (perf_on()) s_perf_rpso += perf_now() - _ps0;
                /* PSO_ASYNC: its pipeline is still building -- skip, don't draw with vpso. */
                if (dr->fp_addr && !dpso && s_fp_pending) { s_paj_skips++; continue; }
                /* A packed vertex only matches a PSO whose input layout packs
                 * the same slots; the fallback vpso reads 256 B vertices. */
                if (dr->vstride && dr->vstride != 256) {
                    const int vi = dr->vs_idx;
                    const u32 want = (dpso && !vtx_pack_off() && vi >= 0 && vi < s_d3d.vp_vs_n &&
                                      s_d3d.vp_vs[vi].vs) ? s_d3d.vp_vs[vi].in_mask : 0xFFFFu;
                    if (want != dr->vmask) {
                        static int n = 0;
                        if (PS3_LOG_FIRST(n, 8))
                            fprintf(stderr, "[VPSTRIDE] skip draw: vmask %04X layout %04X pso %d%c",
                                    dr->vmask, want, dpso != NULL, 10);
                        continue;
                    }
                }
                { ID3D12PipelineState* np = dpso ? dpso : vpso;
                  if (!dedup || np != last_pso) {
                      s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, np); s_cnt_pso++;
                      last_pso = np;
                  } else s_perf_nskip++;
                  const int sref = (int)(dr->stencil_ref & 0xFFu);
                  if (!dedup || sref != last_sref) {
                      s_d3d.cmd_list->lpVtbl->OMSetStencilRef(s_d3d.cmd_list, (UINT)sref);
                      last_sref = sref;
                  } else s_perf_nskip++;
                  if (((dr->zs_key >> 48) & 1u) && s_d3d.db_ok > 0) {
                      ID3D12GraphicsCommandList1* cl1 = NULL;
                      if (SUCCEEDED(s_d3d.cmd_list->lpVtbl->QueryInterface(s_d3d.cmd_list,
                              &IID_ID3D12GraphicsCommandList1, (void**)&cl1)) && cl1) {
                          cl1->lpVtbl->OMSetDepthBounds(cl1, dr->db_min, dr->db_max);
                          cl1->lpVtbl->Release(cl1);
                      }
                      { static int _n = 0; if (getenv("DB_DBG") && PS3_LOG_FIRST(_n, 16))
                          fprintf(stderr, "[DB] fp=%08X bounds %.6f..%.6f sref=%d%c",
                                  dr->fp_addr, dr->db_min, dr->db_max, sref, 10); }
                  } }
                /* A draw changes the depth surface only if it writes depth, or
                 * stencil with a non-zero write mask and an op other than KEEP.
                 * Counting every stencil-tested draw forced a full depth->colour
                 * conversion before most sampling draws (~300 a frame).
                 * DSGEN_EXACT=0 restores the old test. */
                { static int exact = -1;
                  if (exact < 0) { const char* e = getenv("DSGEN_EXACT"); exact = e ? atoi(e) : 1; }
                  const u64 k = dr->zs_key;
                  const int writes = exact
                      ? ((k & 2u) || ((k & (1u << 5)) && ((k >> 40) & 0xFFu) &&
                                      ((k & (0x1FFull << 9)) || (k & (0x1FFull << 21)))))
                      : ((k & (2u | (1u << 5))) != 0);
                  if (cur_z >= 0 && writes) s_d3d.off_ds[cur_z].gen++;
                  { static int dbg2 = -2; static unsigned nlog2 = 0;
                    if (dbg2 == -2) { const char* e = getenv("DSCONV_DBG"); dbg2 = e ? atoi(e) : -1; }
                    if (dbg2 >= 0 && s_cnt_cp >= dbg2 * 1000 && nlog2 < 800 && cur_z >= 0) { nlog2++;
                        fprintf(stderr, "[DSDRAW] d=%u fp=%08X curz=%d w=%d zs=%llx tex=%d,%d,%d,%d ds=%d,%d,%d,%d%c",
                                d, dr->fp_addr, cur_z, writes, (unsigned long long)k,
                                dr->tex_rt[0], dr->tex_rt[1], dr->tex_rt[2], dr->tex_rt[3],
                                dr->tex_ds[0], dr->tex_ds[1], dr->tex_ds[2], dr->tex_ds[3], 10); } } }
                /* Per-draw viewport: the guest rect when sane, else the
                 * full target. Scissor tracks the same rect. */
                {
                    float tw = (cur_rt >= 0) ? (float)s_d3d.off_rt[cur_rt].w : (float)s_d3d.width;
                    float th = (cur_rt >= 0) ? (float)s_d3d.off_rt[cur_rt].h : (float)s_d3d.height;
                    if (cur_nc && cur_z >= 0) {
                        tw = (float)s_d3d.off_ds[cur_z].w;
                        th = (float)s_d3d.off_ds[cur_z].h;
                    }
                    D3D12_VIEWPORT dvp = {0, 0, tw, th, 0.0f, 1.0f};
                    if (dr->vp_w >= 2 && dr->vp_h >= 2 &&
                        (float)(dr->vp_x + dr->vp_w) <= tw + 0.5f &&
                        (float)(dr->vp_y + dr->vp_h) <= th + 0.5f) {
                        dvp.TopLeftX = (float)dr->vp_x;
                        dvp.TopLeftY = (float)dr->vp_y;
                        dvp.Width    = (float)dr->vp_w;
                        dvp.Height   = (float)dr->vp_h;
                    }
                    const float ks = RSF((cur_rt >= 0 && !(cur_nc && cur_z >= 0)) ? RTS(cur_rt) : RS2);
                    dvp.TopLeftX *= ks; dvp.TopLeftY *= ks; dvp.Width *= ks; dvp.Height *= ks;   /* guest px -> host px */
                    D3D12_RECT dsc = {(LONG)dvp.TopLeftX, (LONG)dvp.TopLeftY,
                                      (LONG)ceilf(dvp.TopLeftX + dvp.Width),    /* ceil: 1.5x edges land mid-pixel */
                                      (LONG)ceilf(dvp.TopLeftY + dvp.Height)};
                    { static int _gs = -1;   /* GUEST_SCISSOR=0 reverts to viewport-only */
                      if (_gs < 0) { const char *e = getenv("GUEST_SCISSOR"); _gs = (e && e[0] == '0') ? 0 : 1; }
                      if (_gs) {
                          LONG sx0 = (LONG)((float)dr->sc_x * ks), sy0 = (LONG)((float)dr->sc_y * ks);
                          LONG sx1 = (LONG)ceilf((float)(dr->sc_x + dr->sc_w) * ks), sy1 = (LONG)ceilf((float)(dr->sc_y + dr->sc_h) * ks);
                          if (sx0 > dsc.left) dsc.left = sx0;
                          if (sy0 > dsc.top) dsc.top = sy0;
                          if (sx1 < dsc.right) dsc.right = sx1;
                          if (sy1 < dsc.bottom) dsc.bottom = sy1;
                          if (dsc.right < dsc.left) dsc.right = dsc.left;
                          if (dsc.bottom < dsc.top) dsc.bottom = dsc.top; } }
                    dvp_x = dvp.TopLeftX; dvp_y = dvp.TopLeftY;
                    dvp_w = dvp.Width;    dvp_h = dvp.Height;
                    if (!dedup || !last_dvp_ok || memcmp(&dvp, &last_dvp, sizeof dvp) || memcmp(&dsc, &last_dsc, sizeof dsc)) {
                        s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &dvp);
                        s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &dsc);
                        last_dvp = dvp; last_dsc = dsc; last_dvp_ok = 1;
                    } else s_perf_nskip++;
                }
                /* Per-draw textures: bind this draw's t0-t3 SRV window.
                 * Any sampled offscreen RT transitions to PSR first (never
                 * one of the currently-bound colour targets). */
                for (int _u = 0; _u < NTEX; _u++) {
                    int rt = dr->tex_rt[_u];
                    if (rt >= 0 && rt != cur_rt &&
                        rt != cur_m[0] && rt != cur_m[1] && rt != cur_m[2])
                        off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    const int sz = dr->tex_shz[_u];
                    if (sz >= 0 && sz != cur_z)   /* rebinding it as a DSV returns it to DEPTH_WRITE */
                        off_ds_transition(sz, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
                /* RSX_CAP_STEPS: snapshot the target before this draw. */
                if (step_off_get() && !dr->is_clear && cur_rt >= 0 && d >= step_from_get() &&
                    s_d3d.off_rt[cur_rt].off == step_off_get() && s_nstep < STEP_MAX &&
                    (s_nstep == 0 || s_step[s_nstep - 1].fp != dr->fp_addr ||
                     (getenv("RSX_CAP_STEPS_ALL") != NULL))) {
                    OffRT* r = &s_d3d.off_rt[cur_rt];
                    const int k = s_nstep;
                    if (s_step[k].res && (s_step[k].w != r->w || s_step[k].h != r->h || s_step[k].dxgi != r->dxgi)) {
                        defer_release_obj(s_step[k].res); s_step[k].res = NULL; }
                    if (!s_step[k].res) {
                        D3D12_RESOURCE_DESC rd; r->res->lpVtbl->GetDesc(r->res, &rd);
                        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
                        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                                D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                &IID_ID3D12Resource, (void**)&s_step[k].res))) s_step[k].res = NULL;
                        s_step[k].w = r->w; s_step[k].h = r->h; s_step[k].dxgi = r->dxgi;
                    }
                    if (s_step[k].res) {
                        const D3D12_RESOURCE_STATES back = r->st;
                        off_rt_transition(cur_rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list, s_step[k].res, r->res);
                        off_rt_transition(cur_rt, back);
                        s_step[k].op = (int)d; s_step[k].fp = dr->fp_addr;
                        s_nstep++; s_step_valid = s_nstep;
                    }
                }
                /* Self-sampled target: snapshot it into s_selfcp now, so the draw
                 * reads the scene as it stands before it. */
                /* SELFCP_RUN (default 022CD841, 0 = off): fragment programs whose back-to-back
                 * draws into one target share one copy. MotorStorm's tyre-track decal reads
                 * only the alpha of the scene pixel under it from the copy and writes that
                 * alpha back unchanged, so the earlier decals of a run never change what a
                 * later one reads: the copy taken before the first is exactly the copy each
                 * would take. Copying the whole scene per decal cost ~1 ms at 3x (12%). */
                static u32 s_scr_fp[8]; static int s_scr_n = -1;
                static u32 s_scr_last_d = 0xFFFFFFFFu, s_scr_last_fp, s_scr_last_rt; static ID3D12Resource* s_scr_last_res;
                if (s_scr_n < 0) { s_scr_n = 0; const char* e = getenv("SELFCP_RUN"); if (!e) e = "22CD841";
                    while (e && *e && s_scr_n < 8) { char* q; const u32 v = (u32)strtoul(e, &q, 16); if (q == e) break;
                        if (v) s_scr_fp[s_scr_n++] = v; e = (*q == ',') ? q + 1 : q; } }
                int scr_skip_rt = -1;
                if (dr->self_cp) {
                    int in_list = 0; for (int _k = 0; _k < s_scr_n; _k++) if (s_scr_fp[_k] == dr->fp_addr) in_list = 1;
                    const int own = off_rt_find(dr->rt_off);
                    if (in_list && own >= 0 && s_scr_last_d != 0xFFFFFFFFu && (u32)d == s_scr_last_d + 1 &&
                        s_scr_last_fp == dr->fp_addr && s_scr_last_rt == dr->rt_off && s_selfcp[own].res == s_scr_last_res &&
                        s_selfcp[own].st == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
                        scr_skip_rt = own;
                    if (in_list && own >= 0) { s_scr_last_d = (u32)d; s_scr_last_fp = dr->fp_addr; s_scr_last_rt = dr->rt_off; s_scr_last_res = s_selfcp[own].res; }
                    else s_scr_last_d = 0xFFFFFFFFu;
                } else s_scr_last_d = 0xFFFFFFFFu;
                if (dr->self_cp) {
                    u64 done = 0;
                    if (scr_skip_rt >= 0) done |= 1ull << scr_skip_rt;
                    for (int _u = 0; _u < NTEX && _u < 32; _u++) {
                        if (!(dr->self_cp & (1u << _u))) continue;
                        const int rt = dr->tex_rt[_u];
                        if (rt < 0 || rt >= MAX_OFF_RTS || (done & (1ull << rt)) || !s_selfcp[rt].res) continue;
                        done |= 1ull << rt;
                        const D3D12_RESOURCE_STATES back = s_d3d.off_rt[rt].st;
                        if (s_selfcp[rt].st != D3D12_RESOURCE_STATE_COPY_DEST) {
                            D3D12_RESOURCE_BARRIER b = {0};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b.Transition.pResource   = s_selfcp[rt].res;
                            b.Transition.StateBefore = s_selfcp[rt].st;
                            b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
                        }
                        off_rt_transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        s_cnt_cp++; s_cnt_cpk[1]++;
                        s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list, s_selfcp[rt].res,
                                                             s_d3d.off_rt[rt].res);
                        off_rt_transition(rt, back);
                        { D3D12_RESOURCE_BARRIER b = {0};
                          b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                          b.Transition.pResource   = s_selfcp[rt].res;
                          b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                          b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                          b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                          s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b); }
                        s_selfcp[rt].st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    }
                }
                /* Region of an RT (s_subcp): copy it to the left edge now. */
                for (int _u = 0; dr->sub_cp && _u < NTEX && _u < 32; _u++) {
                    if (!(dr->sub_cp & (1u << _u))) continue;
                    const int rt = dr->sub_rt[_u];
                    if (rt < 0 || !s_subcp[rt].res || !s_d3d.off_rt[rt].res) continue;
                    /* Only the region the draw reads: its declared size (AA samples -> pixels)
                     * plus a pixel for filtering, from the copy's top-left (RT_UV_SCALE maps the
                     * texture onto that much of it). Copying to the RT's far edge moved up to the
                     * whole 2x target ~900 times a 4-player frame. SUBCP_TRIM=0 copies it all. */
                    static int trim = -1;
                    if (trim < 0) { const char* e = getenv("SUBCP_TRIM"); trim = !(e && e[0] == '0'); }
                    const u32 _aa = s_d3d.off_rt[rt].aa_x == 2 ? 2u : 1u;
                    const u32 need_w = trim ? (dr->tex[_u].w + _aa - 1) / _aa + 1 : 0xFFFFu;
                    const u32 need_h = trim ? dr->tex[_u].h + 1 : 0xFFFFu;
                    { static int en = -1;
                      if (en < 0) { const char* e = getenv("SUBCP_CACHE"); en = !(e && e[0] == '0'); }
                      static unsigned long long nocache = ~0ull;   /* SUBCP_NOCACHE=<hex slot mask> (debug) */
                      if (nocache == ~0ull) { const char* e = getenv("SUBCP_NOCACHE"); nocache = e ? strtoull(e, NULL, 16) : 0; }
                      const int hit = en && !((nocache >> rt) & 1ull) && s_subcp[rt].kv && s_subcp[rt].kx == dr->sub_x[_u] && s_subcp[rt].ky == dr->sub_y[_u] &&
                          s_subcp[rt].kgen == s_rt_wgen[rt] && s_subcp[rt].kframe == s_d3d.frame_count &&
                          s_subcp[rt].kw >= need_w && s_subcp[rt].kh >= need_h &&
                          s_subcp[rt].st == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      if (subcp_log_on())
                          fprintf(stderr, "[SUBCP] f=%u d=%d %s rt=%d u=%d x=%u y=%u need=%ux%u gen=%u fp=%08X dst=%08X%c", s_d3d.frame_count, d,
                                  hit ? "HIT " : "COPY", rt, _u, dr->sub_x[_u], dr->sub_y[_u], need_w, need_h, s_rt_wgen[rt],
                                  dr->fp_addr, dr->rt_off, 10);
                      if (hit) continue;
                      s_subcp[rt].kv = 1; s_subcp[rt].kx = dr->sub_x[_u]; s_subcp[rt].ky = dr->sub_y[_u];
                      s_subcp[rt].kgen = s_rt_wgen[rt]; s_subcp[rt].kframe = s_d3d.frame_count;
                      s_subcp[rt].kw = need_w; s_subcp[rt].kh = need_h;
                      /* This draw also renders into the RT it reads a region of
                       * (split screen's post passes do): the copy holds the RT
                       * from before the draw, so it must not serve later draws.
                       * (Reusing it blacked out player 2's world and player 1's
                       * shadows.) */
                      if (rt == want || rt == wantm[0] || rt == wantm[1] || rt == wantm[2]) s_subcp[rt].kv = 0; }
                    const D3D12_RESOURCE_STATES back = s_d3d.off_rt[rt].st;
                    D3D12_RESOURCE_BARRIER b = {0};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource   = s_subcp[rt].res;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    if (s_subcp[rt].st != D3D12_RESOURCE_STATE_COPY_DEST) {
                        b.Transition.StateBefore = s_subcp[rt].st;
                        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
                    }
                    off_rt_transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    D3D12_RESOURCE_DESC rd; s_d3d.off_rt[rt].res->lpVtbl->GetDesc(s_d3d.off_rt[rt].res, &rd);
                    const u32 ks = RTS(rt);   /* halves */
                    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
                    dl.pResource = s_subcp[rt].res; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    sl.pResource = s_d3d.off_rt[rt].res; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_BOX box = { (UINT)RSZ2(dr->sub_x[_u], ks), (UINT)RSZ2(dr->sub_y[_u], ks), 0, (UINT)rd.Width, rd.Height, 1 };
                    if (box.left + RSZ2(need_w, ks) < box.right) box.right = box.left + RSZ2(need_w, ks);
                    if (box.top + RSZ2(need_h, ks) < box.bottom) box.bottom = box.top + RSZ2(need_h, ks);
                    if (box.left < box.right && box.top < box.bottom) {
                        s_cnt_cp++; s_cnt_cpk[2]++;
                        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, &box);
                    }
                    off_rt_transition(rt, back);
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
                    s_subcp[rt].st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                }
                D3D12_GPU_DESCRIPTOR_HANDLE gh = gh_base;
                gh.ptr += (u64)(DRAW_SRV_BASE + dr->srv_win * NTEX) * s_d3d.srv_inc;
                if (!dedup || gh.ptr != last_srv_gh) {
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
                    last_srv_gh = gh.ptr;
                } else s_perf_nskip++;
                if (s_d3d.samp_heap) {
                    D3D12_GPU_DESCRIPTOR_HANDLE sb;
                    s_d3d.samp_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.samp_heap, &sb);
                    DrawTexState* const ts_ = (DrawTexState*)dr->tex;
                    if (ts_->samp_ep != s_fpm_epoch) {
                        for (int _u = 0; _u < NTEX; _u++) ts_->samp[_u] = (s16)vp_sampler(dr, _u);
                        ts_->samp_ep = s_fpm_epoch;
                    }
                    for (int _u = 0; _u < NTEX; _u++) {
                        const int si = ts_->samp[_u];
                        if (si == samp_bound[_u]) continue;
                        samp_bound[_u] = si;
                        D3D12_GPU_DESCRIPTOR_HANDLE sh = sb;
                        sh.ptr += (u64)si * s_d3d.samp_inc;
                        s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 3 + _u, sh);   /* s0-s15: root params 3..18 */
                    }
                }
                /* RT sampled with normalized UVs: the guest texture's [0,1] spans
                 * its declared size, but our RT is allocated at the surface clip
                 * size and only the viewport part holds the image. MotorStorm's
                 * race scene is 1235x694 (dynamic res) in a 1280x720 RT, read as
                 * 2470x694 (2x horizontal AA layout): without this, u=1 lands at
                 * host x=1280 and the right/bottom edges smear stale texels.
                 * Scale = (declared / AA factor) / RT size. RT_UV_SCALE=0 off. */
                { static int en = -1;
                  if (en < 0) { const char* e = getenv("RT_UV_SCALE"); en = e ? atoi(e) : 1; }
                  if (en && s_d3d.vp_fpcb_mapped) {
                    float* ts = (float*)((char*)s_d3d.vp_fpcb_mapped
                        + ((u64)t_batch->vp_parity * MAX_DRAWS + dr->cb_slot) * VP_FPCB_STRIDE);
                    static int hi = -1;
                    if (hi < 0) { const char* e = getenv("RT_UV_SCALE_HI"); hi = e ? atoi(e) : 1; }
                    for (int _u = 0; _u < (hi ? 8 : 4); _u++) {
                        const int rt = (dr->sub_cp >> _u & 1u) ? dr->sub_rt[_u] : dr->tex_rt[_u];
                        if (rt < 0 || !dr->tex[_u].set || !dr->tex[_u].w || !dr->tex[_u].h) continue;
                        if (_u >= 4 && (dr_cube_mask(dr) >> _u & 1u)) continue;
                        const OffRT* r = &s_d3d.off_rt[rt];
                        if (!r->w || !r->h) continue;
                        u32 gw = dr->tex[_u].w, gh = dr->tex[_u].h;
                        /* An antialiased target is read at its sample grid: a
                         * split-screen half of a 2x one is declared 1280 wide
                         * and holds 640 pixels. The size test below covers the
                         * full-screen case (2470 in 1280) without it. */
                        if (r->aa_x == 2) gw = (gw + 1) / 2;
                        else if (gw > r->w && gw <= 2 * r->w) gw = (gw + 1) / 2;
                        if (gh > r->h && gh <= 2 * r->h) gh = (gh + 1) / 2;
                        if (gw >= r->w && gh >= r->h) continue;
                        float cx = gw < r->w ? (float)gw / (float)r->w : 1.0f;
                        float cy = gh < r->h ? (float)gh / (float)r->h : 1.0f;
                        float bx = 1.0f, by = 1.0f;
                        if (dr->tex[_u].fmt & 0x40) {
                            bx = 1.0f / (float)dr->tex[_u].w; by = 1.0f / (float)dr->tex[_u].h;
                        }
                        if (_u < 4) { ts[_u*4+0] = bx * cx; ts[_u*4+1] = by * cy; }
                        else { ts[(_u-4)*4+2] = cx; ts[(_u-4)*4+3] = cy; }
                        { static int _n = 0; if (PS3_LOG_FIRST(_n, _u >= 4 ? 12 : 6))
                            fprintf(stderr, "[RTUV] fp=0x%X unit %d tex %ux%u rt %ux%u scale %.4f,%.4f%c",
                                    dr->fp_addr, _u, dr->tex[_u].w, dr->tex[_u].h, r->w, r->h, cx, cy, 10); }
                    }
                  } }
                /* Per-draw constants: this draw's vp_cb + FP texscale slots. */
                s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                    s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb)
                    + ((u64)t_batch->vp_parity * MAX_DRAWS + dr->cb_slot) * VP_CB_STRIDE);
                if (s_d3d.vp_fpcb)
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 2,
                        s_d3d.vp_fpcb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_fpcb)
                        + ((u64)t_batch->vp_parity * MAX_DRAWS + dr->cb_slot) * VP_FPCB_STRIDE);
                /* DRAWARGS=<N>: the arguments actually handed to the GPU, plus
                 * the target they are aimed at. A zero vertex count, or a start
                 * vertex past the buffer, rasterises nothing while every other
                 * check upstream still says the draw is fine. */
                { static int dcap = -1, dn = 0;
                  if (dcap < 0) { const char* e = getenv("DRAWARGS"); dcap = e ? atoi(e) : 0; }
                  if (dcap && dn < dcap) { dn++;
                      D3D12_CPU_DESCRIPTOR_HANDLE _rh =
                          (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      fprintf(stderr, "[DRAWARGS] verts=%u start=%u rt=%d rec=0x%08X bound=0x%08X"
                              " tex0=0x%08X texrt=%d dvp=%.0f,%.0f %.0fx%.0f%c",
                              dr->vertex_count, dr->vb_byte_offset / 256, cur_rt,
                              dr->rt_off,
                              (cur_rt >= 0) ? s_d3d.off_rt[cur_rt].off : 0u,
                              dr->tex[0].raw, dr->tex_rt[0],
                              (double)dvp_x, (double)dvp_y,
                              (double)dvp_w, (double)dvp_h, 10); } }
                /* RT_REBIND=1: re-issue OMSetRenderTargets immediately before
                 * every draw instead of only when the target changes. A clear
                 * proves the RTV descriptor is good but not that the binding is
                 * still live at draw time -- ClearRenderTargetView writes
                 * through the descriptor and never consults the OM. If anything
                 * between the retarget and here drops the binding, this restores
                 * it. */
                { static int rb = -1;
                  if (rb < 0) { const char* e = getenv("RT_REBIND"); rb = e ? atoi(e) : 0; }
                  if (rb) {
                      D3D12_CPU_DESCRIPTOR_HANDLE brh[4];
                      UINT bn = 1;
                      brh[0] = (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      for (int _m = 0; _m < 3; _m++)
                          if (cur_m[_m] >= 0) brh[bn++] = off_rt_rtv(cur_m[_m]);
                      s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                          s_d3d.cmd_list, bn, brh, FALSE, &cur_dsv);
                  } }
                if (dr->indexed) {
                    if (!ib_bound) {
                        D3D12_INDEX_BUFFER_VIEW ibv;
                        ibv.BufferLocation = s_d3d.vp_ib->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_ib)
                                           + (u64)t_batch->vp_parity * VP_MAX_INDICES * 4;
                        ibv.SizeInBytes = VP_MAX_INDICES * 4;
                        ibv.Format = DXGI_FORMAT_R32_UINT;
                        s_d3d.cmd_list->lpVtbl->IASetIndexBuffer(s_d3d.cmd_list, &ibv);
                        ib_bound = 1;
                    }
                }
                { const u64 loc = (dr->gpu_vb ? gf_vb0 : vb_gpu0) + dr->vb_byte_offset;
                  const u32 vst = dr->vstride ? dr->vstride : 256;
                  if (loc != vb_last || vst != vs_last) {
                      vbv.BufferLocation = loc;
                      vbv.SizeInBytes    = (UINT)((dr->gpu_vb ? (u64)GF_VB_BYTES : VP_VB_BYTES) - dr->vb_byte_offset);
                      vbv.StrideInBytes  = vst;
                      s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
                      vb_last = loc; vs_last = vst;
                  } }
                dred_mark_draw(s_d3d.cmd_list, dr->fp_addr, dr->vs_idx, dr->indexed ? dr->index_count : dr->vertex_count, (u32)d, dr->indexed ? dr->ib_first : 0);
                if (dr->indexed)
                    s_d3d.cmd_list->lpVtbl->DrawIndexedInstanced(s_d3d.cmd_list,
                        dr->index_count, 1, dr->ib_first, 0, 0);
                else
                s_d3d.cmd_list->lpVtbl->DrawInstanced(s_d3d.cmd_list,
                    dr->vertex_count, 1, 0, 0);
                s_gt_rt = dr->rt_off;
                gtime_draw(s_d3d.cmd_list, (u32)d, dr->fp_addr, dr->vs_idx,
                           dr->indexed ? dr->index_count : dr->vertex_count, dr->indexed ? dr->ib_first : 0, dr->indexed);
                /* VP_SUBMIT=<N>: prove the VP pass actually reaches the GPU.
                 * "records exist" and "draws were submitted" are different
                 * claims, and every blank-output investigation conflates them. */
                { static int cap = -1, n = 0;
                  if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
                  if (cap && n < cap) { n++;
                    fprintf(stderr, "[VPSUBMIT] draw[%u] verts=%u pso=%s vp=%ux%u tex0=0x%X(set=%d) tex1=0x%X slot=%d fp=0x%X%c",
                            d, dr->vertex_count, dpso ? "guest-fp" : "fallback",
                            dr->vp_w, dr->vp_h, dr->tex[0].raw, dr->tex[0].set,
                            dr->tex[1].raw, dr->tex_slot, dr->fp_addr, 10);
                    fprintf(stderr, "            vs_idx=%d cb_slot=%u vbofs=%u cull=%u blend=%d%c",
                            dr->vs_idx, dr->cb_slot, dr->vb_byte_offset / 256,
                            dr->cull, dr->blend, 10); } }
            }
            if (perf_on()) s_perf_gpu += perf_now() - _rec0;   /* reuse: record time */
#undef REC_INVALIDATE
            /* Leave the backbuffer bound for the dump/present epilogue. */
            if (cur_rt >= 0) {
                s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);
                D3D12_VIEWPORT vp = {0, 0, (float)RSZ(s_d3d.width), (float)RSZ(s_d3d.height), 0.0f, 1.0f};
                D3D12_RECT sc = {0, 0, (LONG)RSZ(s_d3d.width), (LONG)RSZ(s_d3d.height)};
                s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
            }
        }
    }

    if (perf_on()) {
        const double _rfd = perf_now() - _rf0;
        s_perf_rf += _rfd;
        if (_rfd >= 0.040)
            fprintf(stderr, "[rfhitch] frame %llu rf %.1fms wait %.1f early %.1f (zr %.1f font %.1f rtt %.1f) pre %.1f [srv %.1f (srvw %.1f self %.1f sub %.1f tex %.1f n%d cs %.1f n%d %lluKB) pso %.1f miss %d (hlsl %.1f bc %.1f pipe %.1f)] rec %.1f%c",
                    (unsigned long long)s_d3d.frame_count, _rfd * 1e3,
                    (s_perf_wait - _hw0) * 1e3, (s_perf_early - _he0) * 1e3, (_ea1 - _ea0) * 1e3, (_ea2 - _ea1) * 1e3, (_pre0 - _ea2) * 1e3, (s_perf_pre - _hp0) * 1e3,
                    (s_perf_srv - _hs0) * 1e3, (s_perf_srvw - _hsw0) * 1e3, (s_perf_self - _hsf0) * 1e3,
                    (s_perf_sub - _hsb0) * 1e3, (s_perf_tex - _ht0) * 1e3, s_perf_ntex - _hn0,
                    (s_tx_cst - _hc0) * 1e3, s_tx_ncs - _hcs0, (unsigned long long)((s_tx_csb - _hcb0) >> 10),
                    (s_perf_pso - _hk0) * 1e3, s_perf_pso_miss - _hm0,
                    (s_pm_hlsl - _pmh0) * 1e3, (s_pm_bc - _pmb0) * 1e3, (s_pm_pipe - _pmp0) * 1e3, (s_perf_gpu - _hg0) * 1e3, 10);
        if (_rfd >= 0.040 && s_rth_n) {
            fprintf(stderr, "[rthitch] frame %llu loop1 %.1f loop2 %.1f new %d%c", (unsigned long long)s_d3d.frame_count,
                    (_ea3 - _ea2) * 1e3, (_pre0 - _ea3) * 1e3, s_rth_n, 10);
            for (int i = 0; i < s_rth_n; i++) {
                const RtHitch* t = &s_rth[i];
                fprintf(stderr, "[rthitch]   %s 0x%08X %ux%u x%u fmt %02X create %.2f upbuf %.2f seed %.2f how %u%c",
                        t->ds ? "ds" : "rt", t->off, t->w, t->h, t->sc, t->fmt, t->cr, t->up, t->sd, t->how, 10);
            }
        }
        if (_rfd >= 0.040)
            fprintf(stderr, "[tuhitch] frame %llu up n%d %lluKB repl %.1f create %.1f decode %.1f tail %.1f | pool n%d %lluKB own n%d %.1fms | pool peak %lluKB%c",
                    (unsigned long long)s_d3d.frame_count, s_tu_n - _tun0, (unsigned long long)((s_tu_b - _tub0) >> 10),
                    (s_tu_repl - _tur0) * 1e3, (s_tu_cr - _tuc0) * 1e3, (s_tu_dec - _tud0) * 1e3, (s_tu_tail - _tut0) * 1e3,
                    s_tu_bp_n - _tupn0, (unsigned long long)((s_tu_bp_b - _tupb0) >> 10),
                    s_tu_fb_n - _tufn0, (s_tu_fb_t - _tuft0) * 1e3, (unsigned long long)(s_bp_hi >> 10), 10);
    }
    /* MEMPEEK=<hex addr>:<n>: n big-endian floats at a guest address each frame,
     * with a min/max so a buffer of constants is distinguishable from real data. */
    { const char* mp = env_str("MEMPEEK", &s_env_mempeek);
      if (mp) { extern uint8_t* vm_base; static int _n = 0;
        u32 addr = 0; int cnt = 8; sscanf(mp, "%x:%d", &addr, &cnt);
        if (vm_base && addr && PS3_LOG_FIRST(_n, 6)) {
            float lo = 1e30f, hi = -1e30f; u32 nz = 0;
            for (int i = 0; i < cnt; i++) {
                const u8* q = vm_base + addr + i * 4;
                u32 bits = ((u32)q[0]<<24)|((u32)q[1]<<16)|((u32)q[2]<<8)|q[3];
                float f; memcpy(&f, &bits, 4);
                if (f == f && f < 1e30f && f > -1e30f) { if (f < lo) lo = f; if (f > hi) hi = f; }
                if (bits) nz++;
            }
            fprintf(stderr, "[MEMPEEK] 0x%08X n=%d nonzero=%u range[%g..%g]%c",
                    addr, cnt, nz, lo, hi, 10);
        } } }
    /* VRAMSCAN=1: which 64 KB blocks of guest memory change between frames.
     * "nothing writes the buffer we read" is only half an answer -- this says
     * where the producer IS writing, so the two can be matched up. */
    { static int vs = -1; if (vs < 0) vs = getenv("VRAMSCAN") ? 1 : 0;
      if (vs) { extern uint8_t* vm_base;
        static u32 prev[512]; static int have = 0; static int reported = 0;
        u32 base = 0xC6000000u; u32 nblk = 512;          /* 32 MB window */
        const char* bs = getenv("VRAMSCAN_BASE");
        if (bs) base = (u32)strtoul(bs, NULL, 0);
        if (vm_base && reported < 6) {
            u32 changed = 0; char list[512]; int ln = 0;
            for (u32 b = 0; b < nblk; b++) {
                const u8* p = vm_base + base + b * 0x10000u;
                u32 h = 2166136261u;
                for (u32 i = 0; i < 0x10000u; i += 61) h = (h ^ p[i]) * 16777619u;
                if (have && h != prev[b]) { changed++;
                    if (ln < 400) ln += snprintf(list + ln, sizeof(list) - ln,
                                                 " +0x%X", b * 0x10000u); }
                prev[b] = h;
            }
            if (have && changed) { reported++;
                fprintf(stderr, "[VRAMSCAN] base=0x%08X %u/512 blocks changed:%s%c",
                        base, changed, list, 10); }
            have = 1;
        } } }
    /* FRAME_BUDGET=1: geometry a frame asked for vs what the batch can hold.
     * Reported from render_frame so it works under RSX_ACCUM_FRAME too -- it
     * used to live in the clear-boundary present path, which accum bypasses, so
     * it silently produced nothing in exactly the configuration being used. */
    { static int fb = -1;
      if (fb < 0) { const char* e = getenv("FRAME_BUDGET"); fb = e ? atoi(e) : 0; }
      if (fb && s_req_draws) { static int n = 0; if (PS3_LOG_FIRST(n, 40))
        fprintf(stderr, "[BUDGET] frame: requested %llu verts / %llu draws, "
                        "buffer holds %u verts, %llu draws truncated%c",
                (unsigned long long)s_req_verts, (unsigned long long)s_req_draws,
                MAX_VERTICES, (unsigned long long)s_drop_draws, 10); }
      s_req_verts = 0; s_req_draws = 0; s_drop_draws = 0; }
    if (perf_on()) {
        static double s_t_prev = 0.0; static int s_n = 0;
        double now = perf_now();
        if (s_t_prev > 0.0) s_perf_frame += now - s_t_prev;
        s_t_prev = now;
        extern unsigned cellGcm_flip_request_count(void);
        static unsigned s_perf_flip0 = 0;
        if (++s_n % 20 == 0) {
            double fr = s_perf_frame > 0 ? s_perf_frame : 1;
            fprintf(stderr, "[PERF] %.2f fps | tex %.2fs (%.0f%%, %d calls) | vtx %.2fs"
                            " (%.0f%%, %.0fk verts) | render_frame %.2fs (%.0f%%)"
                            " | prepass %.2fs (%.0f%%) [srv %.2fs %.0f%% | pso %.2fs %.0f%% %d calls %d MISS %dKB hashed] | guest %.2fs (%.0f%%)"
                            " | presents %.1f/s flips %.1f/s | vbflush vpvb %u vb %u ib %u draws %u (last vpvb %uk ib %uk draws %u)%c",
                    20.0 / fr,
                    s_perf_tex, 100.0 * s_perf_tex / fr, s_perf_ntex,
                    s_perf_vtx, 100.0 * s_perf_vtx / fr,
                    (double)s_perf_nverts / 1000.0,
                    s_perf_rf, 100.0 * s_perf_rf / fr,
                    s_perf_pre, 100.0 * s_perf_pre / fr,
                    s_perf_srv, 100.0 * s_perf_srv / fr,
                    s_perf_pso, 100.0 * s_perf_pso / fr,
                    s_perf_pso_calls, s_perf_pso_miss, s_perf_pso_hashbytes / 1024,
                    fr - s_perf_rf, 100.0 * (fr - s_perf_rf) / fr,
                    s_perf_npresent / fr, (cellGcm_flip_request_count() - s_perf_flip0) / fr,
                    s_perf_why[0], s_perf_why[1], s_perf_why[2], s_perf_why[3],
                    t_batch->vp_vb_offset / 256 / 1000, t_batch->vp_ib_offset / 1000, t_batch->draw_count, 10);
            memset(s_perf_why, 0, sizeof s_perf_why);
            fprintf(stderr, "[PERF2] rf %.2fs = wait %.2f + early %.2f + prepass %.2f + rec %.2f + rest %.2f"
                            " | srv: csrv %.2fs (%d of %d writes) reuse %d wide %d subvp %.2fs selfrt %.2fs"
                            " | rec: pso %.2fs retgt %.2fs dedup %d | tx scan %d cs %d %.3fs %lluKB | dbwait %.2fs jobgw %.2fs kickw %.3fs | n bar %d rtb %d pso %d cp %d%c",
                    s_perf_rf, s_perf_wait, s_perf_early, s_perf_pre, s_perf_gpu,
                    s_perf_rf - s_perf_wait - s_perf_early - s_perf_pre - s_perf_gpu,
                    s_perf_srvw, s_perf_nsrvw, s_perf_nsrvc, s_perf_nreuse, s_perf_nwide, s_perf_sub, s_perf_self,
                    s_perf_rpso, s_perf_rtgt, s_perf_nskip, s_tx_nscan, s_tx_ncs, s_tx_cst, (unsigned long long)(s_tx_csb >> 10), s_perf_dbwait, s_perf_jobgw, perf_kickw_take(),
                    s_cnt_bar, s_cnt_rtb, s_cnt_pso, s_cnt_cp, 10);
            fprintf(stderr, "[PERF3] srv head %.3fs sub %.3fs depth %.3fs rt %.3fs | cp snap %u self %u sub %u%c",
                    s_perf_x[0], s_perf_x[1], s_perf_x[2], s_perf_x[3], s_cnt_cpk[0], s_cnt_cpk[1], s_cnt_cpk[2], 10);
            memset(s_cnt_cpk, 0, sizeof s_cnt_cpk);
            memset(s_perf_x, 0, sizeof s_perf_x);
            s_cnt_bar = s_cnt_rtb = s_cnt_pso = s_cnt_cp = s_cnt_clr = 0;
            s_perf_dbwait = 0.0; s_perf_jobgw = 0.0;
            s_perf_wait = s_perf_early = s_perf_srvw = s_perf_sub = s_perf_self = 0.0;
            s_perf_rpso = s_perf_rtgt = 0.0; s_perf_nskip = 0; s_perf_nreuse = 0; s_perf_nwide = 0; s_tx_nscan = s_tx_ncs = 0; s_tx_csb = 0; s_tx_cst = 0.0;
            s_perf_nsrvw = s_perf_nsrvc = 0;
            if (getenv("PRIMHIST")) {
                fprintf(stderr, "[PRIMHIST]");
                for (int ix = 0; ix < 2; ix++) for (int pr = 0; pr < 16; pr++)
                    if (s_perf_prim[ix][pr]) fprintf(stderr, " %s%d=%lluk", ix ? "ix" : "ar", pr,
                                                     (unsigned long long)(s_perf_prim[ix][pr] / 1000));
                fprintf(stderr, "%c", 10);
                memset(s_perf_prim, 0, sizeof s_perf_prim);
            }
            s_perf_npresent = 0; s_perf_flip0 = cellGcm_flip_request_count();
            s_perf_frame = 0.0; s_perf_tex = 0.0; s_perf_vtx = 0.0; s_perf_rf = 0.0;
            s_perf_gpu = 0.0; s_perf_pre = 0.0; s_perf_srv = 0.0; s_perf_pso = 0.0;
            s_perf_pso_calls = 0; s_perf_pso_miss = 0; s_perf_pso_hashbytes = 0;
            s_perf_ntex = 0; s_perf_texbytes = 0; s_perf_nverts = 0;
        }
    }
    { static int dt = -1;
      if (dt < 0) { const char* e = getenv("RSX_DBG_TRACK"); dt = e ? atoi(e) : 0; }
      if (dt) { static int fr = 0; fr++;
        if (s_lock_n)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: %u duck draws, ndc=(%.3f,%.3f)%c",
                    fr, s_lock_n, (float)(s_lock_sx/s_lock_n), (float)(s_lock_sy/s_lock_n), 10);
        else if (fr % 20 == 0)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: NO duck draws%c", fr, 10);
      } }
    if (s_lock_n) {                       /* publish this frame's centroid */
        s_lock_x = (float)(s_lock_sx / s_lock_n);
        s_lock_y = (float)(s_lock_sy / s_lock_n);
        s_lock_valid = 1;
        s_lock_sx = s_lock_sy = 0.0; s_lock_n = 0;
    }
    s_dbg_last_draws = t_batch->draw_count;
    t_batch->vb_offset  = 0; /* reset for next frame */
    t_batch->vp_vb_offset = 0;
    t_batch->gf_vbyte = t_batch->gf_jobs = t_batch->gf_verts = t_batch->gf_stage = 0;
    t_batch->vp_ib_offset = 0;
    for (u32 _i = 0; _i < t_batch->draw_count && _i < MAX_DRAWS; _i++) t_batch->draws[_i].indexed = 0;
    if (!t_is_worker) s_ix_run_valid = 0;
    t_batch->draw_count = 0; t_batch->tex_n = 0;
    t_batch->vp_parity ^= 1;  /* next frame's records go to the other half */

    /* Debug: RTT_SAVERT=<hex raw offset>[:frame] copies that offscreen RT
     * into a readback buffer this frame and writes rt_save.bmp (half-float
     * RTs are tonemapped |v| -> byte). */
    static ID3D12Resource* s_rtsave_buf = NULL;
    static u32 s_rtsave_state = 0;   /* 1 = copy queued this frame */
    static u32 s_rtsave_w, s_rtsave_h, s_rtsave_pitch, s_rtsave_dxgi;
    { const char* sv = env_str("RTT_SAVERT", &s_env_rtt_savert);
      static int _done = 0;
      static u32 _skip = 0xFFFFFFFFu;
      if (_skip == 0xFFFFFFFFu) { const char* sk = getenv("RTT_SAVERT_SKIP");
          _skip = sk ? (u32)strtoul(sk, NULL, 0) : 0; }   /* frame 60 is far too
          early for a title that takes a minute to reach its menu */
      /* RTT_SAVERT_AFTER=<seconds> triggers on wall time instead of a frame
       * count. This title runs its menu at a few frames a second, so a frame
       * number is not a usable way to say "once it has settled". */
      static u32 _after = 0xFFFFFFFFu;
      if (_after == 0xFFFFFFFFu) { const char* sa = getenv("RTT_SAVERT_AFTER");
          _after = sa ? (u32)strtoul(sa, NULL, 0) : 0; }
      static clock_t _t0 = 0;
      if (!_t0) _t0 = clock();
      const int _due = _after
          ? ((u32)((clock() - _t0) / CLOCKS_PER_SEC) >= _after)
          : (s_d3d.frame_count > 60 + _skip);
      { static int _p1 = 0;
        if (sv && _due && !_p1) { _p1 = 1;
            printf("[RTT_SAVERT] due: want=0x%lX found_rt=%d frame=%u\n",
                   strtoul(sv, NULL, 16), off_rt_find((u32)strtoul(sv, NULL, 16)),
                   (unsigned)s_d3d.frame_count); fflush(stdout); } }
      if (sv && !_done && _due) {
        int rt = off_rt_find((u32)strtoul(sv, NULL, 16));
        fprintf(stderr, "[RTT_SAVERT] rt=%d res=%p\n", rt, rt >= 0 ? (void*)s_d3d.off_rt[rt].res : NULL);
        if (rt >= 0 && s_d3d.off_rt[rt].res) {
            OffRT* r = &s_d3d.off_rt[rt];
            u32 bpp = (r->dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
                      (r->dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
            u32 pitch = (r->w * bpp + 255) & ~255u;
            fprintf(stderr, "[RTT_SAVERT] rt=%d w=%u h=%u bpp=%u pitch=%u dxgi=%d bytes=%llu\n",
                    rt, r->w, r->h, bpp, pitch, (int)r->dxgi,
                    (unsigned long long)((u64)pitch * r->h));
            if (!s_rtsave_buf) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd = {0};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = (u64)pitch * r->h; rd.Height = 1; rd.DepthOrArraySize = 1;
                rd.MipLevels = 1; rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&s_rtsave_buf);
            }
            if (!s_rtsave_buf) fprintf(stderr, "[RTT_SAVERT] readback buffer alloc FAILED\n");
            if (s_rtsave_buf) {
                off_rt_transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                cdst.pResource = s_rtsave_buf;
                cdst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                cdst.PlacedFootprint.Footprint.Format   = (DXGI_FORMAT)r->dxgi;
                cdst.PlacedFootprint.Footprint.Width    = r->w;
                cdst.PlacedFootprint.Footprint.Height   = r->h;
                cdst.PlacedFootprint.Footprint.Depth    = 1;
                cdst.PlacedFootprint.Footprint.RowPitch = pitch;
                csrc.pResource = r->res;
                csrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_BOX svbx = { 0, 0, 0, r->w, r->h, 1 };
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, &svbx);
                off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                s_rtsave_state = 1;
                s_rtsave_w = r->w; s_rtsave_h = r->h;
                s_rtsave_pitch = pitch; s_rtsave_dxgi = r->dxgi;
                fprintf(stderr, "[RTT_SAVERT] copy queued: rt=%d %ux%u pitch=%u\n",
                        rt, r->w, r->h, pitch);
                _done = 1;
            }
        }
      } }

    rt_writeback(s_nw_on ? s_ring_k : fi);
    zq_end();
    if (s_zq_n && s_zq_heap)
        s_d3d.cmd_list->lpVtbl->ResolveQueryData(s_d3d.cmd_list, s_zq_heap,
            D3D12_QUERY_TYPE_OCCLUSION, ZQ_BASE, s_zq_n, s_zq_rb, (u64)ZQ_BASE * 8);

    /* CELLMARK_DUMP_MINDRAWS=<N>: only consider frames carrying at least N draw
     * records. Most render_frame calls come from the guest flip with a batch the
     * clear boundary already drained, so they present an empty backbuffer -- and
     * sampling those wastes every dump on a black image while the frames that do
     * hold the scene go uncaptured. */
    { static int mind = -1;
      if (mind < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                      mind = e ? atoi(e) : 0; }
      /* draw_count is already reset by here; s_dbg_last_draws holds the
       * count this frame actually rendered. */
      if (mind > 0 && s_dbg_last_draws < (u32)mind) goto skip_dump_consider; }
    if (s_d3d.dump_skip_left > 0 && s_d3d.dump_frames_left > 0) s_d3d.dump_skip_left--;
skip_dump_consider: ;
    DB_STAGE(4); guest_fb_present(fi);
    composite_present(fi);
    host_overlay_draw(fi);
    host_layers_draw(fi);
    ms_frame_copy(s_d3d.cmd_list, fi);   /* split screen on several monitors */
    int dumping = (s_d3d.dump_frames_left > 0 && s_d3d.readback_buf
                   && s_d3d.dump_skip_left == 0);
    { static int mind2 = -1;
      if (mind2 < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                       mind2 = e ? atoi(e) : 0; }
      if (mind2 > 0 && s_dbg_last_draws < (u32)mind2) dumping = 0; }
    /* CELLMARK_DUMP_EVERY=N: after each dump, skip N-1 frames -- samples the whole
     * run instead of one contiguous window, so a short burst of real content
     * can't fall between the dumped frames. */
    if (dumping) {
        static int s_every = -1;
        if (s_every < 0) { const char* e = getenv("CELLMARK_DUMP_EVERY");
                           s_every = e ? atoi(e) : 0; }
        if (s_every > 1) s_d3d.dump_skip_left = s_every - 1;
        rdoc_request();
    }
    if (dumping) {
        /* RT -> COPY_SOURCE, copy into the readback buffer, then -> PRESENT. */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = s_d3d.readback_buf;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width    = s_d3d.width;
        dst.PlacedFootprint.Footprint.Height   = s_d3d.height;
        dst.PlacedFootprint.Footprint.Depth    = 1;
        dst.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
        src.pResource = s_d3d.render_targets[fi];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_BOX rbbx = { 0, 0, 0, s_d3d.width, s_d3d.height, 1 };   /* top-left at RSX_RES_SCALE>1 */
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, &rbbx);

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    } else {
        /* End-of-frame fallback snapshot: used when the frame never contained a
         * reduced-viewport pass to capture mid-frame. */
        screen_copy_capture(fi);
        /* Transition render target to PRESENT state */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    }

    /* Close and execute */
    gtime_end(s_d3d.cmd_list);
    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    ID3D12CommandList* cmd_lists[] = {(ID3D12CommandList*)s_d3d.cmd_list};
    if (s_gt_live) { LARGE_INTEGER c; QueryPerformanceCounter(&c); s_gt_sub_qpc = (unsigned long long)c.QuadPart; }
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cmd_lists);
    if (s_gt_live) {
        wait_for_gpu();
        { LARGE_INTEGER c; QueryPerformanceCounter(&c); s_gt_done_qpc = (unsigned long long)c.QuadPart; }
        if (s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) >= s_d3d.fence_values[s_d3d.frame_index])
            gtime_read(s_d3d.cmd_queue, (unsigned long long)s_d3d.frame_count);
        else s_gt_live = 0;
    }

    /* D3D12_IQ=1: drain the debug layer's message queue after submitting the
     * frame. The legacy (is_vp=0) DrawInstanced path silently produced ZERO
     * pixels in flOw's render injection while ClearRenderTargetView worked, and
     * every input (verts, offsets, layout, MVP, PSO, root sig, depth, cull) was
     * verified correct -- so the only remaining explanation is a validation
     * error the debug layer is swallowing. Off unless the env var is set. */
    { static int _iq = -1;
      if (_iq < 0) { const char* e = getenv("D3D12_IQ"); _iq = e ? 1 : 0; }
      if (_iq && s_d3d.device) {
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            /* Errors/warnings only, at most 4 per message ID, so early
             * noise can't use up the budget before a late fault. */
            static int _printed = 0;
            static unsigned short _per_id[2048];
            for (UINT64 mi = 0; mi < n && _printed < 600; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len))
                    && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING
                    && _per_id[(unsigned)m->ID & 2047u]++ < 4) {
                    fprintf(stderr, "[D3D12-IQ][f%llu sev=%d id=%d] %s\n",
                            (unsigned long long)s_d3d.frame_count,
                            (int)m->Severity, (int)m->ID, m->pDescription);
                    _printed++;
                }
                free(m);
            }
            if (n) iq->lpVtbl->ClearStoredMessages(iq);
            iq->lpVtbl->Release(iq);
            fflush(stderr);
        }
      } }

    if (s_sc_dump_pending) {
        s_sc_dump_pending = 0;
        wait_for_gpu();
        s_dump_name = "screencopy";
        dump_backbuffer_bmp();
        s_dump_name = NULL;
    }
    if (dumping) {
        wait_for_gpu();            /* ensure the copy finished before mapping */
        dump_backbuffer_bmp();
        s_d3d.dump_frames_left--;
    }

    if (s_rtsave_state) {
        fprintf(stderr, "[RTT_SAVERT] writing rt_save.bmp %ux%u\n", s_rtsave_w, s_rtsave_h);
        if (!dumping) { double _g = perf_on() ? perf_now() : 0.0;
                        wait_for_gpu();
                        if (perf_on()) s_perf_gpu += perf_now() - _g; }
        void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)s_rtsave_pitch * s_rtsave_h};
        if (SUCCEEDED(s_rtsave_buf->lpVtbl->Map(s_rtsave_buf, 0, &rr, &mp)) && mp) {
            FILE* f = fopen("rt_save.bmp", "wb");
            if (f) {
                u32 w = s_rtsave_w, h = s_rtsave_h;
                u32 rowb = (w * 3 + 3) & ~3u;
                u32 datasz = rowb * h;
                u8 hdr[54] = {0};
                hdr[0]='B'; hdr[1]='M';
                *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54;
                *(u32*)(hdr+14) = 40; *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
                *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
                fwrite(hdr, 1, 54, f);
                u8* line = (u8*)malloc(rowb);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = (const u8*)mp + (u64)y * s_rtsave_pitch;
                    memset(line, 0, rowb);
                    for (u32 x = 0; x < w; x++) {
                        float rv, gv, bv;
                        if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                            const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                            /* crude half->float: sign|exp|mant */
                            float v[3];
                            for (int c2 = 0; c2 < 3; c2++) {
                                u16 hv = hp16[c2];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                float fv;
                                if (exp == 0) fv = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&fv, &fb, 4); }
                                v[c2] = fv;
                            }
                            rv = v[0]; gv = v[1]; bv = v[2];
                        } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                            const float* fp32 = (const float*)(srow + (u64)x * 16);
                            rv = fp32[0]; gv = fp32[1]; bv = fp32[2];
                        } else {
                            const u8* p8 = srow + (u64)x * 4;
                            rv = p8[0] / 255.0f; gv = p8[1] / 255.0f; bv = p8[2] / 255.0f;
                        }
                        /* RTT_SAVEA=1: show the alpha lane in RED (gates
                         * like wave's mask.w live there). */
                        if (getenv("RTT_SAVEA")) {
                            float av;
                            if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                                const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                                u16 hv = hp16[3];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                if (exp == 0) av = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&av, &fb, 4); }
                            } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                                av = ((const float*)(srow + (u64)x * 16))[3];
                            } else {
                                av = (srow + (u64)x * 4)[3] / 255.0f;
                            }
                            rv = av;
                        }
                        /* |v| tonemap so signed heights are visible */
                        float ar = rv < 0 ? -rv : rv, ag = gv < 0 ? -gv : gv, ab = bv < 0 ? -bv : bv;
                        if (ar > 1) ar = 1; if (ag > 1) ag = 1; if (ab > 1) ab = 1;
                        line[x*3+0] = (u8)(ab * 255.0f);
                        line[x*3+1] = (u8)(ag * 255.0f);
                        line[x*3+2] = (u8)(ar * 255.0f);
                    }
                    fwrite(line, 1, rowb, f);
                }
                free(line);
                fclose(f);
                printf("[D3D12] wrote rt_save.bmp (%ux%u dxgi=%u)\n", w, h, s_rtsave_dxgi);
            }
            s_rtsave_buf->lpVtbl->Unmap(s_rtsave_buf, 0, NULL);
        }
        s_rtsave_state = 0;
    }

    /* rsxcap: snapshot whole frames (backbuffer + every offscreen RT + a draw
     * manifest) at RSX_CAP=start[:count[:stride]] frame_counts. Runs before the
     * present transition would matter -- the backbuffer is in PRESENT here and
     * is restored to PRESENT after each readback. */
    { const char* cap = env_str("RSX_CAP", &s_env_rsx_cap);
      if (cap) {
        static int s_cap_parsed = 0;
        static u32 s_cap_start = 0, s_cap_count = 1, s_cap_stride = 1, s_cap_done = 0;
        if (!s_cap_parsed) {
            s_cap_parsed = 1;
            u32 a = 0, b = 1, c = 1;
            int n = sscanf(cap, "%u:%u:%u", &a, &b, &c);
            s_cap_start  = (n >= 1 && a) ? a : 200;
            s_cap_count  = (n >= 2 && b) ? b : 1;
            s_cap_stride = (n >= 3 && c) ? c : 1;
        }
        /* RSX_CAP_FLUSH=K: ignore the start frame and arm at the K-th
         * vb_flush_if_full() split, capturing that partial batch first.
         * Frame counts drift between runs; this lands on a split frame. */
        { static int kf = -1; static int armed = 0;
          if (kf < 0) { const char* e = getenv("RSX_CAP_FLUSH"); kf = e ? atoi(e) : 0; }
          if (kf > 0 && !armed) {
              if (s_vbflush_n >= (u32)kf) { armed = 1; s_cap_start = (u32)s_d3d.frame_count; }
              else s_cap_start = 0xFFFFFFFFu;
          } }
        if (s_cap_done < s_cap_count) {
            u32 target = s_cap_start + s_cap_done * s_cap_stride;
            static int capmin = -1;
            if (capmin < 0) { const char* e = getenv("RSX_CAP_MINDRAWS"); capmin = e ? atoi(e) : 0; }
            if (s_d3d.frame_count >= target && s_dbg_last_draws > (u32)(capmin > 0 ? capmin - 1 : 0)) {
                rsx_capture_frame(fi, s_dbg_last_draws, s_cap_done);
                s_cap_done++;
            }
        }
      } }

    /* Debug console `cap <mindraws> [count] [stride]` (src/main.cpp): capture
     * the next frames with at least that many draws, as rsxcap/frame_1NN. */
    { static u32 s_req_next = 0, s_req_idx = 100;
      /* RSX_CAP_AT_S=<sec>:<count>:<stride>: the same capture, armed <sec>
       * seconds after the first frame (unattended runs). */
      { static int at_init; static double at_s; static u32 at_n, at_st; static ULONGLONG at_t0;
        if (!at_init) { at_init = 1; at_t0 = GetTickCount64(); const char* e = getenv("RSX_CAP_AT_S");
                        if (e && sscanf(e, "%lf:%u:%u", &at_s, &at_n, &at_st) < 2) at_n = 0; if (!e) at_n = 0; }
        if (at_n && GetTickCount64() - at_t0 >= (ULONGLONG)(at_s * 1000.0)) {
            g_cap_req_min = 1; g_cap_req_stride = at_st ? at_st : 1; g_cap_req_n = at_n; at_n = 0;
            fprintf(stderr, "[RSXCAP] timed capture armed at %.1f s%c", at_s, 10); } }
      if (g_cap_req_n && s_dbg_last_draws >= g_cap_req_min && s_d3d.frame_count >= s_req_next) {
          rsx_capture_frame(fi, s_dbg_last_draws, s_req_idx++);
          fprintf(stderr, "[RSXCAP] console capture frame=%llu draws=%u%c",
                  (unsigned long long)s_d3d.frame_count, s_dbg_last_draws, 10);
          g_cap_req_n--;
          s_req_next = (u32)s_d3d.frame_count + (g_cap_req_stride ? g_cap_req_stride : 1);
      } }

    /* Present, on the vblank unless D3D12_VSYNC=0: that one is for measuring a
     * title past the display's rate. Skipped for an offscreen-only batch. */
    if (t_is_worker ? t_batch->present : s_present_this_frame) {
        s_perf_npresent++; DB_STAGE(5);
        const uint64_t _ftp = RFT_T0();
        ms_pace();   /* split screen: steady 30 fps (MS_FPS_CAP) */
        if (!d3d12_vsync_off())
            s_d3d.swap_chain->lpVtbl->Present(s_d3d.swap_chain, 1, 0);
        else
            s_d3d.swap_chain->lpVtbl->Present(s_d3d.swap_chain, 0,
                                              s_d3d.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        ms_present();
        RFT_END(PS3_FT_GPU_WAIT, 1, _ftp);
    }
    /* Report the first frame the device is gone: after a removal every D3D
     * call fails quietly and the window just stops updating. */
    { static int s_removed_logged = 0;
      if (!s_removed_logged) {
          HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
          if (rr != S_OK) {
              s_removed_logged = 1;
              printf("[D3D12] DEVICE REMOVED by frame %llu reason=0x%08lX (last draws=%u)\n",
                     (unsigned long long)s_d3d.frame_count, (unsigned long)rr, s_dbg_last_draws);
              fflush(stdout);
              dred_dump(s_d3d.device);
          }
      } }
    rdoc_frame_end();

    DB_STAGE(6);
    { const uint64_t _ftm = RFT_T0(); move_to_next_frame(); RFT_END(PS3_FT_GPU_WAIT, 2, _ftm); }

    s_d3d.frame_count++;
    { extern void sys_timer_note_present(void); sys_timer_note_present(); }
    /* FRAME_LOG=1 (diagnostic): one line per presented frame: draws and the
     * time since the previous present. */
    {   static int fl = -1; static LARGE_INTEGER fq, fp;
        if (fl < 0) { const char* e = getenv("FRAME_LOG"); fl = e && e[0] == '1'; QueryPerformanceFrequency(&fq); }
        if (fl) { LARGE_INTEGER t; QueryPerformanceCounter(&t);
            fprintf(stderr, "[frame] %llu draws %u dt %.1f t=%.3f vb %u vpvb %u ib %u gfv %u gfb %u\n", (unsigned long long)s_d3d.frame_count, s_dbg_last_draws,
                    fp.QuadPart ? (double)(t.QuadPart - fp.QuadPart) * 1000.0 / (double)fq.QuadPart : 0.0,
                    (double)t.QuadPart / (double)fq.QuadPart,
                    t_batch->vb_offset, t_batch->vp_vb_offset, t_batch->vp_ib_offset, t_batch->gf_verts, t_batch->gf_vbyte);
            fp = t; } }

    /* RPCS3-style titlebar stats, refreshed once a second: presented FPS,
     * draw count of the last frame, and the backbuffer size. */
    {
        static ULONGLONG s_tt0 = 0;
        static u64 s_tframes = 0;
        s_tframes++;
        ULONGLONG tnow = GetTickCount64();
        if (s_tt0 == 0) s_tt0 = tnow;
        if (tnow - s_tt0 >= 1000 && s_d3d.hwnd) {
            extern char g_rsx_title_base[128];
            char tb[256];
            snprintf(tb, sizeof(tb), "%s | FPS: %.2f | draws: %u | %ux%u | res scale x%g (%ux%u)%s",
                     g_rsx_title_base,
                     s_tframes * 1000.0 / (double)(tnow - s_tt0),
                     s_dbg_last_draws, s_d3d.width, s_d3d.height,
                     (double)RSF(RS2), RSZ(s_d3d.width), RSZ(s_d3d.height),
                     rf_nowait() ? " | nowait" : "");
            /* SetWindowText waits on the window's thread: the drain, which may
             * be waiting on this render thread. Hand the title over instead. */
            if (t_is_worker) {
                memcpy((void*)s_db_title, tb, sizeof tb);
                InterlockedExchange(&s_db_title_new, 1);
            } else
                SetWindowTextA(s_d3d.hwnd, tb);
            s_tframes = 0;
            s_tt0 = tnow;
        }
    }
}

/* RSX_BATCH_DB=1 (patch 0108): render_frame hands the recorded batch to a
 * render thread and returns at once, so the FIFO drain records the next batch
 * while this one is translated, submitted and presented. The drain waits only
 * when it closes the next batch before the previous job is done. The render
 * thread waits for the GPU after each job, so the parity half the drain writes
 * next is never still in use. Off: render_frame_impl runs inline, as before. */
static HANDLE s_db_thread, s_db_kick, s_db_done;
static volatile LONG s_db_busy;
static DrawBatch* volatile s_db_job;
static volatile LONG s_db_quit;

volatile unsigned long g_d3d_worker_tid;   /* for PS3_SAMPLE_WORKER */
static DWORD WINAPI db_worker(LPVOID arg)
{
    ps3_thread_name("rsx submit");
    g_d3d_worker_tid = GetCurrentThreadId();
    (void)arg;
    for (;;) {
        WaitForSingleObject(s_db_kick, INFINITE);
        if (s_db_quit) break;
        DrawBatch* b = s_db_job;
        if (b) {
            t_job_batch = b;
            DB_STAGE(1);
            const uint64_t _fte = RFT_T0();
            render_frame_impl();
            RFT_END(PS3_FT_GPU_ENCODE, b->present ? 1u : 0u, _fte);
            DB_STAGE(7);
            b->gpu_fence = s_last_submit_fence;
            if (!pipe_on()) { double _g = perf_on() ? perf_now() : 0.0;
              const uint64_t _ftg = RFT_T0();
              wait_for_gpu();
              RFT_END(PS3_FT_GPU_WAIT, 0, _ftg);
              if (perf_on()) s_perf_jobgw += perf_now() - _g; }
            DB_STAGE(8);
            t_job_batch = NULL;
        }
        s_db_stage = 0;
        InterlockedExchange(&s_db_busy, 0);
        SetEvent(s_db_done);
    }
    return 0;
}

static void db_wait_idle(void)
{
    if (!s_db_thread || t_is_worker) return;
    double _w = perf_on() ? perf_now() : 0.0;
    const uint64_t _ftw = RFT_T0();
    int spins = 0;
    while (InterlockedCompareExchange(&s_db_busy, 0, 0)) {
        WaitForSingleObject(s_db_done, 50);
        if (++spins % 40 == 0)
            fprintf(stderr, "[RSX] RSX_BATCH_DB: drain waited %ds, render thread at stage %ld%c",
                    spins / 20, (long)s_db_stage, 10);
    }
    if (_ftw && ps3_ft_now() - _ftw > 20000) RFT_END(PS3_FT_GPU_WAIT, 3, _ftw);  /* >20 us only */
    if (perf_on()) s_perf_dbwait += perf_now() - _w;
}

static void db_start(void)
{
    const char* e = getenv("RSX_BATCH_DB");
    s_batch_db = !(e && *e == '0');   /* on by default; RSX_BATCH_DB=0 reverts */
    if (!s_batch_db) return;
    s_db_kick = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_db_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_db_thread = CreateThread(NULL, 0, db_worker, NULL, 0, NULL);
    if (!s_db_thread) { s_batch_db = 0; return; }
    { const char* p = getenv("SMALL_CPU_PRIO");   /* main.cpp: 4 logical processors or fewer */
      SetThreadPriority(s_db_thread, p && *p == '1' ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL); }
    fprintf(stderr, "[RSX] RSX_BATCH_DB: draw batches render on their own thread (=0 reverts)%c", 10);
}

static void db_stop(void)
{
    if (!s_db_thread) return;
    db_wait_idle();
    s_db_quit = 1; SetEvent(s_db_kick);
    WaitForSingleObject(s_db_thread, 5000);
    CloseHandle(s_db_thread); s_db_thread = NULL;
}

static void pv_flush_pending(void);
static void render_frame(void)
{
    pv_flush_pending();
    if (s_present_this_frame) InterlockedIncrement(&s_msh_rframe);
    /* After a presented frame, before the next one is recorded. */
    static int after_present = 1;
    if (!s_db_thread) {
        if (after_present) res_scale_apply();
        after_present = s_present_this_frame;
        render_frame_impl(); return;
    }
    db_wait_idle();
    if (after_present) res_scale_apply();
    after_present = s_present_this_frame;
    if (InterlockedExchange(&s_db_title_new, 0) && s_d3d.hwnd)
        SetWindowTextA(s_d3d.hwnd, (const char*)s_db_title);
    DrawBatch* cur = s_rec_batch;
    DrawBatch* nxt = (cur == &s_batch[0]) ? &s_batch[1] : &s_batch[0];
    cur->bb_keep = s_bb_keep;             s_bb_keep = 0;
    cur->present = s_present_this_frame;
    cur->composite_src = s_composite_src; s_composite_src = 0;
    /* nxt was reset by its own job; the drain records into the other parity. */
    nxt->draw_count = 0; nxt->tex_n = 0;
    nxt->vb_offset = nxt->vp_vb_offset = nxt->vp_ib_offset = 0;
    nxt->gf_vbyte = nxt->gf_jobs = nxt->gf_verts = nxt->gf_stage = 0;
    nxt->vp_parity = cur->vp_parity ^ 1;
    s_ix_run_valid = 0;
    s_d3d.merge_prev_draw = 0;
    s_rec_batch = nxt;
    InterlockedExchange(&s_db_busy, 1);
    s_db_job = cur;
    SetEvent(s_db_kick);
    /* RSX_PIPE_TEST: the drain is about to overwrite nxt's parity half; wait
     * only for the GPU job that last read it (two jobs back), not the newest. */
    if (pipe_on() && nxt->gpu_fence &&
        s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < nxt->gpu_fence) {
        static HANDLE s_pipe_ev;
        if (!s_pipe_ev) s_pipe_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        const uint64_t _ftp = RFT_T0();
        const double _pw0 = perf_on() ? perf_now() : 0.0;
        s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence, nxt->gpu_fence, s_pipe_ev);
        if (WaitForSingleObject(s_pipe_ev, 2000) != WAIT_OBJECT_0)
            fprintf(stderr, "[RSX] RSX_PIPE_TEST: drain fence STUCK 2s: want %llu got %llu%c",
                    (unsigned long long)nxt->gpu_fence,
                    (unsigned long long)s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence), 10);
        RFT_END(PS3_FT_GPU_WAIT, 4, _ftp);
        if (perf_on()) {
            const double _pw = perf_now() - _pw0;
            if (_pw >= 0.020) fprintf(stderr, "[drainwait] %.1fms for the GPU%c", _pw * 1e3, 10);
        }
    }
}

/* ---------------------------------------------------------------------------
 * RSX backend callbacks
 * -----------------------------------------------------------------------*/

static int d3d12_init(void* ud, u32 width, u32 height)
{
    (void)ud;
    printf("[D3D12] Backend init(%ux%u)\n", width, height);
    return 0;
}

static void d3d12_shutdown(void* ud)
{
    (void)ud;
    printf("[D3D12] Backend shutdown\n");
}

static void d3d12_begin_frame(void* ud)
{
    (void)ud;
}

static void d3d12_end_frame(void* ud)
{
    (void)ud;
}

static u32 s_dbg_clears_since_present = 0;   /* CELLMARK_BLINKDBG */
static u32 s_clear_presents = 0;   /* presents issued at clear (frame boundary) */
static unsigned s_last_clear_boundary_flip = 0;
static unsigned s_last_clear_presented_flip = 0;

/* FRAME_BUDGET=1: how much geometry a guest frame actually asks for, versus
 * what the per-frame vertex buffer can hold. A frame that overflows is silently
 * truncated -- the tail of the scene never renders -- which reads as "the object
 * is missing" rather than "the batch is too small". */

static int blink_dbg(void)
{
    static int v = -1;
    if (v < 0) v = getenv("CELLMARK_BLINKDBG") ? 1 : 0;
    return v;
}

static u32 s_vr_frame, s_vr_frame_d;   /* VTX_REUSE frame counter */
static void d3d12_present(void* ud, u32 buffer_id)
{
    (void)ud;
    (void)buffer_id;

    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u\n",
               t_batch->draw_count, s_dbg_clears_since_present);
    s_dbg_clears_since_present = 0;

    /* An accumulated batch with draws but NONE targeting a display buffer is
     * offscreen pass work only (demosaic flips once per effect pass): showing
     * it would strobe the bare backbuffer clear. Keep accumulating -- the
     * composite draw that targets the display presents the whole chain, in
     * order, in one command list. Empty batches still present (boot/idle). */
    int flip_has_display = (t_batch->draw_count == 0);
    for (u32 _i = 0; _i < t_batch->draw_count && _i < MAX_DRAWS; _i++)
        if (!t_batch->draws[_i].is_clear && t_batch->draws[_i].rt_off == 0) {
            flip_has_display = 1;
            break;
        }

    if (s_d3d.initialized && flip_has_display)
        render_frame();

    /* FPS tracking */
    ULONGLONG now = GetTickCount64();
    if (now - s_d3d.last_fps_time >= 1000) {
        s_d3d.fps = (u32)s_d3d.frame_count; /* rough estimate */
        s_d3d.last_fps_time = now;
        s_d3d.frame_count = 0;
    }
}

static void d3d12_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud;

    /* Convert RSX ARGB u32 to float[4] RGBA */
    float cc[4];
    cc[0] = ((color >> 16) & 0xFF) / 255.0f; /* R */
    cc[1] = ((color >> 8) & 0xFF) / 255.0f;  /* G */
    cc[2] = (color & 0xFF) / 255.0f;          /* B */
    cc[3] = ((color >> 24) & 0xFF) / 255.0f;  /* A */
    /* CLEAR_RGB=r,g,b: override the guest clear colour. Black holes (geometry
     * that never rasterized) and black pixels a shader really wrote look
     * identical against a black clear; this separates them in one run. */
    { static int _cinit = 0; static float _co[3]; static int _con = 0;
      if (!_cinit) { _cinit = 1; const char* e = getenv("CLEAR_RGB");
          if (e && sscanf(e, "%f,%f,%f", &_co[0], &_co[1], &_co[2]) == 3) _con = 1; }
      if (_con) { cc[0] = _co[0]; cc[1] = _co[1]; cc[2] = _co[2]; } }

    u32 rt_w = 0, rt_h = 0, mrt[3] = {0, 0, 0};
    u32 rt = current_rt_off(&rt_w, &rt_h, mrt);
    { static int _cd = -1; if (_cd < 0) _cd = getenv("CLR_DBG") ? 1 : 0;
      const rsx_state* _st = s_d3d.current_rsx_state;
      if (_cd && _st && s_d3d.frame_count >= 4000 && s_d3d.frame_count < 4004)
          fprintf(stderr, "[CLR] f=%u mask=0x%X col=0x%08X tgt=0x%X off=%X,%X,%X,%X zeta=%X clip=%u,%u %ux%u fmt=0x%X -> rt=0x%X%c",
                  (unsigned)s_d3d.frame_count, flags, color, _st->color_target,
                  _st->surface_color_offset[0], _st->surface_color_offset[1], _st->surface_color_offset[2],
                  _st->surface_color_offset[3], _st->surface_zeta_offset, _st->surface_clip_x, _st->surface_clip_y,
                  _st->surface_clip_w, _st->surface_clip_h, _st->surface_format, rt, 10); }

    /* An OFFSCREEN clear is just an ordered op in the current frame's pass
     * chain (demosaic clears each effect pass's surface) -- record it, don't
     * touch the frame boundary. So is a clear with no colour bits, wherever
     * it lands: God of War HD clears depth (mask 0x1/0x3) between compositing
     * its scene into the final surface and drawing the HUD over it, and
     * clearing colour there wiped the scene -- the menu came out black. It is
     * not a frame boundary either. */
    if (rt != 0 || !(flags & 0xF0u)) {
        if (t_batch->draw_count < MAX_DRAWS) {
            D3D12DrawRecord* dr = &t_batch->draws[t_batch->draw_count++];
            memset(dr, 0, sizeof(*dr)); dr->tex = s_tex_none.t;
            dr->is_vp = 1; dr->is_clear = 1; dr->gpu_vb = 0; dr->tex_slot = -1;
            dr->rt_off = rt; memcpy(dr->rt_mrt, mrt, sizeof(mrt));
            rec_zeta(dr);
            dr->rt_w = rt_w; dr->rt_h = rt_h;
            dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
            memcpy(dr->cc, cc, sizeof(cc));
            dr->clear_mask = flags;
            dr->clear_z = depth;
            dr->clear_s = stencil;
            /* The RSX clears only inside the scissor (and surface clip). Keep
             * that region for the depth clear (see the is_clear path). */
            { const rsx_state* _st = s_d3d.current_rsx_state;
              if (_st) {
                  u32 x0 = _st->scissor_x, y0 = _st->scissor_y;
                  u32 x1 = x0 + _st->scissor_w, y1 = y0 + _st->scissor_h;
                  u32 cx1 = _st->surface_clip_x + _st->surface_clip_w;
                  u32 cy1 = _st->surface_clip_y + _st->surface_clip_h;
                  /* A depth surface made larger than its clip (Ultra shadows,
                   * ds_big_note): its band clears reach past the clip. */
                  if (dr->zeta_off && !_st->surface_clip_x && !_st->surface_clip_y) ds_big_size(dr->zeta_off, &cx1, &cy1);
                  if (_st->surface_clip_w && _st->surface_clip_h) {
                      if (x0 < _st->surface_clip_x) x0 = _st->surface_clip_x;
                      if (y0 < _st->surface_clip_y) y0 = _st->surface_clip_y;
                      if (x1 > cx1) x1 = cx1;
                      if (y1 > cy1) y1 = cy1;
                  }
                  dr->sc_x = x0; dr->sc_y = y0;
                  dr->sc_w = x1 > x0 ? x1 - x0 : 0; dr->sc_h = y1 > y0 ? y1 - y0 : 0;
              } else { dr->sc_w = dr->sc_h = 4096; } }
        }
        return;
    }

    memcpy(s_d3d.clear_color, cc, sizeof(cc));

    /* A DISPLAY clear marks the start of a new visible frame. If a completed
     * frame is still accumulated (the drain gulped across a frame boundary --
     * guaranteed at the FIFO ring wrap, where rest-of-frame-N + clear-N+1
     * arrive in one batch), PRESENT it now instead of discarding it. Only a
     * batch that actually contains DISPLAY draws is a completed frame: a
     * batch of offscreen pass work (render-to-texture) must keep accumulating
     * until its composite draw arrives, or the screen strobes intermediates. */
    int have_display_draws = 0;
    for (u32 i = 0; i < t_batch->draw_count && i < MAX_DRAWS; i++)
        if (!t_batch->draws[i].is_clear && t_batch->draws[i].rt_off == 0) {
            have_display_draws = 1;
            break;
        }
    if (!have_display_draws)
        return;   /* keep accumulating the in-progress frame */

    /* A title that DOUBLE-BUFFERS the display (DeferredShading clears both
     * 0x0 and 0x440000 per frame, plus a HUD pass) issues several display
     * clears per real frame -- treating each as a boundary presented the
     * 1-2-draw intermediates, strobing black between the full 146-draw
     * frames. Anchor the boundary to the FLIP instead: only present once a
     * cellGcmSetFlip has landed since the last present. Titles that flip once
     * per frame (wave/cellmark/gcmcube) are unaffected -- their single
     * display clear still follows their single flip. Fall back to the old
     * clear-only heuristic for titles that never flip (fc stays 0). */
    static u32 s_frame_draws_max = 0;   /* running max frame size (typical full frame) */
    if (t_batch->draw_count > s_frame_draws_max) s_frame_draws_max = t_batch->draw_count;
    {
        extern unsigned cellGcm_flip_request_count(void);
        unsigned fc = cellGcm_flip_request_count();
        if (fc != 0) {
            if (fc == s_last_clear_boundary_flip)
                return;   /* no flip since last present -> not a real boundary */
            /* A double-buffered title issues several display clears per flip
             * (DeferredShading: clear back-buffer, HUD pass, ...). They can
             * arrive in either order, so a small batch here may be an
             * intermediate that precedes the full frame's clear. Don't present
             * (or consume the flip) until the batch is a substantial fraction
             * of a full frame -- keep accumulating so the complete frame lands
             * in one present. Gauged against the running MAX frame size (not
             * the last, which a leaked tiny batch would poison), so it
             * self-scales per title with no fixed threshold. */
            if (s_frame_draws_max > 16 && t_batch->draw_count < s_frame_draws_max / 4) {
                /* A second flip with the batch still small, though, is not an
                 * intermediate: the title's frames have become small. God of
                 * War HD plays a movie inside the game as one quad a frame
                 * after hundreds of draws of game, and holding those back until
                 * a quarter of the game's size had piled up presented one frame
                 * every four seconds or so while the movie's sound played on.
                 * Take the new size as the title's frame size. */
                if (fc - s_last_clear_boundary_flip < 2u)
                    return;   /* intermediate: keep accumulating, flip stays pending */
                s_frame_draws_max = t_batch->draw_count;
            }
            s_last_clear_boundary_flip = fc;
        }
    }

    /* RSX_ACCUM_FRAME=1: never present at a clear boundary, so every draw in a
     * guest frame accumulates into one image. A title that clears several times
     * per frame (render-to-texture passes) otherwise gets presented mid-scene,
     * and each captured frame holds only a slice of the geometry -- the floor in
     * one, a wall in the next -- which makes a single model impossible to see. */
    { static int accum = -1;
      if (accum < 0) { const char* e = getenv("RSX_ACCUM_FRAME"); accum = e ? atoi(e) : 0; }
      if (accum) return; }
    if (s_d3d.initialized) {
        if (blink_dbg())
            printf("[CLEAR] presenting %u accumulated draws at frame boundary\n",
                   t_batch->draw_count);
        render_frame();
        s_clear_presents++;
        s_last_clear_presented_flip = s_last_clear_boundary_flip;
    }
    s_dbg_clears_since_present++;
    for (u32 _i = 0; _i < t_batch->draw_count && _i < MAX_DRAWS; _i++) t_batch->draws[_i].indexed = 0;
    s_ix_run_valid = 0;
    t_batch->draw_count   = 0; t_batch->tex_n = 0;
    t_batch->vb_offset    = 0;
    t_batch->vp_vb_offset = 0;
    t_batch->gf_vbyte = t_batch->gf_jobs = t_batch->gf_verts = t_batch->gf_stage = 0;
    t_batch->vp_ib_offset = 0;
}

static void d3d12_set_render_target(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;
    /* Log only the first few; set_render_target is called every frame and
     * floods the log otherwise. */
    static int s_count = 0;
    if (s_count < 5) {
        printf("[D3D12] set_render_target(%ux%u)\n",
               state->surface_clip_w, state->surface_clip_h);
        s_count++;
    }
}

static void d3d12_set_viewport(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: update D3D12 viewport from RSX state */
    (void)state;
}

/* Our host vertex layout for the fallback path: position (xyz) + color (rgba)
 * + texcoord (uv), 36 bytes. (The real VP path feeds raw float4 attrib0.) */
typedef struct { float x, y, z; float r, g, b, a; float u, v; } BasicVertex;


/* Read one RSX vertex (by absolute vertex index) from guest memory into our
 * host layout. Position is attrib 0 (float3+), color is attrib 3 (ubyte4 or
 * float4); missing attribs default to opaque white. RSX stores each 32-bit
 * component big-endian, so every lane is byte-swapped. */
static void read_rsx_vertex(const rsx_state* state, u32 vindex, BasicVertex* out)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    out->x = out->y = out->z = 0.0f;
    out->r = out->g = out->b = out->a = 1.0f;
    out->u = out->v = 0.0f;
    if (!state || !vm_base) return;

    const rsx_vertex_attrib* pos = &state->vertex_attribs[0];
    if (pos->enabled && pos->type == 2 /* float */ && pos->size >= 2) {
        u8* src = vm_base + cellGcmResolveOffset(pos->offset + vindex * pos->stride);
        out->x = rsx_rd_bef(src);
        out->y = rsx_rd_bef(src + 4);
        if (pos->size >= 3) out->z = rsx_rd_bef(src + 8);

        /* dbgfont (and similar 2D overlays) store screen positions biased far
         * outside clip space; their vertex program folds them back to clip
         * space using transform constants we don't execute. When a position is
         * well outside NDC, recover the fractional part as a normalized [0,1]
         * screen coord and map it to NDC (screen Y-down -> clip Y-up). In this
         * layout the attribute is [posX, posY, U, V] (size 4), so the last two
         * components are the atlas texcoords, not depth.
         * TODO: execute the real vertex-program / RSX viewport transform so
         * this is not needed. */
        if (out->x > 2.0f || out->x < -2.0f || out->y > 2.0f || out->y < -2.0f) {
            float sx = out->x - floorf(out->x);
            float sy = out->y - floorf(out->y);
            out->x = sx * 2.0f - 1.0f;
            out->y = 1.0f - sy * 2.0f;
            out->z = 0.0f;
            if (pos->size >= 4) {
                out->u = rsx_rd_bef(src + 8);   /* U */
                out->v = rsx_rd_bef(src + 12);  /* V */
            }
        }
    }

    const rsx_vertex_attrib* col = &state->vertex_attribs[3];
    if (col->enabled && col->size >= 3) {
        u8* src = vm_base + cellGcmResolveOffset(col->offset + vindex * col->stride);
        if (col->type == 4 /* ubyte */) {
            out->r = src[0] / 255.0f;
            out->g = src[1] / 255.0f;
            out->b = src[2] / 255.0f;
            out->a = (col->size >= 4) ? src[3] / 255.0f : 1.0f;
        } else if (col->type == 2 /* float */) {
            u32 fr, fg, fb, fa;
            memcpy(&fr, src,     4); fr = ((fr>>24)&0xFF)|((fr>>8)&0xFF00)|((fr<<8)&0xFF0000)|((fr<<24)&0xFF000000);
            memcpy(&fg, src + 4, 4); fg = ((fg>>24)&0xFF)|((fg>>8)&0xFF00)|((fg<<8)&0xFF0000)|((fg<<24)&0xFF000000);
            memcpy(&fb, src + 8, 4); fb = ((fb>>24)&0xFF)|((fb>>8)&0xFF00)|((fb<<8)&0xFF0000)|((fb<<24)&0xFF000000);
            memcpy(&out->r, &fr, 4); memcpy(&out->g, &fg, 4); memcpy(&out->b, &fb, 4);
            if (col->size >= 4) {
                memcpy(&fa, src + 12, 4); fa = ((fa>>24)&0xFF)|((fa>>8)&0xFF00)|((fa<<8)&0xFF0000)|((fa<<24)&0xFF000000);
                memcpy(&out->a, &fa, 4);
            }
        }
    }
}

/* Upload `count` sequential vertices [first, first+count). Returns the count
 * actually written (clamped to the remaining per-frame buffer). */
static u32 upload_vertices_from_rsx(u32 first, u32 count)
{
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped
        + (size_t)(t_batch->vp_parity & 1) * MAX_VERTICES * VERTEX_STRIDE + t_batch->vb_offset);
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - t_batch->vb_offset) / sizeof(BasicVertex);
    if (count > max_verts) count = max_verts;
    const rsx_state* state = s_d3d.current_rsx_state;
    for (u32 i = 0; i < count; i++)
        read_rsx_vertex(state, first + i, &verts[i]);
    t_batch->vb_offset += count * sizeof(BasicVertex);
    return count;
}

/* Upload RSX QUADS (prim 8) as a triangle list: each 4-vertex quad v0..v3
 * (perimeter winding) splits into triangles (v0,v1,v2) and (v0,v2,v3).
 * D3D12 has no quad topology, so this expansion is how quads render at all.
 * Returns the number of triangle-list vertices emitted (6 per quad). */
static u32 upload_quads_from_rsx(u32 first, u32 count)
{
    const rsx_state* state = s_d3d.current_rsx_state;
    u32 quads = count / 4;
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - t_batch->vb_offset) / sizeof(BasicVertex);
    if (quads * 6 > max_verts) quads = max_verts / 6;
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped
        + (size_t)(t_batch->vp_parity & 1) * MAX_VERTICES * VERTEX_STRIDE + t_batch->vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        BasicVertex c[4];
        for (u32 k = 0; k < 4; k++)
            read_rsx_vertex(state, first + q * 4 + k, &c[k]);
        verts[o++] = c[0]; verts[o++] = c[1]; verts[o++] = c[2];
        verts[o++] = c[0]; verts[o++] = c[2]; verts[o++] = c[3];
    }
    t_batch->vb_offset += o * sizeof(BasicVertex);
    return o;
}

/* Upload RSX QUADS as raw float4 attrib0 (byte-swapped) into vp_vb, expanded
 * to a triangle list (6 verts/quad). The decompiled vertex shader does the
 * transform. Returns emitted vertex count. */
/* Generic VP vertex: all 16 RSX vertex attributes, each converted to a float4
 * slot -- 256 bytes/vertex, input layout ATTRi @ i*16. Apps place attributes at
 * arbitrary indices (tiny3d: pos=a0 colour=a3 tex=a8; SDK gcm samples: pos=a0
 * colour=a1 tex=a2; dbgfont: a0..a2), so a hardcoded pos+colour pair can't
 * cover them: every enabled attrib is fetched from guest memory and converted
 * by its RSX type; disabled slots read (0,0,0,1). */
typedef struct { float v[4]; } VPSlot;
/* n 16-byte slots, inline: the per-vertex copies below ran ~3 M library
 * memcpy calls a second (variable size, 1-16 slots). Same bytes. */
static inline void vps_copy(VPSlot* d, const VPSlot* s, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        __m128 x = _mm_loadu_ps(s[i].v);
        __asm__("" : "+x"(x));   /* keeps clang from turning the loop back into a memcpy call */
        _mm_storeu_ps(d[i].v, x);
    }
}
#define VP_VERT_STRIDE (16 * sizeof(VPSlot))   /* 256: unpacked vertex */


void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n);

/* Fill all 16 attribute slots for one vertex. The per-attribute work lives in
 * rsx_vertex_fetch.c so the Metal and null backends read guest vertices the
 * same way this one does, rather than each porting the logic again. */
/* VTX_STATS=1: every 5 s, what the vertex path is given and what it does with
 * it -- draws by primitive, index references against distinct vertices, the
 * conversions actually run, vertices written, attribute formats, and the time
 * the indexed uploads take. */
static int s_vs_on = -1;
static struct {
    unsigned long long draws_idx[11], draws_arr[11], refs_idx, refs_arr, uniq, range, conv, out;
    unsigned long long attr[8][5], nattr[17], freq, wide;
    unsigned long long hist[6], par;   /* conversions by per-call batch size; done by workers */
    long long t_up, t0;
} s_vs;
static u32* s_vs_stamp;
static unsigned long long s_vsp[4], s_vsp_tsc0;   /* VTX_STATS phase tsc: strip loop, stage, job, calls */
static u32 s_vs_gen;
static int s_vr_on = -1;
static unsigned long long s_vr_hash;
typedef struct { unsigned long long key, h; u32 frame; } VREnt;
static VREnt* s_vr_tab;
static struct { unsigned long long same, changed, fresh, rep_same, rep_diff, calls; } s_vr;
static int vs_on(void) { if (s_vs_on < 0) s_vs_on = getenv("VTX_STATS") ? 1 : 0; return s_vs_on; }
static long long vs_now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static u32 read_guest_index(const rsx_state* st, u32 k);
static void vs_attrs(const rsx_state* st)
{
    int n = 0;
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || !a->stride) continue;
        n++;
        u32 sz = a->size ? a->size : 4; if (sz > 4) sz = 4;
        s_vs.attr[a->type & 7][sz]++;
        if (a->frequency > 1) s_vs.freq++;
    }
    s_vs.nattr[n]++;
}
static void vs_report(void)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const long long now = vs_now();
    if (!s_vs.t0) { s_vs.t0 = now; return; }
    if (now - s_vs.t0 < 5 * f.QuadPart) return;
    const double sec = (double)(now - s_vs.t0) / (double)f.QuadPart;
    { const unsigned long long tn = __rdtsc(); const double tps = s_vsp_tsc0 ? (double)(tn - s_vsp_tsc0) / sec : 1.0;
      if (s_vsp_tsc0) fprintf(stderr, "[vtx-phase] strip loop %.1f ms/s, stage %.1f ms/s, job %.1f ms/s, gpu calls %.0f/s%c",
              1000.0 * s_vsp[0] / tps / sec, 1000.0 * s_vsp[1] / tps / sec, 1000.0 * s_vsp[2] / tps / sec, s_vsp[3] / sec, 10);
      memset(s_vsp, 0, sizeof s_vsp); s_vsp_tsc0 = tn; }
    fprintf(stderr, "[vtx-stats] %.1f s; indexed draws/s:", sec);
    for (int p = 0; p < 11; p++) if (s_vs.draws_idx[p]) fprintf(stderr, " prim%d=%.0f", p, s_vs.draws_idx[p] / sec);
    fprintf(stderr, "; array draws/s:");
    for (int p = 0; p < 11; p++) if (s_vs.draws_arr[p]) fprintf(stderr, " prim%d=%.0f", p, s_vs.draws_arr[p] / sec);
    fprintf(stderr, "%c", 10);
    fprintf(stderr, "[vtx-stats]   per s: index refs %.0f, distinct %.0f, index range %.0f, array verts %.0f,"
                    " conversions %.0f, vertices written %.0f; indexed upload %.1f ms/s%c",
            s_vs.refs_idx / sec, s_vs.uniq / sec, s_vs.range / sec, s_vs.refs_arr / sec,
            s_vs.conv / sec, s_vs.out / sec, 1000.0 * (double)s_vs.t_up / (double)f.QuadPart / sec, 10);
    fprintf(stderr, "[vtx-stats]   attributes (type x size, per s):");
    for (int t = 0; t < 8; t++) for (int z = 0; z < 5; z++)
        if (s_vs.attr[t][z]) fprintf(stderr, " t%dx%d=%.0f", t, z, s_vs.attr[t][z] / sec);
    fprintf(stderr, "; draws by enabled count:");
    for (int k = 0; k < 17; k++) if (s_vs.nattr[k]) fprintf(stderr, " %d:%.0f", k, s_vs.nattr[k] / sec);
    fprintf(stderr, "; freq-divided %.0f, indices >= 2^20 %.0f%c", s_vs.freq / sec, s_vs.wide / sec, 10);
    fprintf(stderr, "[vtx-stats]   conversions by call size /s: <64 %.0f, <256 %.0f, <512 %.0f, <2048 %.0f, <8192 %.0f, more %.0f; parallel %.0f%c",
            s_vs.hist[0] / sec, s_vs.hist[1] / sec, s_vs.hist[2] / sec, s_vs.hist[3] / sec,
            s_vs.hist[4] / sec, s_vs.hist[5] / sec, s_vs.par / sec, 10);
    if (s_vr_on > 0) {
        const double tot = (double)(s_vr.same + s_vr.changed + s_vr.fresh + s_vr.rep_same + s_vr.rep_diff) + 1e-9;
        fprintf(stderr, "[vtx-reuse] frames/s %.1f, calls/s %.0f; conversions: unchanged-vs-earlier-frame %.1f%%,"
                        " changed %.1f%%, new %.1f%%, repeat-same-frame same %.1f%% diff %.1f%%%c",
                s_vr_frame_d / sec, s_vr.calls / sec, 100.0 * s_vr.same / tot, 100.0 * s_vr.changed / tot,
                100.0 * s_vr.fresh / tot, 100.0 * s_vr.rep_same / tot, 100.0 * s_vr.rep_diff / tot, 10);
        memset(&s_vr, 0, sizeof s_vr); s_vr_frame_d = 0;
    }
    memset(&s_vs, 0, sizeof s_vs);
    s_vs.t0 = now;
}
static long long vs_begin_indexed(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    if (!vs_on() || !st) return 0;
    if (s_vr_on < 0) s_vr_on = getenv("VTX_REUSE") ? 1 : 0;
    vs_report();
    if (prim < 11) s_vs.draws_idx[prim]++;
    s_vs.refs_idx += count;
    vs_attrs(st);
    if (!s_vs_stamp) s_vs_stamp = (u32*)calloc(1u << 20, sizeof(u32));
    if (!s_vs_stamp) return 0;
    if (++s_vs_gen == 0) { memset(s_vs_stamp, 0, (1u << 20) * sizeof(u32)); s_vs_gen = 1; }
    u32 lo = 0xFFFFFFFFu, hi = 0, uq = 0;
    for (u32 k = 0; k < count; k++) {
        const u32 ix = read_guest_index(st, first + k);
        if (ix < lo) lo = ix;
        if (ix > hi) hi = ix;
        if (ix < (1u << 20)) { if (s_vs_stamp[ix] != s_vs_gen) { s_vs_stamp[ix] = s_vs_gen; uq++; } }
        else s_vs.wide++;
    }
    s_vs.uniq += uq;
    if (count) s_vs.range += hi - lo + 1;
    return vs_now();
}
static void vs_end(long long t0, u32 emitted)
{
    if (!t0) return;
    s_vs.t_up += vs_now() - t0;
    s_vs.out += emitted;
}
/* VTX_REUSE=1 (with VTX_STATS): per indexed upload call, key it by what it
 * draws (index buffer, range, primitive, attribute layout, program) and hash
 * what it converts, to measure how much a cross-frame vertex cache would hit. */
static inline unsigned long long vr_mix(unsigned long long h, unsigned long long w)
{ h ^= w; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
static inline void vr_vertex(const VPSlot* p, u32 n)
{
    const unsigned long long* w = (const unsigned long long*)p;
    unsigned long long h = s_vr_hash;
    for (u32 i = 0; i < n * 2; i++) h = vr_mix(h, w[i]);
    s_vr_hash = h;
}
static void vr_call(const rsx_state* st, u32 prim, u32 first, u32 count, u32 conv, const u8* ip, int sixteen)
{
    if (!s_vr_tab) { s_vr_tab = (VREnt*)calloc(1u << 16, sizeof(VREnt)); if (!s_vr_tab) return; }
    unsigned long long k = vr_mix(vr_mix(vr_mix(0x1234567ull, st->index_array_offset | ((u64)st->index_array_dma << 32)),
                                  first | ((u64)count << 32)), prim | ((u64)st->shader_program << 8));
    for (int i = 0; i < 16; i++) { const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (a->enabled && a->stride) k = vr_mix(k, a->offset | ((u64)a->format << 32)); }
    if (!k) k = 1;
    unsigned long long h = s_vr_hash;
    const u32 nb = count * (sixteen ? 2 : 4);
    for (u32 i = 0; i + 8 <= nb; i += 8) { unsigned long long w; memcpy(&w, ip + i, 8); h = vr_mix(h, w); }
    s_vr.calls++;
    u32 slot = (u32)(k >> 40) & 0xFFFF;
    for (int probe = 0; probe < 8; probe++, slot = (slot + 1) & 0xFFFF) {
        VREnt* e = &s_vr_tab[slot];
        if (e->key == k) {
            if (e->frame == s_vr_frame) { if (e->h == h) s_vr.rep_same += conv; else s_vr.rep_diff += conv; }
            else if (e->h == h) s_vr.same += conv; else s_vr.changed += conv;
            e->h = h; e->frame = s_vr_frame; return;
        }
        if (!e->key || s_vr_frame - e->frame > 4) { e->key = k; e->h = h; e->frame = s_vr_frame; s_vr.fresh += conv; return; }
    }
    s_vr.fresh += conv;
}
static void vs_arrays(const rsx_state* st, u32 prim, u32 count)
{
    if (!vs_on() || !st) return;
    vs_report();
    if (prim < 11) s_vs.draws_arr[prim]++;
    s_vs.refs_arr += count;
    vs_attrs(st);
}

/* Per-draw vertex fetch plan. rsx_fetch_attrib re-derives everything per
 * attribute per vertex (16 calls, a resolver call each, the type switch); the
 * creator screen spent ~17% of the render thread there. The plan keeps the
 * constant registers once and, for each enabled array, its base, stride, type
 * and divisor mode: a LOCAL array is linear from one resolved base, a MAIN
 * array re-resolves only when the element leaves the last 1 MB IO page.
 * Same results as rsx_fetch_attrib (VTX_FETCH_SLOW=1 goes back to it).
 * Rebuilt whenever s_fp_gen moves (every draw entry). */
typedef struct { u8 idx, type, n, mode, kidx, gpu_normal; u32 off, stride, freq; int main; const u8* lbase; } FPAttr;
static struct { u32 gen; int cnt; const rsx_state* st; VPSlot konst[16]; FPAttr at[16];
                u32 mpage; const u8* mbase; u32 use; int kn; u8 kidx[16], kpos[16], fast[16]; } s_fp;
static u32 s_fp_gen = 1;

static inline u32 fp_be32(const u8* p) { u32 w; memcpy(&w, p, 4);
    return (w >> 24) | ((w >> 8) & 0xFF00u) | ((w << 8) & 0xFF0000u) | (w << 24); }
static inline float fp_bef(const u8* p) { u32 w = fp_be32(p); float f; memcpy(&f, &w, 4); return f; }
static int vtx_decode_whole_on(void)
{
    static int on = -1;
    if (on < 0) { const char* a = getenv("VTX_DECODE_SIMD"); const char* b = getenv("VTX_DECODE_WHOLE");
        on = !(a && a[0] == '0') && !(b && b[0] == '0'); }
    return on;
}
/* rsx_rd_half_be inlined (same denormal flush); the out-of-line call per
 * component was a sixth of the RSX thread on the character creator. */
static inline float fp_half(const u8* p)
{
    const u32 h = ((u32)p[0] << 8) | p[1];
    const u32 sgn = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
    const u32 f = exp == 0 ? sgn : exp == 31 ? (sgn | 0x7F800000u | (man << 13))
                                             : (sgn | ((exp + 112u) << 23) | (man << 13));
    float o; memcpy(&o, &f, 4); return o;
}

/* 1 = whole decode4 (n==4 or type 6), 2 = SSE2 partial (type 2/3, n 2-3,
 * tail lanes from konst), 0 = vp_fetch_attr_slow. VTX_FAST2=0 disables 2. */
static __forceinline u8 vp_fast_kind(const FPAttr* f)
{
    static int on2 = -1;
    if (on2 < 0) { const char* e = getenv("VTX_FAST2"); on2 = !(e && e[0] == '0'); }
    static int on3 = -1;
    if (on3 < 0) { const char* e = getenv("VTX_FAST3"); on3 = !(e && e[0] == '0'); }
    static int onm = -1;
    if (onm < 0) { const char* e = getenv("VTX_MAIN_FAST"); onm = e && e[0] == '1'; }
    if (f->type < 1 || f->type > 7) return 0;
    if (f->main) {
        if (!onm || f->mode != 0 || f->gpu_normal) return 0;
        if (f->n == 4 || (f->type == 6 && f->n >= 1 && f->n <= 4)) return 5;
        if ((f->type == 2 || f->type == 3) && (f->n == 2 || f->n == 3)) return 6;
        return 0;
    }
    if (f->mode != 0) return on3 && !f->gpu_normal && f->freq ? 4 : 0;
    if (f->gpu_normal) return on3 ? 3 : 0;
    if (f->n == 4 || (f->type == 6 && f->n >= 1 && f->n <= 4)) return 1;
    if (on2 && (f->type == 2 || f->type == 3) && (f->n == 2 || f->n == 3)) return 2;
    return 0;
}

static void fp_build(const rsx_state* st)
{
    static int nofreq = -1;
    if (nofreq < 0) nofreq = getenv("VP_NOFREQ") ? 1 : 0;
    s_fp.gen = s_fp_gen; s_fp.st = st; s_fp.cnt = 0; s_fp.mpage = 0xFFFFFFFFu; s_fp.kn = 0;
    /* Write only the slots the vertex program reads. Every vertex is 16 float4
     * (256 B) into write-combined upload memory and the creator frame pushes
     * ~1M of them; most programs read 3-5 inputs. Unread slots keep whatever
     * the buffer held: the shader never loads them. VTX_PACK_OFF=1 writes all. */
    { const int vs = vtx_pack_off() ? -1 : vp_get_vs(st);
      s_fp.use = vs >= 0 ? s_d3d.vp_vs[vs].in_mask : 0xFFFFu;
      if (!s_fp.use) s_fp.use = 1;   /* keep a 16 B vertex */
      for (int i = 0; i < 16; i++) s_vpos[i] = (u8)vp_popc16(s_fp.use & ((1u << i) - 1));
      s_vn = vp_popc16(s_fp.use); s_vstride = (u32)s_vn * 16; }
    const u8* lbase = vm_base ? vm_base + cellGcmResolveLocated(1, 0) : NULL;
    for (int i = 0; i < 16; i++) {
        memcpy(s_fp.konst[i].v, st->vertex_data4f[i], sizeof s_fp.konst[i].v);
        if (!(s_fp.use & (1u << i))) continue;
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || a->stride == 0 || !vm_base) { s_fp.kidx[s_fp.kn] = (u8)i; s_fp.kpos[s_fp.kn++] = s_vpos[i]; continue; }
        FPAttr* f = &s_fp.at[s_fp.cnt++];
        u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
        /* Components past n keep the constant register (rsx_fetch_attrib's
         * behaviour): a size-3 position takes w from it. */
        /* Packed normals always write all four lanes, including w. */
        if (n < 4 && a->type != 6 &&
            !(vtx_decode_whole_on() && n >= 2 && (a->type == 2 || a->type == 3))) {
            s_fp.kidx[s_fp.kn] = (u8)i; s_fp.kpos[s_fp.kn++] = s_vpos[i]; }
        f->idx = s_vpos[i]; f->type = (u8)(a->type > 7 ? 0 : a->type); f->n = (u8)n;
        f->kidx = (u8)i;
        f->gpu_normal = gpu_normal_on() && a->type==6 && vp_get_vs(st)>=0;
        f->off = a->offset & 0x7FFFFFFFu; f->stride = a->stride; f->freq = a->frequency;
        f->main = (a->offset & 0x80000000u) != 0; f->lbase = lbase;
        const u32 mod = (st->frequency_divider_op >> i) & 1u;
        f->mode = (a->frequency == 0 || (a->frequency == 1 && !mod) || nofreq) /* rsx_vertex_freq_plain */ ? 0 : (mod ? 1 : 2);
        s_fp.fast[s_fp.cnt - 1] = vp_fast_kind(f);
        /* VTX_SLOW_LOG=1: count draws whose attribute takes vp_fetch_attr_slow,
         * by (main, mode, type, n). */
        { static int lg = -1; if (lg < 0) lg = getenv("VTX_SLOW_LOG") ? 1 : 0;
          if (lg && !s_fp.fast[s_fp.cnt - 1]) {
            static unsigned cnt[2][3][8][5]; static unsigned tot;
            cnt[f->main][f->mode][f->type][f->n]++;
            if ((++tot & 0x3FFF) == 0) {
                fprintf(stderr, "[vtx-slow] %u:", tot);
                for (int a = 0; a < 2; a++) for (int b = 0; b < 3; b++) for (int c = 0; c < 8; c++) for (int d = 0; d < 5; d++)
                    if (cnt[a][b][c][d]) fprintf(stderr, " m%d/md%d/t%d/n%d=%u", a, b, c, d, cnt[a][b][c][d]);
                fprintf(stderr, "\n"); } } }
    }
}

/* Packed vertex stride for this draw's state (builds s_fp if stale). */
static inline u32 vp_stride_for(const rsx_state* st)
{
    if (s_fp.gen != s_fp_gen || s_fp.st != st) fp_build(st);
    return s_vstride;
}

static int s_vector_decode = -1;
static int vtx_page_cache_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VTX_PAGE_CACHE"); on = e && e[0] == '1'; }
    return on;
}
#if defined(_MSC_VER)
#define RSX_THREAD_LOCAL __declspec(thread)
#else
#define RSX_THREAD_LOCAL _Thread_local
#endif
typedef struct {
    u32 generation;
    u32 page[16];
    const u8* base[16];
    u8 valid[16];
} VtxPageCache;
static RSX_THREAD_LOCAL VtxPageCache s_vtx_page_cache;
/* The conversion itself, given a built s_fp. The legacy main-memory page cache
 * is the caller's; VTX_PAGE_CACHE uses a thread-local entry per attribute to
 * avoid cross-stream page thrashing. */
static void vp_fetch_core(u32 vi, VPSlot* out16, u32* mpage_io, const u8** mbase_io)
{
    const int vector_decode = s_vector_decode;
    const int whole = vtx_decode_whole_on();
    const int page_cache_on = vtx_page_cache_on();
    VtxPageCache* page_cache = &s_vtx_page_cache;
    if (page_cache_on && page_cache->generation != s_fp_gen) {
        memset(page_cache->valid, 0, sizeof page_cache->valid);
        page_cache->generation = s_fp_gen;
    }
    /* Resolve the optional byte-reverse flag once per vertex, not once per attribute. */
    static int rev = -1;
    if (rev < 0) { const char* e = getenv("VTX_UB_REV"); rev = e ? atoi(e) : 0; }
    const int ub_rev = rev;
    u32 mpage = *mpage_io; const u8* mbase = *mbase_io;
    if (s_fp.use == 0xFFFFu) memcpy(out16, s_fp.konst, sizeof s_fp.konst);
    else for (int j = 0; j < s_fp.kn; j++) out16[s_fp.kpos[j]] = s_fp.konst[s_fp.kidx[j]];
    for (int j = 0; j < s_fp.cnt; j++) {
        const FPAttr* f = &s_fp.at[j];
        u32 ei;
        if (f->mode == 0) ei = vi;
        else if (f->freq == 1) ei = f->mode == 1 ? 0 : vi;
        else ei = f->mode == 1 ? vi % f->freq : vi / f->freq;
        const u32 off = f->off + ei * f->stride;
        const u8* p;
        if (!f->main) p = f->lbase + off;
        else {
            if (page_cache_on) {
                const u32 attr_page = off >> 20;
                if (!page_cache->valid[j] || page_cache->page[j] != attr_page) {
                    page_cache->page[j] = attr_page;
                    page_cache->base[j] = vm_base + cellGcmResolveLocated(0, off & ~0xFFFFFu);
                    page_cache->valid[j] = 1;
                }
                p = page_cache->base[j] + (off & 0xFFFFFu);
            } else {
                if ((off >> 20) != mpage) {
                    mpage = off >> 20;
                    mbase = vm_base + cellGcmResolveLocated(0, off & ~0xFFFFFu);
                }
                p = mbase + (off & 0xFFFFFu);
            }
        }
        float* o = out16[f->idx].v;
        const u32 n = f->n;
        /* VTX_UB_REV=1 (experiment): a 4-component ubyte array read as one
         * big-endian word, i.e. components in reverse byte order. */
        if (ub_rev && f->type == 4 && n == 4) {
            o[0] = p[3] / 255.0f; o[1] = p[2] / 255.0f; o[2] = p[1] / 255.0f; o[3] = p[0] / 255.0f;
            continue;
        }
        if(f->gpu_normal) { rsx_gpu_normal_pack(fp_be32(p),o); continue; }
        if (whole) {
            if (rsx_vertex_decode_whole(f->type, p, n, s_fp.konst[f->kidx].v, o)) continue;
        } else if (vector_decode && rsx_vertex_decode_simd(f->type, p, n, o)) continue;
        switch (f->type) {
        case 2: for (u32 k = 0; k < n; k++) o[k] = fp_bef(p + k * 4); break;
        case 3: for (u32 k = 0; k < n; k++) o[k] = fp_half(p + k * 2); break;
        case 4: for (u32 k = 0; k < n; k++) o[k] = p[k] / 255.0f; break;
        case 1: for (u32 k = 0; k < n; k++) o[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]) / 32767.0f; break;
        case 5: for (u32 k = 0; k < n; k++) o[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]); break;
        case 6: { const u32 w = fp_be32(p);
            s32 x = (s32)(w & 0x7FF);          if (x & 0x400) x -= 0x800;
            s32 y = (s32)((w >> 11) & 0x7FF); if (y & 0x400) y -= 0x800;
            s32 z = (s32)((w >> 22) & 0x3FF); if (z & 0x200) z -= 0x400;
            o[0] = (float)x / 1023.0f; o[1] = (float)y / 1023.0f; o[2] = (float)z / 511.0f; o[3] = 1.0f; } break;
        case 7: for (u32 k = 0; k < n; k++) o[k] = (float)p[k]; break;
        default: for (u32 k = 0; k < n; k++) o[k] = fp_bef(p + k * 4); break;
        }
    }
    *mpage_io = mpage; *mbase_io = mbase;
}

/* vp_fetch_core for the plain indexed loop: whole decode on, VTX_UB_REV off,
 * page-cache generation already reset by the caller (once per draw). Local
 * mode-0 attributes skip the divisor and main-memory branches. Same results
 * as vp_fetch_core. VTX_FETCH_PLAIN=0 goes back to it. */
static int vtx_fetch_plain_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VTX_FETCH_PLAIN"); const char* r = getenv("VTX_UB_REV");
        on = !(e && e[0] == '0') && !(r && atoi(r)) && vtx_decode_whole_on(); }
    return on;
}
static __declspec(noinline) void vp_fetch_attr_slow(const FPAttr* f, int j, u32 vi, float* o, int pc_on)
{
    u32 ei;
    if (f->mode == 0) ei = vi;
    else if (f->freq == 1) ei = f->mode == 1 ? 0 : vi;
    else ei = f->mode == 1 ? vi % f->freq : vi / f->freq;
    const u32 off = f->off + ei * f->stride;
    const u8* p;
    if (!f->main) p = f->lbase + off;
    else if (pc_on) {
        VtxPageCache* pc = &s_vtx_page_cache; const u32 pg = off >> 20;
        if (!pc->valid[j] || pc->page[j] != pg) {
            pc->page[j] = pg; pc->base[j] = vm_base + cellGcmResolveLocated(0, off & ~0xFFFFFu); pc->valid[j] = 1; }
        p = pc->base[j] + (off & 0xFFFFFu);
    } else {
        if ((off >> 20) != s_fp.mpage) { s_fp.mpage = off >> 20; s_fp.mbase = vm_base + cellGcmResolveLocated(0, off & ~0xFFFFFu); }
        p = s_fp.mbase + (off & 0xFFFFFu);
    }
    if (f->gpu_normal) { rsx_gpu_normal_pack(fp_be32(p), o); return; }
    if (rsx_vertex_decode_whole(f->type, p, f->n, s_fp.konst[f->kidx].v, o)) return;
    const u32 n = f->n;
    switch (f->type) {
    case 3: for (u32 k = 0; k < n; k++) o[k] = fp_half(p + k * 2); break;
    case 4: for (u32 k = 0; k < n; k++) o[k] = p[k] / 255.0f; break;
    case 1: for (u32 k = 0; k < n; k++) o[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]) / 32767.0f; break;
    case 5: for (u32 k = 0; k < n; k++) o[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]); break;
    case 7: for (u32 k = 0; k < n; k++) o[k] = (float)p[k]; break;
    default: for (u32 k = 0; k < n; k++) o[k] = fp_bef(p + k * 4); break;
    }
}
/* fast[j]: 1 = local, mode 0, not gpu_normal, n==4 (or type 6) so the whole
 * decoder takes it; everything else goes through vp_fetch_attr_slow. */
static __forceinline void vp_fetch_plain(u32 vi, VPSlot* out16, const u8* fast, int pc_on)
{
    if (s_fp.use == 0xFFFFu) memcpy(out16, s_fp.konst, sizeof s_fp.konst);
    else for (int j = 0; j < s_fp.kn; j++) out16[s_fp.kpos[j]] = s_fp.konst[s_fp.kidx[j]];
    for (int j = 0; j < s_fp.cnt; j++) {
        const FPAttr* f = &s_fp.at[j];
        float* o = out16[f->idx].v;
        if (fast[j] == 1) rsx_vertex_decode4(f->type, f->lbase + (u32)(f->off + vi * f->stride), o);
        else if (fast[j] == 2) rsx_vertex_decode_whole(f->type, f->lbase + (u32)(f->off + vi * f->stride), f->n, s_fp.konst[f->kidx].v, o);
        else if (fast[j] == 3) rsx_gpu_normal_pack(fp_be32(f->lbase + (u32)(f->off + vi * f->stride)), o);
        else if (fast[j] == 4) {
            const u32 ei = f->mode == 1 ? vi % f->freq : vi / f->freq;
            const u8* p = f->lbase + (u32)(f->off + ei * f->stride);
            if (!rsx_vertex_decode_whole(f->type, p, f->n, s_fp.konst[f->kidx].v, o)) {
                if (f->type == 2 && f->n == 1) { o[0] = fp_bef(p); memcpy(o + 1, s_fp.konst[f->kidx].v + 1, 12); }
                else vp_fetch_attr_slow(f, j, vi, o, pc_on);
            }
        }
        else if (fast[j] >= 5 && pc_on) {
            /* VTX_MAIN_FAST: main-memory mode-0 array, inline page-cache lookup. */
            const u32 off = f->off + vi * f->stride; const u32 pg = off >> 20;
            VtxPageCache* pc = &s_vtx_page_cache;
            if (!pc->valid[j] || pc->page[j] != pg) {
                pc->page[j] = pg; pc->base[j] = vm_base + cellGcmResolveLocated(0, off & ~0xFFFFFu); pc->valid[j] = 1; }
            const u8* p = pc->base[j] + (off & 0xFFFFFu);
            if (fast[j] == 5) rsx_vertex_decode4(f->type, p, o);
            else if (!rsx_vertex_decode_whole(f->type, p, f->n, s_fp.konst[f->kidx].v, o)) vp_fetch_attr_slow(f, j, vi, o, pc_on);
        }
        else vp_fetch_attr_slow(f, j, vi, o, pc_on);
    }
}

static void read_vp_vertex_fast(const rsx_state* state, u32 vi, VPSlot* out16)
{
    if (s_vector_decode < 0) { const char* e = getenv("VTX_DECODE_SIMD"); s_vector_decode = !(e && e[0] == '0'); }
    if (s_fp.gen != s_fp_gen || s_fp.st != state) fp_build(state);
    if (vtx_fetch_plain_on()) {
        const int pc_on = vtx_page_cache_on();
        if (pc_on && s_vtx_page_cache.generation != s_fp_gen) {
            memset(s_vtx_page_cache.valid, 0, sizeof s_vtx_page_cache.valid); s_vtx_page_cache.generation = s_fp_gen; }
        vp_fetch_plain(vi, out16, s_fp.fast, pc_on);
        return;
    }
    vp_fetch_core(vi, out16, &s_fp.mpage, &s_fp.mbase);
}

/* VTX_CACHE capture cursor: while set, read_vp_vertex also copies each
 * packed vertex here (cached RAM; the upload heap is never read back). */
static u8* s_vc_cap; static u8* s_vc_cap_end; static int s_vc_bad;
/* No read_vp_vertex option that changes or observes a conversion is set
 * (VTX_IX_FAST=0 forces the general path). */
static int rv_plain_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* stg = getenv("VTX_STAGE"); const char* f = getenv("VTX_IX_FAST");
        on = !(f && f[0] == '0') && !(stg && stg[0] == '0') && !getenv("VTX_FETCH_SLOW") &&
             !getenv("VTX_FETCH_CHECK") && !getenv("VTX_POS");
    }
    return on;
}
static void read_vp_vertex(const rsx_state* state, u32 vi, VPSlot* out16)
{
    if (s_vs_on > 0) s_vs.conv++;
    static int slow = -1;
    if (slow < 0) slow = getenv("VTX_FETCH_SLOW") ? 1 : 0;
    if (!slow) {
        /* Keep partial writes and the constant/array ordering in cached RAM;
         * copy the packed vertex to the upload heap in one forward pass.
         * On by default (measured faster in races); VTX_STAGE=0 writes direct. */
        static int stage = -1;
        if (stage < 0) { const char* e = getenv("VTX_STAGE"); stage = !(e && e[0] == '0'); }
        if (stage) {
            VPSlot packed[16];
            read_vp_vertex_fast(state, vi, packed);
            if (s_vr_on > 0) vr_vertex(packed, s_vn);
            vps_copy(out16, packed, s_vn);
            if (s_vc_cap) { if (s_vc_cap + s_vstride <= s_vc_cap_end) { memcpy(s_vc_cap, packed, s_vstride); s_vc_cap += s_vstride; } else s_vc_bad = 1; }
        } else { read_vp_vertex_fast(state, vi, out16); if (s_vc_cap) s_vc_bad = 1; }
        /* VTX_FETCH_CHECK=1: also run rsx_fetch_attrib and count vertices that differ. */
        { static int chk = -1; if (chk < 0) chk = getenv("VTX_FETCH_CHECK") ? 1 : 0;
          if (chk) { static unsigned long long nv, bad; VPSlot ref[16];
            for (int i = 0; i < 16; i++) rsx_fetch_attrib(state, i, vi, ref[i].v);
            int differs = 0;
            for (int i = 0; i < 16; i++) if (s_fp.use & (1u << i))
                { VPSlot actual=out16[s_vpos[i]];
                  if(gpu_normal_on() && state->vertex_attribs[i].enabled && state->vertex_attribs[i].stride && state->vertex_attribs[i].type==6 && vp_get_vs(state)>=0) {
                      u32 w=(u32)actual.v[0] | ((u32)actual.v[1]<<16);u8 be[4]={(u8)(w>>24),(u8)(w>>16),(u8)(w>>8),(u8)w};
                      rsx_vertex_decode4(6,be,actual.v);
                  }
                  if (memcmp(ref[i].v, actual.v, sizeof ref[i])) { differs = 1; break; } }
            nv++; if (differs) bad++;
            if ((nv & 0xFFFFF) == 0)
                fprintf(stderr, "[vtx-fetch-check] %llu vertices, %llu mismatches\n", nv, bad); } }
        static int pos = -1; if (pos < 0) pos = getenv("VTX_POS") ? 1 : 0;
        if (pos) rsx_vtx_pos_dbg(state, out16[0].v, 4);
        return;
    }
    for (int i = 0; i < 16; i++) {
        rsx_fetch_attrib(state, i, vi, out16[i].v);
        if (i == 0) {
            const rsx_vertex_attrib* a = &state->vertex_attribs[0];
            u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
            rsx_vtx_pos_dbg(state, out16[0].v, n);
        }
    }
}

/* VTX_PLAIN4 (default on, =0 disables): when every array is a plain local
 * kind (1..3), the constant slots are written once per draw into a persistent
 * staging buffer and each vertex only decodes its arrays over it. Each decode
 * writes all four lanes of its slot, so nothing stale survives between vertices. */
typedef struct { const u8* base; u32 stride; u8 idx, kind, type, n; const float* tail; } VP4Attr;
static struct { int on, na; VP4Attr a[16]; VPSlot buf[16]; } t_p4;
static void vp_plain4_setup(int fplain, const u8* ffast)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("VTX_PLAIN4"); en = !(e && e[0] == '0'); }
    t_p4.on = 0;
    if (!en || !fplain) return;
    for (int j = 0; j < s_fp.cnt; j++) if (ffast[j] < 1 || ffast[j] > 3) return;
    memset(t_p4.buf, 0, sizeof t_p4.buf);
    if (s_fp.use == 0xFFFFu) memcpy(t_p4.buf, s_fp.konst, sizeof s_fp.konst);
    else for (int j = 0; j < s_fp.kn; j++) t_p4.buf[s_fp.kpos[j]] = s_fp.konst[s_fp.kidx[j]];
    for (int j = 0; j < s_fp.cnt; j++) {
        const FPAttr* f = &s_fp.at[j]; VP4Attr* a = &t_p4.a[j];
        a->base = f->lbase + f->off; a->stride = f->stride; a->idx = f->idx; a->kind = ffast[j];
        a->type = f->type; a->n = f->n; a->tail = s_fp.konst[f->kidx].v;
    }
    t_p4.na = s_fp.cnt; t_p4.on = 1;
}

/* Per-draw setup for converting vertices without read_vp_vertex's per-vertex
 * checks. Returns 0 when a debug/stat/capture hook needs the general path.
 * VTX_PLAIN3=0 disables it. */
static int vp_plain_setup(const rsx_state* state, u8 ffast[16], int* fplain, int* pc_on)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("VTX_PLAIN3"); en = !(e && e[0] == '0'); }
    t_p4.on = 0;
    if (!en || !rv_plain_on() || s_vr_on > 0 || s_vs_on > 0 || s_vc_cap) return 0;
    if (s_vector_decode < 0) { const char* e = getenv("VTX_DECODE_SIMD"); s_vector_decode = !(e && e[0] == '0'); }
    vp_stride_for(state);
    *fplain = vtx_fetch_plain_on(); *pc_on = vtx_page_cache_on();
    memset(ffast, 0, 16);
    if (*fplain) {
        if (*pc_on && s_vtx_page_cache.generation != s_fp_gen) {
            memset(s_vtx_page_cache.valid, 0, sizeof s_vtx_page_cache.valid); s_vtx_page_cache.generation = s_fp_gen; }
        for (int j = 0; j < s_fp.cnt; j++) { const FPAttr* f = &s_fp.at[j];
            ffast[j] = vp_fast_kind(f); }
    }
    vp_plain4_setup(*fplain, ffast);
    return 1;
}
static __forceinline void vp_plain_vertex(u32 vi, float* dst, const u8* ffast, int fplain, int pc_on, u32 vn)
{
    VPSlot packed[16];
    if (t_p4.on) {
        /* VTX_PLAIN4: constants were placed once per draw; each vertex only
         * decodes its arrays into the persistent staging buffer. */
        VPSlot* const pb = t_p4.buf;
        const int na = t_p4.na;
        for (int j = 0; j < na; j++) {
            const VP4Attr* a = &t_p4.a[j];
            const u8* p = a->base + (u32)(vi * a->stride);
            float* o = pb[a->idx].v;
            if (a->kind == 1) rsx_vertex_decode4(a->type, p, o);
            else if (a->kind == 2) rsx_vertex_decode_whole(a->type, p, a->n, a->tail, o);
            else rsx_gpu_normal_pack(fp_be32(p), o);
        }
        const float* src = pb[0].v;
        for (u32 s = 0; s < vn; s++) _mm_storeu_ps(dst + s * 4, _mm_loadu_ps(src + s * 4));
        return;
    }
    if (fplain) vp_fetch_plain(vi, packed, ffast, pc_on); else vp_fetch_core(vi, packed, &s_fp.mpage, &s_fp.mbase);
    const float* src = packed[0].v;
    for (u32 s = 0; s < vn; s++) _mm_storeu_ps(dst + s * 4, _mm_loadu_ps(src + s * 4));
}

/* VTX_PAR=K: the indexed paths collect each draw's new (index, slot) pairs and
 * convert them on the drain thread plus K helper threads once the draw is
 * accepted. s_fp is read-only meanwhile; each thread keeps its own page cache.
 * The claim word packs job (16 bits), total (24) and next (24). */
typedef struct { u32 ix, slot; } PVJob;
static PVJob* s_pv; static u32 s_pv_n, s_pv_cap;
static int s_vpar = -1, s_pv_min = 512;
static VPSlot* s_pv_vb; static u32 s_pv_vn;
static unsigned long long s_pv_claim; static u32 s_pv_done, s_pv_job;
static long s_pv_sleepers; static HANDLE s_pv_sem; static int s_pv_started;
#define PV_CHUNK 128u
static void pv_run(u32* mpage, const u8** mbase)
{
    for (;;) {
        unsigned long long c = __atomic_load_n(&s_pv_claim, __ATOMIC_ACQUIRE);
        const u32 total = (u32)(c >> 24) & 0xFFFFFFu, next = (u32)c & 0xFFFFFFu;
        if (next >= total) return;
        const u32 end = next + PV_CHUNK < total ? next + PV_CHUNK : total;
        const unsigned long long nc = (c & ~0xFFFFFFull) | end;
        if (!__atomic_compare_exchange_n(&s_pv_claim, &c, nc, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        const PVJob* jb = s_pv; VPSlot* vb = s_pv_vb; const u32 vn = s_pv_vn;
        for (u32 i = next; i < end; i++) vp_fetch_core(jb[i].ix, &vb[(u64)jb[i].slot * vn], mpage, mbase);
        __atomic_fetch_add(&s_pv_done, end - next, __ATOMIC_RELEASE);
    }
}
static int pv_has_work(void)
{
    const unsigned long long c = __atomic_load_n(&s_pv_claim, __ATOMIC_ACQUIRE);
    return ((u32)c & 0xFFFFFFu) < ((u32)(c >> 24) & 0xFFFFFFu);
}
static DWORD WINAPI pv_worker(LPVOID arg)
{
    ps3_thread_name("rsx vtx");
    (void)arg;
    u32 mpage = 0xFFFFFFFFu; const u8* mbase = NULL;
    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f);
    const long long spin = f.QuadPart / 50000;   /* ~20 us */
    for (;;) {
        pv_run(&mpage, &mbase);
        QueryPerformanceCounter(&t0);
        int got = 0;
        for (;;) {
            for (int i = 0; i < 64; i++) { if (pv_has_work()) { got = 1; break; } YieldProcessor(); }
            if (got) break;
            QueryPerformanceCounter(&t); if (t.QuadPart - t0.QuadPart > spin) break;
        }
        if (got) continue;
        __atomic_fetch_add(&s_pv_sleepers, 1, __ATOMIC_SEQ_CST);
        if (pv_has_work()) {
            long v = __atomic_load_n(&s_pv_sleepers, __ATOMIC_SEQ_CST);
            while (v > 0 && !__atomic_compare_exchange_n(&s_pv_sleepers, &v, v - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
            continue;   /* a token may be left in the semaphore: one spurious wake */
        }
        WaitForSingleObject(s_pv_sem, INFINITE);
    }
    return 0;
}
static void pv_end_hook(void);
static int vpar_mode(const rsx_state* state)
{
    if (s_vpar < 0) {
        const char* e = getenv("VTX_PAR"); s_vpar = e ? atoi(e) : 0;
        if (s_vpar > 16) s_vpar = 16;
        const char* m = getenv("VTX_PAR_MIN"); if (m) s_pv_min = atoi(m);
        if (getenv("VTX_FETCH_SLOW") || getenv("VTX_FETCH_CHECK") || getenv("VTX_POS")) s_vpar = 0;
        { const char* g = getenv("VTX_STAGE"); if (!(g && g[0] == '0')) s_vpar = 0; }
        if (s_vpar < 0) s_vpar = 0;
        if (s_vpar) { extern void (*rsx_draw_end_hook)(void); rsx_draw_end_hook = pv_end_hook;
            fprintf(stderr, "[vtx-par] %d helper threads, min batch %d%c", s_vpar, s_pv_min, 10); }
    }
    if (!s_vpar) return 0;
    if (s_vector_decode < 0) { const char* e = getenv("VTX_DECODE_SIMD"); s_vector_decode = !(e && e[0] == '0'); }
    vp_stride_for(state);   /* s_fp current before anything is collected */
    return 1;
}
static inline void pv_push(u32 ix, u32 slot)
{
    if (s_pv_n == s_pv_cap) {
        const u32 nc = s_pv_cap ? s_pv_cap * 2 : 65536;
        PVJob* np = (PVJob*)realloc(s_pv, (size_t)nc * sizeof(PVJob));
        if (!np) abort();
        s_pv = np; s_pv_cap = nc;
    }
    s_pv[s_pv_n].ix = ix; s_pv[s_pv_n].slot = slot; s_pv_n++;
}
static inline void vs_hist(u32 m)
{
    if (s_vs_on > 0 && m)
        s_vs.hist[m < 64 ? 0 : m < 256 ? 1 : m < 512 ? 2 : m < 2048 ? 3 : m < 8192 ? 4 : 5] += m;
}
/* Pending conversions span a whole indexed run: one draw arrives as a chain of
 * DRAW_INDEX_ARRAY words of <=256 indices each, so per-call batches never
 * reached the pool. They are converted at END (rsx_draw_end_hook), when a new
 * run starts, before any batch submit, and on an abandoned call (its earlier
 * calls stay published). s_fp is unchanged within one BEGIN/END. */
static VPSlot* s_pv_base; static u32 s_pv_epoch, s_pv_commit;
static void pv_flush(VPSlot* vb)
{
    const u32 total = s_pv_n; s_pv_n = 0; s_pv_commit = 0;
    if (!total) return;
    vs_hist(total);
    if (s_vs_on > 0) s_vs.conv += total;
    if (total < (u32)s_pv_min || total > 0xFFFFFFu) {
        for (u32 i = 0; i < total; i++) vp_fetch_core(s_pv[i].ix, &vb[(u64)s_pv[i].slot * s_vn], &s_fp.mpage, &s_fp.mbase);
        return;
    }
    if (!s_pv_started) {
        s_pv_sem = CreateSemaphoreA(NULL, 0, 1 << 30, NULL);
        for (int i = 0; i < s_vpar; i++) { HANDLE h = CreateThread(NULL, 0, pv_worker, NULL, 0, NULL); if (h) CloseHandle(h); }
        s_pv_started = 1;
    }
    if (s_vs_on > 0) s_vs.par += total;
    s_pv_vb = vb; s_pv_vn = s_vn;
    __atomic_store_n(&s_pv_done, 0, __ATOMIC_RELAXED);
    s_pv_job = (s_pv_job + 1) & 0xFFFFu;
    __atomic_store_n(&s_pv_claim, ((unsigned long long)s_pv_job << 48) | ((unsigned long long)total << 24), __ATOMIC_SEQ_CST);
    const long k = __atomic_exchange_n(&s_pv_sleepers, 0, __ATOMIC_SEQ_CST);
    if (k > 0) ReleaseSemaphore(s_pv_sem, k, NULL);
    pv_run(&s_fp.mpage, &s_fp.mbase);
    while (__atomic_load_n(&s_pv_done, __ATOMIC_ACQUIRE) != total) YieldProcessor();
    { static int chk = -1; if (chk < 0) chk = getenv("VTX_PAR_CHECK") ? 1 : 0;
      if (chk) { static unsigned long long nv, bad; VPSlot ref[16];
        for (u32 i = 0; i < total; i++) {
            vp_fetch_core(s_pv[i].ix, ref, &s_fp.mpage, &s_fp.mbase);
            nv++; if (memcmp(ref, &vb[(u64)s_pv[i].slot * s_vn], sizeof(VPSlot) * s_vn)) bad++;
        }
        static double last; const double now = (double)GetTickCount64();
        if (now - last > 5000) { last = now; fprintf(stderr, "[vtx-par-check] %llu vertices, %llu mismatches%c", nv, bad, 10); } } }
}
static void pv_flush_pending(void) { if (s_pv_n) pv_flush(s_pv_base); }
static void pv_end_hook(void) { if (s_pv_n) pv_flush(s_pv_base); }
/* Start of an ix upload call: a fresh run converts what the last one left. */
static inline void pv_begin_call(int par, int cont, VPSlot* vb, const rsx_state* st)
{
    if (!par) return;
    if (!cont) pv_flush_pending();
    s_pv_base = vb; s_pv_epoch = st->begin_epoch; s_pv_commit = s_pv_n;
}
/* An abandoned call: drop its own pairs, convert the run's earlier ones. */
static inline void pv_abort_call(int par)
{
    if (!par) return;
    s_pv_n = s_pv_commit;
    pv_flush_pending();
}

/* Per-draw vertex cache for the paths that expand one guest vertex into
 * several output vertices: indexed lists (shared vertices), strips and fans
 * (each vertex in up to three triangles) and indexed quads. Fetching all 16
 * attributes of a vertex costs far more than copying its 256 converted bytes,
 * and God of War HD's gameplay frames expand ~370k vertices through these
 * paths; converting each one every time it was referenced was a third of the
 * frame. Direct-mapped on the low index bits (meshes reference nearby
 * indices), and dropped at every draw because attribute state and the guest
 * arrays may change between draws. VTX_NOCACHE=1 disables it. */
#define VC_BITS 13
#define VC_N (1u << VC_BITS)
static VPSlot (*s_vc)[16];
static u32 s_vc_tag[VC_N], s_vc_gen[VC_N], s_vc_cur;

static void vc_begin_draw(void)
{
    static int on = -1;
    if (on < 0) on = getenv("VTX_NOCACHE") ? 0 : 1;
    if (!on) return;
    if (!s_vc) s_vc = malloc(sizeof(*s_vc) * VC_N);
    if (++s_vc_cur == 0) { memset(s_vc_gen, 0, sizeof s_vc_gen); s_vc_cur = 1; }
}

static void read_vp_vertex_cached(const rsx_state* state, u32 vi, VPSlot* out16)
{
    if (!s_vc || !s_vc_cur) { read_vp_vertex(state, vi, out16); return; }
    u32 h = vi & (VC_N - 1);
    if (s_vc_gen[h] != s_vc_cur || s_vc_tag[h] != vi) {
        read_vp_vertex(state, vi, s_vc[h]);
        s_vc_gen[h] = s_vc_cur;
        s_vc_tag[h] = vi;
    }
    vps_copy(out16, s_vc[h], s_vn);   /* packed: the slots read_vp_vertex filled */
    /* VTX_CACHE_CHECK=1: also refetch on every lookup and count differences
     * (validation for a new title; the refetch costs what the cache saves). */
    { static int chk = -1; if (chk < 0) chk = getenv("VTX_CACHE_CHECK") ? 1 : 0;
      if (chk) { static unsigned long long hits, bad; VPSlot fresh[16];
        read_vp_vertex(state, vi, fresh); hits++;
        if (memcmp(fresh, s_vc[h], sizeof(VPSlot) * s_vn)) bad++;
        if ((hits & 0xFFFFF) == 0)
            fprintf(stderr, "[vtx-cache-check] %llu lookups, %llu mismatches\n", hits, bad); } }
}

/* VTX_POS=<N>: print the first fetched position of the first N draws. A guest
 * vertex array that resolves to the wrong memory reads as garbage/denormals, and
 * that is indistinguishable from "the shader is wrong" without seeing the input. */
void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n)
{
    static int cap = -1, seen = 0;
    if (cap < 0) { const char* e = getenv("VTX_POS"); cap = e ? atoi(e) : 0; }
    if (!cap || seen >= cap) return;
    seen++;
    const rsx_vertex_attrib* a = &state->vertex_attribs[0];
    fprintf(stderr, "[VTXPOS] a0 off=0x%X stride=%u size=%u type=%u -> (%g, %g, %g, %g)\n",
            a->offset, a->stride, a->size, a->type,
            v[0], v[1], v[2], v[3]);   /* all four: masking by `size` hid whether w survived */
}

static u32 s_vpa_first = 0, s_vpa_count = 0, s_vpa_prim = 0;   /* set by the ix path for VP_ATTRS_VC */
static void vp_attrs_dbg(const rsx_state* state)
{
    if (!env_on("VP_ATTRS", &s_env_vp_attrs)) return;
    /* VP_ATTRS_VC=<n>: only indexed draws of exactly n indices; dump every
     * vertex they reference (raw stride bytes), up to 12 draws. */
    { static const char* e = (const char*)1; static u32 wvc = 0; static int nd = 0;
      if (e == (const char*)1) { e = getenv("VP_ATTRS_VC"); wvc = e ? (u32)strtoul(e, NULL, 0) : 0; }
      if (wvc) {
        const u32 cnt = s_vpa_count; s_vpa_count = 0;
        if (!cnt || cnt > wvc) return;
        { const char* f = getenv("VP_ATTRS_FP"); u32 w = f ? (u32)strtoul(f, NULL, 0) : 0;
          if (w && state->shader_program != w) return; }
        if (nd >= 12) return; nd++;
        extern uint8_t* vm_base; extern u32 cellGcmResolveLocated(int, u32);
        const int local = ((state->index_array_dma & 0xF) == 0);
        const u8* ip = vm_base + cellGcmResolveLocated(local, state->index_array_offset);
        const int sixteen = (((state->index_array_dma >> 4) & 0xF) == 1);
        fprintf(stderr, "[VPVC] draw %d fp=0x%X prim=%u first=%u count=%u idx16=%d%c", nd, state->shader_program, s_vpa_prim,
                s_vpa_first, cnt, sixteen, 10);
        for (int i = 0; i < 16; i++) { const rsx_vertex_attrib* a = &state->vertex_attribs[i];
          if (a->enabled) fprintf(stderr, "[VPVC]  a%d off=0x%X stride=%u size=%u type=%u freq=%u mod=%u%c", i, a->offset, a->stride, a->size, a->type, a->frequency, (state->frequency_divider_op >> i) & 1u, 10); }
        for (u32 k = 0; k < cnt && k < 12; k++) {
          const u32 ii = s_vpa_first + k;
          u32 ix = (s_vpa_prim & 0x100) ? ii : sixteen ? (u32)((ip[ii*2] << 8) | ip[ii*2+1])
                           : (u32)((ip[ii*4] << 24) | (ip[ii*4+1] << 16) | (ip[ii*4+2] << 8) | ip[ii*4+3]);
          char line[512]; int o = snprintf(line, sizeof line, "[VPVC]  i%u v%u", k, ix);
          for (int ai = 0; ai < 16; ai++) { const rsx_vertex_attrib* a = &state->vertex_attribs[ai];
            if (!a->enabled || !a->stride) continue;
            u32 eix = ix; if (a->frequency > 1 || (a->frequency == 1 && ((state->frequency_divider_op >> ai) & 1u))) eix = ((state->frequency_divider_op >> ai) & 1u) ? ix % a->frequency : ix / a->frequency;
            const u32 aoff = (a->offset & 0x7FFFFFFFu) + eix * a->stride;
            const u8* q = vm_base + cellGcmResolveLocated((a->offset & 0x80000000u) ? 0 : 1, aoff);
            const int nb = a->type == 2 ? 4 * a->size : a->type == 3 ? 2 * a->size : 4;
            o += snprintf(line + o, sizeof line - o, " a%d:", ai);
            for (int b = 0; b < nb && o < (int)sizeof line - 4; b++) o += snprintf(line + o, sizeof line - o, "%02X", q[b]);
            if (a->type == 2) o += snprintf(line + o, sizeof line - o, "(%g,%g,%g)", rsx_rd_bef(q), rsx_rd_bef(q+4), rsx_rd_bef(q+8));
          }
          fprintf(stderr, "%s%c", line, 10);
        }
        return; } }
    /* VP_ATTRS_FP=<hex shader_program>: dump only the draws that use one
     * fragment program. Without it the first six draws are whatever the frame
     * happens to start with, which is never the mesh being investigated. */
    { static const char* e = (const char*)1; static u32 want = 0;
      if (e == (const char*)1) { e = getenv("VP_ATTRS_FP");
          want = e ? (u32)strtoul(e, NULL, 0) : 0; }
      if (want && (!state || state->shader_program != want)) return; }
    /* VP_ATTRS_RAW=<n>: per distinct attribute-0 buffer (24 max), the first n
     * vertices' raw stride bytes plus attribute 3 decoded as ubyte4. */
    { static int nraw = -1; static u32 seenb[24]; static int nb = 0;
      if (nraw < 0) { const char* e = getenv("VP_ATTRS_RAW"); nraw = e ? atoi(e) : 0; }
      const rsx_vertex_attrib* a0 = &state->vertex_attribs[0];
      const rsx_vertex_attrib* a3 = &state->vertex_attribs[3];
      if (nraw > 0 && a0->enabled && a0->stride && nb < 24) {
        int dup = 0; for (int i = 0; i < nb; i++) if (seenb[i] == a0->offset) dup = 1;
        if (!dup) { seenb[nb++] = a0->offset;
          extern uint8_t* vm_base; extern u32 cellGcmResolveLocated(int, u32);
          fprintf(stderr, "[VPRAW] fp=0x%X a0off=0x%X stride=%u a3(en=%d off=0x%X type=%u size=%u) first=%u count=%u%c",
                  state->shader_program, a0->offset, a0->stride, a3->enabled, a3->offset, a3->type, a3->size,
                  s_vpa_first, s_vpa_count, 10);
          for (int v = 0; v < nraw; v++) {
            u32 aoff = (a0->offset & 0x7FFFFFFFu) + (u32)v * a0->stride;
            const u8* q = vm_base + ((a0->offset & 0x80000000u) ? cellGcmResolveLocated(0, aoff) : cellGcmResolveLocated(1, aoff));
            char line[256]; int L = 0;
            for (u32 b = 0; b < a0->stride && b < 48 && L < 240; b++) L += snprintf(line + L, sizeof line - L, "%02X%s", q[b], (b & 3) == 3 ? " " : "");
            u32 coff = (a3->offset & 0x7FFFFFFFu) + (u32)v * a3->stride;
            const u8* c = vm_base + ((a3->offset & 0x80000000u) ? cellGcmResolveLocated(0, coff) : cellGcmResolveLocated(1, coff));
            fprintf(stderr, "[VPRAW]  v%d %s col=(%u %u %u %u)%c", v, line, c[0], c[1], c[2], c[3], 10);
          } } } }
    /* Dedupe by the set of enabled attributes rather than printing the first
     * few draws: one fragment program can be used by meshes with different
     * vertex layouts, and a mesh missing an attribute takes the constant
     * register instead -- which is exactly the case worth seeing. */
    { u32 mask = 0;
      for (int i = 0; i < 16; i++) if (state->vertex_attribs[i].enabled) mask |= 1u << i;
      static u32 seen[16]; static int ns = 0;
      for (int i = 0; i < ns; i++) if (seen[i] == mask) return;
      if (ns >= 16) return;
      seen[ns++] = mask; }
    fprintf(stderr, "[VPATTR] --- fp=0x%X vs=%d ---%c", state->shader_program, vp_get_vs(state), 10);
    fprintf(stderr, "[VPATTR] divider_op=0x%08X\n", state->frequency_divider_op);
    /* The program this draw really runs: decompile it here and write
     * vp_fp<fp>.hlsl, since vs indices are creation order and differ per run. */
    { extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
      extern u32 rsx_vp_program_size_instrs(const u8*, u32);
      u32 vstart = state->transform_program_start * 16u;
      if (vstart >= state->vp_ucode_bytes) vstart = 0;
      const u8* vuc = state->vp_ucode + vstart; u32 vlen = state->vp_ucode_bytes - vstart;
      const u32 ins = rsx_vp_program_size_instrs(vuc, vlen); if (ins) vlen = ins * 16u;
      static char h[262144]; const int ni = rsx_vp_decompile(vuc, vlen, h, sizeof h);
      fprintf(stderr, "[VPATTR] vp start=%u instrs=%u ucode_bytes=%u decompiled=%d\n",
              state->transform_program_start, ins, state->vp_ucode_bytes, ni);
      char pn[48]; snprintf(pn, sizeof pn, "vp_fp%08X.hlsl", state->shader_program);
      FILE* f = ni > 0 ? fopen(pn, "w") : NULL;
      if (f) { fprintf(f, "/* start=%u %d instrs */%s", state->transform_program_start, ni, h); fclose(f); } }
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &state->vertex_attribs[i];
        if (a->enabled) fprintf(stderr, "[VPATTR] a%d off=0x%X stride=%u size=%u type=%u freq=%u fmt=0x%08X\n",
                                i, a->offset, a->stride, a->size, a->type, a->frequency, a->format);
    }
    /* VP_ATTRS_INST=1: raw bytes of the first 4 elements of every enabled
     * attribute >= 8 (per-instance data), read big-endian as floats. */
    { const char* e = getenv("VP_ATTRS_INST"); if (e && atoi(e)) {
      extern uint8_t* vm_base; extern u32 cellGcmResolveLocated(int, u32);
      for (int ai = 0; ai < 16; ai++) { if (ai > 0 && ai < 8) continue; const rsx_vertex_attrib* a = &state->vertex_attribs[ai];
        if (!a->enabled || !a->stride) continue;
        for (int v = 0; v < (ai ? 4 : 36); v++) {
          u32 aoff = (a->offset & 0x7FFFFFFFu) + (u32)v * a->stride;
          const u8* q = vm_base + ((a->offset & 0x80000000u) ? cellGcmResolveLocated(0, aoff) : cellGcmResolveLocated(1, aoff));
          fprintf(stderr, "[VPINST] a%d[%d] %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X f=(%g %g %g %g)%c",
                  ai, v, q[0],q[1],q[2],q[3],q[4],q[5],q[6],q[7],q[8],q[9],q[10],q[11],q[12],q[13],q[14],q[15],
                  rsx_rd_bef(q), rsx_rd_bef(q+4), rsx_rd_bef(q+8), rsx_rd_bef(q+12), 10); } } } }
    /* VP_ATTRS_DUMP=<attr>:<n>: read n entries of that attribute straight out of
     * guest memory. Answers "did the guest write these values, or did our fetch
     * mangle them" without inferring it from the rendered image. */
    { const char* e = getenv("VP_ATTRS_DUMP"); if (!e) return;
      int ai = 0, cnt = 8; sscanf(e, "%d:%d", &ai, &cnt);
      const rsx_vertex_attrib* a = &state->vertex_attribs[ai];
      if (!a->enabled || !a->stride) return;
      extern uint8_t* vm_base;
      extern u32 cellGcmResolveLocated(int, u32);
      u32 nbad = 0, nzero = 0;
      for (int v = 0; v < cnt; v++) {
          u32 aoff = (a->offset & 0x7FFFFFFFu) + (u32)v * a->stride;
          const u8* q = vm_base + ((a->offset & 0x80000000u)
                        ? cellGcmResolveLocated(0, aoff) : cellGcmResolveLocated(1, aoff));
          /* Also read the same offset through the OTHER context-DMA. An array
           * the guest put in main memory but whose offset we resolve as LOCAL
           * reads as untouched VRAM, i.e. all zeros -- indistinguishable from
           * "the producer never ran". */
          if (v == 0) {
              u32 la = cellGcmResolveLocated(1, aoff), ma = cellGcmResolveLocated(0, aoff);
              const u8* lp = vm_base + la; const u8* mp = vm_base + ma;
              const u8* rp = vm_base + (a->offset & 0x7FFFFFFFu);   /* raw, unresolved */
              fprintf(stderr, "[VPDUMP] a%d off=0x%X  LOCAL@0x%X=(%g,%g,%g)  MAIN@0x%X=(%g,%g,%g)"
                              "  RAW@0x%X=(%g,%g,%g)%c",
                      ai, aoff, la, rsx_rd_bef(lp), rsx_rd_bef(lp+4), rsx_rd_bef(lp+8),
                      ma, rsx_rd_bef(mp), rsx_rd_bef(mp+4), rsx_rd_bef(mp+8),
                      (a->offset & 0x7FFFFFFFu), rsx_rd_bef(rp), rsx_rd_bef(rp+4), rsx_rd_bef(rp+8), 10);
          }
          u32 nc = a->size ? a->size : 3; if (nc > 3) nc = 3;
          float f[3] = {0,0,0};
          for (u32 k = 0; k < nc; k++) f[k] = rsx_rd_bef(q + k * 4);
          if (v < 12)
              fprintf(stderr, "[VPDUMP] a%d[%d] = (%g, %g, %g)%c", ai, v, f[0], f[1], f[2], 10);
          int allz = 1; for (u32 k = 0; k < nc; k++) if (f[k] != 0.f) allz = 0;
          if (allz) nzero++;
          else if (f[2] < -0.9f && f[0] > -0.1f && f[0] < 0.1f) nbad++;
      }
      fprintf(stderr, "[VPDUMP] a%d over %d verts: %u zero, %u near (0,0,-1)%c",
              ai, cnt, nzero, nbad, 10);
      /* How many entries differ from the first? An all-identical position array
       * is a degenerate mesh: it rasterizes nothing, which looks the same as
       * "the draw never happened". */
      { float f0[3]; u32 o0 = (a->offset & 0x7FFFFFFFu);
        const u8* q0 = vm_base + ((a->offset & 0x80000000u)
                       ? cellGcmResolveLocated(0, o0) : cellGcmResolveLocated(1, o0));
        for (int k = 0; k < 3; k++) f0[k] = rsx_rd_bef(q0 + k * 4);
        u32 diff = 0;
        for (int v = 1; v < cnt; v++) {
            u32 ao = o0 + (u32)v * a->stride;
            const u8* q = vm_base + ((a->offset & 0x80000000u)
                          ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
            for (int k = 0; k < 3; k++)
                if (rsx_rd_bef(q + k * 4) != f0[k]) { diff++; break; }
        }
        fprintf(stderr, "[VPDUMP] a%d: %u/%d entries differ from entry 0 (%g,%g,%g)%c",
                ai, diff, cnt, f0[0], f0[1], f0[2], 10);
        /* Extent: an isosurface with little fluid is a speck, and a speck that
         * rasterizes nothing is correct, not a bug. */
        { float lo[3] = {1e30f,1e30f,1e30f}, hi[3] = {-1e30f,-1e30f,-1e30f};
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (f < lo[k]) lo[k] = f; if (f > hi[k]) hi[k] = f; } }
          u32 nnan = 0, nfin = 0;
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              int bad = 0;
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (!(f == f) || f > 1e30f || f < -1e30f) bad = 1; }
              if (bad) nnan++; else nfin++;
          }
          fprintf(stderr, "[VPDUMP] a%d extent x[%g..%g] y[%g..%g] z[%g..%g]"
                          "  finite=%u nan/inf=%u%c",
                  ai, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], nfin, nnan, 10); } } }
}

/* A0DROP=1: log draws the VP upload drops because attribute 0 is disabled. */
static void a0drop_dbg(const rsx_state* st, u32 count)
{
    static int on = -1; if (on < 0) on = getenv("A0DROP") ? 1 : 0;
    if (!on || !st) return;
    static u32 seen[64]; static int ns = 0;
    for (int i = 0; i < ns; i++) if (seen[i] == st->shader_program) return;
    if (ns < 64) seen[ns++] = st->shader_program;
    u32 en = 0; for (int i = 0; i < 16; i++) if (st->vertex_attribs[i].enabled) en |= 1u << i;
    fprintf(stderr, "[A0DROP] fp=0x%X count=%u enabled=0x%04X inmask=0x%04X a0.size=%u a0.stride=%u%c",
            st->shader_program, count, en, st->vertex_attrib_input_mask,
            st->vertex_attribs[0].size, st->vertex_attribs[0].stride, 10);
}

static u32 upload_quads_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) { a0drop_dbg(state, count); return 0; }
    vp_attrs_dbg(state);
    vp_stride_for(state);
    u32 quads = count / 4;
    u32 maxv = (u32)((VP_VB_BYTES - t_batch->vp_vb_offset) / s_vstride);
    if (quads * 6 > maxv) quads = maxv / 6;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + t_batch->vp_parity * VP_VB_BYTES + t_batch->vp_vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex(state, first + q*4 + k, c[k]);
        /* quad -> two triangles (perimeter winding) */
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) { vps_copy(&out[o*s_vn], c[idx[t]], s_vn); o++; }
        if (env_on("VTX_DUMP", &s_env_vtx_dump)) { static int _n=0; if (PS3_LOG_FIRST(_n, 4)) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) { for (u32 k = 0; k < 4; k++)
                fprintf(f, "q%02d v%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", _n, k,
                    c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                    c[k][8].v[0],c[k][8].v[1]);
              fclose(f); } } }
    }
    t_batch->vp_vb_offset += o * s_vstride;
    return o;
}

/* Straight triangle-list upload through the VP path (gcm/cube's cube draws
 * TRIANGLES, prim 5 -- no expansion needed). */
static u32 upload_tris_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) { a0drop_dbg(state, count); return 0; }
    vp_attrs_dbg(state);
    vp_stride_for(state);
    u32 maxv = (u32)((VP_VB_BYTES - t_batch->vp_vb_offset) / s_vstride);
    if (count > maxv) { s_drop_draws++;
        { static int _n = 0; if (getenv("VBFULL") && PS3_LOG_FIRST(_n, 12))
            fprintf(stderr, "[VBFULL] fp=0x%X wanted %u verts, room for %u%c",
                    state->shader_program, count, maxv, 10); }
        count = maxv - (maxv % 3); }
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + t_batch->vp_parity * VP_VB_BYTES + t_batch->vp_vb_offset);
    { double _tv = perf_on() ? perf_now() : 0.0;
      u8 pffast[16]; int pfplain = 0, ppc = 0;
      if (vp_plain_setup(state, pffast, &pfplain, &ppc)) {
          for (u32 k = 0; k < count; k++)
              vp_plain_vertex(first + k, out[k*s_vn].v, pffast, pfplain, ppc, s_vn);
      } else
      for (u32 k = 0; k < count; k++)
          read_vp_vertex(state, first + k, &out[k*s_vn]);
      if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += count; } }
    /* IDXDBG=<hex shader_program>: vertex range for that program's draws. */
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (PS3_LOG_FIRST(_n, 12))
          fprintf(stderr, "[IDXDBG] tris first=%u count=%u a0off=0x%X stride=%u%c",
                  first, count, state->vertex_attribs[0].offset,
                  state->vertex_attribs[0].stride, 10); } }
    /* RSX_DBG_VTX=<hex tex0 offset>: dump attribute-0 positions for the draws that
     * bind that texture. The duck's texture resolves and its 9960 draws all
     * target the backbuffer, yet none of its texels reach the screen -- so the
     * question is whether its vertices are where they should be. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 6) { n++;
        fprintf(stderr, "[DUCKVTX] first=%u count=%u", first, count);
        for (u32 k = 0; k < count && k < 4; k++)
            fprintf(stderr, "  v%u=(%.2f,%.2f,%.2f)", k,
                    out[k*s_vn].v[0], out[k*s_vn].v[1], out[k*s_vn].v[2]);
        { int lo = -1, hi = -1, nz = 0;
          for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
              const float* m = state->vertex_constants[r];
              if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
          }
          fprintf(stderr, "  | constants: %d non-zero, slots %d..%d", nz, lo, hi); }
        fprintf(stderr, "%c", 10);
      } }
    if (env_on("VTX_DUMP", &s_env_vtx_dump) && state->surface_color_offset[0] == 0xCC0000) {
        static int _n=0; if (PS3_LOG_FIRST(_n, 1)) {
        FILE* f = fopen("vtx_dump.txt", "w");
        if (f) { fprintf(f, "G-buffer draw surf0=0x%X count=%u first=%u\n",
                         state->surface_color_offset[0], count, first);
          for (u32 k = 0; k < count && k < 30; k++)
            fprintf(f, "v%02u a0=(%.3f,%.3f,%.3f) a2=(%.3f,%.3f,%.3f) a9=(%.4f,%.4f,%.4f,%.4f)\n", k,
                out[k*s_vn].v[0],out[k*s_vn].v[1],out[k*s_vn].v[2],
                out[k*s_vn+2].v[0],out[k*s_vn+2].v[1],out[k*s_vn+2].v[2],
                out[k*s_vn+9].v[0],out[k*s_vn+9].v[1],out[k*s_vn+9].v[2],out[k*s_vn+9].v[3]);
          fclose(f); } } }
    t_batch->vp_vb_offset += count * s_vstride;
    return count;
}

/* Non-indexed TRIANGLE_STRIP (fan=0) / TRIANGLE_FAN (fan=1) through the VP
 * path, expanded to a triangle list. LBP's Bink movie draws its YUV quad as a
 * non-indexed 4-vertex strip (prim 6); without this it fell to the fixed-
 * function fallback with is_vp=0 (no vertex-program transform -> the quad
 * collapsed to a line) and textured=0 (the Y/U/V planes never sampled). */
static u32 upload_strip_vp(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) { a0drop_dbg(state, count); return 0; }
    vp_attrs_dbg(state);
    vp_stride_for(state);
    if (count < 3) return 0;
    u32 tris = count - 2;
    u32 maxv = (u32)((VP_VB_BYTES - t_batch->vp_vb_offset) / s_vstride);
    if (tris * 3 > maxv) tris = maxv / 3;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + t_batch->vp_parity * VP_VB_BYTES + t_batch->vp_vb_offset);
    u32 o = 0;
    vc_begin_draw();
    for (u32 t = 0; t < tris; t++) {
        u32 i0 = fan ? 0 : t;
        /* strip winding alternates per triangle to keep facing consistent */
        u32 i1 = t + 1, i2 = t + 2;
        if (!fan && (t & 1)) { u32 tmp = i1; i1 = i2; i2 = tmp; }
        read_vp_vertex_cached(state, first + i0, &out[o*s_vn]); o++;
        read_vp_vertex_cached(state, first + i1, &out[o*s_vn]); o++;
        read_vp_vertex_cached(state, first + i2, &out[o*s_vn]); o++;
    }
    t_batch->vp_vb_offset += o * s_vstride;
    return o;
}

/* Fetch index k from the guest index array (SET_INDEX_ARRAY_ADDRESS/_DMA:
 * dma [3:0] = location (0 local, 1 main), [7:4] = type (0 u32, 1 u16)).
 * Indices are big-endian in guest memory. */
static u32 read_guest_index(const rsx_state* st, u32 k)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    int local = ((st->index_array_dma & 0xF) == 0);
    u32 base = cellGcmResolveLocated(local, st->index_array_offset);
    const u8* p = vm_base + base;
    if (((st->index_array_dma >> 4) & 0xF) == 1) {
        p += (u64)k * 2;
        return ((u32)p[0] << 8) | p[1];
    }
    p += (u64)k * 4;
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* Primitive restart in effect for the current index array; *val gets the
 * sentinel. As in RPCS3, a u16 index array disables restart when the
 * sentinel does not fit in 16 bits. */
static int restart_index_on(const rsx_state* st, u32* val)
{
    if (!st || !(st->restart_index_enable & 1)) return 0;
    if (((st->index_array_dma >> 4) & 0xF) == 1 && st->restart_index > 0xFFFFu) return 0;
    *val = st->restart_index;
    return 1;
}

/* Indexed variants of the VP-path uploads. */
static u32 upload_quads_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) { a0drop_dbg(state, count); return 0; }
    vp_attrs_dbg(state);
    vp_stride_for(state);
    u32 quads = count / 4;
    u32 maxv = (u32)((VP_VB_BYTES - t_batch->vp_vb_offset) / s_vstride);
    if (quads * 6 > maxv) quads = maxv / 6;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + t_batch->vp_parity * VP_VB_BYTES + t_batch->vp_vb_offset);
    u32 o = 0;
    vc_begin_draw();
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex_cached(state, read_guest_index(state, first + q*4 + k), c[k]);
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) { vps_copy(&out[o*s_vn], c[idx[t]], s_vn); o++; }
        if (env_on("VTX_DUMP", &s_env_vtx_dump)) { static int _n=0; if (PS3_LOG_FIRST(_n, 6)) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) {
                const float* vs_ = state->viewport_scale;
                const float* vo_ = state->viewport_offset;
                fprintf(f, "iq%02d vp_scale=(%.1f,%.1f,%.3f) vp_off=(%.1f,%.1f,%.3f)\n", _n,
                        vs_[0], vs_[1], vs_[2], vo_[0], vo_[1], vo_[2]);
                for (int _c = 464; _c <= 467; _c++)
                    fprintf(f, "  c[%d]=(%.3f,%.3f,%.3f,%.3f)\n", _c,
                            state->vertex_constants[_c][0], state->vertex_constants[_c][1],
                            state->vertex_constants[_c][2], state->vertex_constants[_c][3]);
                for (u32 k = 0; k < 4; k++)
                    fprintf(f, "  v%u i%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", k,
                        read_guest_index(state, first + q*4 + k),
                        c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                        c[k][8].v[0],c[k][8].v[1]);
                fclose(f);
            } } }
    }
    t_batch->vp_vb_offset += o * s_vstride;
    return o;
}

/* Indexed TRIANGLES without the list expansion: each distinct vertex of the
 * draw is converted once, straight into the vertex buffer, and the draw keeps
 * its indices (DrawIndexedInstanced). The expansion wrote 256 bytes per index
 * reference; God of War HD gameplay makes 6.4M references a second to 2.0M
 * distinct vertices, and that copy was most of the drain. A run continues
 * across the BEGIN/END batches the list path merges (count need not be a
 * multiple of 3): the batches share the run's vertices and append indices.
 * VTX_LIST=1 goes back to the expansion. */
/* Stamp and slot interleaved so each lookup touches one cache line. */
typedef struct { u32 stamp; u32 slot; } IxEnt;   /* generation that converted it, vertex within the run */
static IxEnt* s_ix_ent;
/* IX_CACHE: cross-frame results of fresh-run strip/fan assembly (see upload_strip_vp_ix).
 * blob = guest index bytes (padded to 4) + slots[m] + new-vertex list[nnew]. Drain thread only. */
#define IXC_N 8192u
typedef struct { u8* blob; u32 cap, ioff, dma, first, count, rv, m, nnew, minix, maxix, seg_out; u8 fan, restart; } IxcEnt;
static IxcEnt s_ixc_tab[IXC_N];
static unsigned long long s_ixc_hit, s_ixc_miss;
static u32  s_ix_gen, s_ix_vbyte, s_ix_vstride, s_ix_nverts;
static int  s_ix_gpu;   /* the open run's vertices are GPU-fetched (gf_vb) */

/* VTX_CACHE=1: cross-frame cache of converted vertices for indexed TRIANGLES
 * calls that start a run. Races redraw the same meshes every frame and most
 * conversions repeat an earlier frame's output byte for byte. An entry keys a
 * call by what it draws (index buffer and range, attribute layout and resolved
 * bases, constants, program) and holds the converted vertices, the call's
 * local indices and its guest indices, plus a hash of every source byte the
 * conversion read (the index range and each array's element range). A hit
 * re-hashes those bytes and replays only on an exact match, so the result is
 * the same as converting again. (Write watch was tried first: the game
 * rewrites these pages every frame, unchanged, so it never validated.)
 * Entries are admitted on a second sighting whose source hash matched. */
#define VC_TAB   (1u << 15)
#define VC_RANGES 17
typedef struct {
    unsigned long long key, src_hash;
    u32 seen, last_frame;
    u32 m, count, vstride, nr;
    u32 rlo[VC_RANGES], rhi[VC_RANGES];   /* VM byte ranges [lo, hi) */
    u8* data;                             /* m*vstride verts | count u32 local | m u32 guest */
    size_t bytes;
} VCEnt;
static int s_vc_on = -1;
static VCEnt* s_vc_tab;
static size_t s_vc_bytes;
static struct { unsigned long long hit_calls, hit_verts, miss_calls, miss_verts, cont_verts, caps, inval,
                fresh, rbad, capfail, mism, hash_bytes, hash_us; } s_vcs;

static int vc_on(void)
{
    if (s_vc_on < 0) {
        s_vc_on = 0;
        if (getenv("VTX_CACHE")) {
            s_vc_tab = (VCEnt*)calloc(VC_TAB, sizeof(VCEnt));
            if (s_vc_tab) s_vc_on = 1;
            fprintf(stderr, "[vtx-cache] %s%c", s_vc_on ? "on (source hash)" : "off: no memory", 10);
        }
    }
    return s_vc_on;
}

/* Once per present: report. */
static void vc_frame(void)
{
    static u32 nf;
    if (++nf < 300) return;
    nf = 0;
    const double calls = (double)(s_vcs.hit_calls + s_vcs.miss_calls) + 1e-9;
    const double verts = (double)(s_vcs.hit_verts + s_vcs.miss_verts + s_vcs.cont_verts) + 1e-9;
    fprintf(stderr, "[vtx-cache] hits %.1f%% of calls, %.1f%% of all ix vertices (miss %.1f%%, cont %.1f%%);"
                    " captures %llu, changed %llu, fresh %llu, mismatch %llu, ranges-bad %llu, capfail %llu;"
                    " %.1f MB held; hashed %.2f MB/frame in %.0f us/frame%c",
            100.0 * s_vcs.hit_calls / calls, 100.0 * s_vcs.hit_verts / verts,
            100.0 * s_vcs.miss_verts / verts, 100.0 * s_vcs.cont_verts / verts,
            s_vcs.caps, s_vcs.inval, s_vcs.fresh, s_vcs.mism, s_vcs.rbad, s_vcs.capfail,
            s_vc_bytes / 1048576.0, s_vcs.hash_bytes / 300.0 / 1048576.0, s_vcs.hash_us / 300.0, 10);
    memset(&s_vcs, 0, sizeof s_vcs);
}

static inline unsigned long long vc_rot(unsigned long long x, int r) { return (x << r) | (x >> (64 - r)); }
static unsigned long long vc_hash_bytes(const u8* p, size_t n, unsigned long long h)
{
    const unsigned long long P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full;
    unsigned long long a = h ^ P1, b = h + P2, c = h, d = h - P1;
    while (n >= 32) {
        unsigned long long w0, w1, w2, w3;
        memcpy(&w0, p, 8); memcpy(&w1, p + 8, 8); memcpy(&w2, p + 16, 8); memcpy(&w3, p + 24, 8);
        a = vc_rot(a + w0 * P2, 31) * P1; b = vc_rot(b + w1 * P2, 31) * P1;
        c = vc_rot(c + w2 * P2, 31) * P1; d = vc_rot(d + w3 * P2, 31) * P1;
        p += 32; n -= 32;
    }
    h = vc_rot(a, 1) + vc_rot(b, 7) + vc_rot(c, 12) + vc_rot(d, 18) + n;
    while (n >= 8) { unsigned long long w; memcpy(&w, p, 8); h = vc_rot(h ^ (w * P2), 27) * P1; p += 8; n -= 8; }
    while (n) { h = vc_rot(h ^ (*p * P1), 11) * P2; p++; n--; }
    h ^= h >> 33; h *= P2; h ^= h >> 29;
    return h;
}
static unsigned long long vc_src_hash(u32 nr, const u32* lo, const u32* hi)
{
    extern uint8_t* vm_base;
    static u32 tick; const int timed = (++tick & 15) == 0;   /* time 1 call in 16 */
    LARGE_INTEGER t0, t1; if (timed) QueryPerformanceCounter(&t0);
    unsigned long long h = 0x27D4EB2F165667C5ull;
    for (u32 r = 0; r < nr; r++) { h = vc_hash_bytes(vm_base + lo[r], hi[r] - lo[r], h); s_vcs.hash_bytes += hi[r] - lo[r]; }
    if (timed) {
        QueryPerformanceCounter(&t1);
        static long long fq; if (!fq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); fq = f.QuadPart; }
        s_vcs.hash_us += (unsigned long long)((t1.QuadPart - t0.QuadPart) * 16000000 / fq);
    }
    return h;
}

/* Key of an indexed call under the current s_fp plan (built by the caller). */
static unsigned long long vc_key(const rsx_state* st, u32 first, u32 count, u32 rflag)
{
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    unsigned long long k = vr_mix(vr_mix(vr_mix(0x5bd1e995ull, st->index_array_offset | ((u64)st->index_array_dma << 32)),
                                  first | ((u64)count << 32)), (u64)st->shader_program | ((u64)rflag << 32));
    k = vr_mix(k, s_fp.use | ((u64)s_vstride << 16) | ((u64)s_fp.cnt << 40));
    for (int j = 0; j < s_fp.cnt; j++) {
        const FPAttr* f = &s_fp.at[j];
        k = vr_mix(k, f->idx | ((u64)f->type << 8) | ((u64)f->n << 16) | ((u64)f->mode << 24) |
                      ((u64)f->kidx << 32) | ((u64)f->gpu_normal << 40) | ((u64)f->main << 48));
        k = vr_mix(k, f->off | ((u64)f->stride << 32));
        k = vr_mix(k, f->freq | ((u64)(f->main ? cellGcmResolveLocated(0, f->off & ~0xFFFFFu) : (u32)(uintptr_t)f->lbase) << 32));
    }
    const unsigned long long* w = (const unsigned long long*)s_fp.konst;
    for (int i = 0; i < 32; i++) k = vr_mix(k, w[i]);
    return k ? k : 1;
}

static inline u32 vc_elem_bytes(const FPAttr* f)
{
    switch (f->type) {
    case 1: case 3: case 5: return 2u * f->n;
    case 4: case 7: return f->n;
    case 6: return 4;
    default: return 4u * f->n;
    }
}

/* VM byte ranges the call read: each array's element range, then the indices.
 * Returns 0 when a range is not contiguous in the VM (uncacheable). */
static int vc_ranges(u32* lo, u32* hi, u32* nr, u32 minix, u32 maxix, const u8* ip, u32 first, u32 count, int sixteen)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 n = 0;
    for (int j = 0; j < s_fp.cnt; j++) {
        const FPAttr* f = &s_fp.at[j];
        u32 e0 = minix, e1 = maxix;
        if (f->mode == 1) { if (maxix >= f->freq) { e0 = 0; e1 = f->freq - 1; } }
        else if (f->mode == 2) { e0 = minix / f->freq; e1 = maxix / f->freq; }
        const u32 eb = f->gpu_normal ? 4 : vc_elem_bytes(f);
        const u64 b0 = (u64)f->off + (u64)e0 * f->stride, b1 = (u64)f->off + (u64)e1 * f->stride + eb;
        u64 v0, v1;
        if (!f->main) { v0 = (u64)(f->lbase - vm_base) + b0; v1 = (u64)(f->lbase - vm_base) + b1; }
        else {
            if (b1 > 0xFFFFFFFFull) return 0;
            v0 = cellGcmResolveLocated(0, (u32)b0 & ~0xFFFFFu) + (b0 & 0xFFFFF);
            v1 = cellGcmResolveLocated(0, (u32)(b1 - 1) & ~0xFFFFFu) + ((b1 - 1) & 0xFFFFF) + 1;
            if (v1 - v0 != b1 - b0) return 0;
        }
        if (v1 >= 0xFFFFFFFFull || v1 <= v0) return 0;
        lo[n] = (u32)v0; hi[n] = (u32)v1; n++;
    }
    const u64 i0 = (u64)(ip - vm_base) + (u64)first * (sixteen ? 2 : 4);
    const u64 i1 = i0 + (u64)count * (sixteen ? 2 : 4);
    if (i1 >= 0xFFFFFFFFull) return 0;
    lo[n] = (u32)i0; hi[n] = (u32)i1; n++;
    *nr = n;
    return 1;
}

static VCEnt* vc_find(unsigned long long k, int create)
{
    VCEnt* victim = NULL;
    u32 slot = (u32)(k >> 33) & (VC_TAB - 1);
    for (int p = 0; p < 4; p++, slot = (slot + 1) & (VC_TAB - 1)) {
        VCEnt* e = &s_vc_tab[slot];
        if (e->key == k) return e;
        if (!victim || !e->key || (victim->key && s_vr_frame - e->last_frame > s_vr_frame - victim->last_frame)) victim = e;
    }
    if (!create) return NULL;
    if (victim->key && s_vr_frame - victim->last_frame < 2) return NULL;   /* all four in use */
    if (victim->data) { s_vc_bytes -= victim->bytes; free(victim->data); }
    memset(victim, 0, sizeof *victim);
    victim->key = k;
    return victim;
}
static inline void vc_drop(VCEnt* e)
{
    if (e->data) { s_vc_bytes -= e->bytes; free(e->data); e->data = NULL; e->bytes = 0; }
}
/* A cache hit leaves the run's index stamps unwritten; they are only needed
 * if the next call continues the run, which writes them first. A new run
 * (or a cache drop, which only happens at a run start) discards them. */
static const u32* s_ix_lazy_gi; static u32 s_ix_lazy_m;
static inline void ix_lazy_flush(int cont)
{
    if (!s_ix_lazy_gi) return;
    if (cont) for (u32 i = 0; i < s_ix_lazy_m; i++) { s_ix_ent[s_ix_lazy_gi[i]].stamp = s_ix_gen; s_ix_ent[s_ix_lazy_gi[i]].slot = i; }
    s_ix_lazy_gi = NULL;
}

/* VTX_GPU_FETCH: index + stamp the call on the CPU, stage the raw guest bytes
 * it reads, and queue one decode job; the compute pass writes the packed
 * vertices into gf_vb. Mirrors upload_tris_vp_ix's run bookkeeping. */
static unsigned long long s_gf_abort, s_gf_sparse;
typedef struct { u32 a0, len, pos, gen; } StgEnt;
static StgEnt s_stg_ent[4096];
static u32 s_stg_gen = 1;
static int s_stg_dd = -1;
static inline u32 ix_ld16(const u8* p, u64 i) { u16 v; memcpy(&v, p + i * 2, 2); return __builtin_bswap16(v); }
static inline u32 ix_ld32(const u8* p, u64 i) { u32 v; memcpy(&v, p + i * 4, 4); return __builtin_bswap32(v); }
/* Abort bookkeeping shared by ix_gpu_call and the fused strip path. */
static void ixg_abort(int r)
{
    s_ix_run_valid = 0;
    if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }
    s_gf_abort++; s_gfc[r]++;
}
/* Room for up to nv new vertices and one job in this batch? */
static int ixg_room(const rsx_state* state, u32 nv)
{
    if (s_fp.gen != s_fp_gen || s_fp.st != state) fp_build(state);
    return !(t_batch->gf_verts + nv > GF_GI_LIMIT || t_batch->gf_jobs + 1 > GF_JOBS_MAX || s_fp.cnt + 1 > VC_RANGES ||
             (u64)s_ix_vbyte + (u64)(s_ix_nverts + nv) * s_ix_vstride > GF_VB_BYTES);
}
/* pre: {n, nnew, minix, maxix} when the caller already remapped gcount
 * indices into ib and gi (fused strip path; caller checked ixg_room). */
static u32 ix_gpu_call(const rsx_state* state, u32 first, u32 count, const u8* ip, int sixteen,
                       int restart, u32 rv, u32* ib, const u32* gx, u32 gcount, const u32* pre)
{
    extern uint8_t* vm_base;
#define GF_ABORT do { ixg_abort(_r); return 0; } while (0)
    int _r = 2; s_gfc[0]++;
    const u32 par = (u32)t_batch->vp_parity, vstride = s_ix_vstride, job = t_batch->gf_jobs;
    const u32 nk = (gx || pre) ? gcount : count;
    if (!pre && !ixg_room(state, nk)) GF_ABORT;
    u32* gi = (u32*)s_d3d.gf_gi_m + (u64)par * GF_GI_MAX + t_batch->gf_verts;
    u32 n = s_ix_nverts, nnew = 0, minix = 0xFFFFFFFFu, maxix = 0;
    if (pre) { n = pre[0]; nnew = pre[1]; minix = pre[2]; maxix = pre[3]; }
    else {
        IxEnt* const ent = s_ix_ent; const u32 gen = s_ix_gen;
#define IXG_BODY(IXEXPR, BAD)         for (u32 k = 0; k < nk; k++) {             const u32 ix = (IXEXPR);             if (ix >= (1u << 20) || (BAD)) { _r = 3; GF_ABORT; }             IxEnt* const e = &ent[ix];             u32 sl;             if (e->stamp != gen) {                 e->stamp = gen; e->slot = sl = n++;                 if (ix < minix) minix = ix;                 if (ix > maxix) maxix = ix;                 gi[nnew++] = ix;             } else sl = e->slot;             ib[k] = sl;         }
        if (gx) { IXG_BODY(gx[k], 0) }
        else if (sixteen) {
            const u8* const p = ip + (u64)first * 2;
            if (restart) { IXG_BODY(ix_ld16(p, k), ix == rv) } else { IXG_BODY(ix_ld16(p, k), 0) }
        } else {
            const u8* const p = ip + (u64)first * 4;
            if (restart) { IXG_BODY(ix_ld32(p, k), ix == rv) } else { IXG_BODY(ix_ld32(p, k), 0) }
        }
#undef IXG_BODY
    }
    const unsigned long long _vt1 = s_vs_on > 0 ? __rdtsc() : 0;
    if (_vt1) s_vsp[3]++;
    if (nnew) {
        u32 lo[VC_RANGES], hi[VC_RANGES], nr = 0;
        if (!vc_ranges(lo, hi, &nr, minix, maxix, ip, first, count, sixteen)) { _r = 4; GF_ABORT; }
        const int na = s_fp.cnt;
        int ord[16], grp[16]; u32 glo[16], ghi[16], gpos[16]; int ng = 0;
        for (int j = 0; j < na; j++) {   /* insertion sort by lo */
            int p = j; while (p > 0 && lo[ord[p - 1]] > lo[j]) { ord[p] = ord[p - 1]; p--; } ord[p] = j;
        }
        for (int q = 0; q < na; q++) {
            const int j = ord[q];
            if (ng && lo[j] <= ghi[ng - 1] + 256u) { if (hi[j] > ghi[ng - 1]) ghi[ng - 1] = hi[j]; }
            else { glo[ng] = lo[j]; ghi[ng] = hi[j]; ng++; }
            grp[j] = ng - 1;
        }
        u64 total = 0;
        for (int g = 0; g < ng; g++) total += 16 + (((u64)ghi[g] - (glo[g] & ~3u) + 3) & ~3ull) + 4;
        if (total > 65536 && total > (u64)nnew * vstride * 8) { s_gf_sparse++; _r = 5; GF_ABORT; }
        if ((u64)t_batch->gf_stage + total > GF_STAGE_BYTES) { _r = 6; GF_ABORT; }
        u8* sbase = (u8*)s_d3d.gf_stage_m + (u64)par * GF_STAGE_BYTES;
        u32 sp = t_batch->gf_stage;
        if (s_stg_dd < 0) { const char* e = getenv("GF_STAGE_DEDUP"); s_stg_dd = !(e && e[0] == '0'); }
        if (job == 0 && ++s_stg_gen == 0) { memset(s_stg_ent, 0, sizeof s_stg_ent); s_stg_gen = 1; }
        for (int g = 0; g < ng; g++) {
            const u32 sp0 = sp;
            sp = (sp + 15) & ~15u;
            const u32 a0 = glo[g] & ~3u, len = ghi[g] - a0, plen = ((len + 3) & ~3u) + 4;
            /* GF_STAGE_DEDUP (=0 reverts): passes over one mesh stage the same
             * guest range again and again within a frame. Reuse the copy this
             * batch already holds for an identical (address, length). */
            StgEnt* se = NULL;
            if (s_stg_dd) {
                u32 h = ((a0 >> 2) * 2654435761u ^ len * 40503u) >> 20;
                int hit = 0;
                for (int pr = 0; pr < 4; pr++) {
                    StgEnt* e = &s_stg_ent[(h + pr) & 4095];
                    if (e->gen != s_stg_gen) { if (!se) se = e; break; }
                    if (e->a0 == a0 && e->len == len) { gpos[g] = e->pos; s_gf_dd[0] += plen; hit = 1; break; }
                }
                if (hit) { sp = sp0; continue; }
            }
            memcpy(sbase + sp, vm_base + a0, len);
            memset(sbase + sp + len, 0, plen - len);
            if (se) { se->a0 = a0; se->len = len; se->pos = sp; se->gen = s_stg_gen; }
            s_gf_dd[1] += plen;
            gpos[g] = sp; sp += plen;
        }
        const unsigned long long _vt2 = _vt1 ? __rdtsc() : 0;
        if (_vt1) s_vsp[1] += _vt2 - _vt1;
        u32* J = (u32*)((u8*)s_d3d.gf_jobs_m + ((u64)par * GF_JOBS_MAX + job) * GF_JOB_BYTES);
        const int all = s_fp.use == 0xFFFFu;
        const u32 kn = all ? 16u : (u32)s_fp.kn;
        J[0] = s_ix_vbyte + s_ix_nverts * vstride; J[1] = t_batch->gf_verts; J[2] = vstride;
        J[3] = (u32)na | (kn << 16);
        memcpy(J + 4, s_fp.konst, 256);
        for (u32 j = 0; j < kn; j++) J[68 + j] = all ? (j | (j << 8)) : ((u32)s_fp.kpos[j] | ((u32)s_fp.kidx[j] << 8));
        for (int j = 0; j < na; j++) {
            const FPAttr* f = &s_fp.at[j];
            u32 e0 = minix;
            if (f->mode == 1) { if (maxix >= f->freq) e0 = 0; }
            else if (f->mode == 2) e0 = minix / f->freq;
            u32* A = J + 84 + j * 5;
            A[0] = gpos[grp[j]] + (lo[j] - (glo[grp[j]] & ~3u)) - e0 * f->stride;
            A[1] = f->stride; A[2] = f->freq;
            A[3] = (u32)f->idx | ((u32)f->type << 8) | ((u32)f->n << 16) | ((u32)f->mode << 24);
            A[4] = (u32)f->gpu_normal | ((u32)f->kidx << 8);
        }
        s_gfc[9] += nnew; t_batch->gf_verts += nnew; t_batch->gf_jobs++;
        t_batch->gf_vbyte += nnew * vstride; t_batch->gf_stage = sp;
        if (_vt1) s_vsp[2] += __rdtsc() - _vt2;
    }
#undef GF_ABORT
    s_gfc[1]++;
    s_ix_nverts = n;
    t_batch->vp_ib_offset += nk;
    s_ix_run_valid = 1;
    return nk;
}

/* STRIP_IX=0: strips/fans take the expanding list path again. */
static int strip_ix_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("STRIP_IX"); on = e ? atoi(e) : 1; }
    return on;
}

static int ix_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("VTX_LIST") ? 0 : 1;
    return on;
}

static int gf_env(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("VTX_GPU_FETCH");
        const char* stg = getenv("VTX_STAGE");
        /* Default ON since 2026-11-27 (weak hardware: moves vertex decode off the
           CPU, ~+3 fps at 8 E-core race start, no P-core loss). VTX_GPU_FETCH=0 opts out. */
        on = !(e && e[0] == '0') &&
             !getenv("VTX_CACHE") && !getenv("VTX_FETCH_SLOW") && !getenv("VTX_FETCH_CHECK") &&
             !getenv("VTX_POS") && !getenv("VP_TESTTRI") && !getenv("VTX_PACK_OFF") &&
             !getenv("FLOORDBG") && !getenv("VTX_REUSE") && !(stg && stg[0] == '0');
    }
    return on;
}
static inline int gf_on(void) { return s_d3d.gf_ready && gf_env(); }
/* On a window not shaped like the frame, the HUD draws (blended, into the
 * display buffer) take the CPU vertex path, so vp_record_cb can read where
 * they sit and pin them to an edge. Only a handful of small draws a frame. */
static int hud_cpu_draw(const rsx_state* st)
{
    static unsigned long long fr = ~0ull; static int on = 0;
    if (fr != s_d3d.frame_count) { fr = s_d3d.frame_count;
        float sx, sy; rsx_host_hud_scale(&sx, &sy); on = sx < 1.0f || sy < 1.0f || rsx_multiscreen_layout() >= 2; }
    if (!on || !st || !st->blend_enable) return 0;
    u32 w = 0; return current_rt_off(&w, NULL, NULL) == 0 && w == 0;
}
static inline int gf_mode(const rsx_state* st) { return gf_on() && !vpar_mode(st) && !hud_cpu_draw(st); }

/* IX_RANGE (default 1, =0 off, =2 check against a plain assembly):
 * 16-bit strips and lists drawn with GPU fetch use the game's own indices. The call's whole
 * index range is decoded, so a vertex's slot is index - lowest index: one min/max pass and
 * one shuffle pass instead of a stamp lookup per corner. Sparse calls take the old path.
 * Zero-area strip triangles stay in the list (the GPU drops them). */
static u32 s_rg_lo, s_rg_hi, s_rg_base;      /* range decoded last in this run, and its first slot */
static long long s_rg_n[8];                  /* calls, range verts, sparse, compared, bad, spare, cycles old/new */
static int ixr_mode(void)
{
    static int m = -1;
    if (m < 0) { const char* e = getenv("IX_RANGE"); m = e && *e ? atoi(e) : 1; }
    return m;
}
static inline __m128i ixr_ld(const u8* p) { return _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p), _mm_setr_epi8(1,0,3,2,5,4,7,6,9,8,11,10,13,12,15,14)); }
/* lowest and highest of n indices; returns 1 if the restart value (rv < 0: none) is among them */
static int ixr_minmax(const u8* p, u32 n, int rv, u32* mn, u32* mx)
{
    u32 lo = 0xFFFF, hi = 0, k = 0; int hit = 0;
    if (n >= 8) {
        __m128i a = _mm_set1_epi16(-1), b = _mm_setzero_si128(), h = b; const __m128i r = _mm_set1_epi16((short)rv), on = _mm_set1_epi16(rv >= 0 ? -1 : 0);
        for (;;) {
            const __m128i v = ixr_ld(p + (size_t)k * 2), e = _mm_and_si128(_mm_cmpeq_epi16(v, r), on);
            h = _mm_or_si128(h, e); a = _mm_min_epu16(a, _mm_or_si128(v, e)); b = _mm_max_epu16(b, _mm_andnot_si128(e, v));
            if (k + 8 == n) break;
            k = k + 16 <= n ? k + 8 : n - 8;
        }
        hit = _mm_movemask_epi8(h) != 0;
        lo = (u32)_mm_extract_epi16(_mm_minpos_epu16(a), 0);
        hi = 0xFFFFu - (u32)_mm_extract_epi16(_mm_minpos_epu16(_mm_xor_si128(b, _mm_set1_epi16(-1))), 0);
    } else for (; k < n; k++) { const u32 v = ix_ld16(p, k); if ((int)v == rv) { hit = 1; continue; } if (v < lo) lo = v; if (v > hi) hi = v; }
    *mn = lo; *mx = hi;
    return hit;
}
/* Gives [mn, mx] slots in the current run: pre = {n, nnew, first new, last new}, *delta = slot - index. */
static int ixr_place(const rsx_state* state, u32 mn, u32 mx, u32 pre[4], u32* delta)
{
    const u32 n = s_ix_nverts; u32 lo = s_rg_lo, hi = s_rg_hi, base = s_rg_base, from;
    if (hi > lo && mn >= lo && mx < hi) from = mx + 1;                                      /* all there */
    else if (hi > lo && mn >= lo && mn <= hi && base + (hi - lo) == n) { from = hi; hi = mx + 1; }   /* longer upwards */
    else { from = lo = mn; hi = mx + 1; base = n; }
    const u32 nnew = mx + 1 - from;
    if (nnew && !ixg_room(state, nnew)) return 0;
    if (nnew) {
        u32* gi = (u32*)s_d3d.gf_gi_m + (u64)t_batch->vp_parity * GF_GI_MAX + t_batch->gf_verts;
        __m128i v = _mm_add_epi32(_mm_set1_epi32((int)from), _mm_setr_epi32(0, 1, 2, 3)); u32 j = 0;
        for (; j + 4 <= nnew; j += 4) { _mm_storeu_si128((__m128i*)(gi + j), v); v = _mm_add_epi32(v, _mm_set1_epi32(4)); }
        for (; j < nnew; j++) gi[j] = from + j;
    }
    s_rg_lo = lo; s_rg_hi = hi; s_rg_base = base;
    pre[0] = n + nnew; pre[1] = nnew; pre[2] = from; pre[3] = mx;
    *delta = base - lo;
    return 1;
}
static inline int ixr_dense(u32 mn, u32 mx, u32 count)
{
    if (mx >= mn && mx - mn <= count + (count >> 1) + 16) return 1;
    s_rg_n[2]++; return 0;
}
/* the triangles of one strip piece [a, b), those ending at k >= from */
static u32 ixr_strip(const u8* p, u32 a, u32 b, u32 from, u32 delta, u32* out)
{
    u32 k = a + 2 > from ? a + 2 : from, m = 0; const __m128i d = _mm_set1_epi32((int)delta);
#define IXR_ONE do { const u32 x = ix_ld16(p, k - 2) + delta, y = ix_ld16(p, k - 1) + delta, z = ix_ld16(p, k) + delta; \
        out[m] = x; if ((k - a) & 1) { out[m + 1] = z; out[m + 2] = y; } else { out[m + 1] = y; out[m + 2] = z; } m += 3; k++; } while (0)
    if (k < b && ((k - a) & 1)) IXR_ONE;
    for (; k + 6 <= b; k += 4) {        /* i0..i5: 012 132 234 354 */
        const __m128i v = _mm_loadu_si128((const __m128i*)(p + (size_t)(k - 2) * 2));
        _mm_storeu_si128((__m128i*)(out + m),     _mm_add_epi32(d, _mm_shuffle_epi8(v, _mm_setr_epi8(1,0,-1,-1, 3,2,-1,-1, 5,4,-1,-1, 3,2,-1,-1))));
        _mm_storeu_si128((__m128i*)(out + m + 4), _mm_add_epi32(d, _mm_shuffle_epi8(v, _mm_setr_epi8(7,6,-1,-1, 5,4,-1,-1, 5,4,-1,-1, 7,6,-1,-1))));
        _mm_storeu_si128((__m128i*)(out + m + 8), _mm_add_epi32(d, _mm_shuffle_epi8(v, _mm_setr_epi8(9,8,-1,-1, 7,6,-1,-1, 11,10,-1,-1, 9,8,-1,-1))));
        m += 12;
    }
    while (k < b) IXR_ONE;
#undef IXR_ONE
    return m;
}
/* first restart value in [k, b), or b */
static u32 ixr_next(const u8* p, u32 k, u32 b, u32 rv)
{
    const __m128i r = _mm_set1_epi16((short)(u16)((rv >> 8) | (rv << 8)));
    for (; k + 8 <= b; k += 8) { const int h = _mm_movemask_epi8(_mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(p + (size_t)k * 2)), r)); if (h) return k + ((u32)__builtin_ctz((unsigned)h) >> 1); }
    for (; k < b; k++) if (ix_ld16(p, k) == rv) return k;
    return b;
}
static void ixr_note(int bad, u32 count)
{
    s_rg_n[3]++; if (bad) { s_rg_n[4]++; static int q; if (q++ < 10) fprintf(stderr, "[ix-range] DIFFERENT %d, %u indices\n", bad, count); }
}
/* IX_RANGE=2: the written list against a plain assembly from the guest indices */
static void ixr_check_strip(const u8* p, u32 seg, u32 first, u32 end, int restart, u32 rv, const u32* ib, u32 m, u32 delta)
{
    u32 o = 0; int bad = 0;
    for (u32 k = first; k < end; k++) {
        const u32 c = ix_ld16(p, k); if (restart && c == rv) { seg = k + 1; continue; }
        if (k < seg + 2) continue;
        const u32 a = ix_ld16(p, k - 2), b = ix_ld16(p, k - 1), odd = (k - seg) & 1;
        if (o + 3 > m || ib[o] - delta != a || ib[o + 1] - delta != (odd ? c : b) || ib[o + 2] - delta != (odd ? b : c)) { bad = 1; break; }
        if (ib[o] >= s_ix_nverts || ib[o + 1] >= s_ix_nverts || ib[o + 2] >= s_ix_nverts) { bad = 2; break; }
        o += 3;
    }
    if (!bad && o != m) bad = 3;
    ixr_note(bad, end - first);
}
static void ixr_stat(u32 nnew)
{
    s_rg_n[1] += nnew;
    if ((++s_rg_n[0] & 0x3FFFF) == 0)
        fprintf(stderr, "[ix-range] %lld calls, %lld vertices, sparse %lld, compared %lld, %lld different\n", s_rg_n[0], s_rg_n[1], s_rg_n[2], s_rg_n[3], s_rg_n[4]);
}

/* May this batch extend the indexed run of the previous record? Mirrors the
 * list path's merge test, plus the run's own buffers lining up. */
static int ix_can_continue(u32 first, int tris)
{
    if (!s_ix_run_valid || !s_d3d.merge_prev_draw || t_batch->draw_count == 0) return 0;
    const D3D12DrawRecord* pv = &t_batch->draws[t_batch->draw_count - 1];
    const rsx_state* st = s_d3d.current_rsx_state;
    return pv->indexed && s_d3d.merge_first_end == first &&
           pv->fp_addr == (st ? st->shader_program : 0) &&
           pv->begin_epoch == (st ? st->begin_epoch : 0) &&
           pv->ib_first + pv->index_count == t_batch->vp_ib_offset &&
           pv->vb_byte_offset == s_ix_vbyte &&
           (s_ix_gpu ? t_batch->gf_vbyte : t_batch->vp_vb_offset) == s_ix_vbyte + s_ix_nverts * s_ix_vstride &&
           pv->gpu_vb == s_ix_gpu && s_ix_gpu == (st && gf_mode(st)) && (tris || 1) &&
           (st ? vp_stride_for(st) : s_vstride) == s_ix_vstride &&
           pv->vstride == s_ix_vstride && pv->vmask == s_fp.use;
}

/* Returns the number of indices written; 0 means "use the list path". */
static u32 upload_tris_vp_ix(const rsx_state* state, u32 first, u32 count, int cont)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (!state || !vm_base || !s_d3d.vp_vb_mapped || !s_d3d.vp_ib_mapped) return 0;
    if (!state->vertex_attribs[0].enabled || !count) return 0;
    if (t_batch->vp_ib_offset + count > VP_MAX_INDICES) return 0;
    if (!s_ix_ent) {
        s_ix_ent = (IxEnt*)calloc(1u << 20, sizeof(IxEnt));
        if (!s_ix_ent) return 0;
    }
    ix_lazy_flush(cont);
    if (!cont) {
        if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }
        s_ix_vbyte  = t_batch->vp_vb_offset; s_ix_vstride = vp_stride_for(state);
        s_ix_nverts = 0; s_rg_lo = s_rg_hi = 0;
        s_ix_gpu = gf_mode(state); if (s_ix_gpu) s_ix_vbyte = t_batch->gf_vbyte;
    }
    VPSlot* vb = (VPSlot*)((u8*)s_d3d.vp_vb_mapped + t_batch->vp_parity * VP_VB_BYTES + s_ix_vbyte);
    u32* ib = (u32*)s_d3d.vp_ib_mapped + (u64)t_batch->vp_parity * VP_MAX_INDICES + t_batch->vp_ib_offset;
    const int local = ((state->index_array_dma & 0xF) == 0);
    const u8* ip = vm_base + cellGcmResolveLocated(local, state->index_array_offset);
    const int sixteen = (((state->index_array_dma >> 4) & 0xF) == 1);
    u32 rv;
    const int restart = restart_index_on(state, &rv);   /* a restart takes the list path */
    if (s_ix_gpu && sixteen && ixr_mode()) {
        const u8* const p = ip + (u64)first * 2; u32 mn, mx, pre[4], d;
        if (!ixr_minmax(p, count, restart ? (int)rv : -1, &mn, &mx) && ixr_dense(mn, mx, count) && ixr_place(state, mn, mx, pre, &d)) {
            u32 k = 0; const __m128i dv = _mm_set1_epi32((int)d);
            for (; k + 8 <= count; k += 8) {
                const __m128i v = ixr_ld(p + (size_t)k * 2);
                _mm_storeu_si128((__m128i*)(ib + k), _mm_add_epi32(dv, _mm_cvtepu16_epi32(v)));
                _mm_storeu_si128((__m128i*)(ib + k + 4), _mm_add_epi32(dv, _mm_cvtepu16_epi32(_mm_srli_si128(v, 8))));
            }
            for (; k < count; k++) ib[k] = ix_ld16(p, k) + d;
            if (!ix_gpu_call(state, first, count, ip, 1, 0, 0, ib, NULL, count, pre)) return 0;
            if (ixr_mode() == 2) { int bad = 0; for (k = 0; k < count; k++) if (ib[k] - d != ix_ld16(p, k) || ib[k] >= s_ix_nverts) bad = 1; ixr_note(bad, count); }
            ixr_stat(pre[1]);
            return count;
        }
    }
    if (s_ix_gpu) return ix_gpu_call(state, first, count, ip, sixteen, restart, rv, ib, NULL, 0, NULL);
    s_gfc[7]++;
    const int par = vpar_mode(state);
    /* VTX_CACHE: replay an earlier conversion of this exact call. */
    VCEnt* vce = NULL; u8* vbuf = NULL; u32 minix = 0xFFFFFFFFu, maxix = 0;
    if (!cont && !par && vc_on()) {
        vce = vc_find(vc_key(state, first, count, restart ? rv + 1 : 0), 1);
        if (vce && vce->seen) {
            if (vce->count != count || vce->vstride != s_ix_vstride) { s_vcs.mism++; vc_drop(vce); vce->seen = 0; }
            else if (vc_src_hash(vce->nr, vce->rlo, vce->rhi) != vce->src_hash) {
                if (vce->data) s_vcs.inval++;
                vc_drop(vce); vce->seen = 0;
            } else if (vce->data) {
                const u32 m = vce->m;
                if ((u64)s_ix_vbyte + (u64)m * s_ix_vstride <= VP_VB_BYTES) {
                    memcpy(vb, vce->data, (size_t)m * s_ix_vstride);
                    const u32* li = (const u32*)(vce->data + (size_t)m * s_ix_vstride);
                    memcpy(ib, li, (size_t)count * 4);
                    s_ix_lazy_gi = li + count; s_ix_lazy_m = m;
                    t_batch->vp_vb_offset += m * s_ix_vstride;
                    s_ix_nverts = m;
                    t_batch->vp_ib_offset += count;
                    s_ix_run_valid = 1;
                    vce->last_frame = s_vr_frame;
                    s_vcs.hit_calls++; s_vcs.hit_verts += m;
                    return count;
                }
            } else if (vce->m && s_vc_bytes < ((size_t)512 << 20)) {
                /* Second sighting with the same source bytes: capture. */
                const size_t vb_bytes = (size_t)vce->m * s_ix_vstride;
                vbuf = (u8*)malloc(vb_bytes + (size_t)count * 4 + (size_t)vce->m * 4);
                if (vbuf) { s_vc_cap = vbuf; s_vc_cap_end = vbuf + vb_bytes; s_vc_bad = 0; }
            }
        } else if (vce) s_vcs.fresh++;
    }
    u32* const cap_li = vbuf ? (u32*)(vbuf + (size_t)vce->m * s_ix_vstride) : NULL;
    u32* const cap_gi = vbuf ? cap_li + count : NULL;
    pv_begin_call(par, cont, vb, state);
    if (s_vr_on > 0) s_vr_hash = 0;
    u32 n = s_ix_nverts;
    if (!par && s_vr_on <= 0 && s_vs_on <= 0 && rv_plain_on()) {
        /* Plain path (no debug hooks): convert into cached RAM and copy each
         * packed vertex out with 16-byte stores, prefetching the guest vertex
         * lines of indices a few ahead. Same results as read_vp_vertex. */
        if (s_vector_decode < 0) { const char* e = getenv("VTX_DECODE_SIMD"); s_vector_decode = !(e && e[0] == '0'); }
        vp_stride_for(state);
        const u8* pfb[4]; u32 pfs[4]; int npf = 0;
        for (int j = 0; j < s_fp.cnt && npf < 4; j++) {
            const FPAttr* f = &s_fp.at[j];
            if (f->mode != 0 || f->main || !f->stride) continue;
            const u8* b = f->lbase + f->off; int dup = 0;
            for (int q = 0; q < npf; q++) if (pfs[q] == f->stride && (u32)(b - pfb[q]) < f->stride) dup = 1;
            if (!dup) { pfb[npf] = b; pfs[npf] = f->stride; npf++; }
        }
        const int fplain = vtx_fetch_plain_on(), pc_on = vtx_page_cache_on();
        u8 ffast[16] = {0};
        if (fplain) {
            if (pc_on && s_vtx_page_cache.generation != s_fp_gen) {
                memset(s_vtx_page_cache.valid, 0, sizeof s_vtx_page_cache.valid); s_vtx_page_cache.generation = s_fp_gen; }
            for (int j = 0; j < s_fp.cnt; j++) { const FPAttr* f = &s_fp.at[j];
                ffast[j] = vp_fast_kind(f); }
        }
        const u32 vn = s_vn, gen = s_ix_gen;
        const u64 vlimit = VP_VB_BYTES;
        #define IX_AT(kk) (sixteen ? (((u32)ip[(kk) * 2] << 8) | ip[(kk) * 2 + 1]) \
                               : (((u32)ip[(kk) * 4] << 24) | ((u32)ip[(kk) * 4 + 1] << 16) | \
                                  ((u32)ip[(kk) * 4 + 2] << 8) | ip[(kk) * 4 + 3]))
        for (u32 k = 0; k < count; k++) {
            const u32 kk = first + k;
            if (npf && k + 8 < count) {
                const u32 px = IX_AT(kk + 8);
                if (px < (1u << 20) && s_ix_ent[px].stamp != gen)
                    for (int q = 0; q < npf; q++) _mm_prefetch((const char*)(pfb[q] + (u64)px * pfs[q]), _MM_HINT_T0);
            }
            const u32 ix = IX_AT(kk);
            if (ix >= (1u << 20) || (u64)s_ix_vbyte + (u64)(n + 1) * s_ix_vstride > vlimit || (restart && ix == rv)) {
                s_ix_run_valid = 0;
                if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }
                if (vbuf) { free(vbuf); s_vc_cap = NULL; }
                if (vce) { vc_drop(vce); vce->seen = 0; }
                return 0;
            }
            IxEnt* e = &s_ix_ent[ix];
            if (e->stamp != gen) {
                e->stamp = gen; e->slot = n;
                VPSlot packed[16];
                if (fplain) vp_fetch_plain(ix, packed, ffast, pc_on);
                else vp_fetch_core(ix, packed, &s_fp.mpage, &s_fp.mbase);
                float* dst = vb[(u64)n * vn].v; const float* src = packed[0].v;
                for (u32 s = 0; s < vn; s++) _mm_storeu_ps(dst + s * 4, _mm_loadu_ps(src + s * 4));
                if (vce) {   /* VTX_CACHE miss: range for the source hash, and the capture */
                    if (ix < minix) minix = ix;
                    if (ix > maxix) maxix = ix;
                    if (vbuf) {
                        if (n < vce->m) cap_gi[n] = ix; else s_vc_bad = 1;
                        if (s_vc_cap + s_vstride <= s_vc_cap_end) { memcpy(s_vc_cap, packed, s_vstride); s_vc_cap += s_vstride; } else s_vc_bad = 1;
                    }
                }
                n++;
            }
            ib[k] = e->slot;
            if (vbuf) cap_li[k] = e->slot;
        }
        #undef IX_AT
    } else
    for (u32 k = 0; k < count; k++) {
        const u32 kk = first + k;
        const u32 ix = sixteen ? (((u32)ip[kk * 2] << 8) | ip[kk * 2 + 1])
                               : (((u32)ip[kk * 4] << 24) | ((u32)ip[kk * 4 + 1] << 16) |
                                  ((u32)ip[kk * 4 + 2] << 8) | ip[kk * 4 + 3]);
        if (ix >= (1u << 20) || (u64)s_ix_vbyte + (u64)(n + 1) * s_ix_vstride > VP_VB_BYTES || (restart && ix == rv)) {
            /* Out of range for the tables, or the buffer is full: abandon the
             * run; nothing of it is published, the list path takes the draw. */
            s_ix_run_valid = 0;
            if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }
            pv_abort_call(par);
            if (vbuf) { free(vbuf); s_vc_cap = NULL; }
            if (vce) { vc_drop(vce); vce->seen = 0; }
            return 0;
        }
        if (s_ix_ent[ix].stamp != s_ix_gen) {
            s_ix_ent[ix].stamp = s_ix_gen;
            s_ix_ent[ix].slot = n;
            if (vce) {
                if (ix < minix) minix = ix;
                if (ix > maxix) maxix = ix;
                if (vbuf) { if (n < vce->m) cap_gi[n] = ix; else s_vc_bad = 1; }
            }
            if (par) pv_push(ix, n); else read_vp_vertex(state, ix, &vb[(u64)n * s_vn]);
            n++;
        }
        ib[k] = s_ix_ent[ix].slot;
        if (vbuf) cap_li[k] = s_ix_ent[ix].slot;
    }
    if (vce) {
        s_vcs.miss_calls++; s_vcs.miss_verts += n;
        u32 lo[VC_RANGES], hi[VC_RANGES], nr = 0;
        const int rok = s_fp.cnt + 1 <= VC_RANGES && n &&
                        vc_ranges(lo, hi, &nr, minix, maxix, ip, first, count, sixteen);
        int same = rok && vce->seen && n == vce->m && nr == vce->nr &&
                   !memcmp(lo, vce->rlo, nr * 4) && !memcmp(hi, vce->rhi, nr * 4);
        if (vbuf) {
            s_vc_cap = NULL;
            if (same && !s_vc_bad) {
                vce->data = vbuf;
                vce->bytes = (size_t)n * s_ix_vstride + (size_t)count * 4 + (size_t)n * 4;
                s_vc_bytes += vce->bytes;
                s_vcs.caps++;
            } else { free(vbuf); s_vcs.capfail++; }
        }
        if (!vce->data && !same) {
            if (rok) {
                vce->seen = 1; vce->m = n; vce->nr = nr;
                memcpy(vce->rlo, lo, nr * 4); memcpy(vce->rhi, hi, nr * 4);
                vce->count = count; vce->vstride = s_ix_vstride;
                vce->src_hash = vc_src_hash(nr, lo, hi);
            } else { vce->seen = 0; s_vcs.rbad++; }
        }
        vce->last_frame = s_vr_frame;
    } else if (s_vc_on > 0) s_vcs.cont_verts += n - s_ix_nverts;
    if (!par) vs_hist(n - s_ix_nverts);
    if (!par && s_vr_on > 0) { vr_call(state, 5, first, count, n - s_ix_nverts, ip + (u64)first * (sixteen ? 2 : 4), sixteen); s_vr_hash = 0; }
    t_batch->vp_vb_offset += (n - s_ix_nverts) * s_ix_vstride;
    s_ix_nverts = n;
    t_batch->vp_ib_offset += count;
    s_ix_run_valid = 1;
    return count;
}

static u32 upload_tris_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) { a0drop_dbg(state, count); return 0; }
    vp_attrs_dbg(state);
    vp_stride_for(state);
    u32 maxv = (u32)((VP_VB_BYTES - t_batch->vp_vb_offset) / s_vstride);
    if (count > maxv) { s_drop_draws++;
        { static int _n = 0; if (getenv("VBFULL") && PS3_LOG_FIRST(_n, 12))
            fprintf(stderr, "[VBFULL] fp=0x%X wanted %u verts, room for %u%c",
                    state->shader_program, count, maxv, 10); }
        count = maxv - (maxv % 3); }
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + t_batch->vp_parity * VP_VB_BYTES + t_batch->vp_vb_offset);
    { double _tv = perf_on() ? perf_now() : 0.0;
      vc_begin_draw();
      u32 rv;
      const int restart = restart_index_on(state, &rv);
      for (u32 k = 0; k < count; k++)
          read_vp_vertex_cached(state, read_guest_index(state, first + k), &out[k*s_vn]);
      /* A restart index in a list: collapse its triangle to a point. */
      if (restart)
          for (u32 k = 0; k < count; k++)
              if (read_guest_index(state, first + k) == rv) {
                  const u32 t0 = k - k % 3;
                  for (u32 j = t0; j < t0 + 3 && j < count; j++)
                      memcpy(&out[j*s_vn], &out[(k == t0 ? (t0 + 1 < count ? t0 + 1 : t0) : t0)*s_vn], s_vn * sizeof(VPSlot));
              }
      if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += count; } }
    /* IDXDBG=<hex shader_program>: index range for that program's draws. An
     * index past the vertex array reads unmapped guest memory as zero, which
     * shows up as a spike triangle with a zero texcoord, not as a missing draw. */
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (PS3_LOG_FIRST(_n, 12)) {
          u32 lo = 0xFFFFFFFFu, hi = 0;
          for (u32 k = 0; k < count; k++) { u32 ix = read_guest_index(state, first + k);
              if (ix < lo) lo = ix; if (ix > hi) hi = ix; }
          fprintf(stderr, "[IDXDBG] first=%u count=%u idx=[%u..%u] dma=0x%X a0off=0x%X stride=%u%c",
                  first, count, lo, hi, state->index_array_dma,
                  state->vertex_attribs[0].offset, state->vertex_attribs[0].stride, 10); } } }
    /* DBG_LOCK tracking: projected centroid of this mesh, updated every draw. */
    { static const char* dl = (const char*)1; static u32 wantl = 0; static int mvpb = 256;
      if (dl == (const char*)1) { dl = getenv("RSX_DBG_VTX");
                                  wantl = dl ? (u32)strtoul(dl, NULL, 16) : 0;
                                  const char* mb = getenv("MVP_BASE");
                                  if (mb) mvpb = atoi(mb); }
      /* RSX_DBG_TRACK=1 tracks the content-identified duck without needing its
       * offset passed in (VRAM offsets move between runs). Re-read every call:
       * s_duck_raw is filled by the texture upload, which happens AFTER the
       * first draws, so caching it once left the tracker watching offset 0. */
      { static int dtrk = -1;
        if (dtrk < 0) { const char* e = getenv("RSX_DBG_TRACK"); dtrk = e ? atoi(e) : 0; }
        if (dtrk && s_duck_raw) wantl = s_duck_raw; }
      /* RSX_DBG_PICK=<first>: track ONLY the draw with that starting index. The
       * mesh is one big vertex buffer sliced into 256-index chunks, so averaging
       * across all of them converges on the centre of the whole field -- which is
       * where there is nothing in particular. A single slice is a stable target
       * and can be magnified without drifting off it. */
      static int pick = -1, pick_read = 0;
      if (!pick_read) { const char* e = getenv("RSX_DBG_PICK"); pick = e ? atoi(e) : -2; pick_read = 1; }
      if (wantl && s_d3d.cur_texs[0].raw == wantl && count
          && (pick == -2 || (int)first == pick)) {
          double sx = 0, sy = 0, sz = 0;
          for (u32 k = 0; k < count; k++) {
              sx += out[k*s_vn].v[0]; sy += out[k*s_vn].v[1]; sz += out[k*s_vn].v[2];
          }
          float v[4] = { (float)(sx/count), (float)(sy/count), (float)(sz/count), 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[mvpb + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          if (clip[3] > 1e-6f) {
              float nx = clip[0]/clip[3], ny = clip[1]/clip[3];
              if (nx > -2.0f && nx < 2.0f && ny > -2.0f && ny < 2.0f) {
                  s_lock_sx += nx; s_lock_sy += ny; s_lock_n++;
                  if (!s_lock_valid) {        /* seed so frame 1 is usable */
                      s_lock_x = nx; s_lock_y = ny; s_lock_valid = 1;
                  }
              }
          }
      } }
    /* RSX_DBG_SCALE=<f>: multiply attribute-0 positions for the draws binding
     * RSX_DBG_VTX's texture. The duck's object-space bbox is ~0.2 units and its
     * draws rasterize only a few dozen pixels per frame -- sub-pixel. Growing it
     * about its own origin tests the rest of the chain (index buffer, texture,
     * per-draw transform): if a duck-shaped, duck-coloured object appears, only
     * the scale is wrong. Diagnostic. */
    { static const char* ds = (const char*)1; static float sc = 0.0f;
      if (ds == (const char*)1) { ds = getenv("RSX_DBG_SCALE");
                                  sc = ds ? (float)atof(ds) : 0.0f; }
      static const char* dv2 = (const char*)1; static u32 want2 = 0;
      if (dv2 == (const char*)1) { dv2 = getenv("RSX_DBG_VTX");
                                   want2 = dv2 ? (u32)strtoul(dv2, NULL, 16) : 0; }
      if (sc > 0.0f && want2 && s_d3d.cur_texs[0].raw == want2 && count) {
        /* Magnify about a FIXED point captured from the first tracked draw, not
         * about each chunk's own centre -- recentring per chunk would stack every
         * chunk of the mesh on top of the others. Combined with VP_BYPASS (which
         * maps attribute 0 straight to clip space) this renders the mesh's real
         * geometry and texture at a readable size. */
        /* RSX_DBG_RECENTER=1: recentre EVERY chunk on its own centroid, overlaying
         * them. If each chunk is one instance of the same mesh they align into a
         * single silhouette; if they are arbitrary slices of one big mesh they
         * smear. Either way the answer is visible at a glance. */
        static int recen = -1;
        if (recen < 0) { const char* e = getenv("RSX_DBG_RECENTER"); recen = e ? atoi(e) : 0; }
        static int have_c = 0; static float ox = 0, oy = 0, oz = 0;
        if (!have_c || recen) {
            double sx = 0, sy = 0, sz = 0;
            for (u32 k = 0; k < count; k++) {
                sx += out[k*s_vn].v[0]; sy += out[k*s_vn].v[1]; sz += out[k*s_vn].v[2];
            }
            ox = (float)(sx/count); oy = (float)(sy/count); oz = (float)(sz/count);
            have_c = 1;
        }
        for (u32 k = 0; k < count; k++) {
            /* RSX_DBG_SHIFT="dx,dy": nudge after scaling. VP_BYPASS applies the
             * guest's posoffset, so a recentred mesh does not land at screen
             * centre -- without this the magnified geometry sits clipped against
             * the top edge. */
            static int shf = -1; static float dx = 0.0f, dy = 0.0f;
            if (shf < 0) { const char* e = getenv("RSX_DBG_SHIFT");
                           if (e) { double a=0,b=0; sscanf(e, "%lf,%lf", &a, &b);
                                    dx = (float)a; dy = (float)b; }
                           shf = 1; }
            out[k*s_vn].v[0] = (out[k*s_vn].v[0] - ox) * sc + dx;
            out[k*s_vn].v[1] = (out[k*s_vn].v[1] - oy) * sc + dy;
            /* Leave z alone: under VP_BYPASS the object z maps straight to clip
             * z, so scaling it walks the geometry out of the depth range and
             * everything clips away. */
            (void)oz;
        }
      } }
    /* RSX_DBG_VTX=<hex tex0 offset>: attribute-0 positions for the draws binding
     * that texture (see upload_tris_vp). The duck's meshes are indexed, so this
     * is the copy that actually fires for it. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 8) { n++;
        float mnx=1e30f,mny=1e30f,mnz=1e30f,mxx=-1e30f,mxy=-1e30f,mxz=-1e30f;
        for (u32 k = 0; k < count; k++) {
            float x=out[k*s_vn].v[0], y=out[k*s_vn].v[1], z=out[k*s_vn].v[2];
            if (x<mnx)mnx=x; if (y<mny)mny=y; if (z<mnz)mnz=z;
            if (x>mxx)mxx=x; if (y>mxy)mxy=y; if (z>mxz)mxz=z;
        }
        const rsx_vertex_attrib* _a3 = &state->vertex_attribs[3];
        fprintf(stderr, "[DUCKVTX] a3(en=%d type=%u size=%u stride=%u off=0x%08X freq=%u)"
                        " -> col0 v0=(%.3f %.3f %.3f %.3f)%c",
                _a3->enabled, _a3->type, _a3->size, _a3->stride, _a3->offset,
                _a3->frequency,
                out[3].v[0], out[3].v[1], out[3].v[2], out[3].v[3], 10);
        const rsx_vertex_attrib* _a0 = &state->vertex_attribs[0];
        fprintf(stderr, "[DUCKVTX] first=%u count=%u a0(type=%u size=%u stride=%u off=0x%08X)"
                        " obj-bbox x[%.3f,%.3f] y[%.3f,%.3f] z[%.3f,%.3f]%c",
                first, count, _a0->type, _a0->size, _a0->stride, _a0->offset,
                mnx,mxx, mny,mxy, mnz,mxz, 10);
        /* Project the object-space bbox corners through the first four transform
         * constants (the conventional MVP rows) and report NDC. Sub-pixel output
         * with correct vertices means the placement transform is the problem, and
         * the NDC extent says by how much. */
        { float cx=(mnx+mxx)*0.5f, cy=(mny+mxy)*0.5f, cz=(mnz+mxz)*0.5f;
          /* This title's Cg programs keep their MVP at c[256..259], not c[0..3]
           * (see the vp_uses_c03 note); projecting through c0 reported zeros. */
          static int MVP = -1;
          if (MVP < 0) { const char* e = getenv("MVP_BASE"); MVP = e ? atoi(e) : 256; }
          float v[4] = { cx, cy, cz, 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[MVP + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          float ex[4];
          { float e[4] = { mxx-cx, mxy-cy, mxz-cz, 0.0f };
            for (int r = 0; r < 4; r++) {
                const float* m = state->vertex_constants[MVP + r];
                ex[r] = m[0]*e[0] + m[1]*e[1] + m[2]*e[2];
            } }
          { int lo = -1, hi = -1, nz = 0;
            for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
                const float* m = state->vertex_constants[r];
                if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
            }
            fprintf(stderr, "[DUCKVTX]   constants: %d non-zero, slots %d..%d;", nz, lo, hi);
            for (int r = (lo < 0 ? 0 : lo); r < (lo < 0 ? 0 : lo) + 4 && r < RSX_MAX_VERTEX_CONSTANTS; r++)
                fprintf(stderr, " c%d=(%.3f %.3f %.3f %.3f)", r,
                        state->vertex_constants[r][0], state->vertex_constants[r][1],
                        state->vertex_constants[r][2], state->vertex_constants[r][3]);
            fprintf(stderr, "%c", 10); }
          fprintf(stderr, "[DUCKVTX]   mvp0=(%.3f %.3f %.3f %.3f) clip=(%.3f %.3f %.3f w=%.3f)",
                  state->vertex_constants[MVP][0], state->vertex_constants[MVP][1],
                  state->vertex_constants[MVP][2], state->vertex_constants[MVP][3],
                  clip[0], clip[1], clip[2], clip[3]);
          if (clip[3] > 1e-6f)
              fprintf(stderr, " ndc=(%.4f %.4f) half-extent-px=(%.2f %.2f)",
                      clip[0]/clip[3], clip[1]/clip[3],
                      ex[0]/clip[3]*640.0f, ex[1]/clip[3]*360.0f);
          fprintf(stderr, "%c", 10); }
      } }
    /* IDX_DBG=<N>: the first indices and the position they resolve to. An index
     * buffer read with the wrong element size or base yields huge indices and
     * degenerate triangles -- an INDEXED mesh vanishes while non-indexed
     * geometry in the same scene renders fine. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("IDX_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && count >= 3) { n++;
        extern u32 cellGcmResolveOffset(u32);
        const rsx_vertex_attrib* a0 = &state->vertex_attribs[0];
        u32 vbase = cellGcmResolveOffset(a0->offset & 0x7FFFFFFFu);
        u32 nz = 0; for (u32 q = 0; q < 0x1000u; q += 29) if (vm_base[vbase + q]) nz++;
        fprintf(stderr, "[IDX] idxoff=0x%X idx: %u %u %u | a0 off=0x%08X(->0x%08X nz=%u/142)"
                        " stride=%u size=%u type=%u  pos0=(%g %g %g)%c",
                state->index_array_offset,
                read_guest_index(state, first), read_guest_index(state, first+1),
                read_guest_index(state, first+2),
                a0->offset, vbase, nz, a0->stride, a0->size, a0->type,
                out[0].v[0], out[0].v[1], out[0].v[2], 10); } }
    t_batch->vp_vb_offset += count * s_vstride;
    return count;
}

/* Indexed TRIANGLE_STRIP / TRIANGLE_FAN, expanded CPU-side into a triangle
 * list (the whole VP path draws lists). DeferredShading's spline tube meshes
 * -- the octopus tentacles -- are indexed strips. Odd strip triangles swap
 * two vertices, as in upload_strip_vp: guest culling is honoured now, and
 * without the swap every second triangle comes out back-facing (God of War
 * HD's fullscreen 4-index quads lost their lower-right half). */
/* Strip/fan continuation across the DRAW_INDEX_ARRAY words of one BEGIN_END
 * (see upload_strip_vp_indexed); shared with the indexed strip path. */
static u32 s_sc_epoch = 0, s_sc_end = 0, s_sc_seg = 0, s_sc_ioff = 0; static int s_sc_fan = -1;
static int strip_cont_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("STRIP_CONT"); on = e ? atoi(e) : 1; }
    return on;
}

static u32 upload_strip_vp_indexed(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) { a0drop_dbg(state, count); return 0; }
    vp_attrs_dbg(state);
    vp_stride_for(state);
    if (count < 3) return 0;
    u32 maxv = (u32)((VP_VB_BYTES - t_batch->vp_vb_offset) / s_vstride);
    maxv -= maxv % 3;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + t_batch->vp_parity * VP_VB_BYTES + t_batch->vp_vb_offset);
    u32 rv;
    const int restart = restart_index_on(state, &rv);
    u32 o = 0;
    vc_begin_draw();
    /* A restart index ends the strip/fan; the next index starts a new one with
     * its own anchor and winding parity. Without this, MotorStorm PR's menu
     * mesh (u16 strips cut by 0xFFFF) read vertex 65535 as a corner and
     * stretched zero-normal triangles over the whole scene (black menu).
     *
     * DRAW_INDEX_ARRAY carries at most 256 indices, so a longer strip arrives
     * as consecutive words inside one BEGIN_END, and the GPU treats them as one
     * stream. Expanding each word as its own strip dropped two triangles at
     * every seam and, where a restart segment straddled a seam, restarted its
     * anchor and winding parity -- culling then threw away whole pieces of
     * MotorStorm PR's character creator driver (legs gone, stray slivers
     * beside him). Continue from where the previous word of the same
     * BEGIN_END left off. STRIP_CONT=0 disables. */
    u32 seg = first;        /* first index of the current strip/fan (absolute) */
    if (strip_cont_on() && s_sc_fan == fan && s_sc_epoch == state->begin_epoch && s_sc_end == first
        && s_sc_ioff == state->index_array_offset)
        seg = s_sc_seg;
    const u32 end = first + count;
    for (u32 k = first; k < end; k++) {
        if (restart && read_guest_index(state, k) == rv) { seg = k + 1; continue; }
        if (k < seg + 2) continue;
        if (o + 3 > maxv) break;
        const u32 t = k - seg - 2;
        u32 i0 = fan ? seg : k - 2;
        u32 i1 = k - 1, i2 = k;
        if (!fan && (t & 1)) { u32 tmp = i1; i1 = i2; i2 = tmp; }
        read_vp_vertex_cached(state, read_guest_index(state, i0), &out[o*s_vn]); o++;
        read_vp_vertex_cached(state, read_guest_index(state, i1), &out[o*s_vn]); o++;
        read_vp_vertex_cached(state, read_guest_index(state, i2), &out[o*s_vn]); o++;
    }
    s_sc_fan = fan; s_sc_epoch = state->begin_epoch; s_sc_end = end; s_sc_seg = seg;
    s_sc_ioff = state->index_array_offset;
    t_batch->vp_vb_offset += o * s_vstride;
    return o;
}

/* The same strip/fan assembly as upload_strip_vp_indexed, but through the
 * indexed run of upload_tris_vp_ix: each guest vertex is converted once and the
 * triangles become list indices. MotorStorm PR's character creator draws ~1.8M
 * strip indices a frame; expanded at 256 bytes a corner they overflowed the
 * vertex buffer ~10 times a frame, and every overflow drained the GPU, so the
 * screen ran at ~6 fps. Zero-area triangles (strip stitching) are dropped.
 * Returns 1 with *emitted indices, or 0 to take the list path. */
/* The fused strip loop in its own small functions: inside upload_strip_vp_ix
 * (184 KB once inlined) the loop kept n, nnew, maxix, gen, gi, gib, gip, rv
 * and seg on the stack. Same loop text, same results. Off by default (FS_SPLIT=1 turns it
 * on; unmeasured on the Deck). min/max are tracked while writing: gi is a GPU upload
 * buffer (write-combined), and a pass reading it back after the loop made
 * this ~5x slower on the Deck (0.1.2). Otherwise the
 * inline copy runs. */
typedef struct { u32 seg, n, nnew, minix, maxix, m; } FsSt;
#define FSX_RES(V, S) do { if ((S) == ~0u) { const u32 _v = (V);                 if (_v >= (1u << 20)) { ixg_abort(3); return 0; }                 IxEnt* const _e = &ent[_v];                 if (_e->stamp != gen) { _e->stamp = gen; _e->slot = (S) = n++;                     if (_v < minix) minix = _v; if (_v > maxix) maxix = _v; gi[nnew++] = _v; }                 else (S) = _e->slot; } } while (0)
#define FSX_STRIP(LD, RST, FAN) do {             u32 pm2 = (first >= seg + 2) ? LD(gip, first - 2) : 0;             u32 pm1 = (first >= seg + 1) ? LD(gip, first - 1) : 0;             u32 fa  = (first > seg) ? LD(gip, seg) : 0;             u32 s2 = ~0u, s1 = ~0u, sf = ~0u;             for (u32 k = first; k < gend; k++) {                 const u32 cur = LD(gip, k); u32 sc = ~0u;                 if (RST && cur == rv) { seg = k + 1; continue; }                 if (FAN && k == seg) { fa = cur; sf = ~0u; }                 if (k >= seg + 2) {                     if (FAN) {                         if (fa != pm1 && pm1 != cur && fa != cur) {                             FSX_RES(fa, sf); FSX_RES(pm1, s1); FSX_RES(cur, sc);                             gib[m] = sf; gib[m + 1] = s1; gib[m + 2] = sc; m += 3; }                     } else if (pm2 != pm1 && pm1 != cur && pm2 != cur) {                         if ((k - seg) & 1) { FSX_RES(pm2, s2); FSX_RES(cur, sc); FSX_RES(pm1, s1);                             gib[m] = s2; gib[m + 1] = sc; gib[m + 2] = s1; }                         else { FSX_RES(pm2, s2); FSX_RES(pm1, s1); FSX_RES(cur, sc);                             gib[m] = s2; gib[m + 1] = s1; gib[m + 2] = sc; }                         m += 3;                     }                 }                 pm2 = pm1; pm1 = cur; s2 = s1; s1 = sc;             } } while (0)
#define FSX_FN(NAME, LD, RST, FAN) static __attribute__((noinline)) int NAME(const u8* gip, u32 first, u32 gend, u32 rv, IxEnt* const ent, const u32 gen, u32* const gi, u32* const gib, FsSt* st) {     u32 seg = st->seg, n = st->n, nnew = 0, m = 0, minix = 0xFFFFFFFFu, maxix = 0; (void)rv;     FSX_STRIP(LD, RST, FAN);     st->seg = seg; st->n = n; st->nnew = nnew; st->minix = minix; st->maxix = maxix; st->m = m; return 1; }
FSX_FN(fsx_16_r_f, ix_ld16, 1, 1)
FSX_FN(fsx_16_r_s, ix_ld16, 1, 0)
FSX_FN(fsx_16_n_f, ix_ld16, 0, 1)
FSX_FN(fsx_16_n_s, ix_ld16, 0, 0)
FSX_FN(fsx_32_r_f, ix_ld32, 1, 1)
FSX_FN(fsx_32_r_s, ix_ld32, 1, 0)
FSX_FN(fsx_32_n_f, ix_ld32, 0, 1)
FSX_FN(fsx_32_n_s, ix_ld32, 0, 0)
#undef FSX_FN
#undef FSX_STRIP
#undef FSX_RES
typedef int (*FsxFn)(const u8*, u32, u32, u32, IxEnt*, u32, u32*, u32*, FsSt*);
static const FsxFn s_fsx[8] = { fsx_16_r_f, fsx_16_r_s, fsx_16_n_f, fsx_16_n_s, fsx_32_r_f, fsx_32_r_s, fsx_32_n_f, fsx_32_n_s };
static int upload_strip_vp_ix(const rsx_state* state, u32 first, u32 count, int fan, int cont, u32* emitted)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    *emitted = 0;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped || !s_d3d.vp_ib_mapped) return 0;
    if (!state->vertex_attribs[0].enabled || count < 1) return 0;
    if ((u64)t_batch->vp_ib_offset + (u64)count * 3 > VP_MAX_INDICES) return 0;
    if (!s_ix_ent) {
        s_ix_ent = (IxEnt*)calloc(1u << 20, sizeof(IxEnt));
        if (!s_ix_ent) return 0;
    }
    u32 rv;
    const int restart = restart_index_on(state, &rv);
    u32 seg = first;
    if (strip_cont_on() && s_sc_fan == fan && s_sc_epoch == state->begin_epoch && s_sc_end == first
        && s_sc_ioff == state->index_array_offset)
        seg = s_sc_seg;
    ix_lazy_flush(cont);
    if (!cont) {
        if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }
        s_ix_vbyte  = t_batch->vp_vb_offset; s_ix_vstride = vp_stride_for(state);
        s_ix_nverts = 0; s_rg_lo = s_rg_hi = 0;
        s_ix_gpu = gf_mode(state); if (s_ix_gpu) s_ix_vbyte = t_batch->gf_vbyte;
    }
    static int s_strip_fuse = -1;
    if (s_strip_fuse < 0) { const char* e = getenv("STRIP_FUSE"); s_strip_fuse = !(e && e[0] == '0'); }
    if (s_ix_gpu && s_strip_fuse && ixg_room(state, count + 3)) {
        /* Fused path: assemble triangles and remap to slots in one pass,
         * writing slots straight into the index buffer. Slots resolve in
         * a,b,c emit order, so the result matches the two-pass path. */
        const u8* gip = vm_base + cellGcmResolveLocated(((state->index_array_dma & 0xF) == 0), state->index_array_offset);
        const int g16 = (((state->index_array_dma >> 4) & 0xF) == 1);
        u32* const gib = (u32*)s_d3d.vp_ib_mapped + (u64)t_batch->vp_parity * VP_MAX_INDICES + t_batch->vp_ib_offset;
        u32* const gi = (u32*)s_d3d.gf_gi_m + (u64)t_batch->vp_parity * GF_GI_MAX + t_batch->gf_verts;
        IxEnt* const ent = s_ix_ent; const u32 gen = s_ix_gen;
        u32 n = s_ix_nverts, nnew = 0, minix = 0xFFFFFFFFu, maxix = 0;
        u32 m = 0; const u32 gend = first + count;
#define FS_RES(V, S) do { if ((S) == ~0u) { const u32 _v = (V);                 if (_v >= (1u << 20)) { ixg_abort(3); return 0; }                 IxEnt* const _e = &ent[_v];                 if (_e->stamp != gen) { _e->stamp = gen; _e->slot = (S) = n++;                     if (_v < minix) minix = _v; if (_v > maxix) maxix = _v; gi[nnew++] = _v; }                 else (S) = _e->slot; } } while (0)
#define FS_STRIP(LD, RST, FAN) do {             u32 pm2 = (first >= seg + 2) ? LD(gip, first - 2) : 0;             u32 pm1 = (first >= seg + 1) ? LD(gip, first - 1) : 0;             u32 fa  = (first > seg) ? LD(gip, seg) : 0;             u32 s2 = ~0u, s1 = ~0u, sf = ~0u;             for (u32 k = first; k < gend; k++) {                 const u32 cur = LD(gip, k); u32 sc = ~0u;                 if (RST && cur == rv) { seg = k + 1; continue; }                 if (FAN && k == seg) { fa = cur; sf = ~0u; }                 if (k >= seg + 2) {                     if (FAN) {                         if (fa != pm1 && pm1 != cur && fa != cur) {                             FS_RES(fa, sf); FS_RES(pm1, s1); FS_RES(cur, sc);                             gib[m] = sf; gib[m + 1] = s1; gib[m + 2] = sc; m += 3; }                     } else if (pm2 != pm1 && pm1 != cur && pm2 != cur) {                         if ((k - seg) & 1) { FS_RES(pm2, s2); FS_RES(cur, sc); FS_RES(pm1, s1);                             gib[m] = s2; gib[m + 1] = sc; gib[m + 2] = s1; }                         else { FS_RES(pm2, s2); FS_RES(pm1, s1); FS_RES(cur, sc);                             gib[m] = s2; gib[m + 1] = s1; gib[m + 2] = sc; }                         m += 3;                     }                 }                 pm2 = pm1; pm1 = cur; s2 = s1; s1 = sc;             } } while (0)
#define FS_STRIP_W(LD) do {             if (restart) { if (fan) FS_STRIP(LD, 1, 1); else FS_STRIP(LD, 1, 0); }             else         { if (fan) FS_STRIP(LD, 0, 1); else FS_STRIP(LD, 0, 0); } } while (0)
        if (!fan && g16 && ixr_mode()) {
            const u32 from = first >= seg + 2 ? first - 2 : seg; u32 mn, mx, pre[4], d;
            const int cuts = ixr_minmax(gip + (u64)from * 2, gend - from, restart ? (int)rv : -1, &mn, &mx);
            if (ixr_dense(mn, mx, count) && ixr_place(state, mn, mx, pre, &d)) {
                const u32 seg0 = seg;
                if (!cuts) m = ixr_strip(gip, seg, gend, first, d, gib);
                else for (u32 a = first;;) {
                    const u32 b = ixr_next(gip, a, gend, rv);
                    m += ixr_strip(gip, seg, b, a, d, gib + m);
                    if (b == gend) break;
                    seg = a = b + 1;
                }
                if (m) { if (!ix_gpu_call(state, first, count, gip, 1, 0, 0, gib, NULL, m, pre)) return 0; }
                else { s_rg_lo = s_rg_hi = 0; s_ix_run_valid = 1; }     /* nothing drawn: the vertices were not queued */
                if (ixr_mode() == 2) ixr_check_strip(gip, seg0, first, gend, restart, rv, gib, m, d);
                ixr_stat(m ? pre[1] : 0);
                s_sc_fan = fan; s_sc_epoch = state->begin_epoch; s_sc_end = gend; s_sc_seg = seg;
                s_sc_ioff = state->index_array_offset;
                *emitted = m;
                return 1;
            }
        }
        /* IX_CACHE (off by default, =1 on; measured 12-09: 97% hits, no fps gain): a strip/fan draw that starts a fresh run
         * (no continuation, no carried strip state) assembles to a result that
         * depends only on its own index bytes. Keep that result across frames
         * and reuse it when the bytes compare equal: slots (run-relative), the
         * new-vertex list and its index range, and restore the stamp table so a
         * following continuation draw still finds these vertices. */
        static int s_ixc = -1;
        if (s_ixc < 0) { const char* e = getenv("IX_CACHE"); s_ixc = (e && e[0] == '1'); }
        IxcEnt* ixc = NULL;
        const u32 ibytes = count * (g16 ? 2u : 4u);
        if (s_ixc && !cont && seg == first && n == 0 && ibytes <= (1u << 20)) {
            const u32 key_h = (state->index_array_offset * 2654435761u) ^ (first * 40503u) ^ (count * 2246822519u) ^
                              ((u32)fan << 1) ^ (u32)g16 ^ ((u32)restart << 2) ^ (restart ? rv * 3266489917u : 0);
            ixc = &s_ixc_tab[(key_h >> 16) & (IXC_N - 1)];
            if (ixc->blob && ixc->ioff == state->index_array_offset && ixc->dma == state->index_array_dma &&
                ixc->first == first && ixc->count == count && ixc->fan == (u8)fan && ixc->restart == (u8)restart &&
                ixc->rv == (restart ? rv : 0) && !memcmp(ixc->blob, gip + (u64)first * (g16 ? 2 : 4), ibytes)) {
                const u32 hm = ixc->m, hn = ixc->nnew;
                const u32* sl = (const u32*)(ixc->blob + ((ibytes + 3) & ~3u));
                const u32* gv = sl + hm;
                memcpy(gib, sl, (size_t)hm * 4);
                memcpy(gi, gv, (size_t)hn * 4);
                for (u32 j = 0; j < hn; j++) { IxEnt* const e = &ent[gv[j]]; e->stamp = gen; e->slot = j; }
                s_ixc_hit++;
                if ((s_ixc_hit & 0x3FFFFu) == 0) fprintf(stderr, "[IXC] hits %llu misses %llu%c", s_ixc_hit, s_ixc_miss, 10);
                if (hm) {
                    const u32 pre[4] = { hn, hn, ixc->minix, ixc->maxix };
                    if (!ix_gpu_call(state, first, count, gip, g16, 0, 0, gib, NULL, hm, pre)) return 0;
                } else s_ix_run_valid = 1;
                s_sc_fan = fan; s_sc_epoch = state->begin_epoch; s_sc_end = gend; s_sc_seg = ixc->seg_out;
                s_sc_ioff = state->index_array_offset;
                *emitted = hm;
                return 1;
            }
        }
        const unsigned long long _vt0 = s_vs_on > 0 ? __rdtsc() : 0;
        static int s_fs_split = -1;
        if (s_fs_split < 0) { const char* e = getenv("FS_SPLIT"); s_fs_split = (e && e[0] == '1'); }
        if (s_fs_split) {
            FsSt fst = { seg, n, 0, 0, 0, 0 };
            if (!s_fsx[(g16 ? 0 : 4) + (restart ? 0 : 2) + (fan ? 0 : 1)](gip, first, gend, rv, ent, gen, gi, gib, &fst)) return 0;
            seg = fst.seg; n = fst.n; nnew = fst.nnew; minix = fst.minix; maxix = fst.maxix; m = fst.m;
        } else if (g16) FS_STRIP_W(ix_ld16); else FS_STRIP_W(ix_ld32);
        if (_vt0) s_vsp[0] += __rdtsc() - _vt0;
#undef FS_STRIP_W
#undef FS_STRIP
#undef FS_RES
        if (ixc) {   /* store this fresh run's result for the next frames */
            const size_t need = ((ibytes + 3) & ~3u) + ((size_t)m + nnew) * 4;
            if (need <= (4u << 20)) {
                if (ixc->cap < need) { free(ixc->blob); ixc->blob = (u8*)malloc(need); ixc->cap = ixc->blob ? (u32)need : 0; }
                if (ixc->blob) {
                    memcpy(ixc->blob, gip + (u64)first * (g16 ? 2 : 4), ibytes);
                    u32* sl = (u32*)(ixc->blob + ((ibytes + 3) & ~3u));
                    memcpy(sl, gib, (size_t)m * 4); memcpy(sl + m, gi, (size_t)nnew * 4);
                    ixc->ioff = state->index_array_offset; ixc->dma = state->index_array_dma;
                    ixc->first = first; ixc->count = count; ixc->fan = (u8)fan; ixc->restart = (u8)restart;
                    ixc->rv = restart ? rv : 0; ixc->m = m; ixc->nnew = nnew;
                    ixc->minix = minix; ixc->maxix = maxix; ixc->seg_out = seg;
                    s_ixc_miss++;
                }
            }
        }
        if (m) {
            const u32 pre[4] = { n, nnew, minix, maxix };
            if (!ix_gpu_call(state, first, count, gip, g16, 0, 0, gib, NULL, m, pre)) return 0;
        } else s_ix_run_valid = 1;
        s_sc_fan = fan; s_sc_epoch = state->begin_epoch; s_sc_end = gend; s_sc_seg = seg;
        s_sc_ioff = state->index_array_offset;
        *emitted = m;
        return 1;
    }
    if (s_ix_gpu) {
        static u32* gxb; static u64 gxcap;
        if ((u64)count * 3 > gxcap) {
            gxcap = (u64)count * 3 + 4096; free(gxb); gxb = (u32*)malloc(gxcap * sizeof(u32));
            if (!gxb) { gxcap = 0; s_ix_run_valid = 0; return 0; }
        }
        const u8* gip = vm_base + cellGcmResolveLocated(((state->index_array_dma & 0xF) == 0), state->index_array_offset);
        const int g16 = (((state->index_array_dma >> 4) & 0xF) == 1);
        u32 m = 0; const u32 gend = first + count;
        /* Each index is decoded once: a sliding window keeps the previous two
         * and the fan anchor. seg <= first, and nothing in [seg, first) is a
         * restart, so the window preloads straight from the buffer. */
#define GX_STRIP(LD, RST, FAN) do {             u32 pm2 = (first >= seg + 2) ? LD(gip, first - 2) : 0;             u32 pm1 = (first >= seg + 1) ? LD(gip, first - 1) : 0;             u32 fa  = (first > seg) ? LD(gip, seg) : 0;             u32* const gw = gxb;             for (u32 k = first; k < gend; k++) {                 const u32 cur = LD(gip, k);                 if (RST && cur == rv) { seg = k + 1; continue; }                 if (FAN && k == seg) fa = cur;                 if (k >= seg + 2) {                     u32 a, b, c;                     if (FAN) { a = fa; b = pm1; c = cur; }                     else { a = pm2; if ((k - seg) & 1) { b = cur; c = pm1; } else { b = pm1; c = cur; } }                     if (a != b && b != c && a != c) { gw[m] = a; gw[m + 1] = b; gw[m + 2] = c; m += 3; }                 }                 pm2 = pm1; pm1 = cur;             } } while (0)
#define GX_STRIP_W(LD) do {             if (restart) { if (fan) GX_STRIP(LD, 1, 1); else GX_STRIP(LD, 1, 0); }             else         { if (fan) GX_STRIP(LD, 0, 1); else GX_STRIP(LD, 0, 0); } } while (0)
        if (g16) GX_STRIP_W(ix_ld16); else GX_STRIP_W(ix_ld32);
#undef GX_STRIP_W
#undef GX_STRIP
        u32* gib = (u32*)s_d3d.vp_ib_mapped + (u64)t_batch->vp_parity * VP_MAX_INDICES + t_batch->vp_ib_offset;
        if (m) {
            if (!ix_gpu_call(state, first, count, gip, g16, 0, 0, gib, gxb, m, NULL)) return 0;
        } else s_ix_run_valid = 1;
        s_sc_fan = fan; s_sc_epoch = state->begin_epoch; s_sc_end = gend; s_sc_seg = seg;
        s_sc_ioff = state->index_array_offset;
        *emitted = m;
        return 1;
    }
    VPSlot* vb = (VPSlot*)((u8*)s_d3d.vp_vb_mapped + t_batch->vp_parity * VP_VB_BYTES + s_ix_vbyte);
    u32* ib = (u32*)s_d3d.vp_ib_mapped + (u64)t_batch->vp_parity * VP_MAX_INDICES + t_batch->vp_ib_offset;
    u32 n = s_ix_nverts, o = 0;
    const u32 end = first + count;
    const int par = vpar_mode(state);
    pv_begin_call(par, cont, vb, state);
    if (s_vr_on > 0) s_vr_hash = 0;
    u8 pffast[16]; int pfplain = 0, ppc = 0;
    const int plain = !par && vp_plain_setup(state, pffast, &pfplain, &ppc);
    /* Index base resolved once per draw, as upload_tris_vp_ix does; going
     * through read_guest_index here resolved it three times per index. */
    const u8* ip = vm_base + cellGcmResolveLocated(((state->index_array_dma & 0xF) == 0), state->index_array_offset);
    const int sixteen = (((state->index_array_dma >> 4) & 0xF) == 1);
#define IXAT(i) (sixteen ? (((u32)ip[(u64)(i) * 2] << 8) | ip[(u64)(i) * 2 + 1])                          : (((u32)ip[(u64)(i) * 4] << 24) | ((u32)ip[(u64)(i) * 4 + 1] << 16) |                             ((u32)ip[(u64)(i) * 4 + 2] << 8) | ip[(u64)(i) * 4 + 3]))
    {
    /* Sliding window: each index decoded once (IXAT re-decoded every index
     * three times), globals hoisted to locals, and the VB bound turned into a
     * vertex-count limit. Same triangles, corner order and abort points as
     * before. seg <= first and [seg, first) holds no restart, so the window
     * preloads straight from the buffer, as GX_STRIP does. */
    IxEnt* const ent = s_ix_ent; const u32 gen = s_ix_gen;
    const u64 vstr = s_ix_vstride, vby = s_ix_vbyte;
    const u64 maxn = vstr ? (vby >= VP_VB_BYTES ? 0 : (VP_VB_BYTES - vby) / vstr) : ~0ull;
    const u32 vn = s_vn;
#define CS_CORNER(V) do { const u32 _ix = (V);             if (_ix >= (1u << 20) || (u64)n >= maxn) {                 s_ix_run_valid = 0;                 if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }                 pv_abort_call(par);                 return 0;             }             IxEnt* const _e = &ent[_ix];             if (_e->stamp != gen) {                 _e->stamp = gen; _e->slot = n;                 if (par) pv_push(_ix, n);                 else if (plain) vp_plain_vertex(_ix, vb[(u64)n * vn].v, pffast, pfplain, ppc, vn);                 else read_vp_vertex(state, _ix, &vb[(u64)n * vn]);                 n++;             }             ib[o++] = _e->slot; } while (0)
#define CS_STRIP(LD, RST, FAN) do {             u32 pm2 = (first >= seg + 2) ? LD(ip, first - 2) : 0;             u32 pm1 = (first >= seg + 1) ? LD(ip, first - 1) : 0;             u32 fa  = (first > seg) ? LD(ip, seg) : 0;             for (u32 k = first; k < end; k++) {                 const u32 cur = LD(ip, k);                 if (RST && cur == rv) { seg = k + 1; continue; }                 if (FAN && k == seg) fa = cur;                 if (k >= seg + 2) {                     u32 a, b, c;                     if (FAN) { a = fa; b = pm1; c = cur; }                     else { a = pm2; if ((k - seg) & 1) { b = cur; c = pm1; } else { b = pm1; c = cur; } }                     if (a != b && b != c && a != c) { CS_CORNER(a); CS_CORNER(b); CS_CORNER(c); }                 }                 pm2 = pm1; pm1 = cur;             } } while (0)
#define CS_STRIP_W(LD) do {             if (restart) { if (fan) CS_STRIP(LD, 1, 1); else CS_STRIP(LD, 1, 0); }             else         { if (fan) CS_STRIP(LD, 0, 1); else CS_STRIP(LD, 0, 0); } } while (0)
    static int s_cpu_strip_old = -1;
    if (s_cpu_strip_old < 0) { const char* e = getenv("CPU_STRIP_OLD"); s_cpu_strip_old = (e && e[0] == '1'); }
    static int s_strip_carry = -1;
    if (s_strip_carry < 0) { const char* e = getenv("VTX_STRIP_FAST"); s_strip_carry = !(e && e[0] == '0'); }
    if (s_cpu_strip_old) {
    for (u32 k = first; k < end; k++) {
        if (restart && IXAT(k) == rv) { seg = k + 1; continue; }
        if (k < seg + 2) continue;
        const u32 t = k - seg - 2;
        u32 i0 = fan ? seg : k - 2;
        u32 i1 = k - 1, i2 = k;
        if (!fan && (t & 1)) { u32 tmp = i1; i1 = i2; i2 = tmp; }
        const u32 g[3] = { IXAT(i0), IXAT(i1), IXAT(i2) };
        if (g[0] == g[1] || g[1] == g[2] || g[0] == g[2]) continue;
        for (int c = 0; c < 3; c++) {
            const u32 ix = g[c];
            if (ix >= (1u << 20) || (u64)s_ix_vbyte + (u64)(n + 1) * s_ix_vstride > VP_VB_BYTES) {
                /* Nothing of this word is published; the list path redoes it. */
                s_ix_run_valid = 0;
                if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }
                pv_abort_call(par);
                return 0;
            }
            if (s_ix_ent[ix].stamp != s_ix_gen) {
                s_ix_ent[ix].stamp = s_ix_gen;
                s_ix_ent[ix].slot = n;
                if (par) pv_push(ix, n);
                else if (plain) vp_plain_vertex(ix, vb[(u64)n * s_vn].v, pffast, pfplain, ppc, s_vn);
                else read_vp_vertex(state, ix, &vb[(u64)n * s_vn]);
                n++;
            }
            ib[o++] = s_ix_ent[ix].slot;
        }
    }
#define CS_RES(IX, SL) do { const u32 _ix = (IX); if (_ix >= (1u << 20) || (u64)n >= maxn) { s_ix_run_valid = 0; if (++s_ix_gen == 0) { memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; } pv_abort_call(par); return 0; } IxEnt* const _e = &ent[_ix]; if (_e->stamp != gen) { _e->stamp = gen; _e->slot = n; if (par) pv_push(_ix, n); else if (plain) vp_plain_vertex(_ix, vb[(u64)n * vn].v, pffast, pfplain, ppc, vn); else read_vp_vertex(state, _ix, &vb[(u64)n * vn]); n++; } SL = _e->slot; } while (0)
    /* Strip with slot carry: the two reused corners of each triangle keep the
     * slot resolved by the previous triangle, so only the new corner (or one
     * skipped by a degenerate) goes through the stamp table. Corners still
     * resolve in a,b,c order, so slots and output match CS_STRIP. */
#define CS_STRIPC(LD, RST) do { u32 pm2 = (first >= seg + 2) ? LD(ip, first - 2) : 0; u32 pm1 = (first >= seg + 1) ? LD(ip, first - 1) : 0; u32 s2 = 0, s1 = 0; int v2 = 0, v1 = 0; const u32* const _rvp = &rv; const u32 _rv = *_rvp; for (u32 k = first; k < end; k++) { const u32 cur = LD(ip, k); if (_pfk && k + _pfk < end) { const u32 _nx = LD(ip, k + _pfk); for (int _j = 0; _j < t_p4.na; _j++) _mm_prefetch((const char*)(t_p4.a[_j].base + (u32)(_nx * t_p4.a[_j].stride)), _MM_HINT_T0); } if (RST && cur == _rv) { seg = k + 1; v1 = v2 = 0; continue; } u32 sc = 0; int vc = 0; if (k >= seg + 2 && pm2 != pm1 && pm1 != cur && pm2 != cur) { if (!v2) CS_RES(pm2, s2); if ((k - seg) & 1) { CS_RES(cur, sc); if (!v1) CS_RES(pm1, s1); ib[o] = s2; ib[o + 1] = sc; ib[o + 2] = s1; } else { if (!v1) CS_RES(pm1, s1); CS_RES(cur, sc); ib[o] = s2; ib[o + 1] = s1; ib[o + 2] = sc; } o += 3; vc = 1; v1 = 1; } pm2 = pm1; s2 = s1; v2 = v1; pm1 = cur; s1 = sc; v1 = vc; } } while (0)
    } else if (s_strip_carry && !fan) {
        static int s_pfk = -1; if (s_pfk < 0) { const char* e = getenv("VTX_PREFETCH"); s_pfk = e ? atoi(e) : 0; }
        const u32 _pfk = (plain && t_p4.on) ? (u32)s_pfk : 0;
        if (sixteen) { if (restart) CS_STRIPC(ix_ld16, 1); else CS_STRIPC(ix_ld16, 0); }
        else         { if (restart) CS_STRIPC(ix_ld32, 1); else CS_STRIPC(ix_ld32, 0); }
    } else if (sixteen) CS_STRIP_W(ix_ld16); else CS_STRIP_W(ix_ld32);
#undef CS_STRIPC
#undef CS_RES
#undef CS_STRIP_W
#undef CS_STRIP
#undef CS_CORNER
    }
#undef IXAT
    if (!par) vs_hist(n - s_ix_nverts);
    if (!par && s_vr_on > 0) { vr_call(state, fan ? 6 : 7, first, count, n - s_ix_nverts, ip + (u64)first * (sixteen ? 2 : 4), sixteen); s_vr_hash = 0; }
    s_sc_fan = fan; s_sc_epoch = state->begin_epoch; s_sc_end = end; s_sc_seg = seg;
    s_sc_ioff = state->index_array_offset;
    t_batch->vp_vb_offset += (n - s_ix_nverts) * s_ix_vstride;
    s_ix_nverts = n;
    t_batch->vp_ib_offset += o;
    s_ix_run_valid = 1;
    *emitted = o;
    return 1;
}

/* A guest frame that needs more vertices, indices or draw records than one
 * batch holds used to lose its tail: uploads truncated or emitted nothing and
 * the draw was dropped. MotorStorm PR's in-game frames overflow before their
 * last passes, so the final composite into the display buffer never ran and
 * every late frame was black (run57). Instead, execute what is recorded so far
 * (render_frame drains the GPU first) and keep going in a fresh batch. Presents
 * only if the batch already drew into the display. VB_FLUSH=0 disables. */
static void vb_flush_if_full(u32 count)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VB_FLUSH"); on = e ? atoi(e) : 1; }
    if (!on || !s_d3d.initialized || t_batch->draw_count == 0) return;
    const u64 need = (u64)count * 3;   /* worst-case expansion (strips/fans) */
    const int full = (u64)t_batch->vp_vb_offset + need * VP_VERT_STRIDE > VP_VB_BYTES
                  || (u64)t_batch->vb_offset + need * sizeof(BasicVertex) > (u64)MAX_VERTICES * VERTEX_STRIDE
                  || (u64)t_batch->vp_ib_offset + need > VP_MAX_INDICES
                  || t_batch->draw_count + 2 >= MAX_DRAWS;
    if (!full) return;
    if ((u64)t_batch->vp_vb_offset + need * VP_VERT_STRIDE > VP_VB_BYTES) s_perf_why[0]++;
    else if ((u64)t_batch->vb_offset + need * sizeof(BasicVertex) > (u64)MAX_VERTICES * VERTEX_STRIDE) s_perf_why[1]++;
    else if ((u64)t_batch->vp_ib_offset + need > VP_MAX_INDICES) s_perf_why[2]++;
    else s_perf_why[3]++;
    int disp = 0;
    for (u32 i = 0; i < t_batch->draw_count && i < MAX_DRAWS; i++)
        if (!t_batch->draws[i].is_clear && t_batch->draws[i].rt_off == 0) { disp = 1; break; }
    { static int n = 0; if (getenv("VBFULL") && PS3_LOG_FIRST(n, 20))
        fprintf(stderr, "[VBFLUSH] draws=%u vp_vb=%u verts ib=%u next=%u present=%d%c",
                t_batch->draw_count, t_batch->vp_vb_offset / VP_VERT_STRIDE,
                t_batch->vp_ib_offset, count, disp, 10); }
    /* Never present a partial frame, and keep the backbuffer for the next
     * batch: presenting here and clearing at the next render_frame wiped the
     * tonemapped scene, so only the UI drawn after the flush showed (run61). */
    s_vbflush_n++;
    const int saved = s_present_this_frame;
    s_present_this_frame = 0;
    render_frame();
    s_present_this_frame = saved;
    s_bb_keep = 1;
}

/* The draw's texture units: the state the draw before it used, unless a bind changed one since
 * (most draws in a row share all 16 units, 900 bytes that every pass had to read per draw). */
static void rec_tex_state(D3D12DrawRecord* dr)
{
    _Static_assert(sizeof s_tex_none.t == sizeof s_d3d.cur_texs, "tex layout");
    _Static_assert(offsetof(DrawTex, vdepth) - offsetof(DrawTex, off) == 13 * 4, "tex layout");
    DrawBatch* const b = t_batch;
    DrawTexState* t = b->tex_n ? &b->texs[b->tex_n - 1] : NULL;
    if (!t || memcmp(t->t, s_d3d.cur_texs, sizeof t->t)) {
        if (b->tex_n < MAX_DRAWS) b->tex_n++;      /* one a draw at most */
        t = &b->texs[b->tex_n - 1];
        memcpy(t->t, s_d3d.cur_texs, sizeof t->t);
        t->shd_ep = t->samp_ep = 0;
    }
    dr->tex = t->t; dr->pview = dr->mdup = 0; memset(dr->mdvb, 0, sizeof dr->mdvb);
    memset(dr->tex_rt, 0xFF, sizeof dr->tex_rt);
}

/* QUADS_GPU (default 1, =0 off): non-indexed quads, the particles, take the GPU fetch path as an
 * indexed run of their own: 4 vertices and 6 indices a quad. Few quads are cheaper on the CPU. */
static u32 upload_quads_gpu(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    static int on = -1;
    if (on < 0) { const char* e = getenv("QUADS_GPU"); on = !(e && e[0] == '0'); }
    const u32 q = count / 4;
    if (!on || q < 4 || !state || !vm_base || !s_d3d.vp_ib_mapped || !state->vertex_attribs[0].enabled || !gf_mode(state) || first + count < first) return 0;
    if ((u64)t_batch->vp_ib_offset + (u64)q * 6 > VP_MAX_INDICES) return 0;
    {   /* a window not shaped like the frame: vp_record_cb reads where quads on the display buffer sit */
        static unsigned long long fr = ~0ull; static int odd = 0;
        if (fr != s_d3d.frame_count) { float sx, sy; fr = s_d3d.frame_count; rsx_host_hud_scale(&sx, &sy); odd = sx < 1.0f || sy < 1.0f || rsx_multiscreen_layout() >= 2; }
        u32 w = 0;
        if (odd && current_rt_off(&w, NULL, NULL) == 0 && w == 0) return 0;
    }
    ix_lazy_flush(0);
    if (++s_ix_gen == 0) { if (s_ix_ent) memset(s_ix_ent, 0, (1u << 20) * sizeof(IxEnt)); s_ix_gen = 1; }
    s_ix_vstride = vp_stride_for(state); s_ix_vbyte = t_batch->gf_vbyte; s_ix_nverts = 0; s_rg_lo = s_rg_hi = 0; s_ix_gpu = 1;
    u32 pre[4], d, *ib = (u32*)s_d3d.vp_ib_mapped + (u64)t_batch->vp_parity * VP_MAX_INDICES + t_batch->vp_ib_offset;
    if (!ixr_place(state, first, first + q * 4 - 1, pre, &d)) { s_ix_run_valid = 0; return 0; }
    for (u32 k = 0; k < q; k++, ib += 6) {
        const u32 v = k * 4;
        _mm_storeu_si128((__m128i*)ib, _mm_setr_epi32((int)v, (int)v + 1, (int)v + 2, (int)v)); _mm_storel_epi64((__m128i*)(ib + 4), _mm_setr_epi32((int)v + 2, (int)v + 3, 0, 0));
    }
    const u32 n = ix_gpu_call(state, 0, 0, vm_base, 1, 0, 0, NULL, NULL, q * 6, pre);
    s_ix_run_valid = 0;         /* nothing continues it */
    return n;
}

static void d3d12_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    if (s_pv_n && (!s_d3d.current_rsx_state || s_d3d.current_rsx_state->begin_epoch != s_pv_epoch)) pv_flush_pending();
    s_fp_gen++;
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] arrays callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    /* Log the first 20 calls in detail, then every 1000th to show liveness
     * without flooding. */
    static u64 s_total = 0;
    if (s_total < 20 || (s_total % 1000) == 0) {
        printf("[D3D12] draw_arrays #%llu prim=%u first=%u count=%u\n",
               (unsigned long long)s_total, primitive, first, count);
    }
    s_total++;

    if (!s_d3d.pipeline_ready || !s_d3d.vb_mapped) return;
    if (count == 0 || count > MAX_VERTICES) return;
    s_perf_prim[0][primitive & 15] += count;
    vb_flush_if_full(count);
    vs_arrays(s_d3d.current_rsx_state, primitive, count);
    s_vpa_first = first; s_vpa_count = count; s_vpa_prim = primitive | 0x100;   /* 0x100: arrays */

    /* QUADS (prim 8) have no D3D12 topology; expand to a triangle list.
     * dbgfont draws all text as quads. Prefer the real vertex-program path
     * (exact position + texcoord): upload raw float4 attrib0 into vp_vb and
     * mark the draw is_vp; render_frame compiles the VP and draws it. Fall
     * back to the frac-approximation textured path if VP resources are absent. */
    if (primitive == RSX_PRIMITIVE_QUADS) {
        /* Prefer the real vertex-program path whenever VP resources exist --
         * NOT only when a texture is bound. Requiring tex_bound routed vkcube's
         * UNtextured cube to the fixed-function fallback, which never applies the
         * VP's MVP transform, so the cube was drawn in object space and clipped
         * off-screen. Untextured VP draws now render via the colour PSO. */
        if (s_d3d.vp_vb_mapped && s_d3d.vp_root_sig) {
            u32 rec = t_batch->vp_vb_offset;
            const u32 ib0 = t_batch->vp_ib_offset;
            u32 emitted = upload_quads_gpu(s_d3d.current_rsx_state, first, count);
            const int qgpu = emitted != 0;
            if (!qgpu) emitted = upload_quads_vp(s_d3d.current_rsx_state, first, count);
            if (emitted && t_batch->draw_count < MAX_DRAWS) {
                D3D12DrawRecord* dr = &t_batch->draws[t_batch->draw_count];
                dr->vb_byte_offset = rec;
                dr->vertex_count   = emitted;
                dr->indexed        = qgpu;
                if (qgpu) { dr->vb_byte_offset = s_ix_vbyte; dr->vertex_count = s_ix_nverts; dr->ib_first = ib0; dr->index_count = emitted; }
                dr->topology       = RSX_TOPOLOGY_TRIANGLES;
                dr->textured       = s_d3d.tex_bound;
                dr->is_vp          = 1;
                dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0;
                dr->fp_ctrl = rec_fp_ctrl();
                dr->cull = rsx_cull_key(s_d3d.current_rsx_state); dr->zs_key = rsx_zs_key(s_d3d.current_rsx_state); dr->stencil_ref = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->stencil_ref : 0; if (s_d3d.current_rsx_state) { dr->db_min = rsx_db_float(s_d3d.current_rsx_state->depth_bounds_min, 0.0f); dr->db_max = rsx_db_float(s_d3d.current_rsx_state->depth_bounds_max, 1.0f); }
        dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
            dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
        dr->gprim = primitive;
                dr->cmask = 0xF;
                if (s_d3d.current_rsx_state) {
                    u32 _cm = s_d3d.current_rsx_state->color_mask;
                    dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                              | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                              | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                              | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
                    dr->cmask |= rsx_mrt_cmask_bits(s_d3d.current_rsx_state);
                }
                dr->alpha_ctl = 0;
                if (s_d3d.current_rsx_state)
                    dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                                  | ((s_d3d.current_rsx_state->alpha_func & 0xFFu) << 8)
                                  | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
                dr->shader_window = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_window : 0;
                dr->shader_packer = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_packer : 0;
                rec_tex_state(dr);
                dr->tex_slot = -1;
                dr->vs_idx = vp_get_vs(s_d3d.current_rsx_state); if (s_d3d.current_rsx_state) vp_stride_for(s_d3d.current_rsx_state); dr->vstride = s_vstride; dr->vmask = s_fp.use; dr->gpu_vb = qgpu;
                dr->is_clear = 0;
                dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
                dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
                if (getenv("BLENDDBG")) { static u32 seen[32]; static int ns=0;
                    u32 k = (dr->blend ? 0x80000000u : 0u) | dr->blend_key;
                    int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
                    if (!f && ns<32) { seen[ns++]=k;
                        fprintf(stderr, "[BLEND] enable=%d key=0x%X%c",
                                dr->blend, dr->blend_key, 10); } }
                /* QUADFP=1: each distinct (fp, unit-0 format, blend) of a QUADS
                 * draw -- the title's particles. Diagnostic. */
                { static int qf = -1; if (qf < 0) qf = getenv("QUADFP") ? 1 : 0;
                  if (qf) { static u32 seen[256][2]; static int ns = 0;
                    const u32 k0 = dr->fp_addr, k1 = ((u32)s_d3d.cur_texs[0].fmt << 24) | (dr->blend_key & 0xFFFFFF);
                    int f = 0; for (int i = 0; i < ns; i++) if (seen[i][0] == k0 && seen[i][1] == k1) f = 1;
                    if (!f && ns < 256) { seen[ns][0] = k0; seen[ns][1] = k1; ns++;
                      fprintf(stderr, "[QUADFP] fp=0x%08X blend=%d key=0x%X at=0x%X n=%u t0 fmt=0x%02X %ux%u set=%d t1 fmt=0x%02X %ux%u%c",
                              dr->fp_addr, dr->blend, dr->blend_key, dr->alpha_ctl, count,
                              s_d3d.cur_texs[0].fmt, s_d3d.cur_texs[0].w, s_d3d.cur_texs[0].h, s_d3d.cur_texs[0].set,
                              s_d3d.cur_texs[1].fmt, s_d3d.cur_texs[1].w, s_d3d.cur_texs[1].h, 10);
                      if (s_d3d.current_rsx_state) { fprintf(stderr, "[QUADFP]   vs=%d divop=0x%X attrs:", dr->vs_idx, s_d3d.current_rsx_state->frequency_divider_op);
                        for (int ai_ = 0; ai_ < 16; ai_++) { const rsx_vertex_attrib* a_ = &s_d3d.current_rsx_state->vertex_attribs[ai_];
                          if (a_->enabled) fprintf(stderr, " %d:t%u s%u st%u f%u", ai_, a_->type, a_->size, a_->stride, a_->frequency); }
                        fprintf(stderr, "%c", 10);
                        { const rsx_vertex_attrib* a8 = &s_d3d.current_rsx_state->vertex_attribs[8];
                          if (a8->enabled && a8->type == 2 && a8->stride) {
                            extern uint8_t* vm_base; extern u32 cellGcmResolveLocated(int, u32);
                            for (int v_ = 0; v_ < 8; v_++) {
                              u32 ao = (a8->offset & 0x7FFFFFFFu) + (u32)v_ * a8->stride;
                              const u8* q = vm_base + ((a8->offset & 0x80000000u) ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
                              fprintf(stderr, "[QUADFP]   a8[%d]=(%g,%g,%g,%g)%c", v_, rsx_rd_bef(q), rsx_rd_bef(q+4), rsx_rd_bef(q+8), rsx_rd_bef(q+12), 10); } } } } } } }
                dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt); rec_zeta(dr);
                dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
                if (s_d3d.current_rsx_state) {
                    dr->vp_x = s_d3d.current_rsx_state->viewport_x;
                    dr->vp_y = s_d3d.current_rsx_state->viewport_y;
                    dr->vp_w = s_d3d.current_rsx_state->viewport_w;
                    dr->vp_h = s_d3d.current_rsx_state->viewport_h; ms_note_vp(dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, dr->rt_w, dr->rt_h);
                    dr->sc_x = s_d3d.current_rsx_state->scissor_x; dr->sc_y = s_d3d.current_rsx_state->scissor_y;
                    dr->sc_w = s_d3d.current_rsx_state->scissor_w; dr->sc_h = s_d3d.current_rsx_state->scissor_h;
                } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; dr->sc_x = dr->sc_y = 0; dr->sc_w = dr->sc_h = 4096; }
                dr->cb_slot = t_batch->draw_count;
                vp_record_cb(t_batch->draw_count, dr->vs_idx, dr);
                t_batch->draw_count++;
            }
            return;
        }
        u32 record_offset = t_batch->vb_offset;
        u32 emitted = upload_quads_from_rsx(first, count);
        if (emitted == 0) return;
        if (t_batch->draw_count < MAX_DRAWS) {
            t_batch->draws[t_batch->draw_count].vb_byte_offset = record_offset;
            t_batch->draws[t_batch->draw_count].vertex_count   = emitted;
            t_batch->draws[t_batch->draw_count].topology       = RSX_TOPOLOGY_TRIANGLES;
            t_batch->draws[t_batch->draw_count].textured       = s_d3d.tex_bound;
            t_batch->draws[t_batch->draw_count].tex            = s_tex_none.t;
            t_batch->draws[t_batch->draw_count].is_vp          = 0; t_batch->draws[t_batch->draw_count].gpu_vb = 0;
            t_batch->draws[t_batch->draw_count].is_clear       = 0;
            t_batch->draws[t_batch->draw_count].rt_off         = 0;
            t_batch->draw_count++;
        }
        return;
    }

    /* TRIANGLES (prim 5): same VP-path preference as quads -- the guest's
     * vertex program does the MVP transform (gcm/cube draws its cube this way);
     * the fixed-function fallback below applies no transform, so 3D geometry
     * ends up in object space (invisible/garbage). */
    /* Route TRIANGLES/STRIP/FAN through the VP path (sagemono: LBP draws
     * non-indexed strips/fans), but ONLY when the guest ACTUALLY HAS a vertex
     * program (flOw). The VP path transforms via the guest's VP microcode; with
     * no microcode loaded it transforms nothing and the draw silently produces
     * zero pixels (it also uploads to vp_vb, leaving the fixed-function vb empty).
     * Geometry already in clip space with no VP -- flOw's injected scene -- must
     * go down the fixed-function passthrough below instead. */
    if ((primitive == RSX_PRIMITIVE_TRIANGLES || primitive == RSX_PRIMITIVE_TRIANGLE_STRIP
         || primitive == RSX_PRIMITIVE_TRIANGLE_FAN) &&
        s_d3d.vp_vb_mapped && s_d3d.vp_root_sig &&
        s_d3d.current_rsx_state && s_d3d.current_rsx_state->vp_ucode_bytes >= 16) {
        u32 rec = t_batch->vp_vb_offset;
        u32 emitted = (primitive == RSX_PRIMITIVE_TRIANGLES)
            ? upload_tris_vp(s_d3d.current_rsx_state, first, count)
            : upload_strip_vp(s_d3d.current_rsx_state, first, count, primitive == RSX_PRIMITIVE_TRIANGLE_FAN);
        /* RSX splits one primitive stream across several DRAW_ARRAYS entries
         * inside a single BEGIN/END (each carries at most 256 vertices), and the
         * hardware concatenates them before assembling primitives. Recording a
         * draw per batch instead regroups the triangles: this title's tub mesh
         * arrives as 128 then 256,256,..., neither a multiple of 3, so every
         * batch after the first was assembled one vertex out of phase -- which
         * rendered as spike triangles with a zero texcoord along the tub rim.
         * The batches land contiguously in the vertex buffer, so extending the
         * previous record is all that is needed to restore the stream. */
        if (emitted && s_d3d.merge_prev_draw && t_batch->draw_count > 0 &&
            s_d3d.merge_first_end == first) {
            D3D12DrawRecord* pv = &t_batch->draws[t_batch->draw_count - 1];
            u32 fpnow = s_d3d.current_rsx_state
                        ? s_d3d.current_rsx_state->shader_program : 0;
            if (pv->is_vp && !pv->indexed && pv->topology == RSX_TOPOLOGY_TRIANGLES &&
                pv->fp_addr == fpnow && primitive == RSX_PRIMITIVE_TRIANGLES &&
                pv->begin_epoch == (s_d3d.current_rsx_state
                                    ? s_d3d.current_rsx_state->begin_epoch : 0) &&
                pv->vb_byte_offset + pv->vertex_count * pv->vstride == rec &&
                pv->vstride == s_vstride && pv->vmask == s_fp.use) {
                pv->vertex_count += emitted;
                s_d3d.merge_first_end = first + count;
                return;
            }
        }
        if (emitted && t_batch->draw_count < MAX_DRAWS) {
            D3D12DrawRecord* dr = &t_batch->draws[t_batch->draw_count];
            dr->vb_byte_offset = rec;
            dr->vertex_count   = emitted;
            dr->topology       = RSX_TOPOLOGY_TRIANGLES;
            dr->textured       = s_d3d.tex_bound;
            dr->is_vp          = 1;
            dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0;
            dr->fp_ctrl = rec_fp_ctrl();
            dr->cull = rsx_cull_key(s_d3d.current_rsx_state); dr->zs_key = rsx_zs_key(s_d3d.current_rsx_state); dr->stencil_ref = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->stencil_ref : 0; if (s_d3d.current_rsx_state) { dr->db_min = rsx_db_float(s_d3d.current_rsx_state->depth_bounds_min, 0.0f); dr->db_max = rsx_db_float(s_d3d.current_rsx_state->depth_bounds_max, 1.0f); }
        dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
            dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
        dr->gprim = primitive;
            dr->cmask = 0xF;
            if (s_d3d.current_rsx_state) {
                u32 _cm = s_d3d.current_rsx_state->color_mask;
                dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                          | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                          | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                          | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
                dr->cmask |= rsx_mrt_cmask_bits(s_d3d.current_rsx_state);
            }
            dr->alpha_ctl = 0;
            if (s_d3d.current_rsx_state)
                dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                              | ((s_d3d.current_rsx_state->alpha_func & 0xFFu) << 8)
                              | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
            dr->shader_window = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_window : 0;
            dr->shader_packer = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_packer : 0;
            rec_tex_state(dr);
            dr->tex_slot = -1;
            dr->vs_idx = vp_get_vs(s_d3d.current_rsx_state); if (s_d3d.current_rsx_state) vp_stride_for(s_d3d.current_rsx_state); dr->vstride = s_vstride; dr->vmask = s_fp.use; dr->gpu_vb = 0;
            dr->is_clear = 0;
            dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
            dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
            dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt); rec_zeta(dr);
            dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
            if (s_d3d.current_rsx_state) {
                dr->vp_x = s_d3d.current_rsx_state->viewport_x;
                dr->vp_y = s_d3d.current_rsx_state->viewport_y;
                dr->vp_w = s_d3d.current_rsx_state->viewport_w;
                dr->vp_h = s_d3d.current_rsx_state->viewport_h; ms_note_vp(dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, dr->rt_w, dr->rt_h);
                dr->sc_x = s_d3d.current_rsx_state->scissor_x; dr->sc_y = s_d3d.current_rsx_state->scissor_y;
                dr->sc_w = s_d3d.current_rsx_state->scissor_w; dr->sc_h = s_d3d.current_rsx_state->scissor_h;
            } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; dr->sc_x = dr->sc_y = 0; dr->sc_w = dr->sc_h = 4096; }
            dr->cb_slot = t_batch->draw_count;
                vp_record_cb(t_batch->draw_count, dr->vs_idx, dr);
            t_batch->draw_count++;
            /* Anchor for merging the next DRAW_ARRAYS batch of this stream. */
            s_d3d.merge_prev_draw  = (primitive == RSX_PRIMITIVE_TRIANGLES);
            s_d3d.merge_first_end  = first + count;
        }
        return;
    }
    s_d3d.merge_prev_draw = 0;   /* any other primitive breaks the stream */

    u32 topo = (u32)rsx_primitive_topology(primitive);
    if (topo == RSX_TOPOLOGY_UNSUPPORTED) {
        /* Other primitives still needing index-buffer conversion
         * (line loops, triangle fans) — skip rather than draw wrong. */
        static int s_skipped_nontri = 0;
        if (s_skipped_nontri < 3) {
            printf("[D3D12] draw_arrays: skipping prim=%u (needs index conversion)\n",
                   primitive);
            s_skipped_nontri++;
        }
        return;
    }

    u32 record_offset = t_batch->vb_offset;
    u32 actual_count  = upload_vertices_from_rsx(first, count);
    if (actual_count == 0) return;

    if (t_batch->draw_count < MAX_DRAWS) {
        t_batch->draws[t_batch->draw_count].vb_byte_offset = record_offset;
        t_batch->draws[t_batch->draw_count].vertex_count   = actual_count;
        t_batch->draws[t_batch->draw_count].topology       = topo;
        t_batch->draws[t_batch->draw_count].textured       = 0;
        t_batch->draws[t_batch->draw_count].tex            = s_tex_none.t;
        t_batch->draws[t_batch->draw_count].is_vp          = 0; t_batch->draws[t_batch->draw_count].gpu_vb = 0;
        t_batch->draws[t_batch->draw_count].is_clear       = 0;
        t_batch->draws[t_batch->draw_count].rt_off         = 0;
        t_batch->draw_count++;
    }
}

static void d3d12_draw_indexed(void* ud, u32 primitive, u32 first, u32 count)
{
    if (s_pv_n && (!s_d3d.current_rsx_state || s_d3d.current_rsx_state->begin_epoch != s_pv_epoch)) pv_flush_pending();
    s_fp_gen++;
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] indexed callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    static int log_count = 0;
    if (log_count < 8) {
        printf("[D3D12] draw_indexed(prim=%u, first=%u, count=%u)\n",
               primitive, first, count);
        log_count++;
    }
    if (!s_d3d.pipeline_ready) return;
    if (count == 0 || count > MAX_VERTICES) return;
    if (!s_d3d.vp_vb_mapped || !s_d3d.vp_root_sig) return;
    s_perf_prim[1][primitive & 15] += count;
    vb_flush_if_full(count);

    /* Expand through the VP path (indices resolved CPU-side): QUADS -> two
     * triangles per quad, TRIANGLES straight through, STRIP/FAN -> triangle
     * list. Other primitives are skipped rather than drawn wrong. */
    u32 emitted = 0;
    u32 rec = t_batch->vp_vb_offset;
    const long long vs_t0 = vs_begin_indexed(s_d3d.current_rsx_state, primitive, first, count);
    s_vpa_first = first; s_vpa_count = count; s_vpa_prim = primitive;
    int ix_used = 0, ix_cont = 0;
    const u32 ib0 = t_batch->vp_ib_offset;
    if (primitive == RSX_PRIMITIVE_TRIANGLES && ix_on()) {
        vp_attrs_dbg(s_d3d.current_rsx_state);   /* the ix path skips the upload_* call */
        ix_cont = ix_can_continue(first, 1);
        emitted = upload_tris_vp_ix(s_d3d.current_rsx_state, first, count, ix_cont);
        ix_used = emitted != 0;
    } else if ((primitive == RSX_PRIMITIVE_TRIANGLE_STRIP || primitive == RSX_PRIMITIVE_TRIANGLE_FAN)
               && ix_on() && strip_ix_on()) {
        vp_attrs_dbg(s_d3d.current_rsx_state);
        ix_cont = ix_can_continue(first, 0);
        ix_used = upload_strip_vp_ix(s_d3d.current_rsx_state, first, count,
                                     primitive == RSX_PRIMITIVE_TRIANGLE_FAN, ix_cont, &emitted);
    }
    if (ix_used) { /* the indexed run took it */ }
    else if (primitive == RSX_PRIMITIVE_QUADS)        emitted = upload_quads_vp_indexed(s_d3d.current_rsx_state, first, count);
    else if (primitive == RSX_PRIMITIVE_TRIANGLES)    emitted = upload_tris_vp_indexed(s_d3d.current_rsx_state, first, count);
    else if (primitive == RSX_PRIMITIVE_TRIANGLE_STRIP) emitted = upload_strip_vp_indexed(s_d3d.current_rsx_state, first, count, 0);
    else if (primitive == RSX_PRIMITIVE_TRIANGLE_FAN)   emitted = upload_strip_vp_indexed(s_d3d.current_rsx_state, first, count, 1);
    else {
        static int _skip = 0;
        if (PS3_LOG_FIRST(_skip, 3))
            printf("[D3D12] draw_indexed: skipping prim=%u (not wired)\n", primitive);
        return;
    }
    vs_end(vs_t0, emitted);
    if (ix_used && ix_cont) {          /* a batch of the previous record's run */
        D3D12DrawRecord* pv = &t_batch->draws[t_batch->draw_count - 1];
        pv->index_count += emitted;
        pv->vertex_count = s_ix_nverts;
        s_d3d.merge_first_end = first + count;
        return;
    }
    /* Same BEGIN/END batch concatenation as the non-indexed path: this title's
     * fluid arrives as ~3000 DRAW_INDEX_ARRAY batches of 256, and 256 is not a
     * multiple of 3, so every batch after the first assembled out of phase. */
    if (emitted && !ix_used && s_d3d.merge_prev_draw && t_batch->draw_count > 0 &&
        s_d3d.merge_first_end == first && primitive == RSX_PRIMITIVE_TRIANGLES &&
        !t_batch->draws[t_batch->draw_count - 1].indexed) {
        D3D12DrawRecord* pv = &t_batch->draws[t_batch->draw_count - 1];
        u32 fpnow = s_d3d.current_rsx_state
                    ? s_d3d.current_rsx_state->shader_program : 0;
        if (pv->is_vp && pv->topology == RSX_TOPOLOGY_TRIANGLES &&
            pv->fp_addr == fpnow &&
            pv->begin_epoch == (s_d3d.current_rsx_state
                                ? s_d3d.current_rsx_state->begin_epoch : 0) &&
            pv->vb_byte_offset + pv->vertex_count * pv->vstride == rec &&
                pv->vstride == s_vstride && pv->vmask == s_fp.use) {
            pv->vertex_count += emitted;
            s_d3d.merge_first_end = first + count;
            return;
        }
    }
    if (emitted && t_batch->draw_count < MAX_DRAWS) {
        D3D12DrawRecord* dr = &t_batch->draws[t_batch->draw_count];
        dr->vb_byte_offset = rec;
        dr->vertex_count   = emitted;
        dr->indexed        = ix_used;
        if (ix_used) {
            dr->vb_byte_offset = s_ix_vbyte;
            dr->vertex_count   = s_ix_nverts;
            dr->ib_first       = ib0;
            dr->index_count    = emitted;
        }
        dr->topology       = RSX_TOPOLOGY_TRIANGLES;
        dr->textured       = s_d3d.tex_bound;
        dr->is_vp          = 1;
        dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0;
        dr->fp_ctrl = rec_fp_ctrl();
        dr->cull = rsx_cull_key(s_d3d.current_rsx_state); dr->zs_key = rsx_zs_key(s_d3d.current_rsx_state); dr->stencil_ref = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->stencil_ref : 0; if (s_d3d.current_rsx_state) { dr->db_min = rsx_db_float(s_d3d.current_rsx_state->depth_bounds_min, 0.0f); dr->db_max = rsx_db_float(s_d3d.current_rsx_state->depth_bounds_max, 1.0f); }
        { /* ZMINMAX_LOG: distinct (RT, zmin/max control, fp) triples */
            static int lg = -1; static u32 seen[64][3]; static int ns = 0;
            if (lg < 0) lg = getenv("ZMINMAX_LOG") ? 1 : 0;
            const rsx_state* zs = s_d3d.current_rsx_state;
            if (lg && zs && ns < 64) {
                u32 a = zs->surface_color_offset[0], b = zs->zminmax_set ? zs->zminmax_ctrl : 0xFFFFFFFFu, c = dr->fp_addr;
                int k; for (k = 0; k < ns && !(seen[k][0]==a && seen[k][1]==b && seen[k][2]==c); k++) {}
                if (k == ns) { seen[ns][0]=a; seen[ns][1]=b; seen[ns][2]=c; ns++;
                    fprintf(stderr, "[ZMINMAX] rt=0x%08X ctrl=0x%08X fp=0x%08X zs=0x%X\n", a, b, c, dr->zs_key); }
            }
        }
        dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
        dr->gprim = primitive | 0x100u | (ix_used ? 0x200u : 0u);
        dr->cmask = 0xF;
        if (s_d3d.current_rsx_state) {
            u32 _cm = s_d3d.current_rsx_state->color_mask;
            dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                      | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                      | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                      | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
            dr->cmask |= rsx_mrt_cmask_bits(s_d3d.current_rsx_state);
        }
        dr->alpha_ctl = 0;
        if (s_d3d.current_rsx_state)
            dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                          | ((s_d3d.current_rsx_state->alpha_func & 0xFFu) << 8)
                          | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
        /* Indexed draws too: without these the slot kept last frame's value, so
         * every few frames the tyre-track decal read the scene with no WPOS flip
         * and showed sky/black streaks out to the horizon. */
        dr->shader_window = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_window : 0;
        dr->shader_packer = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_packer : 0;
        rec_tex_state(dr);
        dr->tex_slot = -1;
        dr->vs_idx = vp_get_vs(s_d3d.current_rsx_state); if (s_d3d.current_rsx_state) vp_stride_for(s_d3d.current_rsx_state); dr->vstride = s_vstride; dr->vmask = s_fp.use; dr->gpu_vb = ix_used ? s_ix_gpu : 0;
        dr->is_clear = 0;
        dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
        dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
        dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt); rec_zeta(dr);
        dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
        if (s_d3d.current_rsx_state) {
            dr->vp_x = s_d3d.current_rsx_state->viewport_x;
            dr->vp_y = s_d3d.current_rsx_state->viewport_y;
            dr->vp_w = s_d3d.current_rsx_state->viewport_w;
            dr->vp_h = s_d3d.current_rsx_state->viewport_h; ms_note_vp(dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, dr->rt_w, dr->rt_h);
            dr->sc_x = s_d3d.current_rsx_state->scissor_x; dr->sc_y = s_d3d.current_rsx_state->scissor_y;
            dr->sc_w = s_d3d.current_rsx_state->scissor_w; dr->sc_h = s_d3d.current_rsx_state->scissor_h;
        } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; dr->sc_x = dr->sc_y = 0; dr->sc_w = dr->sc_h = 4096; }
        dr->cb_slot = t_batch->draw_count;
                vp_record_cb(t_batch->draw_count, dr->vs_idx, dr);
        t_batch->draw_count++;
        /* Anchor for merging the next batch of this indexed stream. */
        s_d3d.merge_prev_draw = (primitive == RSX_PRIMITIVE_TRIANGLES) || ix_used;
        s_d3d.merge_first_end = first + count;
    }
}

static void d3d12_bind_texture(void* ud, u32 unit, const rsx_texture_state* tex)
{
    (void)ud;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    u32 width  = (tex->image_rect >> 16) & 0xFFFF;
    u32 height = tex->image_rect & 0xFFFF;
    u32 format = (tex->format >> 8) & 0xFF;
    u32 offset = tex->offset;
    /* CUBEDBG=1: NV4097_SET_TEXTURE_FORMAT bit 2 is the cubemap flag, and the
     * line above throws it away with the rest of the low byte. Nothing in this
     * backend handles cube textures, so a cubemap bound for an environment
     * reflection is sampled as a plain 2D image -- which is what the chrome
     * faucet's black patches and banded escutcheons look like. */
    { static int cd = -1;
      if (cd < 0) { const char* e = getenv("CUBEDBG"); cd = e ? atoi(e) : 0; }
      if (cd && (tex->format & 4)) {
          static u32 seen[8]; static int ns = 0; int known = 0;
          for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
          if (!known && ns < 8) { seen[ns++] = offset;
              fprintf(stderr, "[CUBE] unit=%u offset=0x%08X %ux%u fmt=0x%02X"
                              " raw_format=0x%08X (cubemap bit SET)%c",
                      unit, offset, width, height, format, tex->format, 10); }
      } }

    /* TEX3DDBG=1: log textures whose format dimension field is not 2D. */
    { static int d3 = -1; if (d3 < 0) d3 = getenv("TEX3DDBG") ? 1 : 0;
      if (d3 && ((tex->format >> 4) & 0xF) != 2) { static u32 seen[16]; static int ns = 0; int kn = 0;
        for (int k = 0; k < ns; k++) if (seen[k] == offset) kn = 1;
        if (!kn && ns < 16) { seen[ns++] = offset;
          fprintf(stderr, "[TEX3D] unit=%u off=0x%08X %ux%u fmt=0x%02X raw_format=0x%08X ctrl3=0x%08X dim=%u%c",
                  unit, offset, width, height, format, tex->format, tex->control3,
                  (tex->format >> 4) & 0xF, 10); } } }
    static int log_count = 0;
    if (log_count < 10) {
        printf("[D3D12] bind_texture(unit=%u, offset=0x%X, fmt=0x%02X, %ux%u)\n",
               unit, offset, format, width, height);
        log_count++;
    }
    /* MOVIE_BIND=1: trace movie-plane binds (640x360 Y / 320x180 U/V) with the
     * resolved EA + a content probe -- used to diagnose the Bink frame-buffer
     * ring mismatch (the draw binds a cleared buffer 0x4D80 before the one the
     * decoder actually fills). */
    if (env_on("MOVIE_BIND", &s_env_movie_bind) &&
        ((width == 640 && height == 360) || (width == 320 && height == 180))) {
        extern u32 cellGcmResolveLocated(int local, u32 offset);
        static int _mv = 0; if (PS3_LOG_FIRST(_mv, 24)) {
            /* Resolve the SAME raw offset both ways -- as LOCAL (VRAM) and as MAIN
             * (IO-mapped) -- and count nonzero bytes over the whole plane for each.
             * If the plane the game declares (loc bits fmt&3) is zero but the OTHER
             * pool has content, the decoder wrote to a different memory space than
             * our texture resolve picked (the local-vs-main mismatch). */
            u32 loc = tex->format & 3;               /* 1=LOCAL, 2=MAIN */
            u32 ea_loc  = cellGcmResolveLocated(1, offset);
            u32 ea_main = cellGcmResolveLocated(0, offset);
            u32 plane = width * height;
            u32 nz_loc = 0, nz_main = 0;
            if (vm_base) for (u32 i = 0; i < plane; i += 137) {
                if (vm_base[ea_loc  + i]) nz_loc++;
                if (vm_base[ea_main + i]) nz_main++;
            }
            fprintf(stderr, "[mv-bind] unit=%u fmt=0x%02X loc=%u %ux%u off=0x%X | LOCAL ea=0x%08X nz=%u | MAIN ea=0x%08X nz=%u\n",
                    unit, format, loc, width, height, offset,
                    ea_loc, nz_loc, ea_main, nz_main);
        }
    }

    /* TEXBIND_UNIT=<n>: every bind on that unit once the frame counter passes
     * TEXBIND_FROM (default 3000), with the raw registers, to find binds this
     * function drops. */
    { static int bu = -2; static u32 from = 3000; static int n = 0;
      if (bu == -2) { const char* e = getenv("TEXBIND_UNIT"); bu = e ? atoi(e) : -1;
                      e = getenv("TEXBIND_FROM"); if (e) from = (u32)atoi(e); }
      if (bu == (int)unit && s_d3d.frame_count >= from && n < 600) { n++;
          fprintf(stderr, "[TEXBINDU] f=%llu unit=%u off=0x%08X format=0x%08X rect=0x%08X ctrl0=0x%08X filt=0x%08X addr=0x%08X fp=0x%08X%c",
                  (unsigned long long)s_d3d.frame_count, unit, tex->offset, tex->format, tex->image_rect,
                  tex->control0, tex->filter, tex->address, s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0u, 10); } }
    if (!vm_base || width == 0 || height == 0) return;

    /* Record the currently-bound atlas so subsequent quad draws sample it. The
     * actual GPU upload happens in render_frame (we have no open command list
     * here). Only the 8-bit single-channel font atlas (B8, RSX fmt base 0x81 /
     * as-seen 0xA1 with the LN flag) is wired up so far; other formats fall
     * back to untextured. */
    u32 base_fmt = format & 0x9F;   /* strip LN(0x20)/UN(0x40) flags */
    /* VP path: record the latest bound texture (any supported format) so draws
     * can carry it per-draw. Location bits (format[1:0]): 1 = LOCAL, 2 = MAIN. */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    /* Formats the per-draw path below does not take: log each (unit, fmt) once. */
    { static u32 rj[48]; static int nrj = 0; u32 k = (unit << 8) | base_fmt; int f = 0;
      int ok = base_fmt == 0x81 || base_fmt == 0x85 || base_fmt == 0x8B ||
               (base_fmt >= 0x86 && base_fmt <= 0x88) || base_fmt == 0x9A ||
               base_fmt == 0x94 || base_fmt == 0x95 || base_fmt == 0x9C || base_fmt == 0x9F ||
               (base_fmt >= 0x90 && base_fmt <= 0x93);
      for (int i = 0; i < nrj; i++) if (rj[i] == k) f = 1;
      if (!ok && !f && nrj < 48) { rj[nrj++] = k;
          fprintf(stderr, "[TEXREJ] unit=%u fmt=0x%02X %ux%u off=0x%X%c", unit, format, width, height, offset, 10); } }
    if (unit < NTEX &&
        (base_fmt == 0x81 /* B8 */ || base_fmt == 0x85 /* A8R8G8B8 */ ||
         base_fmt == 0x8B /* G8B8: LBP's font atlas */ ||
         (base_fmt >= 0x86 && base_fmt <= 0x88) /* DXT1/23/45 */ ||
         base_fmt == 0x9A /* W16Z16Y16X16 half-float: RTT intermediates */ ||
         base_fmt == 0x94 || base_fmt == 0x95 || base_fmt == 0x9C || base_fmt == 0x9F /* X16, Y16X16, X32F, Y16X16F: lookup tables */ ||
         (base_fmt >= 0x90 && base_fmt <= 0x93) /* DEPTH24/16: shadow maps (dr_shadow) */)) {
        /* TEX_RESOLVE_AUTO=1: resolve through the page tables (local-page map
         * then IO table) instead of trusting the format's location bits. A
         * texture the guest built in main memory but tagged local resolves to
         * untouched VRAM and samples as all-zero -- geometry renders, flat. */
        { static int _ra = -1; if (_ra < 0) _ra = getenv("TEX_RESOLVE_AUTO") ? 1 : 0;
          extern u32 cellGcmResolveIO(u32);
          u32 _r = 0;
          if (_ra) _r = cellGcmResolveIO(offset);          /* IO table first */
          if (!_r) _r = cellGcmResolveLocated((tex->format & 3) == 1, offset);
          /* TEX_PROBE=1: the location bits are not always right. This title
           * binds its menu textures with a location that resolves into main
           * memory, where the bytes are all zero, while the same raw offset
           * resolved as LOCAL lands on real data -- so 100k menu draws sample
           * black and the menu never appears. When the chosen resolution is
           * empty over a sample and the other one is not, take the other. */
          { static int _tp = -1;
            if (_tp < 0) _tp = getenv("TEX_PROBE") ? 1 : 0;
            if (_tp && vm_base && _r) {
                u32 alt = cellGcmResolveLocated((tex->format & 3) != 1, offset);
                if (alt && alt != _r && alt < 0xE0000000u && _r < 0xE0000000u) {
                    u32 span = width * height / 2;
                    if (span > 4096) span = 4096;
                    u32 nz_r = 0, nz_a = 0;
                    for (u32 i = 0; i < span; i += 7) {
                        if (vm_base[_r  + i]) nz_r++;
                        if (vm_base[alt + i]) nz_a++;
                    }
                    if (nz_r == 0 && nz_a > 0) {
                        static u32 seen[32]; static int ns = 0; int known = 0;
                        for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
                        if (!known && ns < 32) { seen[ns++] = offset;
                            fprintf(stderr, "[TEX_PROBE] 0x%08X: %s empty, using %s"
                                            " (%u non-zero)%c", offset,
                                    ((tex->format & 3) == 1) ? "local" : "main",
                                    ((tex->format & 3) == 1) ? "main" : "local",
                                    nz_a, 10); }
                        _r = alt;
                    }
                }
            } }
          s_d3d.cur_texs[unit].off = _r;
          { extern void rsx_film_bind(u32 ea, u32 len);      /* a film picture? see rsx_film_put */
            if (base_fmt == 0x81 && width >= 256 && height >= 128 && _r) rsx_film_bind(_r, width * height); }
          /* TEX_PEEK=<hex raw offset>: print the first 16 big-endian halfs at
           * bind time (paired with [TEXPEEK-UP] at upload). */
          { static u32 pk = 1; static int pn = 0;
            if (pk == 1) { const char* e = getenv("TEX_PEEK"); pk = e ? (u32)strtoul(e, NULL, 16) : 0; }
            if (pk && offset == pk && _r && vm_base && pn < 400 && s_d3d.frame_count >= 2900) { pn++;
              fprintf(stderr, "[TEXPEEK-BIND] f=%llu fp=0x%08X", (unsigned long long)s_d3d.frame_count,
                      s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0u);
              for (int i = 0; i < 16; i++) { const u8* b = vm_base + _r + i * 2;
                  fprintf(stderr, " %04X", (b[0] << 8) | b[1]); }
              fprintf(stderr, "%c", 10); } } }
        s_d3d.cur_texs[unit].raw = offset;
        s_d3d.cur_texs[unit].w = width; s_d3d.cur_texs[unit].h = height;
        s_d3d.cur_texs[unit].fmt = format;   /* full byte: LN(0x20)/UN(0x40) kept */
        s_d3d.cur_texs[unit].ctrl1 = tex->control1;
        s_d3d.cur_texs[unit].cube  = (tex->format & 4) ? 1 : 0;
        /* Dimension field (format[7:4]) 3 = a volume texture, depth in CONTROL3[31:20]. */
        s_d3d.cur_texs[unit].vdepth = (((tex->format >> 4) & 0xFu) == 3u) ? (tex->control3 >> 20) : 0;
        s_d3d.cur_texs[unit].mips  = (tex->format >> 16) & 0xFFFFu;
        s_d3d.cur_texs[unit].addr   = tex->address;
        s_d3d.cur_texs[unit].filter = tex->filter;
        s_d3d.cur_texs[unit].ctrl0  = tex->control0;
        s_d3d.cur_texs[unit].border = tex->border_color;
        if (env_str("TEXFMTDBG", &s_env_texfmtdbg)) { static u32 seen[64]; static int ns=0;
            u32 k = (unit<<24) | (((tex->format>>8) & 0xFFu)<<16) | (width & 0xFFFFu);
            int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
            if (!f && ns < 64) { seen[ns++]=k;
                fprintf(stderr, "[TEXFMT] unit=%u fmt=0x%02X %ux%u mips=%u cube=%d off=0x%X%c",
                        unit, (tex->format >> 8) & 0xFFu, width, height,
                        (tex->format>>16)&0xFFFFu, (tex->format&4)?1:0, offset, 10); } }
        s_d3d.cur_texs[unit].set = 1;
    }
    if (base_fmt == 0x81 /* B8 */) {
        s_d3d.tex_src_offset = cellGcmResolveLocated((tex->format & 3) == 1, offset);
        if (s_d3d.tex_w != width || s_d3d.tex_h != height) {
            /* dims changed -> resource must be (re)created in render_frame */
            s_d3d.tex_ready = 0;
        }
        s_d3d.tex_w     = width;
        s_d3d.tex_h     = height;
        s_d3d.tex_bound = 1;
        s_d3d.tex_dirty = 1;
    } else {
        s_d3d.tex_bound = 0;
    }
}

static void d3d12_set_vertex_attribs(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;

    /* Log enabled vertex attributes for debugging. RSX_VTXDBG=<N> raises the
     * cap: the fixed 5 were all consumed by boot-time setup, so the layouts the
     * real draws use were never printed. */
    static int log_count = 0, log_cap = -1;
    if (log_cap < 0) { const char* e = getenv("RSX_VTXDBG"); log_cap = e ? atoi(e) : 5; }
    if (log_count < log_cap) {
        printf("[D3D12] set_vertex_attribs:\n");
        for (int i = 0; i < 16; i++) {
            const rsx_vertex_attrib* a = &state->vertex_attribs[i];
            if (a->enabled) {
                const char* type_name = "?";
                switch (a->type) {
                case 1: type_name = "snorm16"; break;
                case 2: type_name = "float32"; break;
                case 3: type_name = "float16"; break;
                case 4: type_name = "ubyte"; break;
                case 5: type_name = "s16"; break;
                case 7: type_name = "ubyte256"; break;
                }
                printf("  attrib[%d]: %s x%u, stride=%u, offset=0x%X\n",
                       i, type_name, a->size, a->stride, a->offset);
            }
        }
        log_count++;
    }
}

static void d3d12_set_shader(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;

    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_shader: fp_addr=0x%08X, vp_load=%u, output_mask=0x%08X\n",
               state->fragment_program_addr, state->transform_program_load,
               state->vertex_attrib_output_mask);
        log_count++;
    }

    /* TODO: Look up or compile a PSO matching this shader combination.
     * For now we use the basic vertex-colored PSO for everything. */
}

static void d3d12_set_blend(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: modify PSO blend state or use dynamic state.
     * D3D12 requires PSO recreation for blend state changes,
     * so we'd need a PSO cache keyed by blend configuration. */
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_blend(enable=%d, sfactor=0x%X, dfactor=0x%X)\n",
               state->blend_enable, state->blend_sfactor, state->blend_dfactor);
        log_count++;
    }
}

static void d3d12_set_depth_stencil(void* ud, const rsx_state* state)
{
    (void)ud;
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_depth_stencil(depth=%d, stencil=%d, func=0x%X)\n",
               state->depth_test_enable, state->stencil_test_enable,
               state->depth_func);
        log_count++;
    }
}

/* ---------------------------------------------------------------------------
 * Backend registration
 * -----------------------------------------------------------------------*/

static rsx_backend s_d3d12_backend = {0};

/* ---------------------------------------------------------------------------
 * Public API
 * -----------------------------------------------------------------------*/

int rsx_d3d12_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_d3d, 0, sizeof(s_d3d));
    s_d3d.width = width;
    s_d3d.height = height;
    s_d3d.clear_color[0] = 0.0f;
    s_d3d.clear_color[1] = 0.0f;
    s_d3d.clear_color[2] = 0.1f;
    s_d3d.clear_color[3] = 1.0f;

    /* Debug: dump the first N presented frames to BMP if CELLMARK_DUMP is set
     * (its numeric value when > 1, else 24). */
    {
        const char* dv = getenv("CELLMARK_DUMP");
        int n = dv ? atoi(dv) : 0;
        s_d3d.dump_frames_left = dv ? (n > 1 ? n : 24) : 0;
        /* CELLMARK_DUMP_SKIP=N: ignore the first N presents before dumping.
         * The opening frames are the loading screen; the interesting content
         * only appears once the sim SPUs have advanced the scene. */
        { const char* sv = getenv("CELLMARK_DUMP_SKIP");
          s_d3d.dump_skip_left = sv ? atoi(sv) : 0; }
    }

    /* Create window */
    {
        extern char g_rsx_title_base[128];
        snprintf(g_rsx_title_base, sizeof(g_rsx_title_base), "%s",
                 title ? title : "ps3recomp");
    }
    s_d3d.hwnd = create_window(width, height, title);
    if (!s_d3d.hwnd) {
        printf("[D3D12] ERROR: Window creation failed\n");
        return -1;
    }

    /* Initialize D3D12 */
    if (init_d3d12(width, height) != 0) {
        printf("[D3D12] ERROR: D3D12 initialization failed\n");
        return -1;
    }
    ms_init();   /* MS_MULTISCREEN: windows for players 2-4 on other monitors */

    /* Set up backend callbacks */
    s_d3d12_backend.userdata          = &s_d3d;
    s_d3d12_backend.init              = d3d12_init;
    s_d3d12_backend.shutdown          = d3d12_shutdown;
    s_d3d12_backend.begin_frame       = d3d12_begin_frame;
    s_d3d12_backend.end_frame         = d3d12_end_frame;
    s_d3d12_backend.present           = d3d12_present;
    s_d3d12_backend.clear             = d3d12_clear;
    s_d3d12_backend.set_render_target = d3d12_set_render_target;
    s_d3d12_backend.set_viewport      = d3d12_set_viewport;
    s_d3d12_backend.set_blend         = d3d12_set_blend;
    s_d3d12_backend.set_depth_stencil = d3d12_set_depth_stencil;
    s_d3d12_backend.set_shader        = d3d12_set_shader;
    s_d3d12_backend.set_vertex_attribs = d3d12_set_vertex_attribs;
    s_d3d12_backend.draw_arrays       = d3d12_draw_arrays;
    s_d3d12_backend.draw_indexed      = d3d12_draw_indexed;
    s_d3d12_backend.bind_texture      = d3d12_bind_texture;
    s_d3d12_backend.report            = d3d12_report;

    rsx_set_backend(&s_d3d12_backend);

    s_d3d.initialized = 1;
    s_d3d.last_fps_time = GetTickCount64();

    printf("[D3D12] Backend ready: %ux%u\n", width, height);
    db_start();
    return 0;
}

void rsx_d3d12_backend_shutdown(void)
{
    if (!s_d3d.initialized) return;

    db_stop();
    wait_for_gpu();

    /* Release D3D12 resources */
    if (s_d3d.vertex_buffer) {
        s_d3d.vertex_buffer->lpVtbl->Unmap(s_d3d.vertex_buffer, 0, NULL);
        s_d3d.vertex_buffer->lpVtbl->Release(s_d3d.vertex_buffer);
    }
    if (s_d3d.pipeline_state)        s_d3d.pipeline_state->lpVtbl->Release(s_d3d.pipeline_state);
    if (s_d3d.pipeline_state_lines)  s_d3d.pipeline_state_lines->lpVtbl->Release(s_d3d.pipeline_state_lines);
    if (s_d3d.pipeline_state_points) s_d3d.pipeline_state_points->lpVtbl->Release(s_d3d.pipeline_state_points);
    if (s_d3d.depth_buffer) s_d3d.depth_buffer->lpVtbl->Release(s_d3d.depth_buffer);
    if (s_d3d.dsv_heap)     s_d3d.dsv_heap->lpVtbl->Release(s_d3d.dsv_heap);
    if (s_d3d.root_signature) s_d3d.root_signature->lpVtbl->Release(s_d3d.root_signature);
    if (s_d3d.fence) s_d3d.fence->lpVtbl->Release(s_d3d.fence);
    if (s_d3d.fence_event) CloseHandle(s_d3d.fence_event);
    if (s_d3d.cmd_list) s_d3d.cmd_list->lpVtbl->Release(s_d3d.cmd_list);
    if (s_d3d.tex_ring) s_d3d.tex_ring->lpVtbl->Release(s_d3d.tex_ring);
    if (s_bp) { s_bp->lpVtbl->Release(s_bp); s_bp = NULL; s_bp_ptr = NULL; s_bp_size = s_bp_used = 0; }
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        if (s_d3d.cmd_allocators[i]) s_d3d.cmd_allocators[i]->lpVtbl->Release(s_d3d.cmd_allocators[i]);
        if (s_d3d.render_targets[i]) s_d3d.render_targets[i]->lpVtbl->Release(s_d3d.render_targets[i]);
    }
    if (s_d3d.rtv_heap) s_d3d.rtv_heap->lpVtbl->Release(s_d3d.rtv_heap);
    if (s_d3d.swap_chain) s_d3d.swap_chain->lpVtbl->Release(s_d3d.swap_chain);
    if (s_d3d.cmd_queue) s_d3d.cmd_queue->lpVtbl->Release(s_d3d.cmd_queue);
    if (s_d3d.device) s_d3d.device->lpVtbl->Release(s_d3d.device);

    if (s_d3d.hwnd) DestroyWindow(s_d3d.hwnd);

    rsx_set_backend(NULL);
    s_d3d.initialized = 0;

    printf("[D3D12] Backend shut down\n");
}

int rsx_d3d12_backend_pump_messages(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return -1;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return s_d3d.window_closed ? -1 : 0;
}

void rsx_d3d12_backend_present(void)
{
    s_vr_frame++; s_vr_frame_d++;
    if (s_vc_on > 0) vc_frame();
    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u clear_presents=%u\n",
               t_batch->draw_count, s_dbg_clears_since_present, s_clear_presents);
    s_dbg_clears_since_present = 0;

    /* A clear boundary may have already rendered this exact guest flip. Skip
     * only that duplicate. A lifetime `s_clear_presents > 0` gate permanently
     * disabled flip presentation when a later title phase stopped issuing
     * display clears, so records accumulated to MAX_DRAWS and were truncated. */
    {
        extern unsigned cellGcm_flip_request_count(void);
        if (rsx_present_flip_already_rendered(
                s_clear_presents, s_last_clear_presented_flip,
                cellGcm_flip_request_count()))
            return;
    }

    /* Same display gate as d3d12_present: a batch of offscreen pass work only
     * (render-to-texture) keeps accumulating until its composite arrives.
     * Empty batches present only until the first real frame -- after that an
     * empty present is a flip/drain race and wipes the screen for a frame
     * (wave: black flashes and layout flicker between frames). */
    static int s_seen_content = 0;
    int has_display = (t_batch->draw_count == 0 && !s_seen_content);
    for (u32 _i = t_batch->draw_count < MAX_DRAWS ? t_batch->draw_count : MAX_DRAWS; _i-- > 0;)   /* the HUD comes last */
        if (!t_batch->draws[_i].is_clear && t_batch->draws[_i].rt_off == 0) {
            has_display = 1;
            break;
        }
    /* The guest-framebuffer present needs the pass to run at all. */
    { static int gfb = -1;
      if (gfb < 0) { const char* e = getenv("GCM_GUEST_FB"); gfb = e ? 1 : 0; }
      if (gfb) has_display = 1; }
    /* GCM_COMPOSITE_FALLBACK=<hex offset>: a batch of offscreen work only, with
     * no draw into a display buffer, presents that RT instead of being held back.
     * Diagnostic for MotorStorm PR, whose post-spinner frames end in offscreen RTs
     * (post pass 0x01650000) and never draw a display buffer (run55). */
    { static int s_fb_init = 0; static u32 s_fb_off = 0;
      if (!s_fb_init) { const char* e = getenv("GCM_COMPOSITE_FALLBACK");
                        s_fb_off = e ? (u32)strtoul(e, NULL, 16) : 0; s_fb_init = 1; }
      if (s_fb_off && !has_display && t_batch->draw_count > 0 && !s_composite_src)
          s_composite_src = s_fb_off; }
    if (s_composite_src) has_display = 1;
    if (has_display && t_batch->draw_count > 0) s_seen_content = 1;

    /* VP_SUBMIT=<N>: has_display gates render_frame() entirely, so a batch whose
     * records all target an OFFSCREEN rt (rt_off != 0) presents without ever
     * running the draw pass -- the backbuffer then shows only the clear, which
     * reads as "nothing rasterizes" from every downstream check. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && t_batch->draw_count) { n++;
        u32 onscreen = 0, offscreen = 0, clears = 0;
        for (u32 _i = 0; _i < t_batch->draw_count && _i < MAX_DRAWS; _i++) {
            if (t_batch->draws[_i].is_clear) { clears++; continue; }
            if (t_batch->draws[_i].rt_off) offscreen++; else onscreen++;
        }
        { /* Which surfaces the batch's draws actually target -- "offscreen=57"
           * does not say whether they all go to one RT or scatter. */
          u32 offs[8]; u32 cnt[8]; int nd = 0;
          for (u32 _i = 0; _i < t_batch->draw_count && _i < MAX_DRAWS; _i++) {
              if (t_batch->draws[_i].is_clear) continue;
              u32 o = t_batch->draws[_i].rt_off; int f = -1;
              for (int _j = 0; _j < nd; _j++) if (offs[_j] == o) { f = _j; break; }
              if (f < 0) { if (nd < 8) { offs[nd] = o; cnt[nd] = 1; nd++; } }
              else cnt[f]++;
          }
          { u32 vp = 0, novp = 0;
            for (u32 _i = 0; _i < t_batch->draw_count && _i < MAX_DRAWS; _i++) {
                if (t_batch->draws[_i].is_clear) continue;
                if (t_batch->draws[_i].is_vp) vp++; else novp++;
            }
            /* The execution loop skips anything without is_vp, so a batch full
             * of !is_vp records is counted, gated and then never drawn. */
            fprintf(stderr, "[PRESENTGATE] is_vp=%u not_vp=%u%c", vp, novp, 10); }
          fprintf(stderr, "[PRESENTGATE] targets:");
          for (int _j = 0; _j < nd; _j++)
              fprintf(stderr, " 0x%08X x%u", offs[_j], cnt[_j]);
          fprintf(stderr, "%c", 10); }
        fprintf(stderr, "[PRESENTGATE] records=%u onscreen=%u offscreen=%u clears=%u"
                        " has_display=%d seen_content=%d -> render_frame=%s\n",
                t_batch->draw_count, onscreen, offscreen, clears, has_display,
                s_seen_content, (s_d3d.initialized && has_display) ? "YES" : "SKIPPED"); } }

    /* Execute the batch whenever it has draws. Gating the whole call on
     * has_display meant a render-to-texture pass -- every draw targeting an
     * offscreen surface -- was DISCARDED rather than deferred, so the texture
     * it produces was never written and whatever sampled it later read an
     * empty resource. Only the Present needs onscreen content. */
    if (s_d3d.initialized && (has_display || t_batch->draw_count > 0)) {
        { extern void rsx_reset_upload_claims(void);
          static int remap = -1;
          if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
          if (remap) rsx_reset_upload_claims(); }
        s_present_this_frame = has_display;
        render_frame();
        s_present_this_frame = 1;
    }
}

#else /* !_WIN32 */

#include <ps3emu/ps3types.h>   /* u32 (header includes above are inside the _WIN32 guard) */
#include <stdio.h>

/* Stub for non-Windows — D3D12 is Windows-only */
int rsx_d3d12_backend_init(u32 w, u32 h, const char* t)
{
    (void)w; (void)h; (void)t;
    printf("[D3D12] Not available on this platform (use Vulkan backend)\n");
    return -1;
}
void rsx_d3d12_backend_shutdown(void) {}
int rsx_d3d12_backend_pump_messages(void) { return 0; }
void rsx_d3d12_backend_present(void) {}

#endif /* _WIN32 */
