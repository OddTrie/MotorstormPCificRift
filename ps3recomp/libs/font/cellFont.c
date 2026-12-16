/*
 * ps3recomp - cellFont HLE implementation
 *
 * Font system with optional stb_truetype.h backend for actual TTF rendering.
 * Without stb_truetype, returns valid (but empty) glyph data so games
 * don't crash.
 */

#include "cellFont.h"
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_read/vm_write: guest EA -> host */
#include "../../runtime/ppu/ppu_context.h"  /* ctx handlers: SDK arg order, floats in f1/f2 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Try to include stb_truetype */
#if __has_include("stb_truetype.h")
  #define FONT_HAS_STB 1
  #ifndef STB_TRUETYPE_IMPLEMENTATION
    #define STB_TRUETYPE_IMPLEMENTATION
  #endif
  #include "stb_truetype.h"
#elif defined(PS3RECOMP_HAS_STB_TRUETYPE)
  #define FONT_HAS_STB 1
  #include "stb_truetype.h"
#else
  #define FONT_HAS_STB 0
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

typedef struct {
    int     in_use;
    u32     type;
    float   scale_x;
    float   scale_y;
    float   effect_weight;
    float   effect_slant;
    u32     renderer;       /* bound renderer index, or 0xFFFFFFFF */
    /* Font data */
    u8*     font_data;      /* TTF file data (owned if loaded from file) */
    u32     font_data_size;
    int     font_data_owned;
#if FONT_HAS_STB
    stbtt_fontinfo stb_info;
    int     stb_valid;
#endif
} FontSlot;

typedef struct {
    int in_use;
} RendererSlot;

static int          s_font_initialized = 0;
static u32          s_open_mode = CELL_FONT_OPEN_MODE_DEFAULT;
static FontSlot     s_fonts[CELL_FONT_MAX_OPENED];
static RendererSlot s_renderers[CELL_FONT_MAX_RENDERERS];

/* ---------------------------------------------------------------------------
 * Helpers
 * -----------------------------------------------------------------------*/

static FontSlot* font_alloc_slot(void)
{
    for (int i = 0; i < CELL_FONT_MAX_OPENED; i++) {
        if (!s_fonts[i].in_use) {
            memset(&s_fonts[i], 0, sizeof(FontSlot));
            s_fonts[i].in_use = 1;
            s_fonts[i].scale_x = 1.0f;
            s_fonts[i].scale_y = 1.0f;
            s_fonts[i].renderer = 0xFFFFFFFF;
            return &s_fonts[i];
        }
    }
    return NULL;
}


/* ---------------------------------------------------------------------------
 * Guest struct marshalling
 *
 * The structs in cellFont.h are HOST layout and are not what the title has in
 * memory: CellFontRenderSurface and CellFontGlyphImage lead with an 8-byte host
 * pointer where the guest has 4, and every u32/float field is big-endian on the
 * guest side. So a pointer translation alone is not enough -- casting a guest EA
 * to CellFontGlyphMetrics* and storing floats through it writes little-endian
 * values at the wrong offsets, which is how a title reads a glyph advance of
 * 4.6e-41 and lays every string out on top of itself.
 *
 * The render/metrics bodies keep working on host structs; these move them in and
 * out. Offsets are the guest ABI, listed explicitly so they cannot drift with a
 * host compiler's padding.
 * -----------------------------------------------------------------------*/
enum {
    FONT_O_HANDLE = 0,  FONT_O_TYPE = 4,  FONT_O_SCALEX = 8, FONT_O_SCALEY = 12,
    SURF_O_BUFFER = 0,  SURF_O_WIDTHBYTE = 4, SURF_O_PIXELSIZE = 8,
    SURF_O_WIDTH  = 12, SURF_O_HEIGHT = 16,
    IMG_O_BUFFER  = 0,  IMG_O_WIDTHBYTE = 4,  IMG_O_PIXELSIZE = 8,
    IMG_O_WIDTH   = 12, IMG_O_HEIGHT = 16,
    LAY_O_BASELINEY = 0, LAY_O_LINEHEIGHT = 4, LAY_O_EFFECTHEIGHT = 8
};

#define FONT_EA(p) ((u32)(uintptr_t)(p))

/* CellFontGlyphMetrics is eight consecutive floats in guest order. */
static void font_metrics_store(CellFontGlyphMetrics* guest_ea,
                               const CellFontGlyphMetrics* h)
{
    u32 ea = FONT_EA(guest_ea);
    if (!ea) return;
    vm_write_f32(ea +  0, h->width);
    vm_write_f32(ea +  4, h->height);
    vm_write_f32(ea +  8, h->h_bearing_x);
    vm_write_f32(ea + 12, h->h_bearing_y);
    vm_write_f32(ea + 16, h->h_advance);
    vm_write_f32(ea + 20, h->v_bearing_x);
    vm_write_f32(ea + 24, h->v_bearing_y);
    vm_write_f32(ea + 28, h->v_advance);
}

