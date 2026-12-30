/*
 * ps3recomp - RSX Command Buffer Processor
 *
 * Parses NV47xx GPU methods from the command buffer and updates RSX state.
 * Dispatches to the registered graphics backend for actual rendering.
 *
 * Command buffer format (NV47xx FIFO):
 *   Each command is a 32-bit header followed by N data words.
 *   Header format: [31:29] type | [28:18] count | [17:13] subchannel | [12:2] method | [1:0] flags
 *
 *   Type 0 (increasing): method, method+4, method+8, ... for each data word
 *   Type 2 (non-increasing): same method repeated for each data word
 *   Type 1 (jump): jump to address in data
 *   Type 3 (call/return): call/return from subroutine
 */

#include "rsx_commands.h"
#include "ps3emu/milestone.h"   /* ps3_ms -- boot milestone log */
#include <stdio.h>
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include "../../runtime/memory/vm.h"    /* VM_HLE_INJECT_BASE */
#include "ps3emu/log_first.h"
#ifdef _WIN32
#include <windows.h>
#endif

/* ---------------------------------------------------------------------------
 * Global backend
 * -----------------------------------------------------------------------*/

static rsx_backend* s_backend = NULL;
void (*rsx_draw_end_hook)(void) = NULL;   /* backend: converts deferred vertex work at END */

/* Last NV406E_SET_REFERENCE value seen in the FIFO. The title writes a
 * reference then spins on the GCM control register's `ref` field until the RSX
 * reports it as reached; cellGcmSys mirrors this into the guest control
 * register after each drain so those waits (cellGcmFinish / wait-label) unblock. */
u32 g_rsx_last_reference = 0;

void rsx_set_backend(rsx_backend* backend)
{
    s_backend = backend;
}

rsx_backend* rsx_get_backend(void)
{
    return s_backend;
}

/* ---------------------------------------------------------------------------
 * State initialization
 * -----------------------------------------------------------------------*/

void rsx_state_init(rsx_state* state)
{
    memset(state, 0, sizeof(rsx_state));
    /* RSX reset value for the constant vertex attributes is (0,0,0,1); a zeroed
     * struct would leave w at 0. */
    for (int _i = 0; _i < RSX_MAX_VERTEX_ATTRIBS; _i++)
        state->vertex_data4f[_i][3] = 1.0f;

    /* MotorStorm PR: the skinned character VPs (vp_11..vp_16) scale vertex
     * colour by c38.x (and the lit FP term by it via col0.y), but the game never
     * uploads c38 -- on hardware it presumably comes from data our emulation
     * still leaves zero, so the menu driver renders black. Seed 1.0 until the
     * game writes the slot. VP_C38_DEFAULT=0 turns this off. */
    { const char* e = getenv("VP_C38_DEFAULT");
      if (!e || atoi(e)) state->vertex_constants[38][0] = 1.0f; }

    /* Default viewport */
    state->viewport_w = 1280;
    state->viewport_h = 720;
    state->clip_min = 0.0f;
    state->clip_max = 1.0f;

    /* Default scissor */
    state->scissor_w = 4096;
    state->scissor_h = 4096;

    /* Default depth */
    state->depth_func = 1; /* LESS */
    state->depth_mask = 1;

    /* Default cull */
    state->cull_face = 1; /* BACK */
    state->front_face = 0; /* CW */

    /* Colour target A, as libgcm sets up. With 0 (NONE) a title that never
     * writes the register would look like it draws depth only. */
    state->color_target = 1;

    /* Default color mask: all channels writable (A|R|G|B) */
    state->color_mask = 0x01010101;

    /* Default stencil: sensible initial values */
    state->stencil_func = 0x0207; /* ALWAYS */
    state->stencil_ref = 0;
    state->stencil_mask = 0xFF;
    state->stencil_op_fail = 0x1E00;  /* KEEP */
    state->stencil_op_zfail = 0x1E00; /* KEEP */
    state->stencil_op_zpass = 0x1E00; /* KEEP */
    state->stencil_write_mask = 0xFF;
    state->back_stencil_func = 0x0207;
    state->back_stencil_mask = 0xFF;
    state->back_stencil_write_mask = 0xFF;
    state->back_stencil_op_fail = 0x1E00;
    state->back_stencil_op_zfail = 0x1E00;
    state->back_stencil_op_zpass = 0x1E00;

    /* Default alpha test */
    state->alpha_func = 0x0207; /* ALWAYS */
    state->alpha_ref = 0;

    /* Default shader control: 32-bit colour exports (r0..) -- matches every
     * title that never programs the register. */
    state->shader_control = CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;

    /* Mark everything dirty */
    state->surface_dirty = 1;
    state->viewport_dirty = 1;
    state->blend_dirty = 1;
    state->depth_dirty = 1;
    state->stencil_dirty = 1;
    state->texture_dirty = 1;
    state->vertex_dirty = 1;
    state->color_mask_dirty = 1;
    state->alpha_dirty = 1;
    state->shader_dirty = 1;
}

/* ---------------------------------------------------------------------------
 * Method processing
 * -----------------------------------------------------------------------*/

static int process_surface_method(rsx_state* state, u32 method, u32 data)
{
    switch (method) {
    case NV4097_SET_SURFACE_FORMAT:
        state->surface_format = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_HORIZONTAL:
        state->surface_clip_x = data & 0xFFFF;
        state->surface_clip_w = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_VERTICAL:
        state->surface_clip_y = data & 0xFFFF;
        state->surface_clip_h = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_CONTEXT_DMA_COLOR_A:
        state->surface_color_dma[0] = data;
        return 0;
    case NV4097_SET_CONTEXT_DMA_COLOR_B:
        state->surface_color_dma[1] = data;
        return 0;
    case NV4097_SET_SURFACE_COLOR_AOFFSET:
        state->surface_color_offset[0] = data;
        { static int _s = -1; if (_s < 0) _s = getenv("SURFDBG") ? 1 : 0;
          static unsigned _seen[32]; static int _n = 0;
          if (_s) { int f = 0; for (int k = 0; k < _n; k++) if (_seen[k] == data) f = 1;
              if (!f && _n < 32) { _seen[_n++] = data;
                  fprintf(stderr, "[SURF] color offset -> 0x%08X%c", data, 10); } } }
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_BOFFSET:
        state->surface_color_offset[1] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_COFFSET:
        state->surface_color_offset[2] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_DOFFSET:
        state->surface_color_offset[3] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_ZETA_OFFSET:
        state->surface_zeta_offset = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_TARGET:
        { static int _ct=0; if (PS3_LOG_FIRST(_ct, 24) && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXCT] color_target=0x%X offA=0x%X offB=0x%X offC=0x%X offD=0x%X%s",
                    data, state->surface_color_offset[0], state->surface_color_offset[1],
                    state->surface_color_offset[2], state->surface_color_offset[3], "\n"); }
        state->color_target = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_PITCH_A:
        state->surface_color_pitch[0] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_B:
        state->surface_color_pitch[1] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_C:
        state->surface_color_pitch[2] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_D:
        state->surface_color_pitch[3] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_Z:
        state->surface_zeta_pitch = data;
        return 0;
    default:
        return -1;
    }
}

/* ---------------------------------------------------------------------------
 * Texture method processing
 *
 * Texture registers are laid out in 16 units, each spanning 0x20 bytes:
 *   Unit 0: 0x1A00..0x1A1C
 *   Unit 1: 0x1A20..0x1A3C
 *   ...
 *   Unit N: 0x1A00 + N*0x20 .. 0x1A1C + N*0x20
 * -----------------------------------------------------------------------*/

