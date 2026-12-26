/* ---------------------------------------------------------------- saves (GitHub #25)
 * Included by launcher.cpp. The game keeps one save:
 *   gamedata\dev_hdd0\home\00000001\savedata\BLES00000  AUTOSAVE.DAT, PARAM.SFO, ICON0.PNG
 * (BLES00000 is the runtime's title ID, ps3recomp/libs/system/cellGame.c; the game runs with the
 * install folder as its working directory) and its trophies in gamedata\trophies.
 *
 * Backups are folders in save-backups\, named "<date time> <why>", each holding savedata\ and
 * trophies\. One is made before each Play when the save changed since the newest backup, and
 * one before every import, delete and restore. The newest 10 of each kind are kept.
 * Export writes a .zip with the same two folders; import takes such a .zip or any folder that
 * holds an AUTOSAVE.DAT (an RPCS3 save folder works the same way). */

static wstring save_dir() { return g_root + L"\\gamedata\\dev_hdd0\\home\\00000001\\savedata\\BLES00000"; }
static wstring trophy_dir() { return g_root + L"\\gamedata\\trophies"; }
static wstring backup_root() { return g_root + L"\\save-backups"; }
static bool has_save() { return is_file(save_dir() + L"\\AUTOSAVE.DAT"); }
static const int KEEP_BACKUPS = 10;
static const wchar_t* PLAY_WHY = L"before Play";

static std::vector<wstring> dir_list(const wstring& d, bool dirs)
{
    std::vector<wstring> out;
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..")) continue;
        if (!!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == dirs) out.push_back(f.cFileName);
    } while (FindNextFileW(h, &f));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

static void make_dirs(const wstring& d)
{
    for (size_t i = 3; i <= d.size(); i++)
        if (i == d.size() || d[i] == L'\\') CreateDirectoryW(d.substr(0, i).c_str(), nullptr);
}