static void font_surface_load(CellFontRenderSurface* h,
                              const CellFontRenderSurface* guest_ea)
{
    u32 ea = FONT_EA(guest_ea);
    memset(h, 0, sizeof(*h));
    if (!ea) return;
    u32 buf = vm_read32(ea + SURF_O_BUFFER);
    h->buffer        = buf ? (u8*)(vm_base + buf) : NULL;
    h->widthByte     = (s32)vm_read32(ea + SURF_O_WIDTHBYTE);
    h->pixelSizeByte = (s32)vm_read32(ea + SURF_O_PIXELSIZE);
    h->width         = (s32)vm_read32(ea + SURF_O_WIDTH);
    h->height        = (s32)vm_read32(ea + SURF_O_HEIGHT);
}

/* buffer is left as the title set it -- we render into the surface, never
 * hand back a buffer of our own. */
static void font_image_store(CellFontGlyphImage* guest_ea,
                             s32 widthByte, s32 pixelSizeByte, s32 w, s32 hgt)
{
    u32 ea = FONT_EA(guest_ea);
    if (!ea) return;
    vm_write32(ea + IMG_O_BUFFER,    0);
    vm_write32(ea + IMG_O_WIDTHBYTE, (u32)widthByte);
    vm_write32(ea + IMG_O_PIXELSIZE, (u32)pixelSizeByte);
    vm_write32(ea + IMG_O_WIDTH,     (u32)w);
    vm_write32(ea + IMG_O_HEIGHT,    (u32)hgt);
}

static void font_store(CellFont* guest_ea, u32 handle, u32 type,
                       float sx, float sy)
{
    u32 ea = FONT_EA(guest_ea);
    if (!ea) return;
    vm_write32(ea + FONT_O_HANDLE, handle);
    vm_write32(ea + FONT_O_TYPE,   type);
    vm_write_f32(ea + FONT_O_SCALEX, sx);
    vm_write_f32(ea + FONT_O_SCALEY, sy);
}

static FontSlot* font_get_slot(CellFont* font)
{
    /* font is a guest EA; the handle is the big-endian word at +0. */
    u32 ea = FONT_EA(font);
    if (!ea)
        return NULL;
    u32 handle = vm_read32(ea + FONT_O_HANDLE);
    if (handle >= CELL_FONT_MAX_OPENED)
        return NULL;
    FontSlot* slot = &s_fonts[handle];
    if (!slot->in_use)
        return NULL;
    return slot;
}

#if FONT_HAS_STB
/* libfont is FreeType: SetScalePixel(w, h) sets the em size in pixels
 * (FT_Set_Pixel_Sizes), and w and h scale separately. ScaleForPixelHeight
 * fits ascent-descent to h instead; MotorStorm PR's kab_plain.ttf has
 * ascent-descent = 2.7 em, so its text came out at 37% size.
 * FONT_EM_SCALE=0 restores the old scaling. */
static int font_em_scale_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("FONT_EM_SCALE"); v = !(e && e[0] == '0'); }
    return v;
}

static void font_stb_scales(FontSlot* slot, float* sx, float* sy)
{
    *sx = *sy = 0.0f;
    if (!slot->stb_valid) return;
    if (!font_em_scale_on()) {
        *sx = *sy = stbtt_ScaleForPixelHeight(&slot->stb_info, slot->scale_y);
        return;
    }
    *sx = stbtt_ScaleForMappingEmToPixels(&slot->stb_info, slot->scale_x);
    *sy = stbtt_ScaleForMappingEmToPixels(&slot->stb_info, slot->scale_y);
}
#endif

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellFontInit(const CellFontConfig* config)
{
    (void)config;
    printf("[cellFont] Init()\n");

    if (s_font_initialized)
        return CELL_FONT_ERROR_ALREADY_INITIALIZED;

    memset(s_fonts, 0, sizeof(s_fonts));
    memset(s_renderers, 0, sizeof(s_renderers));
    s_font_initialized = 1;
    return CELL_OK;
}

/* cellFontInitializeWithRevision(revisionFlags, config): the entry point titles built with a newer SDK use instead of
 * cellFontInit (NID 0xF03DCC29). Without it every later cellFont call returns CELL_FONT_ERROR_UNINITIALIZED, which
 * a title that ignores the result never notices. */
s32 cellFontInitializeWithRevision(u64 revisionFlags, const CellFontConfig* config)
{
    (void)revisionFlags;
    return cellFontInit(config);
}

s32 cellFontEnd(void)
{
    printf("[cellFont] End()\n");

    if (!s_font_initialized)
        return CELL_FONT_ERROR_UNINITIALIZED;

    for (int i = 0; i < CELL_FONT_MAX_OPENED; i++) {
        if (s_fonts[i].in_use && s_fonts[i].font_data_owned && s_fonts[i].font_data)
            free(s_fonts[i].font_data);
        s_fonts[i].in_use = 0;
    }

    s_font_initialized = 0;
    return CELL_OK;
}