static int process_texture_method(rsx_state* state, u32 method, u32 data)
{
    /* Compute texture unit index and register offset within the unit */
    u32 base = method - NV4097_SET_TEXTURE_OFFSET; /* 0x1A00 */
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->textures[unit];

    switch (reg) {
    case 0x00: /* TEXTURE_OFFSET */
        tex->offset = data & 0x7FFFFFFFu;   /* 31-bit offset; bit 31 is not an address bit */
        break;
    case 0x04: /* TEXTURE_FORMAT */
        tex->format = data;
        break;
    case 0x08: /* TEXTURE_ADDRESS (wrap S/T/R) */
        tex->address = data;
        break;
    case 0x0C: /* TEXTURE_CONTROL0 (enable, min/max LOD, max aniso) */
        tex->control0 = data;
        break;
    case 0x10: /* TEXTURE_CONTROL1 (remap) */
        tex->control1 = data;
        break;
    case 0x14: /* TEXTURE_FILTER (bias, min/mag filter) */
        tex->filter = data;
        break;
    case 0x18: /* TEXTURE_IMAGE_RECT (width << 16 | height) */
        tex->image_rect = data;
        break;
    case 0x1C: /* TEXTURE_BORDER_COLOR */
        tex->border_color = data;
        break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* Vertex texture unit block: 0x0900 + unit*0x20, eight words. Same order as a
 * fragment unit's except at +0x10, which is CONTROL3 (the row pitch) rather
 * than CONTROL1 (the component crossbar) -- a vertex unit has no crossbar. */
static int process_vertex_texture_method(rsx_state* state, u32 method, u32 data)
{
    u32 base = method - NV4097_SET_VERTEX_TEXTURE_OFFSET;
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_VERTEX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->vertex_textures[unit];

    switch (reg) {
    case 0x00: tex->offset       = data & 0x7FFFFFFFu; break;   /* 31-bit offset */
    case 0x04: tex->format       = data; break;
    case 0x08: tex->address      = data; break;
    case 0x0C: tex->control0     = data; break;
    case 0x10: tex->control3     = data; break;   /* CONTROL1's slot */
    case 0x14: tex->filter       = data; break;
    case 0x18: tex->image_rect   = data; break;
    case 0x1C: tex->border_color = data; break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* SET_TEXTURE_CONTROL3: 0x1840 + unit*4, one word per unit rather than a slot
 * in the 0x20-byte unit block. */
static int process_texture_control3(rsx_state* state, u32 method, u32 data)
{
    u32 unit = (method - NV4097_SET_TEXTURE_CONTROL3) / 4;
    if (unit >= RSX_MAX_TEXTURES)
        return -1;
    state->textures[unit].control3 = data;
    state->textures[unit].dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Vertex attribute method processing
 *
 * FORMAT registers: 0x1740 + attrib*4  (16 attributes)
 * OFFSET registers: 0x1680 + attrib*4  (16 attributes)
 * -----------------------------------------------------------------------*/

static int process_vertex_attrib_method(rsx_state* state, u32 method, u32 data)
{
    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_FORMAT &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4;
        rsx_vertex_attrib* attr = &state->vertex_attribs[index];

        /*
         * Format register layout:
         *   [3:0]   type   (float, half, ubyte, short, etc.)
         *   [7:4]   size   (number of components: 1-4)
         *   [15:8]  stride (bytes between consecutive elements)
         *   [16]    enable
         */
        attr->type      = data & 0xF;
        attr->size      = (data >> 4) & 0xF;
        attr->stride    = (data >> 8) & 0xFF;
        attr->frequency = (data >> 16) & 0xFFFF;   /* instancing divisor */
        /* SIZE (the component count) is what enables the attribute: NV4097 uses
         * size == 0 to mean "this array is off". Keying off `type` instead marked
         * every unused slot enabled-with-zero-components, because PSGL writes a
         * bare type (e.g. 0x00000002 = float32, size 0, stride 0) into the slots
         * it is NOT using -- so the input layout was built from 16 attributes of
         * which most were degenerate, and the draws rasterized nothing. */
        attr->enabled   = (attr->size != 0);
        attr->format    = data;
        state->vertex_dirty = 1;
        return 0;
    }

    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_OFFSET &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4;
        state->vertex_attribs[index].offset = data;
        state->vertex_dirty = 1;
        return 0;
    }

    return -1;
}

/* ---------------------------------------------------------------------------
 * Main method dispatch
 * -----------------------------------------------------------------------*/

/* NV4097_SET_TRANSFORM_PROGRAM[i]: one microcode word at the write cursor. */
static inline void rsx_vp_ucode_word(rsx_state* state, u32 data)
{
    u32 w = state->vp_ucode_write;
    if (w + 4 <= sizeof(state->vp_ucode)) {
        /* data is host-endian already; store as little-endian bytes. */
        /* Titles upload a draw's program before every draw, mostly the
         * one already there. Only a changed word changes the program
         * (vp_dirty lets the backend skip looking it up again). */
        const u8 b[4] = { (u8)data, (u8)(data >> 8), (u8)(data >> 16), (u8)(data >> 24) };
        if (memcmp(&state->vp_ucode[w], b, 4) != 0) {
            memcpy(&state->vp_ucode[w], b, 4);
            state->vp_dirty = 1;
        }
        state->vp_ucode_write = w + 4;
        if (w + 4 > state->vp_ucode_bytes) { state->vp_ucode_bytes = w + 4; state->vp_dirty = 1; }
    }
}

/* Set by the runner (src/main.cpp) when the TWATCH debug watch is built in. */
void (*g_dbg_watch_arm)(unsigned) = 0;

/* NV4097_SET_TRANSFORM_CONSTANT[reg_offset]: one lane of a vertex constant. */

/* Set by the backend FLOORDBG logger at the first floor draw: arms [SEQ2]. */
int g_seq_arm = 0;

static inline void rsx_vp_const_word(rsx_state* state, u32 reg_offset, u32 data)
{
    u32 slot = state->transform_constant_load + (reg_offset >> 2);
    u32 lane = reg_offset & 3;
    if (slot < RSX_MAX_VERTEX_CONSTANTS) {
        float f;
        memcpy(&f, &data, 4);
        { static int _en=-1; if(_en<0){const char*e=getenv("TCONST_DBG");_en=e?1:0;}
          static int _n=0;
          static int _max=-1; if(_max<0){const char*m=getenv("TCONST_MAX");_max=m?atoi(m):64;}
          static int _sl=-2; if(_sl==-2){const char*q=getenv("TCONST_SLOT");_sl=q?atoi(q):-1;}
          int _hit = (_sl>=0 && (int)slot==_sl && _n<_max) || (_en && (getenv("TCONST_ALL") ? (_n<_max) : (slot>=12 && slot<=30 && _n<400)));
          if(_hit){ _n++; fprintf(stderr,"[TCONST] load=%u slot=%u lane=%u = %.4f\n", state->transform_constant_load, slot, lane, f); } }
        /* TCONST_SCAN=<slot>: when lane w of that slot goes below -2.5, list guest
         * floats near the same value (the game-side variable that feeds it). */
        { static int _ss=-2, _done=0; if(_ss==-2){const char*q=getenv("TCONST_SCAN");_ss=q?atoi(q):-1;}
          if(_ss>=0 && (int)slot==_ss && lane==3 && f < -2.5f && _done < 4 && vm_base) { _done++;
            fprintf(stderr,"[TSCAN] #%d c%u.w=%.5f%c", _done, slot, f, 10);
            u32 _arm = 0; unsigned char* p = vm_base + 0x01030000u; unsigned char* end = vm_base + 0x100000000ull; int hits = 0;
            while (p < end && hits < 400) { MEMORY_BASIC_INFORMATION mi;
              if (!VirtualQuery(p, &mi, sizeof mi)) break;
              unsigned char* rb=(unsigned char*)mi.BaseAddress; unsigned char* re=rb+mi.RegionSize;
              if (mi.State==MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS|PAGE_GUARD))) {
                for (unsigned char* q=rb; q+4<=re && hits<400; q+=4) {
                  u32 v=((u32)q[0]<<24)|((u32)q[1]<<16)|((u32)q[2]<<8)|q[3]; float g; memcpy(&g,&v,4);
                  if (g == f && !_arm && (u32)(q-vm_base) >= 0xD0000000u) _arm = (u32)(q-vm_base);
                  if (g > f-0.06f && g < f+0.06f) { hits++;
                    fprintf(stderr,"[TSCAN]   0x%08X = %.5f%c",(u32)(q-vm_base),g,10); } } }
              p = re; }
            /* TWATCH=<hex guest addr> (or 1 = the exact stack copy found above):
             * put a hardware write watch on it. */
            { const char* tw = getenv("TWATCH"); u32 wa = tw ? (u32)strtoul(tw, 0, 16) : 0;
              if (wa <= 1) wa = _arm;
              if (wa && _done == 1 && g_dbg_watch_arm) g_dbg_watch_arm(wa); } } }
        /* The game's screen fade: c59 = (0,0,0,w), w = 1 - 0.5t with no clamp
         * (func_00329048). A long load drives w far below 0 and every FP that
         * lerps toward tc1 overexposes (loading screen, race intro). Clamp w at
         * 0 here so all programs see it. FADE_CLAMP=0 turns it off. */
        { static int fc = -1; if (fc < 0) { const char* e = getenv("FADE_CLAMP"); fc = (e && e[0] == '0') ? 0 : 1; }
          if (fc && slot == 59 && lane == 3 && f < 0.0f && state->vertex_constants[59][0] == 0.0f
              && state->vertex_constants[59][1] == 0.0f && state->vertex_constants[59][2] == 0.0f) {
              static int _fl = 0; if (PS3_LOG_FIRST(_fl, 8)) fprintf(stderr, "[FADE_CLAMP] c59.w=%.3f clamped at 0%c", f, 10);
              f = 0.0f; } }
        state->vertex_constants[slot][lane] = f;
        { static int _sq=0, _e=-1; if (_e < 0) _e = getenv("SEQ_DBG") ? 1 : 0; if (_e && slot==256 && lane==0 && PS3_LOG_FIRST(_sq, 500))
            fprintf(stderr, "[SEQ] upload c256.x=%.4f (load=%u)\n", f, state->transform_constant_load); }
        /* SEQ_SKIP=<n>: like SEQ_DBG but skips the first n c256.x uploads, so a
         * late frame (the character creator) is reachable. */
        { static int _k=-2; static unsigned _c=0; if (_k==-2){const char*q=getenv("SEQ_SKIP");_k=q?atoi(q):-1;}
          if (_k>=0 && g_seq_arm && slot<=7 && ++_c <= 6000)
            fprintf(stderr, "[SEQ2] #%u c%u.%u=%.4f load=%u reg=%u%c", _c, slot, lane, f, state->transform_constant_load, reg_offset, 10); }
        if (!state->vertex_constants_dirty) {
            state->vertex_constants_lo = slot;
            state->vertex_constants_hi = slot;
            state->vertex_constants_dirty = 1;
        } else {
            if (slot < state->vertex_constants_lo) state->vertex_constants_lo = slot;
            if (slot > state->vertex_constants_hi) state->vertex_constants_hi = slot;
        }
    } else {
        static int _d=0, _e=-1; if (_e < 0) _e = getenv("SEQ_SKIP") ? 1 : 0;
        if (_e && PS3_LOG_FIRST(_d, 200))
            fprintf(stderr, "[TCDROP] load=%u reg=%u slot=%u\n", state->transform_constant_load, reg_offset, slot);
    }
}

/* An incrementing run of `count` data words from guest memory (big-endian,
 * `src` at the first) for methods `method`, `method` + 4, ... Vertex-program
 * microcode and constants are most of a frame's words, and every one of them
 * was a call through the FIFO walker and another into rsx_process_method:
 * God of War HD re-uploads each draw's program and constants, about five
 * million microcode words a second. Runs that stay inside the microcode or
 * the constant window (a constant run may open with the load slot) are
 * handled here in one call. Returns 0, having done nothing, for any other run
 * and while RSX_TRACE is on. */
int rsx_process_vp_run(rsx_state* state, u32 method, const u8* src, u32 count)
{
    static int tr = -1;
    if (tr < 0) tr = getenv("RSX_TRACE") ? 1 : 0;
    /* At most the LOAD word plus 32 constants fit. Check before the end
     * calculation so an oversized count cannot wrap into a valid window. */
    if (tr || !count || count > NV4097_SET_TRANSFORM_CONSTANT_DWORDS + 1) return 0;
    const u32 end = method + count * 4;
    if (method >= NV4097_SET_TRANSFORM_PROGRAM && end <= NV4097_SET_TRANSFORM_PROGRAM + 32 * 4) {
        /* Convert a whole upload before comparing it. Most uploads repeat a
         * resident program: one memcmp replaces a branch and dirty-state
         * update per word. Keep the scalar path for partial store overruns. */
        static int bulk = -1;
        if (bulk < 0) { const char* e = getenv("RSX_VP_BULK"); bulk = !(e && e[0] == '0'); }
        const u32 w = state->vp_ucode_write;
        if (bulk && count <= 32 && w <= sizeof(state->vp_ucode) &&
            count <= (sizeof(state->vp_ucode) - w) / 4) {
            u32 words[32];
            const u32 bytes = count * 4;
            for (u32 i = 0; i < count; i++) {
                u32 v; memcpy(&v, src + i * 4, 4);
                words[i] = __builtin_bswap32(v);
            }
            if (memcmp(state->vp_ucode + w, words, bytes) != 0) {
                memcpy(state->vp_ucode + w, words, bytes);
                state->vp_dirty = 1;
            }
            state->vp_ucode_write = w + bytes;
            if (w + bytes > state->vp_ucode_bytes) {
                state->vp_ucode_bytes = w + bytes;
                state->vp_dirty = 1;
            }
            return 1;
        }
        for (u32 i = 0; i < count; i++) {
            u32 v; memcpy(&v, src + i * 4, 4);
            rsx_vp_ucode_word(state, __builtin_bswap32(v));
        }
        return 1;
    }
    if (method >= NV4097_SET_TRANSFORM_CONSTANT_LOAD &&
        end <= NV4097_SET_TRANSFORM_CONSTANT + NV4097_SET_TRANSFORM_CONSTANT_DWORDS * 4) {
        u32 i = 0;
        if (method == NV4097_SET_TRANSFORM_CONSTANT_LOAD) {
            u32 v; memcpy(&v, src, 4);
            static int ld = -1; if (ld < 0) ld = getenv("LOAD_DBG") ? 1 : 0;
            if (ld) rsx_process_method(state, method, __builtin_bswap32(v));
            else state->transform_constant_load = __builtin_bswap32(v);   /* the load slot */
            i = 1;
        } else if (method < NV4097_SET_TRANSFORM_CONSTANT) {
            return 0;
        }
        /* Normal constant uploads need only a byte swap and one dirty-range
         * merge. Diagnostics and the c59 fade workaround retain the exact
         * word-at-a-time path. Invalid/wrapping LOAD values also stay there. */
        static int bulk_const = -1;
        if (bulk_const < 0) {
            const char* e = getenv("RSX_VP_BULK");
            bulk_const = !(e && e[0] == '0') && !getenv("TCONST_DBG") &&
                !getenv("TCONST_SLOT") && !getenv("TCONST_SCAN") &&
                !getenv("SEQ_DBG") && !getenv("SEQ_SKIP");
        }
        const u32 n = count - i;
        const u32 first_lane = (method + i * 4 - NV4097_SET_TRANSFORM_CONSTANT) / 4;
        const u32 load = state->transform_constant_load;
        if (bulk_const && n && load < RSX_MAX_VERTEX_CONSTANTS) {
            const u32 lo = load + first_lane / 4;
            const u32 hi = load + (first_lane + n - 1) / 4;
            if (hi < RSX_MAX_VERTEX_CONSTANTS) {
                for (u32 j = 0; j < n; j++) {
                    u32 v; memcpy(&v, src + (i + j) * 4, 4);
                    v = __builtin_bswap32(v);
                    const u32 lane = first_lane + j;
                    memcpy(&state->vertex_constants[load + lane / 4][lane % 4], &v, 4);
                }
                /* The c59.w screen-fade clamp of rsx_vp_const_word, applied once after
                 * the run: lanes go up in order, so c59.xyz are already final when .w
                 * is checked, as in the word-at-a-time path. Runs over c59 used to take
                 * that path entirely (~10% of the frame-clock thread on the Deck). */
                const u32 w59 = 59u * 4u + 3u, a0 = load * 4u + first_lane;
                if (w59 >= a0 && w59 < a0 + n) {
                    static int fc = -1;
                    if (fc < 0) { const char* e = getenv("FADE_CLAMP"); fc = (e && e[0] == '0') ? 0 : 1; }
                    float* c = state->vertex_constants[59];
                    if (fc && c[3] < 0.0f && c[0] == 0.0f && c[1] == 0.0f && c[2] == 0.0f) {
                        static int _fl = 0; if (PS3_LOG_FIRST(_fl, 8)) fprintf(stderr, "[FADE_CLAMP] c59.w=%.3f clamped at 0 (bulk)%c", c[3], 10);
                        c[3] = 0.0f;
                    }
                }
                if (!state->vertex_constants_dirty) {
                    state->vertex_constants_lo = lo;
                    state->vertex_constants_hi = hi;
                    state->vertex_constants_dirty = 1;
                } else {
                    if (lo < state->vertex_constants_lo) state->vertex_constants_lo = lo;
                    if (hi > state->vertex_constants_hi) state->vertex_constants_hi = hi;
                }
                return 1;
            }
        }
        for (; i < count; i++) {
            u32 v; memcpy(&v, src + i * 4, 4);
            rsx_vp_const_word(state, (method + i * 4 - NV4097_SET_TRANSFORM_CONSTANT) / 4, __builtin_bswap32(v));
        }
        return 1;
    }
    return 0;
}

/* DRAWRT_DBG=1: log each change of the draw-time render target as the game
 * sends it (before any backend early-return), so a pass the backend drops is
 * still visible. Format: [DRAWRT] #n kind tgt off0 off1 count. */
static void drawrt_dbg(const rsx_state* st, const char* kind, u32 count)
{
    static int on = -1; if (on < 0) on = getenv("DRAWRT_DBG") ? 1 : 0;
    if (!on) return;
    static u32 lt = 0xFFFFFFFF, l0 = 0, l1 = 0; static int n = 0;
    if (st->color_target == lt && st->surface_color_offset[0] == l0 &&
        st->surface_color_offset[1] == l1) return;
    lt = st->color_target; l0 = st->surface_color_offset[0]; l1 = st->surface_color_offset[1];
    if (++n > 400000) return;
    fprintf(stderr, "[DRAWRT] #%d %s tgt=0x%X off0=0x%X off1=0x%X count=%u%c",
            n, kind, lt, l0, l1, count, 10);
}

int rsx_process_method(rsx_state* state, u32 method, u32 data)
{
    /* RSX_TRACE=<N>: trace the first N methods (bare "1" keeps the old 250).
     * The fixed 250 was spent entirely on boot-time setup, so the methods around
     * the first real draw -- exactly the ones worth seeing -- were never traced. */
    { static int _rt=-1; if(_rt<0){ const char* e=getenv("RSX_TRACE");
        _rt = e ? (atoi(e) > 1 ? atoi(e) : 250) : 0; }
      if(_rt){ static int _m=0; if(PS3_LOG_FIRST(_m, _rt)) fprintf(stderr,"[rsxm] method=0x%04X data=0x%08X\n", method, data); } }
    /* The methods below are most of what MotorStorm sends one at a time, and each walked up to a hundred
     * comparisons to its handler. Same handlers, reached at once; everything else takes the chain. */
    switch (method) {
    case NV4097_SET_BEGIN_END:            goto m_begin_end;
    case NV4097_DRAW_INDEX_ARRAY:         goto m_draw_index;
    case NV4097_SET_INDEX_ARRAY_ADDRESS:
    case NV4097_SET_INDEX_ARRAY_DMA:
    case NV4097_SET_SHADER_CONTROL:       goto m_shader_control;
    case NV4097_SET_SHADER_PROGRAM:       goto m_shader_program;
    case NV4097_SET_DEPTH_TEST_ENABLE:
    case NV4097_SET_DEPTH_FUNC:           goto m_depth;
    case NV4097_SET_DEPTH_MASK:           goto m_depth_mask;
    default: break;
    }
    if (method >= 0x1A00 && method < 0x1A00 + RSX_MAX_TEXTURES * 0x20) return process_texture_method(state, method, data);
    if (method >= 0x0B00 && method < NV4097_SET_TRANSFORM_PROGRAM) goto m_unknown;      /* no handler */
    /* Vertex-program constants and microcode are most of a frame's method
     * stream (God of War HD: about 140k constant vec4s and 70k microcode
     * headers a second), and their handlers sat behind every check below.
     * None of those checks matches these methods, so they go first. */
    if (method == 0x1478u) {  /* NV4097_SET_USER_CLIP_PLANE_CONTROL */
        state->user_clip_ctl = data;
        { static int _c=0, _ul=-1; if (_ul < 0) _ul = getenv("UCLIP_LOG") ? 1 : 0; if (_ul && _c < 16) { _c++; fprintf(stderr, "[UCLIPW] 0x1478=0x%X%c", data, 10); } }
        return 0;
    }

    if (method == NV4097_SET_TRANSFORM_PROGRAM_LOAD) {
        /* Vertex program load slot — instruction index (each = 16 bytes).
         * Following NV4097_SET_TRANSFORM_PROGRAM words fill from here. */
        state->transform_program_load = data;
        state->vp_ucode_write = data * 16;
        state->shader_dirty = 1;
        return 0;
    }
    /* NV4097_SET_TRANSFORM_PROGRAM[0..31] — a run of 32-bit vertex-program
     * microcode words appended at the current write cursor. Capture them so the
     * backend can decompile the real VP (4 words = one NV40 instruction). */
    if (method >= NV4097_SET_TRANSFORM_PROGRAM &&
        method <  NV4097_SET_TRANSFORM_PROGRAM + 32 * 4) {
        rsx_vp_ucode_word(state, data);
        return 0;
    }
    if (method == NV4097_SET_TRANSFORM_CONSTANT_LOAD) {
        { static int _n=0, _e=-1; if (_e < 0) _e = getenv("LOAD_DBG") ? 1 : 0; if (_e && PS3_LOG_FIRST(_n, 200))
            fprintf(stderr, "[LOAD] transform_constant_load = %u\n", data); }
        state->transform_constant_load = data;
        return 0;
    }
    /* NV4097_SET_TRANSFORM_CONSTANT[0..31] — up to 32 dwords (8 vec4s) per
     * command, 0x1F00..0x1F7C. Each register slot writes to a lane of one
     * vertex constant vec4: vec_index = LOAD + (reg_offset/4), lane = reg_offset%4.
     * The data arrives as a host-endian u32; reinterpret the bits as float
     * because the game's intent is "these 32 bits are a float". The hardware
     * does NOT auto-advance LOAD between commands — games re-issue
     * SET_TRANSFORM_CONSTANT_LOAD before each block. */
    if (method >= NV4097_SET_TRANSFORM_CONSTANT &&
        method <  NV4097_SET_TRANSFORM_CONSTANT + NV4097_SET_TRANSFORM_CONSTANT_DWORDS * 4) {
        rsx_vp_const_word(state, (method - NV4097_SET_TRANSFORM_CONSTANT) / 4, data);
        return 0;
    }
    /* Back-end write label / semaphore (cellGcmSetWriteBackEndLabel): the RSX
     * writes a value to a report/label the CPU polls for CPU<->RSX sync (double
     * buffering). Real hardware DOES this; without it the game's frame-fence
     * loop (func_0006E6E0 polling label 0x41 @ 0x03000410) spins forever and
     * never reaches render. NV4097_SET_SEMAPHORE_OFFSET(0x1D6C)=offset (index*0x10
     * into the GCM label window @0x03000000); NV4097_BACK_END_WRITE_SEMAPHORE_
     * RELEASE(0x1D70)=value. Also NV406E semaphore release (0x0010 offset/0x0014
     * value) for the sub-channel path. */
    /* NV4097_SET_FREQUENCY_DIVIDER_OPERATION: per-attribute modulo/divide mask
     * for the frequency divisor (instancing). Captured for read_vp_vertex. */
    if (method == 0x00001FC0) { state->frequency_divider_op = data; return 0; }

    /* NV4097_SET_CONTEXT_DMA_SEMAPHORE (0x01A4) picks where the semaphore
     * offset points. CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER (0xFEED0001) is
     * main memory by IO offset: Edge-style SPU geometry jobs release ring
     * segments that way, and their producer polls that very word -- written
     * into the label window instead, the read index never moved and every
     * job spun until the DMA repeat limiter killed it. */
    /* NV4097_SET_CONTEXT_DMA_NOTIFIES (0x0180) / NV4097_NOTIFY (0x0104): write
     * {timestamp, 0} to notify slot (ctx & 7) ^ 7 in IO page 0xF1, for the
     * CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_n objects (cellGcmGetNotifyDataAddress). */
    { static u32 s_notify_ctx = 0;
      if (method == 0x0180) s_notify_ctx = data;
      if (method == 0x0104) {
          if ((s_notify_ctx & ~7u) == (0x6660420Fu & ~7u)) {
              extern void vm_write32(uint32_t a, uint32_t v);
              extern u32 gcm_io_offset_to_ea(u32 io);
              extern unsigned long long ps3_ms_now(void);
              u32 ea = gcm_io_offset_to_ea(0x0F100000u + ((s_notify_ctx & 7u) ^ 7u) * 0x40u);
              { static int n = 0; if (n++ < 4)   /* TEMP */
                  fprintf(stderr, "[RSX] NOTIFY slot %u -> ea 0x%08X\n", (s_notify_ctx & 7u) ^ 7u, ea); }
              if (ea) {
                  unsigned long long ts = ps3_ms_now() * 1000000ull;
                  vm_write32(ea, (u32)(ts >> 32)); vm_write32(ea + 4, (u32)ts);
                  vm_write32(ea + 8, 0); vm_write32(ea + 12, 0);
              }
          }
          return 0;
      } }
    { static u32 s_sem_off = 0, s_sem_ctx = 0;
      if (method == 0x01A4) {
          if (data != s_sem_ctx) { static int _l = 0; if (_l++ < 8)
              fprintf(stderr, "[RSX] semaphore context dma = 0x%08X\n", data); }
          s_sem_ctx = data;
      }
      if (method == 0x1D6C) { s_sem_off = data; return 0; }
      if ((method == 0x1D70 || method == 0x1D74) && s_sem_ctx == 0xFEED0001u) {
        extern void vm_write32(uint32_t a, uint32_t v);
        extern u32 gcm_io_offset_to_ea(u32 io);
        u32 ea = gcm_io_offset_to_ea(s_sem_off);
        u32 val = method == 0x1D74 ? data
                : (data & 0xff00ff00u) | ((data >> 16) & 0xffu) | ((data & 0xffu) << 16);
        if (ea) vm_write32(ea, val);
        return 0;
      }
      if (method == 0x1D70) {
        extern void vm_write32(uint32_t a, uint32_t v);
        /* The RSX back-end semaphore write swaps bytes 0<->2 of the value (hw
         * quirk); libgcm's cellGcmSetWriteBackEndLabel PRE-swaps to compensate
         * (SDK gcm_implementation_sub.h: "// swap byte 0 and 2"). Writing the
         * FIFO value verbatim left the label byte-swapped, so gcmutil's
         * cellGcmUtilFinish poll (label 255 == sLabelVal, starts at 1) compared
         * 0x00010000 != 1 and spun forever (gcm/cube sample hang after init).
         * Apply the same swap the hardware does so the pre-swap cancels out. */
        u32 val = (data & 0xff00ff00u) | ((data >> 16) & 0xffu) | ((data & 0xffu) << 16);
        vm_write32(VM_HLE_INJECT_BASE + (s_sem_off & 0x00FFFFFFu), val);
        { static u32 seen[64]; static int ns = 0; int k = 0;   /* TEMP: distinct release offsets */
          for (; k < ns; k++) if (seen[k] == s_sem_off) break;
          if (k == ns && ns < 64) { seen[ns++] = s_sem_off;
              fprintf(stderr, "[RSX] first back-end release @off 0x%X val 0x%08X\n", s_sem_off, val); } }
        { static int _l=0; if(PS3_LOG_FIRST(_l, 8)) fprintf(stderr,"[RSX] label write @0x%08X = 0x%08X (sync fence, raw 0x%08X)\n", VM_HLE_INJECT_BASE+(s_sem_off&0xFFFFFF), val, data); }
        return 0;
      }
      if (method == 0x1D74) {
        extern void vm_write32(uint32_t a, uint32_t v);
        vm_write32(VM_HLE_INJECT_BASE + (s_sem_off & 0x00FFFFFFu), data);
        return 0;
      } }
    if (method == NV4097_SET_CONTEXT_DMA_COLOR_A || method == NV4097_SET_CONTEXT_DMA_COLOR_B)
        return process_surface_method(state, method, data);
    if ((method >= 0x200 && method <= 0x23C) ||
        (method >= 0x280 && method <= 0x28C))
        return process_surface_method(state, method, data);

    /* Texture methods: 0x1A00..0x1A00 + 16*0x20 - 1 */
    if (method >= 0x1A00 && method < 0x1A00 + RSX_MAX_TEXTURES * 0x20)
        return process_texture_method(state, method, data);

    /* Texture CONTROL3: 0x1840..0x187C */
    if (method >= NV4097_SET_TEXTURE_CONTROL3 &&
        method < NV4097_SET_TEXTURE_CONTROL3 + RSX_MAX_TEXTURES * 4)
        return process_texture_control3(state, method, data);

    /* Vertex texture units: 0x0900..0x097C */
    if (method >= NV4097_SET_VERTEX_TEXTURE_OFFSET &&
        method < NV4097_SET_VERTEX_TEXTURE_OFFSET + RSX_MAX_VERTEX_TEXTURES * 0x20)
        return process_vertex_texture_method(state, method, data);

    /* Vertex attribute FORMAT: 0x1740..0x177C */
    if (method >= 0x1740 && method < 0x1740 + RSX_MAX_VERTEX_ATTRIBS * 4)
        return process_vertex_attrib_method(state, method, data);

    /* Vertex attribute OFFSET: 0x1680..0x16BC */
    if (method >= 0x1680 && method < 0x1680 + RSX_MAX_VERTEX_ATTRIBS * 4)
        return process_vertex_attrib_method(state, method, data);

    /* Viewport */
    /* Viewport transform: window = ndc*scale + offset. The z lane is the
     * GL->[0,1] depth remap (offset.z=0.5/scale.z=0.5); without honoring it,
     * GL-convention projections (SDK gcm samples) get their near-camera
     * geometry clipped by D3D's 0<=z<=w rule (gcm/cube: missing polygons). */
    if (method >= 0x0A20 && method < 0x0A30) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_offset[(method - 0x0A20) >> 2] = v;
        return 0;
    }
    if (method >= 0x0A30 && method < 0x0A40) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_scale[(method - 0x0A30) >> 2] = v;
        return 0;
    }

    if (method == NV4097_SET_VIEWPORT_HORIZONTAL) {
        state->viewport_x = data & 0xFFFF;
        state->viewport_w = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_VIEWPORT_VERTICAL) {
        state->viewport_y = data & 0xFFFF;
        state->viewport_h = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }

    /* Color mask */
    if (method == NV4097_SET_COLOR_MASK) {
        state->color_mask = data;
        state->color_mask_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_COLOR_MASK_MRT)   { state->color_mask_mrt = data & 0xFFF0u; return 0; }
    if (method == NV4097_SET_BLEND_ENABLE_MRT) { state->blend_mrt = data & 0xEu; return 0; }

    /* Alpha test */
    if (method == NV4097_SET_ALPHA_TEST_ENABLE) {
        state->alpha_test_enable = data ? 1 : 0;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_FUNC) {
        state->alpha_func = data;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_REF) {
        state->alpha_ref = data;
        state->alpha_dirty = 1;
        return 0;
    }

    /* Clear */
    if (method == NV4097_SET_COLOR_CLEAR_VALUE) {
        state->color_clear_value = data;
        return 0;
    }
    if (method == NV4097_SET_ZSTENCIL_CLEAR_VALUE) {
        state->zstencil_clear_value = data;
        return 0;
    }
    if (method == NV4097_CLEAR_SURFACE) {
        { static int _c=0; int _first = PS3_LOG_FIRST(_c, 12); if (_first) fprintf(stderr, "[RSX] CLEAR_SURFACE mask=0x%X color=0x%08X\n", data, state->color_clear_value);
          /* Each distinct mask once more, however late: a depth-only clear
           * first shows up long after the boot screens used up the 12. */
          static u32 seen[16]; static int ns = 0; int k = 0;
          while (k < ns && seen[k] != data) k++;
          if (k == ns && ns < 16) { seen[ns++] = data;
              if (!_first) fprintf(stderr, "[RSX] CLEAR_SURFACE new mask=0x%X color=0x%08X\n",
                                   data, state->color_clear_value); } }
        if (s_backend && s_backend->clear) {
            float depth = (float)(state->zstencil_clear_value >> 8) / (float)0xFFFFFF;
            u8 stencil = state->zstencil_clear_value & 0xFF;
            s_backend->clear(s_backend->userdata, data,
                           state->color_clear_value, depth, stencil);
        }
        return 0;
    }

    /* Blend */
    if (method == NV4097_SET_BLEND_ENABLE) {
        state->blend_enable = data ? 1 : 0;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_SFACTOR) {
        state->blend_sfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_DFACTOR) {
        state->blend_dfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_EQUATION) {
        state->blend_equation = data;
        state->blend_dirty = 1;
        return 0;
    }

    /* Depth */
