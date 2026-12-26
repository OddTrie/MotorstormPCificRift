/* ui_font.h - the font the port's own notices and menus are drawn with. Proton and
 * Wine have no Segoe UI and stand a serif font in for it, so Arial is used there. */
#pragma once
#include <windows.h>
inline const char* ui_font_name() {
    static const char* const n = []() -> const char* {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        return nt && GetProcAddress(nt, "wine_get_version") ? "Arial" : "Segoe UI"; }();
    return n;
}
