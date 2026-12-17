// cover_tile.cpp  --  the playing song's album cover as Custom's logo on the wheel (see cover_tile.hpp).
#include "cover_tile.hpp"
#include "picture.hpp"

#include <vise.h>
#include <windows.h>

#include <cstddef>
#include <cstdio>
#include <iterator>
#include <vector>

namespace fm {

namespace {

// The start of VISE's game UI table, vise_gameui_api_v1 (core/include/vise/game_ui.hpp, VISE 0.4 and 0.5), up
// to picture_bind. The table only grows at its end. The 33 entries from status to radio_tile_set aren't used.
struct GameUi {
    uint32_t size, version, available, reserved;
    void* ctx;
    void* unused[33];
    vise_status_t (VISE_CALL* picture_load)(void* ctx, const char* path, const char* name, uint64_t* out_key);
    vise_status_t (VISE_CALL* picture_release)(void* ctx, uint64_t key);
    vise_status_t (VISE_CALL* picture_bind)(void* ctx, uint64_t asset_key, uint64_t picture_key);
};
static_assert(offsetof(GameUi, picture_load) == 0x18 + 33 * sizeof(void*), "VISE game UI table layout");
using GetGameUi = int (VISE_CALL*)(void* out_api, uint32_t api_size);

struct Held {   // a picture of ours to take back from VISE
    uint64_t key = 0;
    std::wstring file;
    int tries = 0;
};

LogFn g_log = nullptr;
bool g_started = false;
std::wstring g_dir;          // scripts\gta6-custom-radio-covers
GameUi g_ui{};
bool g_ui_ok = false;
bool g_ui_off = false;       // this VISE has no pictures: nothing more to try
double g_timer = 0, g_ui_wait = 0;
std::wstring g_done;         // the picture asked for last that needs nothing more (shown, or failed)
uint64_t g_key = 0;          // the picture that answers Custom's logo now (0 = the game's own logo)
std::wstring g_file;
std::vector<Held> g_release;
bool g_told_shown = false, g_told_fail = false;

#define LOG(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring trim(std::wstring s)
{
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'"')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'"')) ++a;
    return s.substr(a);
}

// VISE's scripts folder: scripts_dir= in vise.ini beside vise_core.dll, "scripts" when it isn't set.
std::wstring scripts_folder(const std::wstring& root)
{
    std::wstring dir = L"scripts";
    if (FILE* f = _wfopen((root + L"\\vise.ini").c_str(), L"rb")) {
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            const size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = s.substr(0, eq);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
            while (!k.empty() && (k.front() == ' ' || k.front() == '\t')) k.erase(k.begin());
            if (k != "scripts_dir") continue;
            const std::string v = s.substr(eq + 1);
            std::wstring w(v.size(), L'\0');
            w.resize(MultiByteToWideChar(CP_UTF8, 0, v.data(), (int)v.size(), w.data(), (int)w.size()));
            w = trim(w);
            if (!w.empty()) dir = w;
        }
        fclose(f);
    }
    return dir.size() > 1 && dir[1] == L':' ? dir : root + L"\\" + dir;
}

bool get_ui()
{
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    const auto get = core ? reinterpret_cast<GetGameUi>(GetProcAddress(core, "vise_core_get_gameui_api")) : nullptr;
    if (!get) {
        LOG("cover: this VISE has no game UI; Custom keeps its own logo");
        g_ui_off = true;
        return false;
    }
    GameUi ui{};
    if (!get(&ui, (uint32_t)sizeof ui)) return false;   // not published yet
    if (ui.version != 1 || ui.size < offsetof(GameUi, picture_bind) + sizeof ui.picture_bind || !ui.ctx ||
        !ui.picture_load || !ui.picture_release || !ui.picture_bind) {
        LOG("cover: this VISE can't show pictures on the wheel (VISE 0.4 or later can); Custom keeps its own logo");
        g_ui_off = true;
        return false;
    }
    g_ui = ui;
    g_ui_ok = true;
    return true;
}

void forget(const std::wstring& file) { if (!file.empty()) DeleteFileW(file.c_str()); }

void take_back(uint64_t key, const std::wstring& file)
{
    if (key) g_release.push_back({key, file, 0});
    else forget(file);
}

void release_pending()
{
    for (size_t i = 0; i < g_release.size();) {
        Held& h = g_release[i];
        const vise_status_t st = g_ui.picture_release(g_ui.ctx, h.key);
        // UNAVAILABLE: the game still draws it, or this isn't the moment: again in a moment (a minute at most).
        if (st == VISE_ERR_UNAVAILABLE && ++h.tries < 240) { ++i; continue; }
        forget(h.file);
        g_release.erase(g_release.begin() + (std::ptrdiff_t)i);
    }
}