s32 cellFontOpenFontFile(CellFont* font, const char* fontPath, u32 subNum, s32 uniqueId)
{
    (void)subNum;
    (void)uniqueId;
    fontPath = GUEST_PTR(fontPath, const char*);
    printf("[cellFont] OpenFontFile(%s)\n", fontPath ? fontPath : "(null)");

    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;
    if (!font || !fontPath)  return CELL_FONT_ERROR_INVALID_PARAMETER;

    FontSlot* slot = font_alloc_slot();
    if (!slot) return CELL_FONT_ERROR_ALLOCATION_FAILED;

    /* Load TTF file. The path is a guest one (/dev_bdvd/..., /dev_hdd1/...);
     * map it through the VFS like sys_fs does. A font that cannot be read
     * still gets a slot (fallback metrics) -- a title that treats the failure
     * as fatal would otherwise stall its boot UI. */
    char host_path[1024];
    { extern void sys_fs_translate_path(const char*, char*, int);
      sys_fs_translate_path(fontPath, host_path, (int)sizeof(host_path)); }
    FILE* f = fopen(host_path, "rb");
    if (!f) {
        printf("[cellFont] Cannot open font file: %s (%s), using fallback metrics\n", fontPath, host_path);
        font_store(font, (u32)(slot - s_fonts), 0, 1.0f, 1.0f);
        return CELL_OK;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    slot->font_data = (u8*)malloc((size_t)size);
    if (!slot->font_data) {
        fclose(f);
        slot->in_use = 0;
        return CELL_FONT_ERROR_ALLOCATION_FAILED;
    }

    slot->font_data_size = (u32)fread(slot->font_data, 1, (size_t)size, f);
    slot->font_data_owned = 1;
    fclose(f);

#if FONT_HAS_STB
    if (stbtt_InitFont(&slot->stb_info, slot->font_data,
                       stbtt_GetFontOffsetForIndex(slot->font_data, 0))) {
        slot->stb_valid = 1;
    } else {
        printf("[cellFont] stbtt_InitFont failed for: %s\n", fontPath);
        slot->stb_valid = 0;
    }
#endif

    font_store(font, (u32)(slot - s_fonts), 0, 1.0f, 1.0f);

    return CELL_OK;
}

s32 cellFontOpenFontMemory(CellFont* font, const void* data, u32 dataSize, u32 subNum, s32 uniqueId)
{
    (void)subNum;
    (void)uniqueId;
    printf("[cellFont] OpenFontMemory(size=%u)\n", dataSize);

    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;
    if (!font || !data || dataSize == 0) return CELL_FONT_ERROR_INVALID_PARAMETER;

    FontSlot* slot = font_alloc_slot();
    if (!slot) return CELL_FONT_ERROR_ALLOCATION_FAILED;

    slot->font_data = GUEST_PTR(data, u8*); /* borrowed guest buffer */
    slot->font_data_size = dataSize;
    slot->font_data_owned = 0;

#if FONT_HAS_STB
    if (stbtt_InitFont(&slot->stb_info, slot->font_data,
                       stbtt_GetFontOffsetForIndex(slot->font_data, 0))) {
        slot->stb_valid = 1;
    } else {
        slot->stb_valid = 0;
    }
#endif

    font_store(font, (u32)(slot - s_fonts), 0, 1.0f, 1.0f);

    return CELL_OK;
}

s32 cellFontOpenFontset(CellFontLibrary lib, CellFontType* fontType, CellFont* font)
{
    (void)lib;
    u32 want_type = fontType ? vm_read32(FONT_EA(fontType)) : 0;
    printf("[cellFont] OpenFontset(type=0x%X)\n", want_type);

    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;
    if (!font) return CELL_FONT_ERROR_INVALID_PARAMETER;

    /* System fonts are not available in recomp. Allocate a slot anyway
     * so the game can proceed with empty glyphs. */
    FontSlot* slot = font_alloc_slot();
    if (!slot) return CELL_FONT_ERROR_ALLOCATION_FAILED;

    slot->type = want_type;

    font_store(font, (u32)(slot - s_fonts), slot->type, 1.0f, 1.0f);

    return CELL_OK;
}

s32 cellFontCloseFont(CellFont* font)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;

    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;

    if (slot->font_data_owned && slot->font_data)
        free(slot->font_data);

    slot->in_use = 0;
    return CELL_OK;
}

s32 cellFontSetFontOpenMode(u32 openMode)
{
    s_open_mode = openMode;
    return CELL_OK;
}

s32 cellFontCreateRenderer(CellFontLibrary lib, CellFontRenderer* renderer)
{
    (void)lib;
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;
    if (!renderer) return CELL_FONT_ERROR_INVALID_PARAMETER;

    for (u32 i = 0; i < CELL_FONT_MAX_RENDERERS; i++) {
        if (!s_renderers[i].in_use) {
            s_renderers[i].in_use = 1;
            vm_write32(FONT_EA(renderer), i);
            return CELL_OK;
        }
    }

    return CELL_FONT_ERROR_ALLOCATION_FAILED;
}

s32 cellFontDestroyRenderer(CellFontRenderer renderer)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;
    if (renderer >= CELL_FONT_MAX_RENDERERS) return CELL_FONT_ERROR_INVALID_PARAMETER;

    s_renderers[renderer].in_use = 0;
    return CELL_OK;
}

