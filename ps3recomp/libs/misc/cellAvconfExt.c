/*
 * ps3recomp - cellAvconfExt HLE implementation
 *
 * Reports standard LPCM stereo 48kHz as available audio output.
 * Games query this to decide audio format before opening cellAudio ports.
 */

#include "cellAvconfExt.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write32: translate + byte-swap */
#include "../../runtime/ppu/ppu_context.h"  /* the float argument of SetGamma is in f1 */
#include <stdlib.h>

/* The HLE ABI adapter passes pointer parameters as raw guest addresses, so a
 * bare deref here writes to whatever host address shares that number. These
 * three out-params were dereferenced directly, and cellAudioOutGetDeviceInfo
 * memset()s through one -- an access violation the moment a title reaches audio
 * device setup, which is exactly where Tokyo Jungle crashed. Both device structs
 * are all-u8, so translation alone is correct for them; the float needs a
 * byte-swapped store. */
extern u8* vm_base;
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))
#include <stdio.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static float s_gamma = 1.0f;

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellAudioOutGetSoundAvailability(u32 audioOut, u32 type, u32 fs, u32 option)
{
    (void)audioOut;
    (void)option;

    /* Report the SAME capability set a real PS3/RPCS3 reports, not just stereo.
     * Golden trace (RPCS3.log, real YDKJ boot) shows:
     *   cellAudioOut: found support for Linear PCM 2 Ch. / 5.1 Ch. / 7.1 Ch.
     *   cellAudioOut: found support for Dolby Digital 5.1 Ch. / DTS 5.1 Ch.
     * This call returns the MAX channel count available for (type, fs). Under-reporting
     * stereo (the old behaviour) makes FMOD's init probe fail its 8/6-channel checks and
     * then fall through to DTS/AC3 probes that also returned 0 -- YDKJ ends up with no
     * FMOD threads at all. Returning the real 7.1 for LPCM matches the console. */
    if (type == CELL_AUDIO_OUT_CODING_TYPE_LPCM) {
        const char* st = getenv("AUDIO_OUT_STEREO");
        if ((fs & CELL_AUDIO_OUT_FS_48KHZ) && !(st && *st == '1'))
            return CELL_AUDIO_OUT_CHNUM_6;  /* 5.1 (A/B: was 8) */
        return CELL_AUDIO_OUT_CHNUM_2;
    }

    /* Dolby Digital / DTS: real hardware reports 5.1 for these. */
    if (type == CELL_AUDIO_OUT_CODING_TYPE_AC3 || type == CELL_AUDIO_OUT_CODING_TYPE_DTS)
        return CELL_AUDIO_OUT_CHNUM_6;

    return 0; /* not available */
}

s32 cellAudioOutGetSoundAvailability2(u32 audioOut, u32 type, u32 fs, u32 ch, u32 option)
{
    (void)audioOut;
    (void)option;

    if (type == CELL_AUDIO_OUT_CODING_TYPE_LPCM &&
        (fs & CELL_AUDIO_OUT_FS_48KHZ) &&
        (ch == CELL_AUDIO_OUT_CHNUM_2 || ch == CELL_AUDIO_OUT_CHNUM_6 || ch == CELL_AUDIO_OUT_CHNUM_8))
        return 1; /* available */

    return 0;
}