m_depth:;
    if (method == NV4097_SET_DEPTH_TEST_ENABLE) {
        state->depth_test_enable = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_FUNC) {
        state->depth_func = data;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_BOUNDS_TEST_ENABLE) {
        state->depth_bounds_test_enable = data ? 1 : 0;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_BOUNDS_MIN) { state->depth_bounds_min = data; return 0; }
    if (method == NV4097_SET_DEPTH_BOUNDS_MAX) { state->depth_bounds_max = data; return 0; }
    if (method == NV4097_SET_CLIP_MIN || method == NV4097_SET_CLIP_MAX) {
        float f; memcpy(&f, &data, sizeof f);
        if (method == NV4097_SET_CLIP_MIN) state->clip_min = f; else state->clip_max = f;
        { static int n = 0; static float lastmin = -12345.f, lastmax = -12345.f;
          if ((state->clip_min != lastmin || state->clip_max != lastmax) && n < 12) {
              n++; lastmin = state->clip_min; lastmax = state->clip_max;
              fprintf(stderr, "[CLIPRANGE] clip min %g max %g\n", (double)state->clip_min, (double)state->clip_max); } }
        return 0;
    }
    if (method == 0x1D78) { /* NV4097_SET_ZMIN_MAX_CONTROL */
        state->zminmax_ctrl = data; state->zminmax_set = 1;
        static int lg = -1; static u32 seen[16]; static int nseen = 0;
        if (lg < 0) lg = getenv("ZMINMAX_LOG") ? 1 : 0;
        if (lg) {
            int k; for (k = 0; k < nseen && seen[k] != data; k++) {}
            if (k == nseen && nseen < 16) {
                seen[nseen++] = data;
                fprintf(stderr, "[ZMINMAX] new value 0x%08X\n", data);
            }
        }
        return 0;
    }
