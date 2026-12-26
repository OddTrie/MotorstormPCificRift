/* Is there a newer release? Used by the launcher and, for players who start the
 * game without it, by the game (src/trophy_popup.cpp shows the notice).
 *
 * Asks GitHub's "latest release" address where it leads (.../releases/tag/v0.1.17)
 * and compares that with version.txt. Nothing about the player is sent, nothing is
 * downloaded. No network, no answer in a few seconds, or a tag that is not a plain
 * version: no notice. launcher.ini update_check=0 turns it off. */
#pragma once
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#pragma comment(lib, "winhttp.lib")

#define UPDATE_REPO_PATH L"/OddTrie/MotorstormPCificRift/releases/latest"
#define UPDATE_PAGE      L"https://github.com" UPDATE_REPO_PATH

/* "0.1.16" -> its numbers; false for anything else. */
static bool update_parse(const char* s, int v[3])
{
    char end = 0;
    return s && sscanf(s, "%d.%d.%d%c", &v[0], &v[1], &v[2], &end) == 3 && v[0] >= 0 && v[1] >= 0 && v[2] >= 0;
}

/* The newest release's version when it is newer than `have`, else "". Blocks for up to
 * some seconds: call it on a thread of its own. */
static std::string update_newer(const std::string& have)
{
    int h[3], n[3];
    if (!update_parse(have.c_str(), h)) return "";
    std::string tag;
    HINTERNET ses = WinHttpOpen(L"MotorStormPR", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return "";
    WinHttpSetTimeouts(ses, 5000, 5000, 5000, 5000);
    HINTERNET con = WinHttpConnect(ses, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"HEAD", UPDATE_REPO_PATH, nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (req) {
        DWORD off = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
        wchar_t loc[512]; DWORD size = sizeof loc;
        if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr) &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, loc, &size, WINHTTP_NO_HEADER_INDEX)) {
            const std::wstring l(loc, size / sizeof(wchar_t));
            const size_t t = l.rfind(L"/tag/v");
            if (t != std::wstring::npos) for (size_t i = t + 6; i < l.size(); i++) tag += l[i] < 128 ? (char)l[i] : '?';
        }
        WinHttpCloseHandle(req);
    }
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    if (!update_parse(tag.c_str(), n)) return "";
    for (int i = 0; i < 3; i++) if (n[i] != h[i]) return n[i] > h[i] ? tag : "";
    return "";
}

/* The installed version: version.txt, written by the installer ("" in a build from source).
 * MS_UPDATE_TEST=<version> stands in for it (testing). */
static std::string update_have(const wchar_t* version_txt)
{
    if (const char* t = getenv("MS_UPDATE_TEST"); t && *t) return t;
    char v[32] = "";
    if (FILE* f = _wfopen(version_txt, L"r")) {
        if (!fgets(v, sizeof v, f)) v[0] = 0;
        fclose(f);
    }
    std::string s = v;
    while (!s.empty() && (unsigned char)s.back() <= ' ') s.pop_back();
    return s;
}