s32 cellAudioOutGetDeviceInfo(u32 audioOut, u32 deviceIndex,
                               CellAudioOutDeviceInfo* info)
{
    (void)audioOut;
    (void)deviceIndex;

    printf("[cellAvconfExt] AudioOutGetDeviceInfo(out=%u, dev=%u)\n",
           audioOut, deviceIndex);

    if (!info)
        return CELL_EINVAL;
    uint32_t ea = (uint32_t)(uintptr_t)info;

    /* SDK layout: { u8 portType; u8 availableModeCount; u8 state; u8 reserved[3];
     * be16 latency; CellAudioOutSoundMode availableModes[16]; } with 8-byte modes
     * { u8 type; u8 channel; u8 fs; u8 reserved; be32 layout; }, so the modes start
     * at offset 8. The old struct had 4-byte modes at offset 6; MotorStorm PR reads
     * type/channel/fs at +8/+9/+10 and found no usable mode ("CAN'T FIND A SUPPORTED
     * AUDIO RESOLUTION"). Written byte-wise, big-endian, like GetState below.
     *
     * Mode set as a real PS3 reports (RPCS3 golden trace): LPCM 2 / 5.1 / 7.1 ch. */
    static const struct { u8 ch; u32 layout; } modes[3] = {
        { CELL_AUDIO_OUT_CHNUM_2, 0x00000001 },   /* SPEAKER_LAYOUT_2CH         */
        { CELL_AUDIO_OUT_CHNUM_6, 0x00010000 },   /* SPEAKER_LAYOUT_6CH_LREClr  */
        { CELL_AUDIO_OUT_CHNUM_8, 0x40000000 },   /* SPEAKER_LAYOUT_8CH_LREClrxy */
    };
    /* AUDIO_OUT_STEREO=1: offer only the stereo mode (experiment: the host
     * output is stereo anyway, so a title that sizes its mixer by the chosen
     * mode can skip the surround work). */
    static int s_st = -1; if (s_st < 0) { const char* e = getenv("AUDIO_OUT_STEREO"); s_st = e && *e == '1'; }
    for (uint32_t i = 0; i < sizeof(CellAudioOutDeviceInfo); i++)
        vm_write8(ea + i, 0);
    vm_write8(ea + 0, 0);   /* portType HDMI                     */
    vm_write8(ea + 1, s_st ? 1 : 3);   /* availableModeCount     */
    vm_write8(ea + 2, 1);   /* CELL_AUDIO_OUT_DEVICE_STATE_AVAILABLE */
    vm_write16(ea + 6, 0);  /* latency                           */
    for (uint32_t m = 0; m < 3; m++) {
        uint32_t p = ea + 8 + m * 8;
        vm_write8(p + 0, CELL_AUDIO_OUT_CODING_TYPE_LPCM);
        vm_write8(p + 1, modes[m].ch);
        vm_write8(p + 2, CELL_AUDIO_OUT_FS_48KHZ);
        vm_write32(p + 4, modes[m].layout);
    }

    return CELL_OK;
}

s32 cellAudioOutGetConfiguration(u32 audioOut,
                                  CellAudioOutConfiguration* config,
                                  void* option, u32 optionSize)
{
    (void)audioOut;
    (void)option;
    (void)optionSize;

    printf("[cellAvconfExt] AudioOutGetConfiguration()\n");

    if (!config)
        return CELL_EINVAL;
    config = GUEST_PTR(config, CellAudioOutConfiguration*);

    memset(config, 0, sizeof(CellAudioOutConfiguration));
    config->channel = CELL_AUDIO_OUT_CHNUM_2;
    config->encoder = CELL_AUDIO_OUT_CODING_TYPE_LPCM;

    return CELL_OK;
}

/* cellAudioOutGetState(audioOut, deviceIndex, state) -- the audio sibling of
 * cellVideoOutGetState. A title checks it before configuring output; Virtua
 * Fighter 5 calls it once during boot and it was the last unresolved import in
 * the whole title. The device is always present and enabled here: there is no
 * "no audio device" case a recompiled port can be in.
 *
 * CellAudioOutState { u8 state; u8 encoder; u8 reserved[2]; u32 downMixer;
 *                     CellAudioOutSoundMode soundMode; } -- written big-endian
 * a byte at a time, which needs no struct definition to get right. */