m_depth_mask:;
    if (method == NV4097_SET_DEPTH_MASK) {
        state->depth_mask = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }

    /* Stencil */
    if (method == NV4097_SET_STENCIL_TEST_ENABLE) {
        state->stencil_test_enable = data ? 1 : 0;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC) {
        state->stencil_func = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_REF) {
        state->stencil_ref = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_MASK) {
        state->stencil_mask = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_FAIL) {
        state->stencil_op_fail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZFAIL) {
        state->stencil_op_zfail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZPASS) {
        state->stencil_op_zpass = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_MASK) {
        state->stencil_write_mask = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_TWO_SIDED_STENCIL_TEST_ENABLE) {
        state->two_sided_stencil = data ? 1 : 0;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method >= NV4097_SET_BACK_STENCIL_MASK && method <= NV4097_SET_BACK_STENCIL_OP_ZPASS) {
        u32* const back[] = {
            &state->back_stencil_write_mask, &state->back_stencil_func,
            &state->back_stencil_ref, &state->back_stencil_mask,
            &state->back_stencil_op_fail, &state->back_stencil_op_zfail,
            &state->back_stencil_op_zpass,
        };
        *back[(method - NV4097_SET_BACK_STENCIL_MASK) / 4] = data;
        state->stencil_dirty = 1;
        return 0;
    }

    /* Culling */
    if (method == NV4097_SET_CULL_FACE_ENABLE) {
        state->cull_face_enable = data ? 1 : 0;
        return 0;
    }
    if (method == NV4097_SET_CULL_FACE) {
        state->cull_face = data;
        return 0;
    }
    /* Polygon offset. MotorStorm draws its ground overlay (tyre tracks, road
     * dirt) coplanar with the terrain at scale -2; ignored, the overlay lost
     * the depth test on some terrain polygons and the bare base layer showed
     * through as pale patches. */
    if (method == 0x0A68u) { state->poly_offset_fill_enable = data ? 1 : 0; return 0; }
    if (method == 0x0A78u) { memcpy(&state->poly_offset_scale, &data, 4); return 0; }
    if (method == 0x0A7Cu) { memcpy(&state->poly_offset_bias,  &data, 4); return 0; }
    if (method == NV4097_SET_FRONT_FACE) {
        state->front_face = data;
        return 0;
    }

    /* Shader programs */
