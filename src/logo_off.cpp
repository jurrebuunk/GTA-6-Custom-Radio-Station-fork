// logo_off.cpp  --  the off picture as Custom's logo on the wheel (see logo_off.hpp).
#include "logo_off.hpp"

#include <vise.h>
#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace fm {

namespace {

// The start of VISE's game UI table, vise_gameui_api_v1 (core/include/vise/game_ui.hpp; the same layout in VISE
// 0.4 to 0.7), up to picture_bind. The table only grows at its end. The 33 entries from status to radio_tile_set
// aren't used.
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

LogFn g_log = nullptr;
bool g_started = false;
std::wstring g_picture;      // the off picture (the user's file)
std::wstring g_file;         // its square copy in VISE's scripts folder
GameUi g_ui{};
bool g_ui_ok = false;
bool g_ui_off = false;       // this VISE has no pictures, or the picture can't be used: nothing more to try
double g_timer = 0, g_ui_wait = 0;
uint64_t g_key = 0;          // the loaded off picture (0 = not loaded)
bool g_bound = false;        // the off picture answers Custom's logo now
int g_release_tries = 0;

#define LOG(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

template <typename T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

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

// The picture in `file` cut to a square from its middle (one that isn't 1:1 isn't squeezed), at most px wide, as
// JPEG bytes. Empty when it can't be read.
std::string square_jpeg(const std::wstring& file, int px, float quality)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::string out;
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapClipper* clip = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    IStream* mem = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fe = nullptr;
    IPropertyBag2* props = nullptr;
    UINT w = 0, h = 0;
    if (px > 0 &&
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w && h) {
        const UINT side = std::min(w, h);
        const WICRect middle{(INT)((w - side) / 2), (INT)((h - side) / 2), (INT)side, (INT)side};
        const UINT to = std::min<UINT>(side, (UINT)px);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        if (SUCCEEDED(f->CreateBitmapClipper(&clip)) && SUCCEEDED(clip->Initialize(frame, &middle)) &&
            SUCCEEDED(f->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(clip, to, to, WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(f->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(scaler, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                                       WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) &&
            SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(mem, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fe, &props))) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_R4;
            v.fltVal = quality;
            props->Write(1, &opt, &v);
            HGLOBAL g = nullptr;
            STATSTG st{};
            if (SUCCEEDED(fe->Initialize(props)) && SUCCEEDED(fe->SetSize(to, to)) && SUCCEEDED(fe->SetPixelFormat(&fmt)) &&
                IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR) && SUCCEEDED(fe->WriteSource(conv, nullptr)) &&
                SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit()) && SUCCEEDED(GetHGlobalFromStream(mem, &g)) &&
                SUCCEEDED(mem->Stat(&st, STATFLAG_NONAME)))
                if (const void* p = GlobalLock(g)) {
                    out.assign((const char*)p, (size_t)st.cbSize.QuadPart);
                    GlobalUnlock(g);
                }
        }
    }
    release(props); release(fe); release(enc); release(mem); release(conv); release(scaler); release(clip);
    release(frame); release(dec); release(f);
    if (SUCCEEDED(init)) CoUninitialize();
    return out;
}

bool get_ui()
{
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    const auto get = core ? reinterpret_cast<GetGameUi>(GetProcAddress(core, "vise_core_get_gameui_api")) : nullptr;
    if (!get) {
        LOG("logo: this VISE has no game UI; the off logo isn't shown");
        g_ui_off = true;
        return false;
    }
    GameUi ui{};
    if (!get(&ui, (uint32_t)sizeof ui)) return false;   // not published yet
    if (ui.version != 1 || ui.size < offsetof(GameUi, picture_bind) + sizeof ui.picture_bind || !ui.ctx ||
        !ui.picture_load || !ui.picture_release || !ui.picture_bind) {
        LOG("logo: this VISE can't show pictures on the wheel (VISE 0.4 or later can); the off logo isn't shown");
        g_ui_off = true;
        return false;
    }
    g_ui = ui;
    g_ui_ok = true;
    return true;
}