static void remove_tree(const wstring& d)
{
    for (const wstring& f : dir_list(d, false)) { SetFileAttributesW((d + L"\\" + f).c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW((d + L"\\" + f).c_str()); }
    for (const wstring& s : dir_list(d, true)) remove_tree(d + L"\\" + s);
    RemoveDirectoryW(d.c_str());
}

/* The files directly in `from` (not subfolders) into `to`. PARAM.PFD is the PS3's signature file:
 * it only matters on a console, so an imported one is left out. */
static bool copy_flat(const wstring& from, const wstring& to)
{
    make_dirs(to);
    bool ok = true;
    for (const wstring& f : dir_list(from, false)) {
        if (!_wcsicmp(f.c_str(), L"PARAM.PFD")) continue;
        ok &= CopyFileW((from + L"\\" + f).c_str(), (to + L"\\" + f).c_str(), FALSE) != 0;
    }
    return ok;
}

static void clear_flat(const wstring& d)
{
    for (const wstring& f : dir_list(d, false)) { SetFileAttributesW((d + L"\\" + f).c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW((d + L"\\" + f).c_str()); }
}

static string read_all(const wstring& p)
{
    string s;
    if (FILE* f = _wfopen(p.c_str(), L"rb")) {
        char b[65536]; size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
        fclose(f);
    }
    return s;
}

static wstring stamp_now()
{
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t b[64]; swprintf(b, 64, L"%04d-%02d-%02d %02d-%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

/* Backups, newest first. */
static std::vector<wstring> backups()
{
    std::vector<wstring> v = dir_list(backup_root(), true);
    std::reverse(v.begin(), v.end());
    return v;
}
static bool is_play_backup(const wstring& name)
{
    const size_t n = wcslen(PLAY_WHY);
    return name.size() > n && !name.compare(name.size() - n, n, PLAY_WHY);
}

static void prune_backups()
{
    int play = 0, other = 0;
    for (const wstring& b : backups())
        if ((is_play_backup(b) ? ++play : ++other) > KEEP_BACKUPS) remove_tree(backup_root() + L"\\" + b);
}

/* Copy the save and trophies to save-backups\<now> <why>. Nothing to copy: no backup. A Play
 * backup is skipped when the save is the same as in the newest backup. */
static bool backup_save(const wchar_t* why)
{
    if (!has_save()) return true;
    const bool play = !wcscmp(why, PLAY_WHY);
    if (play) {
        const std::vector<wstring> v = backups();
        if (!v.empty() && read_all(backup_root() + L"\\" + v[0] + L"\\savedata\\AUTOSAVE.DAT") == read_all(save_dir() + L"\\AUTOSAVE.DAT"))
            return true;
    }
    wstring d = backup_root() + L"\\" + stamp_now() + L" " + why;
    bool ok = copy_flat(save_dir(), d + L"\\savedata");
    if (is_dir(trophy_dir())) ok &= copy_flat(trophy_dir(), d + L"\\trophies");
    if (!ok) { remove_tree(d); return false; }
    prune_backups();
    return true;
}

/* PARAM.SFO's ACCOUNT_ID names the PSN account that made a save. The game refuses one made by
 * another account, as a PS3 does (GitHub #32: "created by another user", cellSaveData.c
 * foreign_save_check). A save brought in here is the player's own, from their PS3 or RPCS3, so
 * it is adopted: the field becomes sixteen '0's, what the game writes. Saves made by the game and
 * RPCS3 already have that; the file is only rewritten when it differs. */
static uint32_t get16(const string& s, size_t p);
static uint32_t get32(const string& s, size_t p);
static void adopt_save(const wstring& dir)
{
    const wstring p = dir + L"\\PARAM.SFO";
    string s = read_all(p);
    if (s.size() < 20 || s.compare(0, 4, string("\0PSF", 4)) != 0) return;
    const uint32_t keys = get32(s, 8), data = get32(s, 12), count = get32(s, 16);
    for (uint32_t i = 0; i < count && 20 + 16 * (size_t)(i + 1) <= s.size(); i++) {
        const size_t e = 20 + 16 * (size_t)i, ko = keys + (size_t)get16(s, e), dof = data + (size_t)get32(s, e + 12);
        if (ko + 11 > s.size() || s.compare(ko, 11, string("ACCOUNT_ID", 11)) != 0) continue;
        if (get32(s, e + 4) < 16 || dof + 16 > s.size() || s.compare(dof, 16, "0000000000000000") == 0) return;
        s.replace(dof, 16, "0000000000000000");
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (FILE* f = _wfopen(p.c_str(), L"wb")) { fwrite(s.data(), 1, s.size(), f); fclose(f); }
        return;
    }
}

/* Replace the save with the files in `from` (and the trophies with `troph`, when given). */
static bool put_save(const wstring& from, const wstring& troph)
{
    clear_flat(save_dir());
    bool ok = copy_flat(from, save_dir());
    if (ok) adopt_save(save_dir());
    if (!troph.empty() && is_dir(troph)) ok &= copy_flat(troph, trophy_dir());
    return ok;
}

/* The folder at or below `d` (up to 4 levels) that holds an AUTOSAVE.DAT. */
static wstring find_save_in(const wstring& d, int depth = 4)
{
    if (is_file(d + L"\\AUTOSAVE.DAT")) return d;
    if (depth <= 0) return L"";
    for (const wstring& s : dir_list(d, true)) {
        wstring r = find_save_in(d + L"\\" + s, depth - 1);
        if (!r.empty()) return r;
    }
    return L"";
}

/* ---- .zip: stored (uncompressed) entries written; stored read directly, anything else
 * through Windows' tar.exe (Windows 10 and later). */
static uint32_t crc32_of(const string& s)
{
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; }
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : s) c = t[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static void put16(string& o, uint32_t v) { o += (char)(v & 0xFF); o += (char)((v >> 8) & 0xFF); }
static void put32(string& o, uint32_t v) { put16(o, v & 0xFFFF); put16(o, v >> 16); }
static uint32_t get16(const string& s, size_t p) { return p + 2 <= s.size() ? (unsigned char)s[p] | (unsigned char)s[p + 1] << 8 : 0; }
static uint32_t get32(const string& s, size_t p) { return get16(s, p) | get16(s, p + 2) << 16; }

static bool zip_write(const wstring& path, const std::vector<std::pair<string, string>>& files)
{
    SYSTEMTIME t; GetLocalTime(&t);
    const uint32_t dtime = t.wHour << 11 | t.wMinute << 5 | t.wSecond / 2, ddate = (t.wYear - 1980) << 9 | t.wMonth << 5 | t.wDay;
    string out, cd;
    for (const auto& f : files) {
        const uint32_t crc = crc32_of(f.second), off = (uint32_t)out.size(), n = (uint32_t)f.second.size();
        put32(out, 0x04034B50); put16(out, 20); put16(out, 0x0800); put16(out, 0); put16(out, dtime); put16(out, ddate);
        put32(out, crc); put32(out, n); put32(out, n); put16(out, (uint32_t)f.first.size()); put16(out, 0);
        out += f.first; out += f.second;
        put32(cd, 0x02014B50); put16(cd, 20); put16(cd, 20); put16(cd, 0x0800); put16(cd, 0); put16(cd, dtime); put16(cd, ddate);
        put32(cd, crc); put32(cd, n); put32(cd, n); put16(cd, (uint32_t)f.first.size()); put16(cd, 0); put16(cd, 0);
        put16(cd, 0); put16(cd, 0); put32(cd, 0); put32(cd, off); cd += f.first;
    }
    const uint32_t cdo = (uint32_t)out.size();
    out += cd;
    put32(out, 0x06054B50); put16(out, 0); put16(out, 0); put16(out, (uint32_t)files.size()); put16(out, (uint32_t)files.size());
    put32(out, (uint32_t)cd.size()); put32(out, cdo); put16(out, 0);
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    return fclose(f) == 0 && ok;
}

/* Unpack into `to`. 1 done, 0 failed, -1 compressed entries and no tar.exe to unpack them. */
static int zip_extract(const wstring& path, const wstring& to)
{
    const string z = read_all(path);
    size_t e = string::npos;
    for (size_t i = z.size() >= 22 ? z.size() - 22 : 0; i != string::npos && i + 65558 >= z.size(); i--) {
        if (get32(z, i) == 0x06054B50) { e = i; break; }
        if (!i) break;
    }
    if (e == string::npos) return 0;
    size_t p = get32(z, e + 16);
    const uint32_t n = get16(z, e + 10);
    bool compressed = false;
    std::vector<std::pair<string, string>> files;
    for (uint32_t k = 0; k < n && get32(z, p) == 0x02014B50; k++) {
        const uint32_t method = get16(z, p + 10), csz = get32(z, p + 20), nl = get16(z, p + 28), xl = get16(z, p + 30), cl = get16(z, p + 32), lo = get32(z, p + 42);
        const string name = z.substr(p + 46, nl);
        p += 46 + nl + xl + cl;
        if (name.empty() || name.back() == '/') continue;
        if (method != 0) { compressed = true; break; }
        const size_t d = lo + 30 + get16(z, lo + 26) + get16(z, lo + 28);
        if (get32(z, lo) != 0x04034B50 || d + csz > z.size()) return 0;
        files.push_back({name, z.substr(d, csz)});
    }
    if (compressed) {
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        const wstring tar = wstring(sys) + L"\\tar.exe";
        if (!is_file(tar)) return -1;
        make_dirs(to);
        wstring cmd = L"\"" + tar + L"\" -xf \"" + path + L"\" -C \"" + to + L"\"";
        STARTUPINFOW si = {sizeof si}; PROCESS_INFORMATION pi;
        if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return 0;
        WaitForSingleObject(pi.hProcess, 60000);
        DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        return code == 0 ? 1 : 0;
    }
    for (const auto& f : files) {
        wstring rel = W(f.first);
        if (rel.find(L"..") != wstring::npos || rel.find(L':') != wstring::npos || rel[0] == L'/' || rel[0] == L'\\') continue;   /* stays inside `to` */
        for (wchar_t& c : rel) if (c == L'/') c = L'\\';
        const wstring dst = to + L"\\" + rel;
        make_dirs(dst.substr(0, dst.find_last_of(L'\\')));
        FILE* o = _wfopen(dst.c_str(), L"wb");
        if (!o) return 0;
        fwrite(f.second.data(), 1, f.second.size(), o); fclose(o);
    }
    return 1;
}

/* ---- the Saves page */
enum { ID_SV_EXPORT = 800, ID_SV_IMPORT_ZIP, ID_SV_IMPORT_DIR, ID_SV_DELETE, ID_SV_OPEN, ID_SV_LIST, ID_SV_RESTORE, ID_SV_OPEN_BK };
static HWND g_sv_info, g_sv_lv, g_sv_btn[7];

static wstring file_when(const wstring& p)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return L"";
    FILETIME lt; SYSTEMTIME t; FileTimeToLocalFileTime(&a.ftLastWriteTime, &lt); FileTimeToSystemTime(&lt, &t);
    wchar_t b[64]; swprintf(b, 64, L"%04d-%02d-%02d %02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    return b;
}

static void saves_refresh()
{
    if (!g_sv_lv) return;
    const bool idle = !g_game_running && !g_launching && !g_busy;
    if (has_save()) {
        const wstring n = std::to_wstring((read_all(save_dir() + L"\\AUTOSAVE.DAT").size() + 1023) / 1024);
        SetWindowTextW(g_sv_info, (L"Last saved " + file_when(save_dir() + L"\\AUTOSAVE.DAT") + L"  (" + n + L" KB, " +
                                   std::to_wstring(dir_list(trophy_dir(), false).size()) + L" trophy file" +
                                   (dir_list(trophy_dir(), false).size() == 1 ? L"" : L"s") + L")").c_str());
    } else SetWindowTextW(g_sv_info, L"No save yet: the game makes one when you first play.");
    g_filling = true;
    ListView_DeleteAllItems(g_sv_lv);
    int row = 0;
    for (const wstring& b : backups()) {
        if (b.size() < 20) continue;
        wstring when = b.substr(0, 10) + L" " + b.substr(11, 2) + L":" + b.substr(14, 2), why = b.substr(20);
        const wstring kb = std::to_wstring((read_all(backup_root() + L"\\" + b + L"\\savedata\\AUTOSAVE.DAT").size() + 1023) / 1024) + L" KB";
        LVITEMW it = {}; it.mask = LVIF_TEXT; it.iItem = row; it.pszText = &when[0];
        ListView_InsertItem(g_sv_lv, &it);
        ListView_SetItemText(g_sv_lv, row, 1, &why[0]);
        ListView_SetItemText(g_sv_lv, row, 2, (LPWSTR)kb.c_str());
        row++;
    }
    g_filling = false;
    for (int i : {0, 1, 2}) EnableWindow(g_sv_btn[i], idle && (i != 0 || has_save()));
    EnableWindow(g_sv_btn[3], idle && has_save());
    EnableWindow(g_sv_btn[5], idle && selected(g_sv_lv) >= 0);
}

static bool saves_locked()
{
    if (g_game_running || game_running()) { set_status(L"Close the game first: it writes the save while it runs."); return true; }
    return false;
}

static void saves_export()
{
    if (saves_locked() || !has_save()) return;
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t file[MAX_PATH]; swprintf(file, MAX_PATH, L"PCific Rift save %04d-%02d-%02d.zip", t.wYear, t.wMonth, t.wDay);
    OPENFILENAMEW o = {sizeof o}; o.hwndOwner = g_wnd; o.lpstrFilter = L"Zip file (*.zip)\0*.zip\0"; o.lpstrFile = file; o.nMaxFile = MAX_PATH;
    o.lpstrDefExt = L"zip"; o.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST; o.lpstrTitle = L"Export your save";
    if (!GetSaveFileNameW(&o)) return;
    std::vector<std::pair<string, string>> files;
    for (const wstring& f : dir_list(save_dir(), false)) files.push_back({"savedata/" + U(f), read_all(save_dir() + L"\\" + f)});
    for (const wstring& f : dir_list(trophy_dir(), false)) files.push_back({"trophies/" + U(f), read_all(trophy_dir() + L"\\" + f)});
    set_status(zip_write(file, files) ? L"Save exported." : L"Could not write the .zip file.");
}

/* Bring in the save found at or below `src` (and trophies\ next to it, from an exported .zip). */
static void saves_import_from(const wstring& src, const wstring& label)
{
    const wstring found = find_save_in(src);
    if (found.empty()) {
        MessageBoxW(g_wnd, (L"No save found in " + label + L".\n\nA MotorStorm: Pacific Rift save is a folder with an AUTOSAVE.DAT file in it.").c_str(),
                    L"Import save", MB_OK | MB_ICONWARNING);
        return;
    }
    if (MessageBoxW(g_wnd, (L"Replace your save with the one from " + label + L"?\n\n" +
                            (has_save() ? L"Your current save is backed up first (Backups below)." : L"You have no save yet, so nothing is replaced.")).c_str(),
                    L"Import save", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    if (!backup_save(L"before import")) { set_status(L"Could not back up your save, so nothing was imported."); return; }
    const wstring troph = is_dir(src + L"\\trophies") ? src + L"\\trophies" : L"";
    if (!put_save(found, troph)) { set_status(L"The import did not finish: restore the newest backup."); saves_refresh(); return; }
    /* an RPCS3 save: its trophies too (they are next to savedata\ in dev_hdd0\home\<user>) */
    const int nt = troph.empty() ? tr_import_from(found) : -1;
    set_status(nt > 0 ? L"Save imported with " + std::to_wstring(nt) + (nt == 1 ? L" trophy" : L" trophies") + L" from RPCS3. It loads the next time you play."
                      : wstring(L"Save imported. It loads the next time you play."));
    saves_refresh();
}

static void saves_import_zip()
{
    if (saves_locked()) return;
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW o = {sizeof o}; o.hwndOwner = g_wnd; o.lpstrFilter = L"Zip file (*.zip)\0*.zip\0"; o.lpstrFile = file; o.nMaxFile = MAX_PATH;
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST; o.lpstrTitle = L"Import a save (.zip)";
    if (!GetOpenFileNameW(&o)) return;
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    const wstring dir = wstring(tmp) + L"pcific-save-import";
    remove_tree(dir);
    const int r = zip_extract(file, dir);
    if (r == 1) saves_import_from(dir, wstring(file).substr(wstring(file).find_last_of(L'\\') + 1));
    else MessageBoxW(g_wnd, r < 0 ? L"This .zip is compressed in a way the launcher can't read here. Unzip it yourself and use Import folder."
                                  : L"Could not read this .zip file.", L"Import save", MB_OK | MB_ICONWARNING);
    remove_tree(dir);
}

static void saves_import_dir()
{
    if (saves_locked()) return;
    BROWSEINFOW bi = {}; bi.hwndOwner = g_wnd;
    bi.lpszTitle = L"Pick the save folder (the one with AUTOSAVE.DAT in it, or a folder above it). An RPCS3 save works too.";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;   /* the box takes a pasted path */
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
    if (!id) return;
    wchar_t p[MAX_PATH] = L"";
    const bool ok = SHGetPathFromIDListW(id, p) != 0;
    CoTaskMemFree(id);
    if (ok) saves_import_from(p, wstring(L"\"") + p + L"\"");
}

static void saves_delete()
{
    if (saves_locked() || !has_save()) return;
    if (MessageBoxW(g_wnd, L"Delete your save? The game starts from the beginning the next time you play.\n\n"
                           L"A copy is kept in Backups, so you can restore it later. Trophies are kept.",
                    L"Delete save", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
    if (!backup_save(L"before delete")) { set_status(L"Could not back up your save, so it was not deleted."); return; }
    clear_flat(save_dir());
    set_status(L"Save deleted. The backup is in the list below.");
    saves_refresh();
}

static void saves_restore()
{
    if (saves_locked()) return;
    const int i = selected(g_sv_lv);
    const std::vector<wstring> v = backups();
    if (i < 0 || i >= (int)v.size()) return;
    const wstring b = backup_root() + L"\\" + v[i];
    wchar_t when[64] = L""; ListView_GetItemText(g_sv_lv, i, 0, when, 64);
    if (MessageBoxW(g_wnd, (wstring(L"Go back to the save from ") + when + L"?\n\n" +
                            (has_save() ? L"Your current save is backed up first." : L"")).c_str(),
                    L"Restore save", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    if (!backup_save(L"before restore")) { set_status(L"Could not back up your save, so nothing was restored."); return; }
    set_status(put_save(b + L"\\savedata", b + L"\\trophies") ? L"Save restored. It loads the next time you play." : L"The restore did not finish.");
    saves_refresh();
}

static bool saves_command(int id)
{
    switch (id) {
    case ID_SV_EXPORT: saves_export(); return true;
    case ID_SV_IMPORT_ZIP: saves_import_zip(); return true;
    case ID_SV_IMPORT_DIR: saves_import_dir(); return true;
    case ID_SV_DELETE: saves_delete(); return true;
    case ID_SV_OPEN: make_dirs(save_dir()); open_path(g_wnd, save_dir()); return true;
    case ID_SV_RESTORE: saves_restore(); return true;
    case ID_SV_OPEN_BK: make_dirs(backup_root()); open_path(g_wnd, backup_root()); return true;
    }
    return false;
}