m_shader_program:;
    if (method == NV4097_SET_SHADER_PROGRAM) {
        /*
         * Fragment program address register:
         *   [1:0]  location (0 = local, 1 = main)
         *   [31:2] offset (4-byte aligned)
         */
        state->shader_program = data;
        state->fragment_program_addr = data & ~0x3u;
        state->shader_dirty = 1;
        return 0;
    }

    if (method == NV4097_SET_TRANSFORM_PROGRAM_START) {
        if (state->transform_program_start != data) state->vp_dirty = 1;
        state->transform_program_start = data;
        state->shader_dirty = 1;
        return 0;
    }

    if (method == NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK) {
        state->vertex_attrib_output_mask = data;
        return 0;
    }
    /* NV4097_SET_VERTEX_DATA4F_M (0x1C00): the constant/"current" value for each
     * vertex attribute, 16 attributes x 4 floats. The hardware feeds this to
     * every vertex when the attribute's ARRAY is disabled -- it is not zero.
     *
     * Rubber Ducky leaves attribute 3 (diffuse colour) disabled and sets it here
     * instead; its duck shader computes (lighting * col0) * texture + spec, so a
     * zero col0 multiplies the texture away and the ducks rendered as a dim grey
     * specular term only -- present in the framebuffer, invisible on screen.
     * SET_VERTEX_DATA2F/4UB/2S/4S are the other encodings of the same register
     * file; add them if a title needs them. */
    /* The packed encodings of the same register file (layouts as in
     * rsx_dispatch.c's vtx_const_fold; x is the LOW byte/half). MotorStorm
     * draws its ground patches without a colour array and sets the layer
     * weights here with DATA4UB; dropped, col0 stayed (0,0,0,1) and those
     * patches blended to a single pale layer. VDATA_PACKED=0 ignores them. */
    if ((method >= 0x1500u && method < 0x1A00u) || (method >= 0x1E40u && method < 0x1E80u) ||
        (method >= 0x0A80u && method < 0x0B00u)) {
        static int on = -1, said = 0;
        if (on < 0) { const char* e = getenv("VDATA_PACKED"); on = !(e && e[0] == '0'); }
        float f; memcpy(&f, &data, 4);
        u32 attr = 0, word = 0; int hit = 1;
        float (*v)[4] = state->vertex_data4f;
        if (!on) hit = 0;
        else if (method >= 0x1E40u && method < 0x1E80u) {          /* DATA1F: (x,0,0,1) */
            attr = (method - 0x1E40u) >> 2;
            v[attr][0] = f; v[attr][1] = 0.0f; v[attr][2] = 0.0f; v[attr][3] = 1.0f;
        } else if (method >= 0x1880u && method < 0x1900u) {        /* DATA2F: (x,y,0,1) */
            attr = (method - 0x1880u) >> 3; word = ((method - 0x1880u) >> 2) & 1u;
            v[attr][word] = f;
            if (word == 0) { v[attr][2] = 0.0f; v[attr][3] = 1.0f; }
        } else if (method >= 0x1500u && method < 0x1600u) {        /* DATA3F: (x,y,z,1) */
            attr = (method - 0x1500u) >> 4; word = ((method - 0x1500u) >> 2) & 3u;
            if (word < 3) v[attr][word] = f;
            if (word == 0) v[attr][3] = 1.0f;
        } else if (method >= 0x1900u && method < 0x1940u) {        /* DATA2S, unnormalised */
            attr = (method - 0x1900u) >> 2;
            v[attr][0] = (float)(int16_t)(data & 0xFFFFu); v[attr][1] = (float)(int16_t)(data >> 16);
            v[attr][2] = 0.0f; v[attr][3] = 1.0f;
        } else if (method >= 0x1940u && method < 0x1980u) {        /* DATA4UB, normalised */
            attr = (method - 0x1940u) >> 2;
            for (u32 c = 0; c < 4; c++) v[attr][c] = (float)((data >> (8u * c)) & 0xFFu) / 255.0f;
        } else if ((method >= 0x1980u && method < 0x1A00u) ||      /* DATA4S, unnormalised */
                   (method >= 0x0A80u && method < 0x0B00u)) {      /* SCALED4S, normalised */
            const u32 base = method >= 0x1980u ? 0x1980u : 0x0A80u;
            const float k = method >= 0x1980u ? 1.0f : 1.0f / 32767.0f;
            attr = (method - base) >> 3; word = ((method - base) >> 2) & 1u;
            v[attr][word * 2 + 0] = (float)(int16_t)(data & 0xFFFFu) * k;
            v[attr][word * 2 + 1] = (float)(int16_t)(data >> 16) * k;
        } else hit = 0;
        if (hit) {
            if (said < 6) { said++;
                fprintf(stderr, "[VDATA] packed constant attribute: method 0x%04X attr %u data 0x%08X%c",
                        method, attr, data, 10); }
            return 0;
        }
    }
    if (method >= 0x1C00u && method < 0x1C00u + RSX_MAX_VERTEX_ATTRIBS * 16u) {
        u32 idx  = (method - 0x1C00u) >> 4;         /* attribute */
        u32 lane = ((method - 0x1C00u) >> 2) & 3;   /* x/y/z/w   */
        float f; memcpy(&f, &data, 4);
        state->vertex_data4f[idx][lane] = f;
        { static int _d = -1; if (_d < 0) _d = getenv("VDATA_DBG") ? 1 : 0;
          static int _n = 0;
          if (_d && _n < 400) { _n++;
            fprintf(stderr, "[VDATA4F] attr=%u lane=%u = %.4f%c", idx, lane, f, 10); } }
        return 0;
    }


    /* Registers that sit right after the 32-dword constant window. Taken as
     * constants c(load+8..15) they overwrite whatever was uploaded there. */
    if (method == NV4097_SET_VERTEX_ATTRIB_INPUT_MASK) {
        state->vertex_attrib_input_mask = data;
        return 0;
    }
    if (method == NV4097_SET_TRANSFORM_BRANCH_BITS) {
        state->transform_branch_bits = data;
        return 0;
    }
    if (method == NV4097_INVALIDATE_L2) {
        /* Post-transform/L2 cache invalidate: the host keeps no such cache,
         * nothing to drop. */
        return 0;
    }


    /* Draw */