// Loads the off picture into VISE (once). True when it is loaded; a lasting failure turns the off logo off.
bool load()
{
    if (g_key) return true;
    if (GetFileAttributesW(g_file.c_str()) == INVALID_FILE_ATTRIBUTES) {
        CreateDirectoryW(g_file.substr(0, g_file.find_last_of(L'\\')).c_str(), nullptr);
        // Square, cut from the middle: the wheel would squeeze a picture that isn't 1:1.
        const std::string jpeg = square_jpeg(g_picture, 256, 0.92f);
        bool written = false;
        if (!jpeg.empty())
            if (FILE* f = _wfopen(g_file.c_str(), L"wb")) {
                written = fwrite(jpeg.data(), 1, jpeg.size(), f) == jpeg.size();
                written = fclose(f) == 0 && written;
            }
        if (!written) {
            DeleteFileW(g_file.c_str());
            LOG(jpeg.empty() ? "logo: couldn't read the off logo; it isn't shown"
                             : "logo: couldn't put the off logo into VISE's scripts folder; it isn't shown");
            g_ui_off = true;
            return false;
        }
    }
    const vise_status_t st = g_ui.picture_load(g_ui.ctx, utf8(g_file).c_str(), "gta6cr_logo_off", &g_key);
    if (st == VISE_OK && g_key) return true;
    g_key = 0;
    if (st != VISE_ERR_UNAVAILABLE) {   // UNAVAILABLE: not this moment, again next time
        LOG("logo: VISE didn't take the off logo (status %d%s)", (int)st,
            st == VISE_ERR_OUT_OF_MEMORY ? ": its pictures are all in use" : "");
        g_ui_off = true;
        DeleteFileW(g_file.c_str());
    }
    return false;
}

// Shows the off picture (on) or Custom's own logo. Whatever can't happen now is tried again next time.
void show(bool on)
{
    if (on == g_bound || (on && !load())) return;
    const vise_status_t st = g_ui.picture_bind(g_ui.ctx, kCustomLogoAsset, on ? g_key : 0);
    if (st == VISE_ERR_UNAVAILABLE) return;
    if (st != VISE_OK) {
        LOG("logo: VISE couldn't put the off logo on the wheel (status %d)", (int)st);
        g_ui_off = true;
        return;
    }
    g_bound = on;
}

} // namespace
std::wstring logo_off_file(const std::wstring& logo)
{
    const size_t dot = logo.find_last_of(L'.'), slash = logo.find_last_of(L"\\/");
    const std::wstring off =
        (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? logo.substr(0, dot) : logo) + L"-off.png";
    return GetFileAttributesW(off.c_str()) != INVALID_FILE_ATTRIBUTES ? off : std::wstring{};
}

void logo_off_start(LogFn log, const std::wstring& picture)
{
    g_log = log;
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    wchar_t path[MAX_PATH * 2] = {};
    if (picture.empty() || !core || !GetModuleFileNameW(core, path, (DWORD)std::size(path))) {
        if (!picture.empty()) LOG("logo: VISE's core isn't loaded; the off logo isn't shown");
        return;
    }
    std::wstring root(path);
    root = root.substr(0, root.find_last_of(L"\\/"));
    g_picture = picture;
    g_file = scripts_folder(root) + L"\\gta6-custom-radio-logo\\logo-off.jpg";
    DeleteFileW(g_file.c_str());   // made again from the user's picture, which may have changed
    g_started = true;
}

void logo_off_tick(double dt, bool off)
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
    show(off);
}

void logo_off_stop()
{
    if (!g_started) return;
    g_started = false;
    if (!g_ui_ok) return;
    if (g_bound && g_ui.picture_bind(g_ui.ctx, kCustomLogoAsset, 0) == VISE_OK) g_bound = false;
    // VISE takes a picture back only when the game no longer draws it: try a few times, then leave it to VISE,
    // which frees its pictures when the game ends.
    while (g_key && !g_bound && g_release_tries++ < 4) {
        if (g_ui.picture_release(g_ui.ctx, g_key) != VISE_ERR_UNAVAILABLE) g_key = 0;
        else Sleep(50);
    }
    if (!g_key) DeleteFileW(g_file.c_str());
}

} // namespace fm