s32 cellFontBindRenderer(CellFont* font, CellFontRenderer renderer)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;

    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;
    if (renderer >= CELL_FONT_MAX_RENDERERS || !s_renderers[renderer].in_use)
        return CELL_FONT_ERROR_INVALID_PARAMETER;

    if (slot->renderer != 0xFFFFFFFF)
        return CELL_FONT_ERROR_RENDERER_ALREADY_BIND;

    slot->renderer = renderer;
    return CELL_OK;
}

s32 cellFontUnbindRenderer(CellFont* font)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;

    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;

    slot->renderer = 0xFFFFFFFF;
    return CELL_OK;
}

s32 cellFontSetScalePixel(CellFont* font, float w, float h)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;

    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;

    slot->scale_x = w;
    slot->scale_y = h;
    vm_write_f32(FONT_EA(font) + FONT_O_SCALEX, w);
    vm_write_f32(FONT_EA(font) + FONT_O_SCALEY, h);

    return CELL_OK;
}

s32 cellFontSetEffectWeight(CellFont* font, float weight)
{
    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;
    slot->effect_weight = weight;
    return CELL_OK;
}

s32 cellFontSetEffectSlant(CellFont* font, float slant)
{
    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;
    slot->effect_slant = slant;
    return CELL_OK;
}

s32 cellFontGetHorizontalLayout(CellFont* font, CellFontHorizontalLayout* layout)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;
    if (!layout) return CELL_FONT_ERROR_INVALID_PARAMETER;

    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;

#if FONT_HAS_STB
    if (slot->stb_valid) {
        float sx, scale;
        font_stb_scales(slot, &sx, &scale);
        int ascent, descent, lineGap;
        stbtt_GetFontVMetrics(&slot->stb_info, &ascent, &descent, &lineGap);
        vm_write_f32(FONT_EA(layout) + LAY_O_BASELINEY, (float)ascent * scale);
        vm_write_f32(FONT_EA(layout) + LAY_O_LINEHEIGHT,
                     (float)(ascent - descent + lineGap) * scale);
        vm_write_f32(FONT_EA(layout) + LAY_O_EFFECTHEIGHT,
                     (float)(ascent - descent) * scale);
        return CELL_OK;
    }
#endif

    /* Fallback: reasonable defaults based on scale */
    vm_write_f32(FONT_EA(layout) + LAY_O_BASELINEY,    slot->scale_y * 0.8f);
    vm_write_f32(FONT_EA(layout) + LAY_O_LINEHEIGHT,   slot->scale_y * 1.2f);
    vm_write_f32(FONT_EA(layout) + LAY_O_EFFECTHEIGHT, slot->scale_y);
    return CELL_OK;
}

/* Fills a HOST metrics struct. cellFontGetRenderCharGlyphMetrics is the
 * marshalling wrapper; cellFontRenderCharGlyphImage wants the host copy
 * anyway and would otherwise write the guest struct then read it back. */
static s32 font_metrics_host(CellFont* font, u32 code,
                             CellFontGlyphMetrics* metrics)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;

    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;

    memset(metrics, 0, sizeof(CellFontGlyphMetrics));

#if FONT_HAS_STB
    if (slot->stb_valid) {
        float sx, sy;
        font_stb_scales(slot, &sx, &sy);
        int glyph = stbtt_FindGlyphIndex(&slot->stb_info, (int)code);
        if (glyph == 0) {
            /* Not in this font: libfont says CELL_FONT_ERROR_NO_SUPPORT_GLYPH,
             * and titles fall back to their next font on it. MotorStorm PR asks
             * kab_plain.ttf first and only tries russian.ttf after this error;
             * a blank glyph with CELL_OK left its Russian menu text empty. */
            metrics->h_advance = slot->scale_x * 0.5f;
            return (s32)0x80540012;
        }

        int advanceWidth, leftSideBearing;
        stbtt_GetGlyphHMetrics(&slot->stb_info, glyph, &advanceWidth, &leftSideBearing);

        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBox(&slot->stb_info, glyph, sx, sy, &x0, &y0, &x1, &y1);

        metrics->width      = (float)(x1 - x0);
        metrics->height     = (float)(y1 - y0);
        metrics->h_bearing_x = (float)leftSideBearing * sx;
        metrics->h_bearing_y = (float)(-y0);
        metrics->h_advance  = (float)advanceWidth * sx;
        metrics->v_advance  = metrics->height;

        return CELL_OK;
    }
#endif

    /* Fallback: monospace-like metrics */
    metrics->width       = slot->scale_x * 0.6f;
    metrics->height      = slot->scale_y * 0.8f;
    metrics->h_bearing_x = 0.0f;
    metrics->h_bearing_y = slot->scale_y * 0.7f;
    metrics->h_advance   = slot->scale_x * 0.6f;
    metrics->v_advance   = slot->scale_y;

    return CELL_OK;
}

s32 cellFontGetRenderCharGlyphMetrics(CellFont* font, u32 code,
                                       CellFontGlyphMetrics* metrics)
{
    if (!metrics) return CELL_FONT_ERROR_INVALID_PARAMETER;
    CellFontGlyphMetrics h;
    s32 rc = font_metrics_host(font, code, &h);
    if (rc == (s32)CELL_OK) font_metrics_store(metrics, &h);
    return rc;
}