m_begin_end:;
    if (method == NV4097_SET_BEGIN_END) {
        if (data != 0) {
            state->primitive_type = data;
            state->in_begin_end = 1;
            state->begin_epoch++;
            /* CAMLOG=1: dump vertex constants c0..c11 at draw CAMLOG_DRAW of each
             * frame, frames CAMLOG_START.., to see whether the camera moves every frame. */
            { static int on = -1, at = 40; static unsigned start = 6000, last_frame = ~0u, nd = 0;
              extern unsigned rsx_camlog_frame;
              if (on < 0) { const char* e = getenv("CAMLOG"); on = e && e[0] == '1';
                  if ((e = getenv("CAMLOG_DRAW"))) at = atoi(e);
                  if ((e = getenv("CAMLOG_START"))) start = (unsigned)atoi(e); }
              if (on) {
                  if (rsx_camlog_frame != last_frame) { last_frame = rsx_camlog_frame; nd = 0; }
                  /* Draws at, 2at, 4at, 8at: list changed slots vs the same draw last frame,
                   * with the first lane of up to 6 of them. */
                  unsigned k = nd++; int which = -1;
                  for (int w = 0; w < 4; w++) if (k == (unsigned)at << w) which = w;
                  static float prev[4][RSX_MAX_VERTEX_CONSTANTS][4];
                  if (which >= 0 && last_frame >= start && last_frame < start + 600) {
                      fprintf(stderr, "[cam] f%u d%u:", last_frame, k); int shown = 0, n = 0;
                      for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS; i++)
                          if (memcmp(prev[which][i], state->vertex_constants[i], 16)) {
                              n++; if (shown++ < 6) fprintf(stderr, " c%d=%.3f,%.3f,%.3f,%.3f", i, state->vertex_constants[i][0],
                                  state->vertex_constants[i][1], state->vertex_constants[i][2], state->vertex_constants[i][3]); }
                      fprintf(stderr, " n=%d%c", n, 10);
                  }
                  if (which >= 0) memcpy(prev[which], state->vertex_constants, sizeof prev[which]);
              } }

            /* Flush dirty state to backend before drawing */
            if (s_backend) {
                if (state->surface_dirty && s_backend->set_render_target)
                    s_backend->set_render_target(s_backend->userdata, state);
                if (state->viewport_dirty && s_backend->set_viewport)
                    s_backend->set_viewport(s_backend->userdata, state);
                if (state->blend_dirty && s_backend->set_blend)
                    s_backend->set_blend(s_backend->userdata, state);
                if ((state->depth_dirty || state->stencil_dirty) && s_backend->set_depth_stencil)
                    s_backend->set_depth_stencil(s_backend->userdata, state);
                if (state->color_mask_dirty && s_backend->set_color_mask)
                    s_backend->set_color_mask(s_backend->userdata, state);
                if (state->alpha_dirty && s_backend->set_alpha_test)
                    s_backend->set_alpha_test(s_backend->userdata, state);
                if (state->shader_dirty && s_backend->set_shader)
                    s_backend->set_shader(s_backend->userdata, state);
                if (state->vertex_dirty && s_backend->set_vertex_attribs)
                    s_backend->set_vertex_attribs(s_backend->userdata, state);

                /* Bind dirty textures */
                if (state->texture_dirty && s_backend->bind_texture) {
                    for (u32 i = 0; i < RSX_MAX_TEXTURES; i++) {
                        if (state->textures[i].dirty) {
                            s_backend->bind_texture(s_backend->userdata, i, &state->textures[i]);
                            state->textures[i].dirty = 0;
                        }
                    }
                }

                state->surface_dirty = 0;
                state->viewport_dirty = 0;
                state->blend_dirty = 0;
                state->depth_dirty = 0;
                state->stencil_dirty = 0;
                state->color_mask_dirty = 0;
                state->alpha_dirty = 0;
                state->shader_dirty = 0;
                state->vertex_dirty = 0;
                state->texture_dirty = 0;
            }
        } else {
            state->in_begin_end = 0;
            if (rsx_draw_end_hook) rsx_draw_end_hook();
        }
        return 0;
    }

    if (method == NV4097_DRAW_ARRAYS) {
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (PS3_LOG_FIRST(_d, 32)) fprintf(stderr, "[RSX] DRAW_ARRAYS prim=%u first=%u count=%u\n", state->primitive_type, first, count); }
        { static int _sq=0, _e=-1; if (_e < 0) _e = getenv("SEQ_DBG") ? 1 : 0; if (_e && PS3_LOG_FIRST(_sq, 500))
            fprintf(stderr, "[SEQ] DRAW surf0=0x%X c256.x=%.4f c257.y=%.4f\n",
                    state->surface_color_offset[0], state->vertex_constants[256][0],
                    state->vertex_constants[257][1]); }
        /* MVPDBG: dump every non-zero vertex-constant slot the FIRST time a
         * G-buffer draw (surf0=0xCC0000) is dispatched -- the true MVP the GPU
         * will use, read live (no snapshot/parity indirection). */
        static int s_mvp = -1; if (s_mvp < 0) s_mvp = getenv("MVPDBG") ? 1 : 0;
        if (s_mvp && state->surface_color_offset[0] == 0xCC0000) {
            static int _once = 0;
            if (!_once) { _once = 1;
                for (int s = 0; s < RSX_MAX_VERTEX_CONSTANTS; s++) {
                    float* v = state->vertex_constants[s];
                    if (v[0]||v[1]||v[2]||v[3])
                        fprintf(stderr, "[MVP] c[%3d] = %10.4f %10.4f %10.4f %10.4f\n",
                                s, v[0], v[1], v[2], v[3]);
                }
            }
        }
        drawrt_dbg(state, "arr", count);
        ps3_ms("rsx:draw_arrays");
        if (s_backend && s_backend->draw_arrays)
            s_backend->draw_arrays(s_backend->userdata, state->primitive_type, first, count);
        return 0;
    }

    if (method == NV4097_SET_SHADER_PACKER) {
        state->shader_packer = data;
        return 0;
    }

    if (method == NV4097_SET_SHADER_WINDOW) {
        state->shader_window = data;
        return 0;
    }

