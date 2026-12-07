/* example_plugin.c -- a minimal MotorStorm PC-ific Rift plugin.
 *
 * Build (MSVC):  cl /LD /O2 /I mods\_sdk mods\_sdk\example_plugin.c /Fe:mods\mymod\example.dll
 *
 * Logs at boot, prints the frame count every 10 seconds, and toggles the
 * mod's "Infinite boost" cheat (from its patches.txt) with F9.
 */
#include <windows.h>
#include "msmod.h"

static const msmod_api* A;
static int f9_was_down;

__declspec(dllexport) int msmod_init(const msmod_api* api)
{
    if (api->version < MSMOD_API_VERSION) return 1;   /* older loader: stay unloaded */
    A = api;
    A->log("hello from %s (%s)", A->mod_name, A->mod_dir);
    return 0;
}

__declspec(dllexport) void msmod_frame(unsigned frame)
{
    if (frame % 600 == 0) A->log("frame %u", frame);

    int down = A->key_down(VK_F9);
    if (down && !f9_was_down) {
        int on = A->cheat_get("Infinite boost");
        if (on >= 0) {
            A->cheat_set("Infinite boost", !on);
            A->log("Infinite boost %s", on ? "off" : "on");
        }
    }
    f9_was_down = down;
}

__declspec(dllexport) void msmod_shutdown(void)
{
    A->log("bye");
}