s32 cellFontGetRenderCharGlyphMetricsVertical(CellFont* font, u32 code,
                                               CellFontGlyphMetrics* metrics)
{
    /* Vertical metrics: use horizontal metrics as base, swap axes */
    if (!metrics) return CELL_FONT_ERROR_INVALID_PARAMETER;
    CellFontGlyphMetrics h;
    s32 rc = font_metrics_host(font, code, &h);
    if (rc != (s32)CELL_OK) return rc;

    /* Swap horizontal/vertical bearings for vertical layout */
    float tmp;
    tmp = h.h_bearing_x; h.h_bearing_x = h.v_bearing_x; h.v_bearing_x = tmp;
    tmp = h.h_bearing_y; h.h_bearing_y = h.v_bearing_y; h.v_bearing_y = tmp;
    tmp = h.h_advance;   h.h_advance   = h.v_advance;   h.v_advance   = tmp;

    font_metrics_store(metrics, &h);
    return CELL_OK;
}

s32 cellFontRenderCharGlyphImage(CellFont* font, u32 code,
                                  CellFontRenderSurface* surface,
                                  float x, float y,
                                  CellFontGlyphMetrics* metrics,
                                  CellFontGlyphImage* image)
{
    if (!s_font_initialized) return CELL_FONT_ERROR_UNINITIALIZED;

    FontSlot* slot = font_get_slot(font);
    if (!slot) return CELL_FONT_ERROR_INVALID_PARAMETER;

    /* Work from a host copy; hand the title its own if it asked. */
    CellFontGlyphMetrics hm;
    font_metrics_host(font, code, &hm);
    if (metrics) font_metrics_store(metrics, &hm);

    CellFontRenderSurface hs;
    font_surface_load(&hs, surface);

#if FONT_HAS_STB
    if (slot->stb_valid && hs.buffer) {
        float sx, sy;
        font_stb_scales(slot, &sx, &sy);
        int glyph = stbtt_FindGlyphIndex(&slot->stb_info, (int)code);
        if (glyph == 0) goto done;

        int bw, bh, bx, by;
        u8* bitmap = stbtt_GetGlyphBitmap(&slot->stb_info, sx, sy,
                                           glyph, &bw, &bh, &bx, &by);
        if (!bitmap) goto done;

        /* Blit glyph bitmap to surface */
        int dx = (int)(x + hm.h_bearing_x);
        int dy = (int)(y - hm.h_bearing_y);

        for (int row = 0; row < bh; row++) {
            int sy = dy + row;
            if (sy < 0 || sy >= hs.height) continue;
            for (int col = 0; col < bw; col++) {
                int sx = dx + col;
                if (sx < 0 || sx >= hs.width) continue;
                u8 alpha = bitmap[row * bw + col];
                if (alpha > 0) {
                    int offset = sy * hs.widthByte + sx * hs.pixelSizeByte;
                    /* Alpha-blend (simple overwrite for alpha-only surface) */
                    hs.buffer[offset] = alpha;
                }
            }
        }

        stbtt_FreeBitmap(bitmap, NULL);

        /* Fill image output if requested */
        if (image)
            font_image_store(image, bw, 1, bw, bh);

        return CELL_OK;
    }
#endif

done:
    /* Fallback: empty glyph */
    if (image) {
        font_image_store(image, (s32)hm.width, 1,
                         (s32)hm.width, (s32)hm.height);
    }

    return CELL_OK;
}

s32 cellFontSetupRenderScalePixel(CellFont* font, float w, float h)
{
    return cellFontSetScalePixel(font, w, h);
}

/* ---------------------------------------------------------------------------
 * Context handlers (font_register_ctx)
 *
 * The generic HLE table maps arguments by the C prototypes above, and several
 * of those prototypes are not the SDK's: OpenFontFile/OpenFontMemory take the
 * library first and the CellFont* last, CreateRenderer takes (lib, config,
 * renderer*), Bind/DestroyRenderer take a CellFontRenderer* (not an index),
 * and every float argument arrives in f1/f2, not in GPRs. MotorStorm PR also
 * imports InitLibraryFreeTypeWithRevision, GetCharGlyphMetrics and GetKerning,
 * which had no implementation at all: the library pointer was never written,
 * both fonts failed to open, and the text layout ran on garbage.
 * -----------------------------------------------------------------------*/

extern void* sys_heap_malloc(u32 heap, u32 size);

#define FONT_LOG(n, ...) do { static int _c = 0; if (_c < (n)) { _c++; printf(__VA_ARGS__); } } while (0)

/* CellFontLibrary { u32 libraryType; u32 libraryVersion; u32 SystemClosed; } */
static u32 s_font_lib_ea = 0;