m_shader_control:;
    if (method == NV4097_SET_SHADER_CONTROL) {
        { static int _sc=0; if (PS3_LOG_FIRST(_sc, 12) && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXSC] shader_control=0x%X\n", data); }
        state->shader_control = data;
        state->shader_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_ADDRESS) {
        state->index_array_offset = data;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_DMA) {
        state->index_array_dma = data;
        return 0;
    }
    if (method == NV4097_SET_RESTART_INDEX_ENABLE) {
        state->restart_index_enable = data;
        return 0;
    }
    if (method == NV4097_SET_RESTART_INDEX) {
        state->restart_index = data;
        return 0;
    }
m_draw_index:;
    if (method == NV4097_DRAW_INDEX_ARRAY) {
        /* [23:0] first index, [31:24] count-1 (same packing as DRAW_ARRAYS). */
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (PS3_LOG_FIRST(_d, 8)) fprintf(stderr, "[RSX] DRAW_INDEX_ARRAY prim=%u first=%u count=%u idxoff=0x%X dma=0x%X\n", state->primitive_type, first, count, state->index_array_offset, state->index_array_dma); }
        drawrt_dbg(state, "idx", count);
        ps3_ms("rsx:draw_indexed");
        if (s_backend && s_backend->draw_indexed)
            s_backend->draw_indexed(s_backend->userdata, state->primitive_type,
                                    first, count);
        return 0;
    }

    /* Scissor */
    if (method == NV4097_SET_SCISSOR_HORIZONTAL) {
        state->scissor_x = data & 0xFFFF;
        state->scissor_w = (data >> 16) & 0xFFFF;
        return 0;
    }
    if (method == NV4097_SET_SCISSOR_VERTICAL) {
        state->scissor_y = data & 0xFFFF;
        state->scissor_h = (data >> 16) & 0xFFFF;
        return 0;
    }

    /* NV406E_SET_REFERENCE (0x0050): the title writes a reference value it then
     * spins on (cellGcmFinish / cellGcmSetWaitLabel). Record the latest so the
     * GCM control register can report completion back to the guest and unblock
     * the spin. Class 0 (software) method, no subchannel state needed here. */
    if (method == 0x0050) {
        g_rsx_last_reference = data;
        return 0;
    }

    /* GCM_FLIP_HEAD (0xE920/0xE924): immediate display flip from the FIFO.
     * The draw engine handles the actual present; suppress the unknown log. */
    if (method == 0xE920 || method == 0xE924) return 0;

    /* ZPASS occlusion reports. SET_CONTEXT_DMA_REPORT (0x01A8) picks the report
     * memory; GET_REPORT (0x1800) = type<<24 | offset writes {u64 time, u32 value,
     * u32 0} there. The backend counts samples with GPU queries and writes the
     * value once they resolve; until then the guest saw whatever was in memory. */
    {
      static u32 s_report_ctx = 0xFEED0000u;
      if (method == 0x01A8) { s_report_ctx = data; return 0; }
      if (method == 0x1D84 || method == 0x17C8 || method == 0x1800) {
        u32 ea = 0;
        if (method == 0x1800) {
          extern u32 gcm_io_offset_to_ea(u32 io);
          u32 off = data & 0x00FFFFFFu;
          ea = s_report_ctx == 0xFEED0001u ? gcm_io_offset_to_ea(off)
             : s_report_ctx == 0xFEED0000u ? 0xC0000000u + off : 0;
          { static int _n = 0;
            if (PS3_LOG_FIRST(_n, 8))
              fprintf(stderr, "[REPORT] get type=%u off=0x%06X ctx=0x%08X ea=0x%08X\n",
                      data >> 24, off, s_report_ctx, ea); }
        } else {
          static int _n = 0;
          if (PS3_LOG_FIRST(_n, 16))
            fprintf(stderr, "[REPORT] %s data=0x%08X\n", method == 0x1D84 ? "zpass_enable" : "clear", data);
        }
        if (s_backend && s_backend->report)
          s_backend->report(s_backend->userdata, method == 0x1D84 ? 0 : method == 0x17C8 ? 1 : 2,
                            method == 0x1D84 ? (data & 1u) : data >> 24, ea);
        return 0;
      }
    }

