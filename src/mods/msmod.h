/* msmod.h -- plugin API for MotorStorm PC-ific Rift mods.
 *
 * A plugin is a native DLL in a mod's folder (mods/<name>/*.dll). The loader
 * calls its exports with C linkage:
 *
 *   int  msmod_init(const msmod_api* api);   required; return 0 to stay loaded
 *   void msmod_frame(unsigned frame);         optional; once per presented frame
 *   void msmod_shutdown(void);                optional; at process exit
 *
 * msmod_init runs once at boot, before the game's first instruction, so the
 * ELF image is loaded but the game has not initialised anything yet.
 * msmod_frame runs on the presenting thread right after each frame is shown;
 * keep it short. Guest memory is big-endian: use the read and write helpers
 * rather than raw loads from vm_base.
 *
 * The game is statically recompiled, so its code is native x64. Changing
 * PowerPC instructions in guest memory does nothing; change data instead.
 */
#ifndef MSMOD_H
#define MSMOD_H

#include <stdint.h>

#define MSMOD_API_VERSION 1

#ifdef __cplusplus
extern "C" {
#endif

typedef struct msmod_api {
    uint32_t    version;        /* MSMOD_API_VERSION */
    uint8_t*    vm_base;        /* host address of guest address 0 */
    const char* mod_dir;        /* this mod's folder, no trailing slash */
    const char* mod_name;

    void     (*log)(const char* fmt, ...);          /* stderr, prefixed with the mod name */

    /* 1 when [addr, addr+n) is mapped and writable guest memory. */
    int      (*guest_valid)(uint32_t addr, uint32_t n);
    /* Big-endian accessors. Reads of unmapped memory return 0; writes to it
     * are dropped and return 0 (1 on success). */
    uint8_t  (*read8)(uint32_t addr);
    uint16_t (*read16)(uint32_t addr);
    uint32_t (*read32)(uint32_t addr);
    float    (*readf)(uint32_t addr);
    int      (*write8)(uint32_t addr, uint8_t v);
    int      (*write16)(uint32_t addr, uint16_t v);
    int      (*write32)(uint32_t addr, uint32_t v);
    int      (*writef)(uint32_t addr, float v);
    int      (*read_bytes)(uint32_t addr, void* dst, uint32_t n);
    int      (*write_bytes)(uint32_t addr, const void* src, uint32_t n);

    unsigned (*frame_count)(void);                  /* frames presented so far */
    /* 1 while a Windows virtual key is held and the game window has focus
     * (always 0 while the mod menu is open). */
    int      (*key_down)(int vk);
    /* Cheats from this mod's patches.txt, by their [name]. get: 1 on, 0 off,
     * -1 no such cheat. set: turns it on or off as the menu would. */
    int      (*cheat_get)(const char* name);
    int      (*cheat_set)(const char* name, int on);
} msmod_api;

typedef int  (*msmod_init_fn)(const msmod_api* api);
typedef void (*msmod_frame_fn)(unsigned frame);
typedef void (*msmod_shutdown_fn)(void);

#ifdef __cplusplus
}
#endif

#endif /* MSMOD_H */