static s32 font_init_library(u32 lib_out_ea, u32 type)
{
    if (!s_font_initialized) {
        memset(s_fonts, 0, sizeof(s_fonts));
        memset(s_renderers, 0, sizeof(s_renderers));
        s_font_initialized = 1;
    }
    if (!s_font_lib_ea) {
        s_font_lib_ea = (u32)(uintptr_t)sys_heap_malloc(0, 16);
        if (!s_font_lib_ea) return CELL_FONT_ERROR_ALLOCATION_FAILED;
        vm_write32(s_font_lib_ea + 0, type);   /* FreeType */
        vm_write32(s_font_lib_ea + 4, 0);
        vm_write32(s_font_lib_ea + 8, 0);
        vm_write32(s_font_lib_ea + 12, 0);
    }
    if (lib_out_ea) vm_write32(lib_out_ea, s_font_lib_ea);
    printf("[cellFont] InitLibraryFreeType -> lib=0x%08X\n", s_font_lib_ea);
    return CELL_OK;
}

/* InitLibraryFreeTypeWithRevision(u64 rev, config*, const CellFontLibrary** lib) */
static void hle_font_init_lib_rev(ppu_context* ctx)
{ ctx->gpr[3] = (u64)(s64)font_init_library((u32)ctx->gpr[5], 2); }
/* InitLibraryFreeType(config*, const CellFontLibrary** lib) */
static void hle_font_init_lib(ppu_context* ctx)
{ ctx->gpr[3] = (u64)(s64)font_init_library((u32)ctx->gpr[4], 2); }
static void hle_font_end_lib(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

/* OpenFontFile(lib, path, subNum, uniqueId, CellFont* font) */
static void hle_font_open_file(ppu_context* ctx)
{
    ctx->gpr[3] = (u64)(s64)cellFontOpenFontFile((CellFont*)(uintptr_t)(u32)ctx->gpr[7],
        (const char*)(uintptr_t)(u32)ctx->gpr[4], (u32)ctx->gpr[5], (s32)ctx->gpr[6]);
}
/* OpenFontMemory(lib, addr, size, subNum, uniqueId, CellFont* font) */
static void hle_font_open_memory(ppu_context* ctx)
{
    ctx->gpr[3] = (u64)(s64)cellFontOpenFontMemory((CellFont*)(uintptr_t)(u32)ctx->gpr[8],
        (const void*)(uintptr_t)(u32)ctx->gpr[4], (u32)ctx->gpr[5], (u32)ctx->gpr[6], (s32)ctx->gpr[7]);
}

/* CreateRenderer(lib, config*, CellFontRenderer* renderer) */
static void hle_font_create_renderer(ppu_context* ctx)
{
    ctx->gpr[3] = (u64)(s64)cellFontCreateRenderer(0, (CellFontRenderer*)(uintptr_t)(u32)ctx->gpr[5]);
}
/* DestroyRenderer(CellFontRenderer* renderer) */
static void hle_font_destroy_renderer(ppu_context* ctx)
{
    u32 r = (u32)ctx->gpr[3];
    ctx->gpr[3] = (u64)(s64)(r ? cellFontDestroyRenderer(vm_read32(r)) : CELL_FONT_ERROR_INVALID_PARAMETER);
}
/* BindRenderer(CellFont* font, CellFontRenderer* renderer) */
static void hle_font_bind_renderer(ppu_context* ctx)
{
    u32 r = (u32)ctx->gpr[4];
    ctx->gpr[3] = (u64)(s64)(r ? cellFontBindRenderer((CellFont*)(uintptr_t)(u32)ctx->gpr[3], vm_read32(r))
                               : CELL_FONT_ERROR_INVALID_PARAMETER);
}

/* Float setters: (font, f1[, f2]) */
static void hle_font_set_scale_pixel(ppu_context* ctx)
{ ctx->gpr[3] = (u64)(s64)cellFontSetScalePixel((CellFont*)(uintptr_t)(u32)ctx->gpr[3], (float)ctx->fpr[1], (float)ctx->fpr[2]); }
static void hle_font_set_effect_weight(ppu_context* ctx)
{ ctx->gpr[3] = (u64)(s64)cellFontSetEffectWeight((CellFont*)(uintptr_t)(u32)ctx->gpr[3], (float)ctx->fpr[1]); }
static void hle_font_set_effect_slant(ppu_context* ctx)
{ ctx->gpr[3] = (u64)(s64)cellFontSetEffectSlant((CellFont*)(uintptr_t)(u32)ctx->gpr[3], (float)ctx->fpr[1]); }

/* Getters: (font, float* out[, float* out2]) */
static void hle_font_get_scale_pixel(ppu_context* ctx)
{
    FontSlot* s = font_get_slot((CellFont*)(uintptr_t)(u32)ctx->gpr[3]);
    if (!s) { ctx->gpr[3] = (u64)(s64)CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    if ((u32)ctx->gpr[4]) vm_write_f32((u32)ctx->gpr[4], s->scale_x);
    if ((u32)ctx->gpr[5]) vm_write_f32((u32)ctx->gpr[5], s->scale_y);
    ctx->gpr[3] = CELL_OK;
}
static void hle_font_get_effect_weight(ppu_context* ctx)
{
    FontSlot* s = font_get_slot((CellFont*)(uintptr_t)(u32)ctx->gpr[3]);
    if (!s) { ctx->gpr[3] = (u64)(s64)CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    if ((u32)ctx->gpr[4]) vm_write_f32((u32)ctx->gpr[4], s->effect_weight);
    ctx->gpr[3] = CELL_OK;
}
static void hle_font_get_effect_slant(ppu_context* ctx)
{
    FontSlot* s = font_get_slot((CellFont*)(uintptr_t)(u32)ctx->gpr[3]);
    if (!s) { ctx->gpr[3] = (u64)(s64)CELL_FONT_ERROR_INVALID_PARAMETER; return; }
    if ((u32)ctx->gpr[4]) vm_write_f32((u32)ctx->gpr[4], s->effect_slant);
    ctx->gpr[3] = CELL_OK;
}
static void hle_font_get_font_id_code(ppu_context* ctx)
{
    /* (font, code, u32* fontId, u32* fontCode) */
    if ((u32)ctx->gpr[5]) vm_write32((u32)ctx->gpr[5], 0);
    if ((u32)ctx->gpr[6]) vm_write32((u32)ctx->gpr[6], (u32)ctx->gpr[4]);
    ctx->gpr[3] = CELL_OK;
}

/* GetCharGlyphMetrics(font, code, CellFontGlyphMetrics* metrics) */
static void hle_font_get_char_glyph_metrics(ppu_context* ctx)
{
    CellFontGlyphMetrics hm;
    s32 rc = font_metrics_host((CellFont*)(uintptr_t)(u32)ctx->gpr[3], (u32)ctx->gpr[4], &hm);
    if (rc == CELL_OK) font_metrics_store((CellFontGlyphMetrics*)(uintptr_t)(u32)ctx->gpr[5], &hm);
    FONT_LOG(4, "[cellFont] GetCharGlyphMetrics(code=0x%X) rc=0x%X adv=%.1f\n", (u32)ctx->gpr[4], (u32)rc, hm.h_advance);
    ctx->gpr[3] = (u64)(s64)rc;
}

/* GetKerning(font, preCode, code, CellFontKerning* {float offsetX, offsetY}) */
static void hle_font_get_kerning(ppu_context* ctx)
{
    u32 out = (u32)ctx->gpr[6];
    if (out) { vm_write_f32(out, 0.0f); vm_write_f32(out + 4, 0.0f); }
    ctx->gpr[3] = CELL_OK;
}

/* RenderSurfaceInit(surface, buffer, bufferWidthByte, pixelSizeByte, w, h) */
static void hle_font_render_surface_init(ppu_context* ctx)
{
    u32 s = (u32)ctx->gpr[3];
    if (s) {
        u32 w = (u32)ctx->gpr[7], h = (u32)ctx->gpr[8];
        vm_write32(s + SURF_O_BUFFER,    (u32)ctx->gpr[4]);
        vm_write32(s + SURF_O_WIDTHBYTE, (u32)ctx->gpr[5]);
        vm_write32(s + SURF_O_PIXELSIZE, (u32)ctx->gpr[6]);
        vm_write32(s + SURF_O_WIDTH,     w);
        vm_write32(s + SURF_O_HEIGHT,    h);
        vm_write32(s + 20, 0); vm_write32(s + 24, 0);   /* scissor x0,y0 */
        vm_write32(s + 28, w); vm_write32(s + 32, h);   /* scissor x1,y1 */
    }
    ctx->gpr[3] = CELL_OK;
}
/* RenderSurfaceSetScissor(surface, x0, y0, w, h) */
static void hle_font_render_surface_set_scissor(ppu_context* ctx)
{
    u32 s = (u32)ctx->gpr[3];
    if (s) {
        u32 x0 = (u32)ctx->gpr[4], y0 = (u32)ctx->gpr[5];
        vm_write32(s + 20, x0); vm_write32(s + 24, y0);
        vm_write32(s + 28, x0 + (u32)ctx->gpr[6]); vm_write32(s + 32, y0 + (u32)ctx->gpr[7]);
    }
    ctx->gpr[3] = CELL_OK;
}

/* RenderCharGlyphImage(font, code, surface, float x, float y, metrics, transInfo).
 * PPC64 ABI: each float argument also uses up a GPR slot, so x/y take r6/r7
 * and the pointers arrive in r8 (CellFontGlyphMetrics*) and r9
 * (CellFontImageTransInfo*). The out struct is not a CellFontGlyphImage:
 *   { u32 Image; u32 imageWidthByte; u32 imageWidth; u32 imageHeight;
 *     u32 Surface; u32 surfWidthByte; }
 * Image points at the rendered glyph (8-bit alpha). Titles may init the
 * surface with a NULL buffer and copy the glyph from Image into their own
 * atlas; MotorStorm PR does, and its atlas packer spun forever on the
 * unwritten width/height. */
#define FONT_GLYPH_BUF_MAX (256u * 256u)
static u32 s_glyph_buf_ea = 0;

static void hle_font_render_char_glyph_image(ppu_context* ctx)
{
    CellFont* font = (CellFont*)(uintptr_t)(u32)ctx->gpr[3];
    u32 code = (u32)ctx->gpr[4];
    u32 surf = (u32)ctx->gpr[5];
    u32 met  = (u32)ctx->gpr[8];
    u32 ti   = (u32)ctx->gpr[9];

    s32 rc = cellFontRenderCharGlyphImage(font, code,
        (CellFontRenderSurface*)(uintptr_t)surf,
        (float)ctx->fpr[1], (float)ctx->fpr[2],
        (CellFontGlyphMetrics*)(uintptr_t)met, NULL);
    if (rc != (s32)CELL_OK || !ti) { ctx->gpr[3] = (u64)(s64)rc; return; }

    int bw = 0, bh = 0;
    if (!s_glyph_buf_ea) s_glyph_buf_ea = (u32)(uintptr_t)sys_heap_malloc(0, FONT_GLYPH_BUF_MAX);
#if FONT_HAS_STB
    FontSlot* slot = font_get_slot(font);
    if (slot && slot->stb_valid && s_glyph_buf_ea) {
        float sx, sy;
        font_stb_scales(slot, &sx, &sy);
        int glyph = stbtt_FindGlyphIndex(&slot->stb_info, (int)code);
        if (glyph) {
            int bx, by;
            u8* bm = stbtt_GetGlyphBitmap(&slot->stb_info, sx, sy, glyph, &bw, &bh, &bx, &by);
            if (bm && bw > 0 && bh > 0 && (u32)(bw * bh) <= FONT_GLYPH_BUF_MAX) {
                for (int i = 0; i < bw * bh; i++) vm_write8(s_glyph_buf_ea + (u32)i, bm[i]);
            } else {
                bw = bh = 0;
            }
            if (bm) stbtt_FreeBitmap(bm, NULL);
        }
    }
#endif
    vm_write32(ti + 0x00, s_glyph_buf_ea);
    vm_write32(ti + 0x04, (u32)bw);
    vm_write32(ti + 0x08, (u32)bw);
    vm_write32(ti + 0x0C, (u32)bh);
    vm_write32(ti + 0x10, surf ? vm_read32(surf + SURF_O_BUFFER) : 0);
    vm_write32(ti + 0x14, surf ? vm_read32(surf + SURF_O_WIDTHBYTE) : 0);
    FONT_LOG(8, "[cellFont] RenderCharGlyphImage(code=0x%X) -> %dx%d\n", code, bw, bh);
    ctx->gpr[3] = CELL_OK;
}

void font_register_ctx(void)
{
    extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
    ps3_hle_register_ctx(0x7A0A83C4u, "cellFontInitLibraryFreeTypeWithRevision", hle_font_init_lib_rev);
    ps3_hle_register_ctx(0xF9677A46u, "cellFontInitLibraryFreeType", hle_font_init_lib);
    ps3_hle_register_ctx(0x40D40544u, "cellFontEndLibrary", hle_font_end_lib);
    ps3_hle_register_ctx(0x0A7306A4u, "cellFontOpenFontFile", hle_font_open_file);
    ps3_hle_register_ctx(0x9E19072Bu, "cellFontOpenFontMemory", hle_font_open_memory);
    ps3_hle_register_ctx(0x042E74E3u, "cellFontCreateRenderer", hle_font_create_renderer);
    ps3_hle_register_ctx(0x21EBB248u, "cellFontDestroyRenderer", hle_font_destroy_renderer);
    ps3_hle_register_ctx(0x66A23100u, "cellFontBindRenderer", hle_font_bind_renderer);
    ps3_hle_register_ctx(0x297F0E93u, "cellFontSetScalePixel", hle_font_set_scale_pixel);
    ps3_hle_register_ctx(0x227E1E3Cu, "cellFontSetupRenderScalePixel", hle_font_set_scale_pixel);
    ps3_hle_register_ctx(0x70F3E728u, "cellFontSetScalePoint", hle_font_set_scale_pixel);
    ps3_hle_register_ctx(0x4D19C631u, "cellFontSetupRenderScalePoint", hle_font_set_scale_pixel);
    ps3_hle_register_ctx(0x25253FE4u, "cellFontSetEffectWeight", hle_font_set_effect_weight);
    ps3_hle_register_ctx(0x8657C8F5u, "cellFontSetEffectSlant", hle_font_set_effect_slant);
    ps3_hle_register_ctx(0x285D30D6u, "cellFontGetScalePixel", hle_font_get_scale_pixel);
    ps3_hle_register_ctx(0x25DBEFF9u, "cellFontGetEffectWeight", hle_font_get_effect_weight);
    ps3_hle_register_ctx(0xE16E679Au, "cellFontGetEffectSlant", hle_font_get_effect_slant);
    ps3_hle_register_ctx(0x98AC5524u, "cellFontGetFontIdCode", hle_font_get_font_id_code);
    ps3_hle_register_ctx(0xD8EAEE9Fu, "cellFontGetCharGlyphMetrics", hle_font_get_char_glyph_metrics);
    ps3_hle_register_ctx(0x06BE743Du, "cellFontGetKerning", hle_font_get_kerning);
    ps3_hle_register_ctx(0x90B9465Eu, "cellFontRenderSurfaceInit", hle_font_render_surface_init);
    ps3_hle_register_ctx(0xB422B005u, "cellFontRenderSurfaceSetScissor", hle_font_render_surface_set_scissor);
    ps3_hle_register_ctx(0x88BE4799u, "cellFontRenderCharGlyphImage", hle_font_render_char_glyph_image);
}