m_unknown:;
    /* Unrecognized method -- log in debug builds */
#ifndef NDEBUG
    static int s_unknown_count = 0;
    if (s_unknown_count < 50) {
        printf("[RSX] unknown method 0x%04X = 0x%08X\n", method, data);
        s_unknown_count++;
    }
#endif

    return -1;
}

/* ---------------------------------------------------------------------------
 * Command buffer parsing
 * -----------------------------------------------------------------------*/

int rsx_process_command_buffer(rsx_state* state, const u32* buf, u32 size)
{
    int methods_processed = 0;
    u32 pos = 0;
    u32 count = size / 4; /* size in dwords */

    { static int _c=0; if (count && PS3_LOG_FIRST(_c, 16)) fprintf(stderr, "[RSX] process_cmd_buffer words=%u first_hdr=0x%08X\n", count, buf[0]); }
    while (pos < count) {
        u32 header = buf[pos++];
        u32 type = (header >> 29) & 0x7;

        if (type == 0 || type == 2) {
            /* Increasing or non-increasing method */
            u32 method = (header >> 2) & 0x7FF;
            method <<= 2; /* method addresses are dword-aligned */
            u32 num_data = (header >> 18) & 0x7FF;
            int increasing = (type == 0);

            for (u32 i = 0; i < num_data && pos < count; i++) {
                u32 data = buf[pos++];
                u32 m = increasing ? (method + i * 4) : method;
                rsx_process_method(state, m, data);
                methods_processed++;
            }
        } else if (type == 1) {
            /* Jump — change command buffer read position */
            /* In recomp context, this is handled by the caller */
            break;
        } else {
            /* Unknown type, skip */
            break;
        }
    }

    return methods_processed;
}