s32 cellAudioOutGetState(u32 audioOut, u32 deviceIndex, void* state)
{
    (void)deviceIndex;
    uint32_t ea = (uint32_t)(uintptr_t)state;
    printf("[cellAvconfExt] AudioOutGetState(audioOut=%u)\n", audioOut);
    if (!ea)
        return CELL_EINVAL;

    /* SDK layout: { u8 state; u8 encoder; u8 reserved[6]; be32 downMixer;
     * CellAudioOutSoundMode soundMode (8 bytes) } = 20 bytes. */
    vm_write8(ea + 0, 0);                                   /* ENABLED        */
    vm_write8(ea + 1, CELL_AUDIO_OUT_CODING_TYPE_LPCM);
    for (uint32_t i = 2; i < 8; i++) vm_write8(ea + i, 0);
    vm_write32(ea + 8, 0);                                  /* no down-mixer  */
    vm_write8(ea + 12, CELL_AUDIO_OUT_CODING_TYPE_LPCM);    /* soundMode      */
    vm_write8(ea + 13, CELL_AUDIO_OUT_CHNUM_2);
    vm_write8(ea + 14, CELL_AUDIO_OUT_FS_48KHZ);
    vm_write8(ea + 15, 0);
    vm_write32(ea + 16, 0x00000001);                        /* LAYOUT_2CH     */
    return CELL_OK;
}

s32 cellAudioOutSetCopyControl(u32 audioOut, u32 control)
{
    (void)audioOut;
    printf("[cellAvconfExt] AudioOutSetCopyControl(control=%u)\n", control);
    return CELL_OK;
}

s32 cellAudioOutGetNumberOfDevice(u32 audioOut)
{
    (void)audioOut;
    return 1; /* one audio output device */
}

s32 cellVideoOutGetGamma(u32 videoOut, float* gamma)
{
    (void)videoOut;
    if (!gamma) return CELL_EINVAL;
    { float g = s_gamma; uint32_t bits; memcpy(&bits, &g, 4);
      vm_write32((uint32_t)(uintptr_t)gamma, bits); }
    return CELL_OK;
}

s32 cellVideoOutSetGamma(u32 videoOut, float gamma)
{
    (void)videoOut;
    printf("[cellAvconfExt] VideoOutSetGamma(%.2f)\n", gamma);
    if (gamma < 0.8f || gamma > 1.2f) return (s32)0x8002b223;   /* PARAMETER_OUT_OF_RANGE */
    s_gamma = gamma;
    return CELL_OK;
}

/* The gamma is a float, which the PPU ABI passes in f1, not r4: registered
 * through a plain C prototype it arrived as garbage (inFAMOUS 2 logged 0.00)
 * and the game's brightness setting never reached the screen. The context
 * handler reads f1 (avconf_register_ctx, called with the other ctx handlers). */
static void hle_video_out_set_gamma(ppu_context* ctx)
{
    ctx->gpr[3] = (u64)(s64)cellVideoOutSetGamma((u32)ctx->gpr[3], (float)ctx->fpr[1]);
}

void avconf_register_ctx(void)
{
    extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
    ps3_hle_register_ctx(0xC7020F62u, "cellVideoOutSetGamma", hle_video_out_set_gamma);
}

/* The display gamma for the presenter: what the title set (0.8..1.2, 1 by
 * default), or PS3_DISPLAY_GAMMA=<g> to override it. The video out applies
 * it as out = in^gamma, like RPCS3's calibration pass. */
float cellAvconfExt_display_gamma(void)
{
    static float env = -1.0f;
    if (env < 0.0f) { const char* e = getenv("PS3_DISPLAY_GAMMA"); env = e ? (float)atof(e) : 0.0f; }
    return env > 0.0f ? env : s_gamma;
}

/* cellAudioOutConfigure(audioOut, config, option, waitForEvent) -- set the
 * audio output mode. We accept any config and report success (request id 0);
 * the title queries availability separately. NID 0x4692AB35. */
s32 cellAudioOutConfigure(u32 audioOut, void* config, void* option, u32 waitForEvent)
{
    (void)config; (void)option; (void)waitForEvent;
    { uint32_t ea = (uint32_t)(uintptr_t)config;
      printf("[cellAvconfExt] AudioOutConfigure(audioOut=%u, ch=%u, enc=%u) -> ok\n", audioOut,
             ea ? (unsigned)vm_read8(ea + 0) : 0u, ea ? (unsigned)vm_read8(ea + 1) : 0u); }
    return 0;
}