// Back to Custom's own logo. False = not now (again next time).
bool unbind()
{
    if (!g_key) return true;
    const vise_status_t st = g_ui.picture_bind(g_ui.ctx, kCustomLogoAsset, 0);
    if (st == VISE_ERR_UNAVAILABLE) return false;
    take_back(g_key, g_file);
    g_key = 0;
    g_file.clear();
    return true;
}

// Shows a cover. False = not now (again next time).
bool show(const std::wstring& picture)
{
    const size_t slash = picture.find_last_of(L"\\/"), dot = picture.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return true;
    const std::wstring stem = picture.substr(slash == std::wstring::npos ? 0 : slash + 1, dot - (slash + 1));
    const std::wstring file = g_dir + L"\\cover-" + stem + L".jpg";
    if (file == g_file) return true;   // the same cover (the next song of the same album)
    const std::string name = "gta6cr_cover_" + utf8(stem);
    CreateDirectoryW(g_dir.c_str(), nullptr);
    // Square, cut from the middle: the wheel would squeeze a cover that isn't 1:1.
    const std::string jpeg = square_jpeg(picture, 256, 0.9f);
    bool written = false;
    if (!jpeg.empty())
        if (FILE* f = _wfopen(file.c_str(), L"wb")) {
            written = fwrite(jpeg.data(), 1, jpeg.size(), f) == jpeg.size();
            written = fclose(f) == 0 && written;
        }
    if (!written) {
        DeleteFileW(file.c_str());
        if (!g_told_fail) LOG("cover: couldn't put the cover into VISE's scripts folder");
        g_told_fail = true;
        return true;
    }
    uint64_t key = 0;
    vise_status_t st = g_ui.picture_load(g_ui.ctx, utf8(file).c_str(), name.c_str(), &key);
    if (st == VISE_ERR_UNAVAILABLE) { forget(file); return false; }
    if (st != VISE_OK || !key) {
        if (!g_told_fail)
            LOG("cover: VISE didn't take the cover (status %d%s)", (int)st,
                st == VISE_ERR_OUT_OF_MEMORY ? ": its 16 pictures are in use" : "");
        g_told_fail = true;
        forget(file);
        return true;
    }
    st = g_ui.picture_bind(g_ui.ctx, kCustomLogoAsset, key);
    if (st != VISE_OK) {
        take_back(key, file);
        if (st == VISE_ERR_UNAVAILABLE) return false;
        if (!g_told_fail) LOG("cover: VISE couldn't put the cover on the wheel (status %d)", (int)st);
        g_told_fail = true;
        return true;
    }
    // Shown again before VISE took it back (VISE gives the same picture for the same file): keep it.
    for (size_t i = 0; i < g_release.size();)
        if (g_release[i].key == key) g_release.erase(g_release.begin() + (std::ptrdiff_t)i);
        else ++i;
    if (g_key && g_key != key) take_back(g_key, g_file);
    g_key = key;
    g_file = file;
    if (!g_told_shown) LOG("cover: Custom's logo on the wheel shows the album cover of the song that plays");
    g_told_shown = true;
    return true;
}

} // namespace

void cover_tile_start(LogFn log)
{
    g_log = log;
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    wchar_t path[MAX_PATH * 2] = {};
    if (!core || !GetModuleFileNameW(core, path, (DWORD)std::size(path))) {
        LOG("cover: VISE's core isn't loaded; Custom keeps its own logo");
        return;
    }
    std::wstring root(path);
    root = root.substr(0, root.find_last_of(L"\\/"));
    g_dir = scripts_folder(root) + L"\\gta6-custom-radio-covers";
    // Covers left from a game that ended without taking them back: the game has none of them now.
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_dir + L"\\cover-*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do forget(g_dir + L"\\" + fd.cFileName);
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    g_started = true;
}

void cover_tile_tick(double dt, const std::wstring& picture)
{
    if (!g_started || g_ui_off) return;
    g_timer -= dt;
    if (g_timer > 0) return;
    g_timer = 0.25;
    if (!g_ui_ok) {
        g_ui_wait -= 0.25;
        if (g_ui_wait > 0) return;
        g_ui_wait = 2.0;
        if (!get_ui()) return;
    }
    release_pending();
    if (picture == g_done) return;
    if (picture.empty() ? unbind() : show(picture)) g_done = picture;
}

void cover_tile_stop()
{
    if (!g_ui_ok) return;
    unbind();
    release_pending();
    g_started = false;
}

} // namespace fm
