// logo_off.hpp  --  a second logo for Custom on the radio wheel while Custom isn't the station that plays.
//
// Put "<logo>-off.png" beside Custom's logo (logo-off.png for logo.png) and the wheel shows it while the radio is
// off or on another station, e.g. a "not connected" look; Custom's own logo comes back when you tune in.
//
// Custom's logo is the logo of Thrillbilly Mud Club Radio, a hidden station (custom_logo.hpp). The wheel asks
// the game's UI for that picture by its asset id, the texture name radio_mudclub hashed. VISE's game UI can
// answer an asset id with a picture of ours (picture_load + picture_bind, VISE 0.4 and later; it does this for
// phone icons and radio tiles): while Custom isn't tuned in, the off picture answers it; otherwise the game's own
// answer, Custom's logo, comes back.
//
// VISE loads pictures only from its scripts folder: a square JPEG copy of the off picture (cut from its middle,
// so one that isn't 1:1 isn't squeezed) is put into scripts\gta6-custom-radio-logo while it is shown, and
// deleted after.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace fm {

using LogFn = void (*)(const char* fmt, ...);

// The low 64 bits of MurmurHash3 x64-128 (seed 0) of a name in lower case with '\' as '/': how the game keys
// its UI textures, and how VISE keys its pictures.
constexpr uint64_t ui_texture_key(std::string_view name)
{
    constexpr uint64_t c1 = 0x87C37B91114253D5ull, c2 = 0x4CF5AD432745937Full;
    const auto rotl = [](uint64_t x, int r) { return x << r | x >> (64 - r); };
    const auto fmix = [](uint64_t k) {
        k ^= k >> 33; k *= 0xFF51AFD7ED558CCDull; k ^= k >> 33; k *= 0xC4CEB9FE1A85EC53ull; k ^= k >> 33;
        return k;
    };
    const auto at = [&](size_t i) -> uint64_t {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        else if (c == '\\') c = '/';
        return (unsigned char)c;
    };
    const auto word = [&](size_t i, size_t n) {   // up to 8 bytes from i, little endian
        uint64_t k = 0;
        for (size_t j = 0; j < n; ++j) k |= at(i + j) << (8 * j);
        return k;
    };
    const size_t len = name.size(), blocks = len / 16;
    uint64_t h1 = 0, h2 = 0;
    for (size_t b = 0; b < blocks; ++b) {
        uint64_t k1 = word(b * 16, 8), k2 = word(b * 16 + 8, 8);
        k1 *= c1; k1 = rotl(k1, 31); k1 *= c2; h1 ^= k1;
        h1 = rotl(h1, 27); h1 += h2; h1 = h1 * 5 + 0x52DCE729;
        k2 *= c2; k2 = rotl(k2, 33); k2 *= c1; h2 ^= k2;
        h2 = rotl(h2, 31); h2 += h1; h2 = h2 * 5 + 0x38495AB5;
    }
    const size_t tail = len - blocks * 16, t = blocks * 16;
    if (tail > 8) { uint64_t k2 = word(t + 8, tail - 8); k2 *= c2; k2 = rotl(k2, 33); k2 *= c1; h2 ^= k2; }
    if (tail > 0) { uint64_t k1 = word(t, tail < 8 ? tail : 8); k1 *= c1; k1 = rotl(k1, 31); k1 *= c2; h1 ^= k1; }
    h1 ^= len; h2 ^= len;
    h1 += h2; h2 += h1;
    h1 = fmix(h1); h2 = fmix(h2);
    h1 += h2;
    return h1;
}
// The keys VISE's documentation gives, and radio_mudclub as it is in the game's ttdb_ui.ttpf (1.0.2.1).
static_assert(ui_texture_key("loading_screen_01") == 0x4139DEC467B6636Bull);
static_assert(ui_texture_key("radio_mudclub") == 0x4565E7460CD71E92ull);
// radio_mudclub: Custom's logo on the wheel.
constexpr uint64_t kCustomLogoAsset = ui_texture_key("radio_mudclub");

// "<logo>-off.png" beside the logo file, or "" when there is none.
std::wstring logo_off_file(const std::wstring& logo);

// Once, at the start (any thread): the off picture, and where VISE is (the folder of vise_core.dll; its scripts
// folder from vise.ini).
void logo_off_start(LogFn log, const std::wstring& picture);
// From the game's script thread, every tick: whether the off picture should show now. Does nothing until VISE's
// game UI is there; checks 4 times a second.
void logo_off_tick(double dt, bool off);
// At the end: gives the logo back to the game (best effort: VISE takes pictures back only on the script thread).
void logo_off_stop();

} // namespace fm
