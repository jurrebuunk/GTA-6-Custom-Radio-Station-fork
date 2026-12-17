// plugin.cpp  --  GTA6 Custom Radio, a VISE plugin (GTA VI 1.0.2.1, PC runners)
//
// Built on mastersword64/GTA6-FM (PS5 payload), ported to a VISE .asi plugin.
//
// What changed from the PS5 version and why:
//   * PS5 game hooks (radio-wheel clone, silent-audio cave, name-capture cave, pad reads) used
//     hard-coded PPSA38500 eboot addresses. PC runners execute the Xbox build of 1.0.2.1, where
//     every one of those addresses is different, so none of them are used here.
//   * Instead the game side uses VISE's verified natives:
//       PLAYER_PED_ID / GET_VEHICLE_PED_IS_USING   -> "am I in a vehicle"
//       AUDIO::_SET_ENTITY_RADIO_VOLUME (h,f32,b)  -> silence the car radio while Custom plays
//       AUDIO::_GET_PLAYER_RADIO_STATION_HASH (->u32) -> optional "Radio Off = Custom" mode
//   * Audio plays straight from the game process (waveOut), see radio_engine.cpp.
//
// Files (created on first run next to the plugin):   plugins\gta6-custom-radio\
//   radio.ini     settings + key/button bindings
//   music\        your own mp3 / flac / wav / ogg / mp4 / m4a / aac / wma files (sub-folders scanned)
//   logo.png      optional: Custom's logo on the wheel (see custom_logo.cpp)
//   radio.log     this plugin's log (also mirrored into vise.log)

#include "custom_logo.hpp"
#include "cover_tile.hpp"
#include "radio_engine.hpp"
#include "wheel_probe.hpp"
#include "wheel_inject.hpp"
#include "world_mix.hpp"
#include "text_hook.hpp"
#include "meta_hook.hpp"
#include "song_hook.hpp"
#include "overlay.hpp"
#include "menu_settings.hpp"
#include "menu_pause_row.hpp"
#include <shellapi.h>
#include <objbase.h>
#include "radio_volume_hook.hpp"
#include "radio_objects.hpp"
#include "game_audio.hpp"
#include "ds_pad.hpp"
#include "spotify_capture.hpp"
#include "youtube.hpp"
#include "plex.hpp"
#include "subsonic.hpp"
#include "phone_app.hpp"
#include "spotify.hpp"
#include "level.hpp"

#include <vise_game.hpp>

#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

namespace N = vise::natives;

// ---- logging (thread-safe; worker thread lines are forwarded to vise.log from the tick) ------
vise::Host g_host(nullptr);
std::mutex g_log_mx;
std::deque<std::string> g_log_queue;
FILE* g_log_file = nullptr;

// Keep one previous run for reports collected after a restart. An empty
// startup must not displace the last useful log. Never truncate on error.
FILE* start_radio_log(const std::wstring& dir)
{
    const auto current=dir+L"\\radio.log";
    const auto previous=current+L".1";
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if(GetFileAttributesExW(current.c_str(),GetFileExInfoStandard,&info)){
        if(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))return nullptr;
        if(info.nFileSizeLow || info.nFileSizeHigh)
            MoveFileExW(current.c_str(),previous.c_str(),MOVEFILE_REPLACE_EXISTING);
    }
    return _wfopen(current.c_str(),L"a");
}

void logf(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mx);
    if (g_log_file) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::fprintf(g_log_file, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        std::fflush(g_log_file);
    }
    if (g_log_queue.size() < 256) g_log_queue.emplace_back(buf);
}

void flush_log_to_host()
{
    std::deque<std::string> q;
    {
        std::lock_guard<std::mutex> lk(g_log_mx);
        q.swap(g_log_queue);
    }
    for (auto& s : q) g_host.log(VISE_LOG_INFO, s);
}

// ---- config ------------------------------------------------------------------------------
// Apple Music source: still in testing, left out of release builds (1 = include it).
#ifndef GTA6CR_APPLE_MUSIC
#define GTA6CR_APPLE_MUSIC 0
#endif

struct Config {
    bool radio_off_mode = false;     // mode=radio_off
    bool wheel_mode = true;          // mode=wheel: Custom station on the radio wheel
    std::string station_name = "Custom";
    bool silence_clone = true;
    bool custom_text = true;
    int  station_icon = -1;
    std::string custom_logo = "logo.png";   // picture in the data folder; shown as Custom's logo if it exists
    bool song_cover = true;                 // the playing song's album cover in place of the logo (Subsonic)
    bool mute_game_radio = true;
    bool shuffle = true;
    bool radio_clock = true;
    int  volume = 90;
    int  start_station = 0;
    bool pause_unfocused = false;
    bool show_song = true;               // put the song playing on Custom in its wheel label
    bool song_lines = true;              // the wheel's own song title / artist lines for Custom
    std::string wheel_text = "{station}";   // Custom's wheel label while a song plays
    int  song_max_chars = 40;            // longest title / artist / song text on the wheel (0 = no limit)
    int  key_toggle = 0, key_pause = VK_PAUSE, key_next = VK_NEXT, key_prev = VK_PRIOR;
    int  key_next_track = VK_END, key_prev_track = VK_HOME;
    int  key_vol_up = VK_OEM_PLUS, key_vol_down = VK_OEM_MINUS;
    WORD pad_toggle = 0;   // not needed in wheel mode
    WORD pad_pause = 0;
    WORD pad_next_track = 0;
    WORD pad_prev_track = 0;
    WORD pad_next = 0;   // next music source (Local / YouTube links), any time; X on the open wheel does it too
    WORD pad_prev = 0;
    WORD pad_vol_up = 0, pad_vol_down = 0, pad_shuffle = 0;
    int  scrub_step = 5;                              // seconds per step
    int  key_scrub_fwd = 'O', key_scrub_back = 'U';
    int  key_shuffle = 0;
    bool song_bar = true;                             // progress bar (needs the .luau script)
    float bar_x = 0.4350f, bar_y = 0.2850f, bar_w = 0.1220f, bar_h = 0.0055f, bar_text = 0.0250f;
    float speaker_bar_x = 0.4350f, speaker_bar_y = 0.2800f;   // the bar under a speaker's menu
    uint32_t bar_color = 0xFD8AB4FF;                  // RRGGBBAA
    bool wheel_volume = true;                         // Y/B on the open radio wheel = volume
    bool show_controls = true;                        // controls box in the bottom-left while the wheel is open
    int button_names = 0;                             // 0 = from the controller in use, 1 = PlayStation, 2 = Xbox
    WORD pad_wheel_vol_up = XINPUT_GAMEPAD_Y, pad_wheel_vol_down = XINPUT_GAMEPAD_B;
    WORD pad_wheel_source = XINPUT_GAMEPAD_X;          // next music source while the wheel is open
    WORD pad_wheel_next_track = XINPUT_GAMEPAD_DPAD_UP;
    WORD pad_wheel_prev_track = XINPUT_GAMEPAD_DPAD_DOWN;
    int  volume_step = 5;
    int  game_radio_volume = 100;                     // game stations, 0..100
    float vol_bar_height = 0.085f;
    float vol_bar_seconds = 2.0f;
    int   now_playing = 1;                           // "Now playing" card: 0 off, 1 after a skip, 2 every song
    float now_playing_seconds = 4.0f, now_playing_x = 0.0165f, now_playing_y = 0.695f;
    int  media_slider = 1;                            // which game volume slider is Media (radio)
    bool play_outside = true;                         // keep playing from the car after getting out
    float outside_range = 35.0f;                      // metres until it fades out
    float outside_volume = 0.7f;                      // level just outside the car
    bool play_from_radios = true;                     // radios in the world (speakers, stereos) can play Custom
    float radio_range = 15.0f;                        // metres until a radio object fades out
    float radio_volume = 0.8f;                        // level right next to a radio object
    bool spatial_sound = true;                        // heard from outside: left/right, point source, muffling
    bool game_sound = true;                           // Custom through the game's own sound engine (game_audio.cpp)
    float car_muffle = 0.5f;                          // 0-1, how muffled the car sounds from outside
    bool yt_auto_download = true, yt_auto_update = true;
    int  yt_cache_mb = 2048;
    bool spotify = true;                              // "Spotify" source on Custom
    std::string spotify_player = "auto";              // auto | app | browser
    bool spotify_launch = true;
    bool apple_music = GTA6CR_APPLE_MUSIC != 0;       // "Apple Music" source on Custom
    std::string apple_music_player = "auto";
    bool apple_music_launch = true;
    float spotify_boost = 0.0f;                       // dB on top of Spotify's automatic level
    float music_boost = 6.0f;                         // dB on Custom heard through the game (game_sound=1)
    bool level_songs = true;                          // even out how loud songs are (ReplayGain / measured)
    float level_target = -12.0f;                      // LUFS every song is brought to
    bool level_album = false;                         // level_mode=album: prefer album gain tags
    std::string world_genre = "any";                  // cars / world radios pick Custom: any, a genre, or none
    int world_share = 10;                             // world_genre=any: percent of picks that become Custom
};

const char kDefaultIni[] =
    "; GTA6 Custom Radio - settings\n"
    ";\n"
    "; mode = wheel      pick Custom on the radio wheel; no shortcut needed\n"
    "; mode = hotkey     assign key_toggle or pad_toggle first, then use it in a vehicle\n"
    "; mode = radio_off  Custom plays whenever the game radio is set to OFF on the radio wheel\n"
    "mode=wheel\n"
    "; wheel mode: name shown on the radio wheel\n"
    "station_name=Custom\n"
    "; 1 = Custom is played by the game's own sound engine (car, speakers, outside: real direction,\n"
    ";     distance, walls). Needs custom-index.lsix next to this file; dj-index.lsix there also keeps\n"
    ";     the DJ quiet on Custom. 0 = the plugin plays it itself (the settings marked [own player]).\n"
    "game_sound=1\n"
    "; extra loudness in dB for Custom through the game (game_sound=1): the game plays radio quieter\n"
    "; than the plugin's own player. A limiter keeps loud songs from distorting. 0 = none.\n"
    "music_boost=6\n"
    "; Even out how loud your songs are (local music and YouTube; Spotify does this itself): every song is\n"
    "; brought to about the same loudness, so a quiet song isn't drowned out and a loud one doesn't blast.\n"
    "; Uses a song's ReplayGain tag when it has one, otherwise measures the song once in the background\n"
    "; (the results are kept in loudness.txt). 1 = on, 0 = songs play at their own loudness.\n"
    "level_songs=1\n"
    "; loudness target (-20 to -10 LUFS): higher (e.g. -10) = louder, lower (e.g. -16) = quieter\n"
    "level_target=-12\n"
    "; track = every song on its own. album = songs with album ReplayGain tags keep their album's own\n"
    ";         loud and quiet parts (songs without album tags are leveled on their own)\n"
    "level_mode=track\n"
    "; Passing cars and radios in the world (shops, bars, parked cars) pick their station by genre.\n"
    "; any (the default) = whatever they like, world_share percent of them play Custom, with your music.\n"
    "; Or give Custom one of the game's genres: drivers and places that like it sometimes play Custom.\n"
    "; none = only you ever tune to Custom. Change the word, then restart the game.\n"
    "; A specific genre reaches more of them than its family: modern_hip_hop is picked by fans of\n"
    "; modern_hip_hop and fans of hip_hop, but hip_hop only by fans of hip_hop (the game's own rule).\n"
    ";   hip-hop:   modern_hip_hop  classic_hip_hop  latin_hip_hop (latin fans too)  grime  hip_hop\n"
    ";   pop:       eighties_pop  synth_pop  pop_rnb  pop_ballads  pop\n"
    ";   rock:      classic_rock  modern_rock  punk  surf  rock_ballads  rock\n"
    ";   dance:     club_edm  club_house  club_techno  latin_dance (latin fans too)  dance\n"
    ";   latin:     latin_pop  latin_classic_pop  latin_modern_pop (pop fans too)  mexican  latin\n"
    ";   country:   country_classic  country_modern  country\n"
    ";   reggae:    reggae_classic  reggae_modern  reggae\n"
    ";   jazz:      smooth_jazz  jazz\n"
    ";   soul:      soul  funk  motown  blues\n"
    ";   talk:      left_wing_talk  right_wing_talk  talk_radio\n"
    ";   only their own fans: metal  nu_metal  thrash_metal  club_dance  club_pop  club_latin_dance\n"
    ";              club_hiphop_classic  club_hiphop_modern  club_rock_classic  haitian  eighties\n"
    ";              ballads  classical  meditation  all\n"
    "; any  = every taste: cars and places pick Custom about world_share percent of the time, whatever\n"
    ";        they like (cars and places tuned to one fixed station are never changed). The default.\n"
    "; none = never: a car or place that lands on Custom picks another station\n"
    "; (only with game_sound=1: without it the game has nothing of yours to play on those radios)\n"
    "world_genre=any\n"
    "; with world_genre=any: percent of the stations picked for cars and places that become Custom (0-100)\n"
    "world_share=10\n"
    "; [own player] 1 = remove the copied station's songs so only your music plays on Custom\n"
    "; (with game_sound=1 the songs stay: the game plays them and your music replaces them)\n"
    "silence_clone=1\n"
    "; 1 = give Custom its own name via a text hook (0 = safe mode, borrows a hidden station's name)\n"
    "custom_text=1\n"
    "; wheel mode: fallback icon. 0 = legacy icon, 1-22 = use a numbered wheel station\n"
    "; (numbered in the order the game lists its stations; try a few)\n"
    "; -1 (default) = hidden Thrillbilly slot. A personal logo.png overrides the bundled CUSTOM artwork.\n"
    "station_icon=-1\n"
    "; your own logo for Custom: a picture with this name in this folder (PNG, JPG, BMP, ...; square,\n"
    "; best 256x256). Leave custom_logo empty for the game icon without artwork.\n"
    "custom_logo=logo.png\n"
    "; 1 = while a Subsonic song plays, the logo shows its album cover (covers=1 in subsonic.ini; VISE 0.4+)\n"
    "song_cover=1\n"
    "; silence the car's own radio while Custom is on\n"
    "mute_game_radio=1\n"
    "shuffle=1\n"
    "; Radio clock: 1 = Custom keeps \"playing\" while you're away (another station, radio off, out of\n"
    "; range); when you come back you hear where it got to, like the game's stations. 0 = it waits.\n"
    "radio_clock=1\n"
    "volume=90\n"
    "pause_when_unfocused=0\n"
    "; wheel mode: 1 = show the song title and artist on the radio wheel's own song lines\n"
    "; (the smaller text under the station name), like the game's stations. Needs custom_text=1.\n"
    "song_lines=1\n"
    "; wheel mode: 1 = also put the song in Custom's name on the wheel (see wheel_text).\n"
    "; Needs custom_text=1.\n"
    "show_song=1\n"
    "; Custom's name on the wheel while a song plays. {station} = station_name,\n"
    "; {title} / {artist} = from the file's tags, {song} = Artist - Title. ~n~ = new line.\n"
    "; With song_lines=0, try wheel_text=\"{station} | {song}\" or \"{station}~n~{title}~n~{artist}\"\n"
    "wheel_text=\"{station}\"\n"
    "; longest title / artist / song on the wheel, 1-128 characters (0 = no limit)\n"
    "song_max_chars=40\n"
    ";\n"
    "; Keyboard: F1-F12, PGUP, PGDN, HOME, END, INSERT, DELETE, PAUSE, NUMPLUS, NUMMINUS,\n"
    "; a letter/digit, [ ] - = , or a hex virtual-key code. Leave empty to disable.\n"
    "key_toggle=\n"
    "key_pause=PAUSE\n"
    "key_next_track=END\n"
    "key_prev_track=HOME\n"
    "key_vol_up==\n"
    "key_vol_down=-\n"
    ";\n"
    "; Controller (XInput): RB LB A B X Y UP DOWN LEFT RIGHT BACK START LS RS joined with +\n"
"; (toggle is only needed in hotkey mode, e.g. pad_toggle=LB+B)\n"
    "pad_toggle=\n"
    "pad_pause=\n"
    "pad_next_track=\n"
    "pad_prev_track=\n"
    "; volume / shuffle on the controller (empty = not bound), e.g. LB+RIGHT\n"
    "pad_vol_up=\n"
    "pad_vol_down=\n"
    "pad_shuffle=\n"
    "; Custom radio wheel or speaker screen: R2 / RT = fast-forward, L2 / LT = rewind.\n"
    "; light press = one second; full press = scrub_step_seconds (1-20 seconds)\n"
    "scrub_step_seconds=5\n"
    "; On the Custom wheel or speaker screen, hold O to seek forward or U to rewind. Leave a binding empty to disable it.\n"
    "key_scrub_fwd=O\n"
    "key_scrub_back=U\n"
    "key_shuffle=\n"
    ";\n"
    "; progress bar under the song title/artist while the radio wheel is open, with the\n"
    "; position on the left and the song length on the right. Position/size are fractions of\n"
    "; the game window (0.5 = middle); bar_text = height of the times.\n"
    "song_bar=1\n"
    "bar_x=0.4350\n"
    "bar_y=0.2850\n"
    "bar_width=0.1220\n"
    "bar_height=0.0055\n"
    "bar_text=0.0250\n"
    "; RRGGBB or RRGGBBAA\n"
    "bar_color=FD8AB4\n"
    ";\n"
    "; volume on the radio wheel: while the wheel is open, the configured buttons change the volume of the\n"
    "; station playing (Custom's own volume, or the game radio's). A vertical bar under the song\n"
    "; bar stays on the open wheel for vol_bar_seconds (0-10), then fades over 0.5 s.\n"
    "wheel_volume=1\n"
    "; 1 = show the controller controls in the bottom-left corner while the radio wheel is open\n"
    "show_controls=1\n"
    "; button names on screen: auto (from the controller in use), playstation or xbox\n"
    "button_names=auto\n"
    "pad_wheel_vol_up=Y\n"
    "pad_wheel_vol_down=B\n"
    "; Custom songs on the wheel or speaker screen; do not include the wheel opener in the binding\n"
    "pad_wheel_next_track=UP\n"
    "pad_wheel_prev_track=DOWN\n"
    "; Wheel volume step in percentage points (1-10).\n"
    "volume_step=5\n"
    "; game stations' volume, 0-100 (saved automatically when adjusted on the wheel)\n"
    "game_radio_volume=100\n"
    "vol_bar_height=0.085\n"
    "vol_bar_seconds=2\n"
    ";\n"
    "; \"Now playing\" card with the song and its artist, bottom left above the vehicle's name.\n"
    "; now_playing: 1 = when you skip to the next or previous song, turn the car radio on,\n"
    "; switch stations (any station) or switch Custom's music source, 2 = also every new song on\n"
    "; Custom, 0 = off. now_playing_seconds sets the duration (0.5-10 s).\n"
    "; now_playing_x / now_playing_y = its left edge / bottom edge, fractions of the game window.\n"
    "now_playing=1\n"
    "now_playing_seconds=4\n"
    "now_playing_x=0.0165\n"
    "now_playing_y=0.695\n"
    ";\n"
    "; [own player] the next settings only matter with game_sound=0; otherwise the game's own sound\n"
    "; does all of this (outside the car, speakers in the world, direction and muffling).\n"
    "; keep Custom playing from the car after you get out while the engine and radio stay on,\n"
    "; fading out with distance like the game's radio (range 5-100 metres; level just outside, 0-1)\n"
    "play_outside_car=1\n"
    "outside_range=35\n"
    "outside_volume=0.7\n"
    "; how muffled the car sounds from outside, 0 (clear) - 1 (very)\n"
    "car_muffle=0.5\n"
    ";\n"
    "; radios in the world (portable speakers, stereos): tune one to Custom and it plays your music\n"
    "; from where it stands (range 5-100 metres; level right next to it, 0-1)\n"
    "play_from_radios=1\n"
    "radio_range=15\n"
    "radio_volume=0.8\n"
    "; sound heard from outside comes from its direction (left/right from the camera), is a single\n"
    "; point instead of the song's stereo, and gets muffled behind you, far away and through the car\n"
    "spatial_sound=1\n"
    ";\n"
    "; YouTube / YouTube Music: put video, album or playlist links in youtube.txt (one per line).\n"
    "; Each link becomes a music source on Custom, after Local Music; switch with the source buttons.\n"
    "; The first time, the mod downloads the tools it needs (yt-dlp, deno, ffmpeg; about 150 MB)\n"
    "; into the tools folder. 0 = don't download them (put yt-dlp.exe, deno.exe and ffmpeg.exe there yourself)\n"
    "youtube_auto_download=1\n"
    "; 1 = update yt-dlp at each start (YouTube changes often; an old yt-dlp stops working)\n"
    "youtube_auto_update=1\n"
    "; YouTube cache in MiB (0 = off). Check free disk space before exceeding 16384 MiB (16 GiB).\n"
    "youtube_cache_mb=2048\n"
    "; switch music source on Custom: use the source button shown in the controls box,\n"
    "; or these buttons / keys at any time\n"
    "pad_wheel_source=X\n"
    "pad_next_source=\n"
    "pad_prev_source=\n"
    "key_next_source=PGDN\n"
    "key_prev_source=PGUP\n"
    ";\n"
    "; Spotify: a \"Spotify\" music source on Custom that steers the Spotify app or the web player\n"
    "; (play / pause, next, previous, scrubbing, song info, volume) through Windows' media controls.\n"
    "; No login or Premium needed. spotify_player: auto (app first, else a browser), app, or browser\n"
    "spotify=1\n"
    "spotify_player=auto\n"
    "; 1 = start the Spotify app when you pick the Spotify source and no player is open\n"
    "spotify_launch=1\n"
#if GTA6CR_APPLE_MUSIC
    ";\n"
    "; Apple Music: an \"Apple Music\" source that steers the Apple Music app or the web player\n"
    "; (music.apple.com) the same way. apple_music_player: auto (app first, else a browser), app, browser, or window (reads the\n"
    "; app's own window instead of Windows' media controls)\n"
    "apple_music=1\n"
    "apple_music_player=auto\n"
    "; 1 = start the Apple Music app when you pick the source and no player is open\n"
    "apple_music_launch=1\n"
#endif
    ";\n"
    "; With the Spotify app and game_sound=1, Spotify is heard through the game like your music (the app\n"
    "; itself is turned almost silent meanwhile) and brought to a normal music level automatically.\n"
    "; spotify_boost: extra loudness in dB on top of that (e.g. 3 = louder, -3 = quieter)\n"
    "spotify_boost=0\n";

std::string trim(std::string s)
{
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    s = s.substr(a, b - a + 1);
    const size_t c = s.find(" ;");
    if (c != std::string::npos) s = trim(s.substr(0, c));
    return s;
}

std::string upper(std::string s)
{
    for (auto& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

int parse_key(std::string v)
{
    v = upper(trim(v));
    if (v.empty()) return 0;
    if (v.rfind("0X", 0) == 0) return (int)strtol(v.c_str(), nullptr, 16);
    if (v[0] == 'F' && v.size() >= 2 && isdigit((unsigned char)v[1])) {
        const int n = atoi(v.c_str() + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    return fm::menu::key_code(v);
}

WORD parse_pad(std::string v)
{
    v = upper(trim(v));
    WORD bits = 0;
    size_t pos = 0;
    while (pos <= v.size()) {
        size_t e = v.find('+', pos);
        if (e == std::string::npos) e = v.size();
        const std::string t = trim(v.substr(pos, e - pos));
        pos = e + 1;
        struct { const char* n; WORD b; } names[] = {
            {"RB", XINPUT_GAMEPAD_RIGHT_SHOULDER}, {"LB", XINPUT_GAMEPAD_LEFT_SHOULDER},
            {"A", XINPUT_GAMEPAD_A}, {"B", XINPUT_GAMEPAD_B}, {"X", XINPUT_GAMEPAD_X}, {"Y", XINPUT_GAMEPAD_Y},
            {"UP", XINPUT_GAMEPAD_DPAD_UP}, {"DOWN", XINPUT_GAMEPAD_DPAD_DOWN},
            {"LEFT", XINPUT_GAMEPAD_DPAD_LEFT}, {"RIGHT", XINPUT_GAMEPAD_DPAD_RIGHT},
            {"BACK", XINPUT_GAMEPAD_BACK}, {"START", XINPUT_GAMEPAD_START},
            {"LS", XINPUT_GAMEPAD_LEFT_THUMB}, {"RS", XINPUT_GAMEPAD_RIGHT_THUMB},
            // PlayStation names for the same buttons
            {"CROSS", XINPUT_GAMEPAD_A}, {"CIRCLE", XINPUT_GAMEPAD_B}, {"SQUARE", XINPUT_GAMEPAD_X},
            {"TRIANGLE", XINPUT_GAMEPAD_Y}, {"L1", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"R1", XINPUT_GAMEPAD_RIGHT_SHOULDER},
            {"CREATE", XINPUT_GAMEPAD_BACK}, {"SHARE", XINPUT_GAMEPAD_BACK}, {"OPTIONS", XINPUT_GAMEPAD_START},
            {"L3", XINPUT_GAMEPAD_LEFT_THUMB}, {"R3", XINPUT_GAMEPAD_RIGHT_THUMB},
        };
        for (auto& n : names)
            if (t == n.n) bits |= n.b;
    }
    return bits;
}

bool read_text(const std::wstring& path, std::string& out)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char buf[4096];
    size_t r;
    out.clear();
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, r);
    fclose(f);
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF)
        out.erase(0, 3);
    return true;
}

void write_text_if_missing(const std::wstring& path, const char* text)
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    if (FILE* f = _wfopen(path.c_str(), L"wb")) {
        fputs(text, f);
        fclose(f);
    }
}

template <typename F>
void for_each_line(const std::string& text, F&& fn)
{
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(pos, e - pos);
        pos = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        fn(line);
    }
}

// Appends settings that a newer plugin version knows about but the user's radio.ini lacks,
// with their default values, so the file never has to be deleted after an update.
void add_missing_ini_keys(const std::wstring& path)
{
    std::string have;
    if (!read_text(path, have)) return;
    const auto existing = fm::menu::values(have);
    std::string add, notes;   // notes: the comment lines right above a setting, added with it
    for_each_line(kDefaultIni, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty()) return;
        if (line[0] == ';') { notes += raw + "\n"; return; }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) { notes.clear(); return; }
        const auto parsed = fm::menu::values(raw);
        const auto key = parsed.empty() ? std::string{} : parsed.begin()->first;
        if (!key.empty() && !existing.count(key)) add += notes + raw + "\n";
        notes.clear();
    });
    if (add.empty()) return;
    if (FILE* f = _wfopen(path.c_str(), L"ab")) {
        if (!have.empty() && have.back() != '\n') fputs("\n", f);
        fputs("; --- added by a GTA6 Custom Radio update ---\n", f);
        fputs(add.c_str(), f);
        fclose(f);
    }
}

// Use the same bounds for legacy INI values, exact edits and native sliders.
template<class T>
T bounded_setting(const char* name, const std::string& text, T fallback)
{
    const auto* spec = fm::menu::field(name);
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (!spec || end == text.c_str() || !std::isfinite(value)) return fallback;
    return static_cast<T>(std::clamp(value, spec->low, spec->high));
}

Config parse_config(const std::string& text)
{
    // Menu saves retain a UTF-8 BOM on disk. Parse the same first key as read_text().
    Config c;
    bool first = true;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(first && raw.starts_with("\xef\xbb\xbf") ? raw.substr(3) : raw);
        first = false;
        if (line.empty() || line[0] == ';' || line[0] == '#') return;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return;
        const std::string k = upper(trim(line.substr(0, eq)));
        const std::string v = trim(line.substr(eq + 1));
        if (k == "MODE") {
            c.radio_off_mode = upper(v) == "RADIO_OFF";
            c.wheel_mode = upper(v) == "WHEEL";
        }
        else if (k == "STATION_NAME") c.station_name = v;
        else if (k == "CUSTOM_TEXT") c.custom_text = atoi(v.c_str()) != 0;
        else if (k == "SILENCE_CLONE") c.silence_clone = atoi(v.c_str()) != 0;
        else if (k == "STATION_ICON") c.station_icon = atoi(v.c_str());
        else if (k == "CUSTOM_LOGO") c.custom_logo = v;
        else if (k == "SONG_COVER") c.song_cover = atoi(v.c_str()) != 0;
        else if (k == "MUTE_GAME_RADIO") c.mute_game_radio = atoi(v.c_str()) != 0;
        else if (k == "SHUFFLE") c.shuffle = atoi(v.c_str()) != 0;
        else if (k == "RADIO_CLOCK") c.radio_clock = atoi(v.c_str()) != 0;
        else if (k == "VOLUME") c.volume = atoi(v.c_str());
        else if (k == "START_STATION") c.start_station = atoi(v.c_str());
        else if (k == "PAUSE_WHEN_UNFOCUSED") c.pause_unfocused = atoi(v.c_str()) != 0;
        else if (k == "SHOW_SONG") c.show_song = atoi(v.c_str()) != 0;
        else if (k == "SONG_LINES") c.song_lines = atoi(v.c_str()) != 0;
        else if (k == "WHEEL_TEXT")
            c.wheel_text = v.size() >= 2 && v.front() == '"' && v.back() == '"' ? v.substr(1, v.size() - 2) : v;
        else if (k == "SONG_MAX_CHARS") c.song_max_chars = bounded_setting("song_max_chars", v, c.song_max_chars);
        else if (k == "KEY_TOGGLE") c.key_toggle = parse_key(v);
        else if (k == "KEY_NEXT" || k == "KEY_NEXT_SOURCE") c.key_next = parse_key(v);
        else if (k == "KEY_PREV" || k == "KEY_PREV_SOURCE") c.key_prev = parse_key(v);
        else if (k == "KEY_PAUSE") c.key_pause = parse_key(v);
        else if (k == "KEY_NEXT_TRACK" || k == "KEY_SKIP") c.key_next_track = parse_key(v);
        else if (k == "KEY_PREV_TRACK") c.key_prev_track = parse_key(v);
        else if (k == "KEY_VOL_UP") c.key_vol_up = parse_key(v);
        else if (k == "KEY_VOL_DOWN") c.key_vol_down = parse_key(v);
        else if (k == "PAD_TOGGLE") c.pad_toggle = parse_pad(v);
        else if (k == "PAD_NEXT" || k == "PAD_NEXT_SOURCE") c.pad_next = parse_pad(v);
        else if (k == "PAD_PREV" || k == "PAD_PREV_SOURCE") c.pad_prev = parse_pad(v);
        else if (k == "PAD_WHEEL_SOURCE") c.pad_wheel_source = parse_pad(v);
        else if (k == "PAD_WHEEL_NEXT_TRACK") c.pad_wheel_next_track = parse_pad(v);
        else if (k == "PAD_WHEEL_PREV_TRACK") c.pad_wheel_prev_track = parse_pad(v);
        else if (k == "SPOTIFY") c.spotify = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_PLAYER") { c.spotify_player = v; for (auto& ch : c.spotify_player) ch = (char)tolower((unsigned char)ch); }
        else if (k == "SPOTIFY_LAUNCH") c.spotify_launch = atoi(v.c_str()) != 0;
#if GTA6CR_APPLE_MUSIC
        else if (k == "APPLE_MUSIC") c.apple_music = atoi(v.c_str()) != 0;
#endif
        else if (k == "APPLE_MUSIC_PLAYER") { c.apple_music_player = v; for (auto& ch : c.apple_music_player) ch = (char)tolower((unsigned char)ch); }
        else if (k == "MUSIC_BOOST") c.music_boost = (float)atof(v.c_str());
        else if (k == "LEVEL_SONGS") c.level_songs = atoi(v.c_str()) != 0;
        else if (k == "LEVEL_TARGET") c.level_target = bounded_setting("level_target", v, c.level_target);
        else if (k == "LEVEL_MODE") c.level_album = upper(v) == "ALBUM";
        else if (k == "WORLD_GENRE") c.world_genre = v;
        else if (k == "WORLD_SHARE") c.world_share = atoi(v.c_str());
        else if (k == "SPOTIFY_BOOST") c.spotify_boost = (float)atof(v.c_str());
        else if (k == "APPLE_MUSIC_LAUNCH") c.apple_music_launch = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_AUTO_DOWNLOAD") c.yt_auto_download = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_AUTO_UPDATE") c.yt_auto_update = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_CACHE_MB") c.yt_cache_mb = atoi(v.c_str());
        else if (k == "PAD_PAUSE") c.pad_pause = parse_pad(v);
        else if (k == "PAD_NEXT_TRACK" || k == "PAD_SKIP") c.pad_next_track = parse_pad(v);
        else if (k == "PAD_PREV_TRACK") c.pad_prev_track = parse_pad(v);
        else if (k == "PAD_VOL_UP") c.pad_vol_up = parse_pad(v);
        else if (k == "PAD_VOL_DOWN") c.pad_vol_down = parse_pad(v);
        else if (k == "PAD_SHUFFLE") c.pad_shuffle = parse_pad(v);
        else if (k == "SCRUB_STEP_SECONDS") c.scrub_step = std::clamp(atoi(v.c_str()), 1, fm::menu::max_seek_step_seconds);
        else if (k == "KEY_SCRUB_FWD") c.key_scrub_fwd = parse_key(v);
        else if (k == "KEY_SCRUB_BACK") c.key_scrub_back = parse_key(v);
        else if (k == "KEY_SHUFFLE") c.key_shuffle = parse_key(v);
        else if (k == "SONG_BAR") c.song_bar = atoi(v.c_str()) != 0;
        else if (k == "BAR_X") c.bar_x = (float)atof(v.c_str());
        else if (k == "BAR_Y") c.bar_y = (float)atof(v.c_str());
        else if (k == "SPEAKER_BAR_X") c.speaker_bar_x = (float)atof(v.c_str());
        else if (k == "SPEAKER_BAR_Y") c.speaker_bar_y = (float)atof(v.c_str());
        else if (k == "BAR_WIDTH") c.bar_w = (float)atof(v.c_str());
        else if (k == "BAR_HEIGHT") c.bar_h = (float)atof(v.c_str());
        else if (k == "BAR_TEXT") c.bar_text = (float)atof(v.c_str());
        else if (k == "WHEEL_VOLUME") c.wheel_volume = atoi(v.c_str()) != 0;
        else if (k == "SHOW_CONTROLS") c.show_controls = atoi(v.c_str()) != 0;
        else if (k == "BUTTON_NAMES") {
            const std::string u = upper(trim(v));
            c.button_names = u == "PLAYSTATION" || u == "PS" ? 1 : u == "XBOX" ? 2 : 0;
        }
        else if (k == "PAD_WHEEL_VOL_UP") c.pad_wheel_vol_up = parse_pad(v);
        else if (k == "PAD_WHEEL_VOL_DOWN") c.pad_wheel_vol_down = parse_pad(v);
        else if (k == "VOLUME_STEP") c.volume_step = std::clamp(atoi(v.c_str()), 1, fm::menu::max_wheel_volume_step);
        else if (k == "GAME_RADIO_VOLUME") c.game_radio_volume = std::clamp(atoi(v.c_str()), 0, 100);
        else if (k == "VOL_BAR_HEIGHT") c.vol_bar_height = (float)atof(v.c_str());
        else if (k == "VOL_BAR_SECONDS") c.vol_bar_seconds = bounded_setting("vol_bar_seconds", v, c.vol_bar_seconds);
        else if (k == "NOW_PLAYING") c.now_playing = std::clamp(atoi(v.c_str()), 0, 2);
        else if (k == "NOW_PLAYING_SECONDS") c.now_playing_seconds = bounded_setting("now_playing_seconds", v, c.now_playing_seconds);
        else if (k == "NOW_PLAYING_X") c.now_playing_x = (float)atof(v.c_str());
        else if (k == "NOW_PLAYING_Y") c.now_playing_y = (float)atof(v.c_str());
        else if (k == "MEDIA_SLIDER") c.media_slider = atoi(v.c_str());
        else if (k == "PLAY_OUTSIDE_CAR") c.play_outside = atoi(v.c_str()) != 0;
        else if (k == "OUTSIDE_RANGE") c.outside_range = bounded_setting("outside_range", v, c.outside_range);
        else if (k == "OUTSIDE_VOLUME") c.outside_volume = (float)atof(v.c_str());
        else if (k == "GAME_SOUND") c.game_sound = atoi(v.c_str()) != 0;
        else if (k == "PLAY_FROM_RADIOS") c.play_from_radios = atoi(v.c_str()) != 0;
        else if (k == "RADIO_RANGE") c.radio_range = bounded_setting("radio_range", v, c.radio_range);
        else if (k == "RADIO_VOLUME") c.radio_volume = (float)atof(v.c_str());
        else if (k == "SPATIAL_SOUND") c.spatial_sound = atoi(v.c_str()) != 0;
        else if (k == "CAR_MUFFLE") c.car_muffle = (float)atof(v.c_str());
        else if (k == "BAR_COLOR") {
            std::string h = v;
            if (!h.empty() && h[0] == '#') h.erase(0, 1);
            uint32_t col = (uint32_t)strtoul(h.c_str(), nullptr, 16);
            if (h.size() <= 6) col = (col << 8) | 0xFF;
            c.bar_color = col;
        }
    });
    // radio.ini files from before 1.3.2 hold the old, smaller bar as numbers: move those (only if
    // unchanged) to the new size, centred at the same place.
    auto same = [](float a, float b) { return std::fabs(a - b) < 0.00005f; };
    if (same(c.bar_x, 0.4490f) && same(c.bar_w, 0.0940f)) { c.bar_x = 0.4350f; c.bar_w = 0.1220f; }
    if (same(c.bar_y, 0.2800f)) c.bar_y = 0.2850f;
    if (same(c.bar_h, 0.0042f)) c.bar_h = 0.0055f;
    if (same(c.bar_text, 0.0190f)) c.bar_text = 0.0250f;
    if (same(c.speaker_bar_x, 0.4490f)) c.speaker_bar_x = 0.4350f;
    return c;
}

Config load_config(const std::wstring& path)
{
    std::string text;
    return read_text(path,text) ? parse_config(text) : Config{};
}

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

const char kDefaultYoutube[] =
    "# GTA6 Custom Radio - YouTube / YouTube Music links\n"
    "#\n"
    "# One link per line: a playlist, an album or a single video. YouTube Music links work too.\n"
    "# Each link is a music source on the Custom station (switch with the source button shown in the\n"
    "# controls box while the radio wheel is open, or Page Down).\n"
    "# You can put a name before a link:\n"
    "#   Chill Mix=https://music.youtube.com/playlist?list=...\n"
    "# Lines starting with # are ignored. Changes count while the game runs: a link you put in is added\n"
    "# and a link you take out leaves Custom, a second or two after you save the file.\n"
    "\n";

// Use a stable identity for maps, but keep original links in the file, UI, and downloader.
static std::string youtube_key(const std::string &url) {
    auto canonical=fm::menu::youtube_identity(url);
    return canonical.empty() ? url : canonical;
}
std::vector<fm::Station> load_youtube(const std::wstring& path, bool* loaded = nullptr)
{
    std::vector<fm::Station> out;
    std::string text;
    const bool ok = read_text(path, text);
    if (loaded) *loaded = ok;
    if (!ok) return out;
    std::unordered_set<std::string> seen;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        const size_t h = line.find("http");
        if (h == std::string::npos) return;
        std::string url = fm::menu::link_url(line.substr(h));
        if (url.empty() || !seen.insert(youtube_key(url)).second) return;
        std::string name = h > 0 ? trim(line.substr(0, h)) : std::string();
        if (!name.empty() && name.back() == '=') name = trim(name.substr(0, name.size() - 1));
        fm::Station s;
        s.name = widen(name);
        s.url = url;
        s.youtube = true;
        out.push_back(std::move(s));
    });
    return out;
}

const char kDefaultPlex[] =
    "# GTA6 Custom Radio - Plex Media Server\n"
    "#\n"
    "# Plays the music on your Plex server on the Custom station. Fill in server= and token= below,\n"
    "# then restart the game.\n"
    "#\n"
    "# server: where Plex is, with its port, e.g. http://192.168.1.20:32400\n"
    "#   (http://127.0.0.1:32400 when Plex runs on this PC).\n"
    "# token: your Plex token. To find it: open Plex in a browser (app.plex.tv), open a song's ... menu >\n"
    "#   Get Info > View XML. The address of the page that opens ends with X-Plex-Token=<your token>.\n"
    "#   Keep it to yourself: it lets anyone use your Plex server.\n"
    "#\n"
    "# Then the music sources, one per line. Each is a source on Custom:\n"
    "#   *          every music playlist on the server (what you get when no line is given)\n"
    "#   library    all the music in your Plex music libraries, shuffled\n"
    "#   Road Trip  a music playlist, by its name\n"
    "#\n"
    "# Songs are downloaded from the server as they come up and kept in cache\\plex, up to cache_mb MB.\n"
    "# Lines starting with # are ignored.\n"
    "\n"
    "server=\n"
    "token=\n"
    "cache_mb=2048\n"
    "\n"
    "*\n";

struct PlexSetup {
    fm::PlexConfig cfg;
    std::vector<std::string> sources;   // playlist names, "library", "*"
    bool on() const { return !cfg.server.empty() && !cfg.token.empty(); }
};

PlexSetup load_plex(const std::wstring& path)
{
    PlexSetup p;
    std::string text;
    if (!read_text(path, text)) return p;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        const size_t eq = line.find('=');
        std::string key = eq == std::string::npos ? std::string() : trim(line.substr(0, eq));
        for (char& c : key) c = (char)tolower((unsigned char)c);
        const std::string val = eq == std::string::npos ? std::string() : trim(line.substr(eq + 1));
        if (key == "server") p.cfg.server = val;
        else if (key == "token") p.cfg.token = val;
        else if (key == "cache_mb") p.cfg.cache_mb = atoi(val.c_str());
        else if (std::find(p.sources.begin(), p.sources.end(), line) == p.sources.end()) p.sources.push_back(line);
    });
    if (p.sources.empty()) p.sources.push_back("*");
    return p;
}

std::vector<fm::Station> load_stations(const std::wstring& path)
{
    std::vector<fm::Station> out;
    std::string text;
    if (!read_text(path, text)) return out;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        // Name=URL  (split at the '=' that precedes "http")
        const size_t h = line.find("=http");
        if (h == std::string::npos) return;
        fm::Station s;
        s.name = widen(trim(line.substr(0, h)));
        s.url = trim(line.substr(h + 1));
        if (!s.name.empty()) out.push_back(std::move(s));
    });
    return out;
}

bool playable_music_name(std::wstring name) {
    for (auto& c : name) c = (wchar_t)towlower(c);
    for (const wchar_t* ext : {L".mp3",L".flac",L".wav",L".ogg",L".mp4",L".m4a",L".aac",L".wma"})
        if (name.size()>wcslen(ext) && name.ends_with(ext)) return true;
    return false;
}

void scan_music(const std::wstring& dir, std::vector<std::wstring>& out, int depth = 0)
{
    if (depth > 6 || out.size() > 20000) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring full = dir + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_music(full, out, depth + 1);
            continue;
        }
        if (playable_music_name(name)) out.push_back(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Remembered between game sessions in state.ini
std::wstring g_state_path;
std::wstring g_data_dir;               // plugins\gta6-custom-radio

// A short message on screen (in the "Source: ..." spot), e.g. about a YouTube link being added.
std::string g_note;
unsigned long long g_note_ms = 0;
fm::menu::Menu g_menu;
std::string key_label(int);
void note(const std::string& text)
{
    if (g_menu.visible()) g_menu.message = text;
    g_note = text;
    g_note_ms = GetTickCount64();
    logf("custom-radio: %s", text.c_str());
}
bool g_last_custom = false;            // the player's last radio choice was Custom
std::string g_saved_source;            // legacy name + position for older profiles
std::string g_saved_id, pending_source;
std::array<std::string,fm::RadioEngine::kMaxStations> source_ids; // game tick owns these
std::string plex_scope, subsonic_scope;   // empty = off

// Persist opaque keys, not network addresses, credentials or link query parameters.
static std::string source_key(const char* prefix, const std::string& value) {
    uint64_t h=14695981039346656037ull;
    for(unsigned char ch:value) { h^=ch; h*=1099511628211ull; }
    return prefix+std::to_string(h);
}
static std::string youtube_id(const std::string& url) { return source_key("yt:", youtube_key(url)); }
static std::string server_list_id(const std::string& scope, const std::string& key) { return scope+source_key("list:",key); }
static std::string plex_id(const std::string& key) { return server_list_id(plex_scope,key); }
static std::string subsonic_id(const std::string& key) { return server_list_id(subsonic_scope,key); }
// A source of a music server that is on: its list may still have to be read.
static bool server_source(const std::string& id) {
    return (!plex_scope.empty() && id.starts_with(plex_scope)) ||
           (!subsonic_scope.empty() && id.starts_with(subsonic_scope));
}

int g_saved_station = -1;              // Custom's source (Local Music / stream index)
bool g_restore_pending = true;         // tune back to Custom after a load
double g_restore_wait = 0.0;

void save_state()
{
    if (g_state_path.empty()) return;
    if (FILE* f = _wfopen(g_state_path.c_str(), L"wb")) {
        if(!g_saved_id.empty()) fprintf(f,"custom_source_id=%s\n",g_saved_id.c_str());
        fprintf(f, "; GTA6 Custom Radio state (written by the plugin)\nlast_custom=%d\ncustom_station=%d\ncustom_source=%s\n",
                g_last_custom ? 1 : 0, g_saved_station, g_saved_source.c_str());
        fclose(f);
    }
}

void load_state()
{
    std::string text;
    if (!read_text(g_state_path, text)) return;
    for_each_line(text, [](const std::string& raw) {
        const std::string line = trim(raw);
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == ';') return;
        const std::string k = upper(trim(line.substr(0, eq)));
        const int v = atoi(line.c_str() + eq + 1);
        if (k == "LAST_CUSTOM") g_last_custom = v != 0;
        else if (k == "CUSTOM_SOURCE_ID") g_saved_id=trim(line.substr(eq+1));
        else if (k == "CUSTOM_SOURCE") g_saved_source = trim(line.substr(eq + 1));
        else if (k == "CUSTOM_STATION") g_saved_station = v;
    });
}

// ---- input -------------------------------------------------------------------------------
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetStateFn g_xinput = nullptr;

bool game_focused()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

struct EdgeKeys {
    bool prev[256] = {};
    bool pressed(int vk, bool focused)
    {
        if (vk <= 0 || vk > 255) return false;
        const bool down = focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
        const bool e = down && !prev[vk];
        prev[vk] = down;
        return e;
    }
};

WORD g_pad_prev = 0;
WORD g_pad_now = 0;
BYTE g_lt = 0, g_rt = 0;
bool g_custom_live = false;            // in a vehicle, radio on, Custom tuned (last tick)
bool g_game_sound = false;             // Custom goes through the game's own sound engine
double g_music_only_timer = 0.0;       // seconds until Custom is set to songs only again
int g_game_sound_tries = 0;            // game-sound hookup retries left
double g_game_sound_retry = 1.0;
std::wstring g_dir;                    // the plugin's data folder
bool g_custom_here = false;            // Custom tuned near you, playing or paused (last tick)
bool g_custom_speaker_near = false;    // a radio object within hearing range is on and tuned to Custom
constexpr float kSpeakerHearing = 40.0f;   // metres: about where the game's own speaker sound fades out
int g_song_state = 0;                  // progress bar: 0 = not set up, 1 = running, 2 = unavailable
bool g_bar_show_last = false;

unsigned long long g_source_ms = 0;    // when the music source was switched (shown on screen briefly)
// "Now playing" card: the song after a skip (or every song with now_playing=2).
unsigned long long g_np_skip_ms = 0;   // when you last skipped (0 = not waiting for the next song)
unsigned long long g_np_card_ms = 0;   // when the card was started
unsigned g_np_seq = 0;
std::string g_np_title, g_np_artist;
unsigned long long g_np_radio_ms = 0;  // the car radio was just turned on: card for its song (0 = not waiting)
uint32_t g_np_station = 0;             // the station the card last followed (0 = none yet)
unsigned long long g_np_src_ms = 0;    // Custom's music source was just switched: card for its song
unsigned g_np_src_seq = 0;             // the song text's change counter at that moment

// At most 48 characters (UTF-8), "..." when cut.
std::string np_cut(std::string t)
{
    size_t chars = 0, i = 0;
    for (; i < t.size(); ++i) {
        if (((unsigned char)t[i] & 0xC0) == 0x80) continue;
        if (chars == 48) break;
        ++chars;
    }
    if (i < t.size()) { t.resize(i); while (!t.empty() && t.back() == ' ') t.pop_back(); t += "..."; }
    return t;
}
vise::NativeHandle g_custom_veh{};     // the car Custom was playing in (kept after getting out)
bool g_outside_last = false;
int g_outside_kind = 0;                 // 0 = none, 1 = the car (from outside), 2 = a radio object
double g_radio_scan = 0.0;              // seconds until the radio objects are checked again
bool g_radio_found = false;             // a radio object near you plays Custom
vise::Vec3 g_radio_pos{};
float g_radio_dist = 0.0f;
double g_spatial_log = 0.0;
double g_outside_grace = 0.0;
int g_game_vol = -1;                   // game stations' volume 0..100 (-1 = not loaded yet)
int g_game_vol_applied = -1;           // last value set on g_game_vol_veh
vise::NativeHandle g_game_vol_veh{};
double g_game_vol_timer = 0.0;
unsigned long long g_vol_ms = 0;       // last volume change (for the volume bar)
int g_vol_shown = 0;                   // value the volume bar shows
int g_vol_dir = 0;                     // D-pad held: +1 / -1
double g_vol_repeat = 0.0;
int g_radio_on_last = -1;

bool g_pad_sony = false, g_pad_xinput = false;   // controllers seen in the last poll
uint16_t g_pad_direct = 0;   // buttons only this plugin reads (PlayStation / SDL pads), not XInput
struct PadPromptFamily {
    WORD prev_sony=0, prev_xbox=0, pending_mirror=0;
    bool xbox=false;
    void update(WORD sony,WORD xb,bool has_sony,bool has_xbox) {
        const WORD sony_edge=sony & ~prev_sony, xbox_edge=xb & ~prev_xbox;
        // A mapper can lag the native report by one poll. Match only an unpaired edge,
        // never the whole held state: a different button or a later press still takes over.
        if (has_sony!=has_xbox) xbox=has_xbox;
        else if (xbox_edge & ~(sony_edge|pending_mirror)) xbox=true;
        else if (sony_edge) xbox=false;
        pending_mirror=has_sony && has_xbox ? (sony_edge & ~xbox_edge) : 0;
        prev_sony=sony;
        prev_xbox=xb;
    }
} g_pad_prompts;

// ---- controllers through the runner's SDL3 (Larp 1.3+) -------------------------------------
// Larp 1.3 reads controllers with SDL3, and inside the game XInput then reports none. The runner's
// SDL3.dll is already loaded and has the pads open: their state is read with SDL's own getters (no hook,
// nothing opened or changed), the way other mods do on Larp.
struct SdlPads {
    using GetGamepadsFn = uint32_t* (__cdecl*)(int*);
    using FromIdFn = void* (__cdecl*)(uint32_t);
    using ButtonFn = bool (__cdecl*)(void*, int);
    using AxisFn = int16_t (__cdecl*)(void*, int);
    using TypeFn = int (__cdecl*)(void*);
    using FreeFn = void (__cdecl*)(void*);
    GetGamepadsFn get_gamepads = nullptr;
    FromIdFn from_id = nullptr;
    ButtonFn button = nullptr;
    AxisFn axis = nullptr;
    TypeFn type = nullptr, real_type = nullptr;
    static bool sony_family(int real,int mapped) {
        // Xbox 360/One and PS3/4/5 are known physical types. Fall back on mappings
        // only when SDL does not recognize the real family (e.g. generic pads).
        const int effective=real>=2 && real<=6 ? real : mapped;
        return effective>=4 && effective<=6;
    }
    FreeFn sdl_free = nullptr;
    bool tried = false, ok = false, told = false, ids_ready = false;
    std::vector<uint32_t> ids;
    unsigned long long ids_at = 0;

    void init()
    {
        tried = true;
        HMODULE m = GetModuleHandleW(L"SDL3.dll");
        if (!m) return;
        get_gamepads = reinterpret_cast<GetGamepadsFn>(GetProcAddress(m, "SDL_GetGamepads"));
        from_id = reinterpret_cast<FromIdFn>(GetProcAddress(m, "SDL_GetGamepadFromID"));
        button = reinterpret_cast<ButtonFn>(GetProcAddress(m, "SDL_GetGamepadButton"));
        axis = reinterpret_cast<AxisFn>(GetProcAddress(m, "SDL_GetGamepadAxis"));
        type = reinterpret_cast<TypeFn>(GetProcAddress(m, "SDL_GetGamepadType"));
        real_type = reinterpret_cast<TypeFn>(GetProcAddress(m, "SDL_GetRealGamepadType"));
        sdl_free = reinterpret_cast<FreeFn>(GetProcAddress(m, "SDL_free"));
        ok = get_gamepads && from_id && button && axis && sdl_free;
    }

    // Buttons (XInput bits), triggers 0-255; *sony = a PlayStation pad. False when there's no SDL pad.
    bool read(uint16_t& sony_buttons,uint16_t& xbox_buttons,uint8_t* lt,uint8_t* rt,bool& sony,bool& xbox)
    {
        if (!tried || (!ok && GetTickCount64() - ids_at > 5000)) {   // SDL3 may load after the plugin
            ids_at = GetTickCount64();
            init();
        }
        if (!ok) return false;
        const unsigned long long now = GetTickCount64();
        if (!ids_ready || now - ids_at >= 500) {
            ids_ready = true;
            ids_at = now;
            ids.clear();
            int n = 0;
            if (uint32_t* list = get_gamepads(&n)) {
                ids.assign(list, list + std::max(0, n));
                sdl_free(list);
            }
        }
        bool any = false;
        // SDL_GamepadButton: south, east, west, north, back, guide, start, left stick, right stick,
        // left shoulder, right shoulder, d-pad up, down, left, right. Positions, so Cross = A on both pads.
        static const uint16_t kMap[15] = {XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
                                          XINPUT_GAMEPAD_BACK, 0, XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_LEFT_THUMB,
                                          XINPUT_GAMEPAD_RIGHT_THUMB, XINPUT_GAMEPAD_LEFT_SHOULDER,
                                          XINPUT_GAMEPAD_RIGHT_SHOULDER, XINPUT_GAMEPAD_DPAD_UP,
                                          XINPUT_GAMEPAD_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT};
        for (uint32_t id : ids) {
            void* pad = from_id(id);   // only pads the runner has open; never opens one itself
            if (!pad) continue;
            any = true;
            // SDL_GamepadType: 4 = PS3, 5 = PS4, 6 = PS5.
            const int real=real_type ? real_type(pad) : 0;
            const bool ps=sony_family(real,type ? type(pad) : 0);
            if (ps) sony=true; else xbox=true;
            auto &buttons=ps ? sony_buttons : xbox_buttons;
            for (int i=0;i<15;++i)
                if (kMap[i] && button(pad,i)) buttons|=kMap[i];
            *lt = std::max<uint8_t>(*lt, (uint8_t)(std::max<int>(0, axis(pad, 4)) * 255 / 32767));
            *rt = std::max<uint8_t>(*rt, (uint8_t)(std::max<int>(0, axis(pad, 5)) * 255 / 32767));
        }
        if (any && !told) {
            told = true;
            logf("controller: reading %zu controller(s) through the runner's SDL3", ids.size());
        }
        return any;
    }
};
SdlPads g_sdl_pads;

void poll_pad()
{
    g_pad_prev = g_pad_now;
    g_pad_now = 0;
    g_lt = g_rt = 0;
    uint16_t b=0, xb=0;
    uint8_t lt = 0, rt = 0;
    g_pad_sony = fm::ds_pad_state(&b, &lt, &rt);
    g_pad_xinput = false;
    // Every connected XInput controller counts: a virtual one (vise-mnk, bundled with VISE) in the first
    // slot would otherwise hide the real one.
    for (DWORD i = 0; g_xinput && i < 4; ++i) {
        XINPUT_STATE st{};
        if (g_xinput(i, &st) == ERROR_SUCCESS) {
            g_pad_xinput = true;
            xb |= st.Gamepad.wButtons;
            g_lt = std::max(g_lt, st.Gamepad.bLeftTrigger);
            g_rt = std::max(g_rt, st.Gamepad.bRightTrigger);
        }
    }
    // The PlayStation controller read directly counts too, even when an Xbox-style controller is there.
    // Under DSX / DS4Windows the same press arrives from both and simply sets the same button.
    if (g_pad_sony) {
        g_lt = std::max(g_lt, lt);
        g_rt = std::max(g_rt, rt);
    }
    // Controllers the runner reads with SDL3 (Larp 1.3+), where XInput sees none.
    uint8_t slt=0,srt=0;
    if (g_sdl_pads.read(b,xb,&slt,&srt,g_pad_sony,g_pad_xinput)) {
        g_lt=std::max(g_lt,slt);
        g_rt=std::max(g_rt,srt);
    }
    g_pad_now=b|xb;
    g_pad_direct=b&~xb;
    g_pad_prompts.update(b,xb,g_pad_sony,g_pad_xinput);
}

bool pad_combo(WORD combo)
{
    if (!combo) return false;
    return (g_pad_now & combo) == combo && (g_pad_prev & combo) != combo;
}

// ---- state ---------------------------------------------------------------------------------
Config g_cfg;
// The wheel opener belongs to the game. A binding of UP fires on a fresh
// press with or without LEFT held. Do not use the HUD's longer fade timeout
// for input. Poll even when the legend, song bar and wheel volume are off.
static bool playback_input_allowed(bool focused,bool paused,bool menu) {
    return focused && !paused && !menu;
}
// On return, sample the edges once without acting on keys pressed in other
// apps or a menu. Repeating pad actions also need a release, not just an edge.
struct PlaybackGate {
    bool enabled=false;
    WORD blocked=0;
    bool sample(bool allow,WORD pad) {
        const bool ready=enabled && allow;
        enabled=allow;
        blocked=ready ? WORD(blocked & pad) : pad;
        return ready;
    }
};
static bool wheel_input_open(bool custom_wheel,uint64_t seen,uint64_t now) {
    return custom_wheel && seen && now>=seen && now-seen<120;
}

#include "wheel_keys.inc"
#include "hud_corners.inc"

// Radio metadata can arrive before the HUD opens and can stop updating
// while a speaker is still open. Use the HUD for the transition boundaries,
// not to grant radio input. Retain the query-only path on unknown layouts.
struct WheelSession {
    static constexpr uint64_t input_ms=80, car_timeout_ms=120, speaker_timeout_ms=400;
    uint64_t first=0,last=0;
    bool speaker=false,visible=false,speaker_hud=false;
    fm::WheelFade fade;

    bool close(uint64_t when,uint64_t now){
        fade.end(when);
        if(!visible || fade.sample(now)<=0)*this={};
        return false;
    }
    bool update(bool allowed,bool car,bool held,uint64_t seen,uint64_t now,
                fm::WheelHud hud=fm::WheelHud::unknown){
        if(!allowed || !seen || seen>now){
            *this={};
            return false;
        }
        const uint64_t timeout=car ? car_timeout_ms : speaker_timeout_ms;
        const uint64_t age=now-seen;
        if(first && (speaker==car || seen<last))*this={};
        // Pressing the opener can precede the game's hold threshold. Do not
        // start the car clock until the screen is actually shown. Keep the
        // physical release edge even if the HUD outlives the button press.
        if(car && (!held || hud==fm::WheelHud::hidden))return close(now,now);

        // Some speaker screens supply song lines before quick-select appears.
        // Preserve that entry. A confirmed shown -> hidden edge, however,
        // outranks lingering song requests and the dropout timer.
        if(car)speaker_hud=false;
        if(speaker_hud && (hud==fm::WheelHud::hidden ||
            (hud==fm::WheelHud::unknown && (fade.exiting || !first)))){
            close(now,now);
            // Do not reopen on the tail of the same metadata burst, even
            // if a late request arrives on the last frame of the fade.
            speaker_hud=first || age<input_ms;
            return false;
        }
        if(age>=timeout)return close(seen+timeout,now);
        if(first && seen-last>=timeout && !fade.exiting)*this={};
        const bool fresh=age<input_ms;
        if(!first || fade.exiting){
            if(!fresh){
                if(fade.exiting)close(now,now);
                return false;
            }
            // Anchor to first evidence, not to the frame that confirms it.
            // Never backdate a car opening to a background metadata lookup.
            fade.begin(car || fade.exiting ? now : seen);
            first=seen;
            speaker=!car;
        }
        if(speaker && hud==fm::WheelHud::shown)speaker_hud=true;
        last=seen;
        // A speaker signal already identifies the Custom song-line request.
        // Waiting for its next update could miss the entire native ramp.
        if(speaker || seen!=first)visible=true;
        return fresh;
    }
};

static int track_step(bool next,bool previous,bool custom_wheel,uint64_t seen,uint64_t now) {
    if(wheel_input_open(custom_wheel,seen,now)) {
        constexpr WORD shoulders=XINPUT_GAMEPAD_LEFT_SHOULDER|XINPUT_GAMEPAD_RIGHT_SHOULDER;
        auto pressed=[&](WORD chord) {
            return pad_combo(chord) && (g_pad_now & shoulders & ~chord)==0;
        };
        next=next || pressed(g_cfg.pad_wheel_next_track);
        previous=previous || pressed(g_cfg.pad_wheel_prev_track);
    }
    // An overlapping anytime shortcut must never advance two songs.
    return int(next)-int(previous);
}
// Both triggers are also driving controls. Ignore each input that was
// already down before the wheel opened until that input is released.
struct WheelSeek {
    unsigned blocked=0;
    int direction=0;
    uint64_t repeat_at=0, last_seen=0;

    int poll(bool eligible,uint64_t seen,uint64_t now,BYTE lt,BYTE rt,
             bool key_forward,bool key_back,int seconds) {
        constexpr unsigned right=1,left=2,forward=4,back=8;
        const unsigned down=(rt>30?right:0) | (lt>30?left:0) |
                            (key_forward?forward:0) | (key_back?back:0);
        const bool fresh=seen!=last_seen;
        last_seen=seen;
        if(!wheel_input_open(eligible,seen,now)){
            blocked=down;
            direction=0;
            return 0;
        }
        blocked&=down;
        const auto pressed=down & ~blocked;
        const int dir=int(bool(pressed & (right|forward)))-int(bool(pressed & (left|back)));
        if(!dir){direction=0;return 0;}
        // Never start or repeat on the HUD's last cached frame after closing.
        if(!fresh || (dir==direction && now<repeat_at))return 0;
        direction=dir;
        repeat_at=now+250;
        const bool full=((pressed & right) && rt>200) || ((pressed & left) && lt>200);
        return dir*(full?std::clamp(seconds,1,fm::menu::max_seek_step_seconds):1);
    }
};
// A speaker issues fewer song queries than a vehicle. Allow a current HUD
// sample to bridge a query gap only for an already confirmed Custom speaker.
// Neither a nearby radio nor quick-select alone is permission to seek.
static uint64_t seek_sample(const WheelSession& session,bool car,bool menu_open,bool custom,
                            fm::WheelHud hud,uint64_t seen,uint64_t now){
    if(car)return menu_open && custom ? seen : 0;
    if(!seen || now<seen || session.fade.exiting)return 0;
    if(session.visible && session.speaker && session.speaker_hud &&
       hud==fm::WheelHud::shown && now-seen<WheelSession::speaker_timeout_ms)return now;
    return menu_open ? seen : 0;
}
WheelSeek wheel_seek;
fm::RadioEngine g_engine;

// Prefer provider identity. Older state files have only a name and index; keep
// the indexed match when two sources have the same name, never the last match.
static int initial_source(const std::vector<fm::Station>& stations, bool wait_servers) {
    pending_source.clear();
    const int n=int(stations.size());
    const bool in_range=g_saved_station>=0 && g_saved_station<n;
    if(!g_saved_id.empty()){
        for(int i=0;i<n;++i) if(source_ids[i]==g_saved_id) return i;
        if((wait_servers && server_source(g_saved_id)) || g_saved_id=="local")
            pending_source=g_saved_id;
    } else {
        if(g_saved_source.empty() && !in_range)return 0;
        if(in_range && (g_saved_source.empty() || narrow(stations[g_saved_station].name)==g_saved_source))
            return g_saved_station;
        for(int i=0;i<n;++i)
            if(!g_saved_source.empty() && narrow(stations[i].name)==g_saved_source)return i;
        if(wait_servers && !g_saved_source.empty())pending_source="legacy:"+g_saved_source;
        else if(in_range)return g_saved_station;
    }
    // A missing playlist should not implicitly choose an external app.
    for(int i=0;i<n;++i) if(!stations[i].media)return i;
    return 0;
}
static void remember_source(){
    pending_source.clear(); // an explicit switch always wins over delayed discovery
    g_saved_station=g_engine.station_index();
    g_saved_source=narrow(g_engine.station_name(g_saved_station));
    g_saved_id=source_ids[g_saved_station];
    if(g_saved_id.empty() && g_saved_source=="Local Music")g_saved_id="local";
    save_state();
}
// Observing a speaker label or restoring a source is not playback intent.
static void request_selected_player(bool explicit_request) {
    if (!explicit_request || !g_engine.request_media()) return;
    // A removed local library or a delayed playlist may have left an app as
    // the only source. Explicitly tuning it supersedes the pending choice.
    if (!pending_source.empty()) remember_source();
}
static void source_arrived(int i,const std::string& id) {
    if(i<0 || i>=int(source_ids.size()))return;
    source_ids[i]=id;
    if(!pending_source.empty()){
        if(pending_source!=id && pending_source!="legacy:"+narrow(g_engine.station_name(i)))return;
        if(g_engine.select_station(i))remember_source();
    } else if(i==g_engine.station_index() && g_saved_id!=id) {
        // A named Plex or Subsonic entry was resolved to its permanent server playlist key.
        remember_source();
    }
}

// ---- music folder watch: songs added to or removed from music\ are picked up without a restart ----
std::thread g_watch;
HANDLE g_watch_quit = nullptr;

// False while another program still has the file open for writing (a copy or download in progress).
bool file_ready(const std::wstring& p)
{
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_SHARING_VIOLATION;
    CloseHandle(h);
    return true;
}

std::atomic<bool> g_local_songs{false};   // the music folder has songs (set by watch_music)
bool g_has_local = false;                 // Custom has a Local Music source

void watch_music(std::wstring dir, std::vector<std::wstring> known)
{
    HANDLE ch = FindFirstChangeNotificationW(dir.c_str(), TRUE,
                                             FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                                 FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
    if (ch == INVALID_HANDLE_VALUE) {
        logf("custom-radio: can't watch the music folder; songs added now need a restart");
        return;
    }
    DWORD timeout = 0; // scan after subscribing: the startup list predates the notification handle
    for (;;) {
        HANDLE hs[2] = {g_watch_quit, ch};
        const DWORD w = WaitForMultipleObjects(2, hs, FALSE, timeout);
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_OBJECT_0 + 1) {   // something changed: wait until it's quiet for 2 s
            timeout = 2000;
            if (!FindNextChangeNotification(ch)) break;
            continue;
        }
        if (w != WAIT_TIMEOUT) break;
        std::vector<std::wstring> files;
        scan_music(dir, files);
        const std::unordered_set<std::wstring> had(known.begin(), known.end());
        std::vector<std::wstring> ready;
        bool busy = false;
        for (auto& f : files) {
            if (had.count(f) || file_ready(f)) ready.push_back(std::move(f));
            else busy = true;   // still being copied: look again in 2 s
        }
        timeout = busy ? 2000 : INFINITE;
        if (ready != known) {
            std::vector<std::wstring> added;
            for (const auto& f : ready)
                if (!had.count(f)) added.push_back(f);
            known = ready;
            fm::level_add_files(added);   // measured in the background before they come up
            if (!known.empty()) g_local_songs = true;
            g_engine.set_files(std::move(ready));
        }
    }
    FindCloseChangeNotification(ch);
}

// "RB + A", "D-pad Left", ... for the controls box.
// Which names the screen uses: the setting, or the controller in use (a PlayStation controller read
// directly wins, also under DSX; otherwise an Xbox-style controller means Xbox names).
bool xbox_names()
{
    if (g_cfg.button_names == 1) return false;
    if (g_cfg.button_names == 2) return true;
    return g_pad_prompts.xbox;
}

std::string pad_name(WORD w)
{
    struct Name { WORD bit; const char* ps; const char* xb; };
    static const Name kNames[] = {
        {XINPUT_GAMEPAD_LEFT_SHOULDER, "L1", "LB"},       {XINPUT_GAMEPAD_RIGHT_SHOULDER, "R1", "RB"},
        {XINPUT_GAMEPAD_BACK, "Create", "View"},          {XINPUT_GAMEPAD_START, "Options", "Menu"},
        {XINPUT_GAMEPAD_LEFT_THUMB, "L3", "LS"},          {XINPUT_GAMEPAD_RIGHT_THUMB, "R3", "RS"},
        {XINPUT_GAMEPAD_DPAD_UP, "D-pad Up", "D-pad Up"}, {XINPUT_GAMEPAD_DPAD_DOWN, "D-pad Down", "D-pad Down"},
        {XINPUT_GAMEPAD_DPAD_LEFT, "D-pad Left", "D-pad Left"}, {XINPUT_GAMEPAD_DPAD_RIGHT, "D-pad Right", "D-pad Right"},
        {XINPUT_GAMEPAD_A, "Cross", "A"}, {XINPUT_GAMEPAD_B, "Circle", "B"},
        {XINPUT_GAMEPAD_X, "Square", "X"}, {XINPUT_GAMEPAD_Y, "Triangle", "Y"},
    };
    const bool xb = xbox_names();
    std::string out;
    for (auto& n : kNames)
        if (w & n.bit) out += (out.empty() ? "" : " + ") + std::string(xb ? n.xb : n.ps);
    return out;
}

// Use the actual active bindings; the renderer chooses the corresponding glyphs.
std::vector<fm::ControlHint> controls_list(bool in_car_custom, bool speaker = false, int sources = g_engine.visible_count())
{
    const bool custom=in_car_custom || speaker;
    std::vector<fm::ControlHint> c;
    auto bind=[&](const char* action,int key,std::string buttons){
        if(key>0 || !buttons.empty())c.push_back({action,key>0?key_label(key):"",std::move(buttons)});
    };
    auto either=[](WORD a,WORD b){
        auto names=pad_name(a);
        if(b && b!=a)names+=(names.empty()?"":" / ")+pad_name(b);
        return names;
    };
    if(custom){
        bind("Play / pause",g_cfg.key_pause,pad_name(g_cfg.pad_pause));
        bind("Next song",g_cfg.key_next_track,either(g_cfg.pad_wheel_next_track,g_cfg.pad_next_track));
        bind("Previous song",g_cfg.key_prev_track,either(g_cfg.pad_wheel_prev_track,g_cfg.pad_prev_track));
        bind("Seek forward",g_cfg.key_scrub_fwd,xbox_names()?"RT":"R2");
        bind("Seek back",g_cfg.key_scrub_back,xbox_names()?"LT":"L2");
    }
    const bool wheel=g_cfg.wheel_volume;
    bind("Volume up",custom?g_cfg.key_vol_up:0,either(wheel?g_cfg.pad_wheel_vol_up:0,custom?g_cfg.pad_vol_up:0));
    bind("Volume down",custom?g_cfg.key_vol_down:0,either(wheel?g_cfg.pad_wheel_vol_down:0,custom?g_cfg.pad_vol_down:0));
    if(custom && sources>1){
        bind("Next source",g_cfg.key_next,either(g_cfg.pad_wheel_source,g_cfg.pad_next));
        bind("Previous source",g_cfg.key_prev,pad_name(g_cfg.pad_prev));
    }
    if(custom)bind("Toggle shuffle",g_cfg.key_shuffle,pad_name(g_cfg.pad_shuffle));
    if(!g_cfg.radio_off_mode)bind("Toggle Custom Radio",g_cfg.key_toggle,pad_name(g_cfg.pad_toggle));
    return c;
}
bool g_engine_started = false;
vise_handle_t g_tick{};
bool g_tick_registered = false;
EdgeKeys g_keys;

bool g_custom_on = false;              // hotkey mode toggle
bool g_user_paused = false;            // pause/play button

// Your pause holds until you press play, switch the music source or turn the radio back on:
// those mean you want to hear Custom again (it stayed silent before).
void resume_after_pause(const char* why)
{
    if (!g_user_paused) return;
    g_user_paused = false;
    logf("custom-radio: playing (%s)", why);
}
bool g_game_paused = false;            // pause menu (game timer stopped)
int32_t g_last_game_timer = 0;
double g_timer_still = 0.0;            // real seconds the game timer has not moved
int g_wheel_fails = 0;
int g_text_state = 0;                  // 0 = hook not installed, 1 = waiting for template, 2 = done
int g_text_tries = 0;
unsigned g_song_seq = 0;               // engine now-playing version last put on the wheel
bool g_song_logged = false;

// Cuts text to song_max_chars characters (UTF-8 aware), ending in "...".
std::string cut_text(std::string s)
{
    if (g_cfg.song_max_chars > 0) {
        size_t chars = 0, i = 0;
        for (; i < s.size(); ++i) {
            if (((unsigned char)s[i] & 0xC0) == 0x80) continue;   // UTF-8 continuation byte
            if (chars == (size_t)g_cfg.song_max_chars) break;
            ++chars;
        }
        if (i < s.size()) {
            s.resize(i);
            while (!s.empty() && s.back() == ' ') s.pop_back();
            s += "...";
        }
    }
    return s;
}

void replace_all(std::string& s, const std::string& from, const std::string& to)
{
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
}

// Custom's wheel label from wheel_text: {station}, {title}, {artist}, {song}.
std::string wheel_label(const fm::NowPlaying& np)
{
    const std::string name = g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
    if (np.text.empty() || g_cfg.wheel_text.empty()) return name;
    std::string out = g_cfg.wheel_text;
    replace_all(out, "{station}", name);
    replace_all(out, "{title}", cut_text(np.title));
    replace_all(out, "{artist}", cut_text(np.artist));
    replace_all(out, "{song}", cut_text(np.text));
    // A file without an artist leaves a separator or line break dangling at the end: drop it.
    for (bool changed = true; changed;) {
        changed = false;
        while (!out.empty() && (out.back() == ' ' || out.back() == '|' || out.back() == '-')) { out.pop_back(); changed = true; }
        if (out.size() >= 3 && out.compare(out.size() - 3, 3, "~n~") == 0) { out.resize(out.size() - 3); changed = true; }
    }
    return out.empty() ? name : out;
}
constexpr uint32_t kTemplateLabel = 0xFD094486u;   // a real label, only read as a model
double g_wheel_retry = 0.0;
bool g_active = false;                 // Custom audio currently playing
vise::NativeHandle g_muted_veh{};      // vehicle whose radio we silenced
double g_mute_timer = 0.0;
uint32_t g_last_station_hash = 0xFFFFFFFFu;
bool g_logged_mute_result = false;

constexpr uint32_t kRadioOffHash = 0x077E9145u;   // joaat("OFF"), per VISE RE docs

bool same(const vise::NativeHandle& a, const vise::NativeHandle& b) { return a.lo == b.lo && a.hi == b.hi; }

void set_vehicle_radio_volume(const vise::game::NativeInvoker& inv, const vise::NativeHandle& veh, float v)
{
    if (!veh.valid()) return;
    // 3rd argument false: the override is owned like a script's (true used a global owner id
    // and had no audible effect on the game stations).
    const auto r = inv.try_call<bool>(N::AUDIO::_SET_ENTITY_RADIO_VOLUME, veh, v, false);
    static float last = -1.f;
    if (!g_logged_mute_result || v != last) {
        last = v;
        logf("custom-radio: _SET_ENTITY_RADIO_VOLUME(%.1f) -> %s", v, r.has_value() ? (*r ? "true" : "false") : "call failed");
        g_logged_mute_result = true;
    }
}

// ---- YouTube links: youtube.txt, also edited while the game runs ----------------------------------
std::vector<std::string> g_yt_known;   // links on Custom (in youtube.txt)
struct YtAdded {
    std::string url, name;
    std::vector<fm::YtTrack> tracks;
    unsigned long long ticket = 0;
};
std::unordered_set<std::string> g_yt_failed; // tick-owned: resolution failed before an engine slot existed
unsigned long long g_yt_ticket = 0;
std::map<std::string, unsigned long long> g_yt_tickets;
std::map<std::string, int> g_yt_station;   // link -> its source on Custom (also once taken off)
unsigned long long g_yt_txt_time = 0;      // youtube.txt's last write time, to see edits
unsigned long long g_yt_txt_check = 0;

unsigned long long file_time(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return (unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime;
}
std::mutex g_yt_added_mu;
std::vector<YtAdded> g_yt_added;       // read by the YouTube thread, added to Custom on the next tick
int g_yt_reading = 0;                  // links being read

static int g_spotify_station = -1; // tick-owned, retained when hidden; never identify by display name
// Library sources cannot occupy the dedicated Spotify slot or the Local Music fallback.
static size_t library_slot_limit() {
    return fm::RadioEngine::kMaxStations-(g_spotify_station<0 ? 1 : 0)-(g_has_local ? 0 : 1);
}
bool can_add_nonlocal_source()
{
    return g_engine.station_count() < library_slot_limit();
}

fm::YtConfig yt_config()
{
    fm::YtConfig yc;
    yc.dir = g_data_dir;
    yc.auto_download = g_cfg.yt_auto_download;
    yc.auto_update = g_cfg.yt_auto_update;
    yc.cache_mb = g_cfg.yt_cache_mb;
    return yc;
}

static std::string youtube_status(const std::string &key) {
    if (g_yt_tickets.count(key)) return "Checking";
    if (g_yt_failed.count(key)) return "Failed";
    if (auto it=g_yt_station.find(key);it!=g_yt_station.end()) {
        if (g_engine.station_off(it->second)) return "Checking";
        switch(g_engine.track_list_state(it->second)) {
        case 1: return "Ready"; case 2: return "Failed"; default: return "Checking";
        }
    }
    return can_add_nonlocal_source() ? "Checking" : "No free slot";
}
static void queue_youtube_read(const fm::Station &s,bool retry_tools=false) {
    const auto key=youtube_key(s.url);
    if (g_yt_tickets.count(key)) return;
    if (!fm::yt_started()) fm::yt_start(&logf,yt_config(),{},[](int,std::vector<fm::YtTrack>){});
    ++g_yt_reading;
    const auto ticket=g_yt_tickets[key]=++g_yt_ticket;
    const auto given=narrow(s.name);
    fm::yt_add(s.url,[key,given,ticket](std::vector<fm::YtTrack> tracks,std::string name) {
        std::lock_guard<std::mutex> lk(g_yt_added_mu);
        g_yt_added.push_back({key,given.empty() ? std::move(name) : given,std::move(tracks),ticket});
    },retry_tools);
}
// On the game tick: links read since the last tick become music sources.
void take_added_youtube()
{
    std::vector<YtAdded> done;
    {
        std::lock_guard<std::mutex> lk(g_yt_added_mu);
        done.swap(g_yt_added);
    }
    for (auto& a : done) {
        --g_yt_reading;
        const auto request = g_yt_tickets.find(a.url);
        if (request == g_yt_tickets.end() || request->second != a.ticket) continue;
        g_yt_tickets.erase(request);
        if (a.tracks.empty()) {
            g_yt_failed.insert(a.url);
            note("That YouTube link didn't work (private, removed, or not a video / playlist)");
            continue;
        }
        g_yt_failed.erase(a.url);
        if (auto it=g_yt_station.find(a.url);it!=g_yt_station.end()) {
            g_engine.set_tracks(it->second,std::move(a.tracks)); // retry of a failed startup source
            continue;
        }
        fm::Station s;
        s.name = widen(a.name.empty() ? "YouTube " + std::to_string(g_yt_known.size()) : a.name);
        s.url = a.url;
        s.youtube = true;
        const int i = can_add_nonlocal_source() ? g_engine.add_station(s) : -1;
        if (i < 0) {
            note("Saved in youtube.txt. Restart after removing unused sources to free a slot.");
            continue;
        }
        const size_t n = a.tracks.size();
        source_ids[i]=youtube_id(a.url);
        g_yt_station[a.url] = i;
        g_engine.set_tracks(i, std::move(a.tracks));
        note("Added to Custom: " + narrow(s.name) + " (" + std::to_string(n) + (n == 1 ? " song)" : " songs)"));
    }
}

// youtube.txt edited while the game runs: a link taken out takes its source off Custom, a link put in
// is read and added (a link taken off earlier comes back as it was).
bool reload_youtube_txt()
{
    const std::wstring path = g_data_dir + L"\\youtube.txt";
    bool loaded = false;
    std::vector<fm::Station> list = load_youtube(path, &loaded);
    if (!loaded) return false; // a temporary sharing failure is not an empty list
    const int previously_playing = g_engine.station_index();
    std::vector<std::string> now;
    for (const auto& s : list) now.push_back(youtube_key(s.url));
    for (size_t k = 0; k < g_yt_known.size();) {
        const std::string url = g_yt_known[k];
        if (std::find(now.begin(), now.end(), url) != now.end()) { ++k; continue; }
        g_yt_tickets.erase(url);
        g_yt_failed.erase(url);
        g_yt_known.erase(g_yt_known.begin() + k);
        if (const auto it = g_yt_station.find(url); it != g_yt_station.end()) {
            if (!g_has_local && !g_engine.station_off(it->second) && g_engine.visible_count() == 1)
                g_has_local = g_engine.add_station({L"Local Music", ""}) >= 0;
            const std::string name = narrow(g_engine.station_name(it->second));
            g_engine.set_station_off(it->second, true);
            note("Removed from Custom: " + name);
            logf("youtube: '%s' was taken out of youtube.txt, so it's off Custom", name.c_str());
        }
    }
    for (const auto& s : list) {
        const auto key=youtube_key(s.url);
        if (std::find(g_yt_known.begin(),g_yt_known.end(),key)!=g_yt_known.end()) continue;
        g_yt_known.push_back(key);
        if (const auto it = g_yt_station.find(key); it != g_yt_station.end()) {
            g_engine.set_station_off(it->second, false);
            const std::string name = narrow(g_engine.station_name(it->second));
            note("Back on Custom: " + name);
            logf("youtube: '%s' is back in youtube.txt, so it's on Custom again", name.c_str());
            continue;
        }
        if (!can_add_nonlocal_source()) {
            note("Saved in youtube.txt. Restart after removing unused sources to free a slot.");
            continue;
        }
        note("Reading the new link in youtube.txt...");
        queue_youtube_read(s);
    }
    if (g_engine.station_index() != previously_playing) {
        remember_source();
        g_source_ms = GetTickCount64();
        if (g_cfg.now_playing && !g_user_paused) {
            g_np_src_ms = g_source_ms;
            g_np_src_seq = g_engine.now_playing_seq();
        }
    }
    return true;
}

void check_youtube_txt()
{
    const unsigned long long now = GetTickCount64();
    if (now < g_yt_txt_check || g_data_dir.empty()) return;
    g_yt_txt_check = now + 1000;
    const unsigned long long t = file_time(g_data_dir + L"\\youtube.txt");
    if (!t || t == g_yt_txt_time) return;
    if (reload_youtube_txt()) g_yt_txt_time = t;
}

// ---- lists read from a music server (Plex, Subsonic): songs of a source, or a new source ("*") -------
struct ServerList {
    const char* server;   // "plex" or "subsonic"
    int slot;             // its source, or -1 = a playlist to add
    std::string name, id;
    std::vector<fm::YtTrack> tracks;
};
std::mutex g_server_lists_mu;
std::vector<ServerList> g_server_lists;   // put in by the server's thread, taken to Custom on the next tick
bool g_server_full_told = false;

// on_list for a server's start function. slots: per source asked for, its station or -1.
template <typename Id>
auto server_list_sink(const char* server, std::vector<int> slots, Id make_id)
{
    return [server, slots = std::move(slots), make_id](int i, std::string name, std::vector<fm::YtTrack> t, std::string key) {
        const int slot = i >= 0 && i < (int)slots.size() ? slots[i] : -1;
        if (slot < 0 && t.empty()) return;
        std::lock_guard<std::mutex> lk(g_server_lists_mu);
        g_server_lists.push_back({server, slot, std::move(name), key.empty() ? std::string() : make_id(key), std::move(t)});
    };
}

void take_server_lists()
{
    std::vector<ServerList> done;
    {
        std::lock_guard<std::mutex> lk(g_server_lists_mu);
        done.swap(g_server_lists);
    }
    for (auto& a : done) {
        if(a.slot<0 && !a.id.empty()){
            // A server playlist that is already a source (from the server's cached lists, now read again).
            const int n=std::min<int>((int)g_engine.station_count(),(int)source_ids.size());
            for(int j=0;j<n;++j)
                if(source_ids[j]==a.id){ a.slot=j; break; }
        }
        if(a.slot>=0){
            g_engine.set_tracks(a.slot,std::move(a.tracks));
            if(!a.id.empty())source_arrived(a.slot,a.id);
            continue;
        }
        fm::Station s;
        s.name = widen(a.name.empty() ? std::string("Playlist") : a.name);
        s.url = std::string(a.server) + ":" + a.name;
        s.youtube = true;
        const int i = can_add_nonlocal_source() ? g_engine.add_station(s) : -1;
        if (i < 0) {
            if (!g_server_full_told) logf("%s: Custom has as many music sources as it can take; '%s' and later ones left out", a.server, a.name.c_str());
            g_server_full_told = true;
            continue;
        }
        const size_t n = a.tracks.size();
        g_engine.set_tracks(i, std::move(a.tracks));
        source_arrived(i,a.id);
        logf("%s: '%s' is now a source on Custom (%zu songs)", a.server, a.name.c_str(), n);
    }
}

// The album cover of the song that plays, as Custom's logo on the wheel (cover_tile.hpp), while Custom is tuned
// in. With the radio off or on another station: "<logo>-off.png" next to the logo if there is one (e.g. Bluetooth
// not connected), else the logo. Only Subsonic songs have a cover.
bool g_cover_tile = false;   // started: Custom has its own logo slot
std::wstring g_logo_off;     // the picture for Custom not tuned in; empty = none
void cover_tick(double dt)
{
    if (!g_cover_tile) return;
    static unsigned seq = ~0u;
    static std::string id;
    static std::wstring picture;
    static double again = 0;
    if (const unsigned s = g_engine.now_playing_seq(); s != seq) {
        seq = s;
        id = g_engine.now_playing().id;
        picture.clear();
        again = 0;
    }
    if (!(g_custom_live || g_custom_here)) {
        fm::cover_tile_tick(dt, g_logo_off);
        picture.clear();
        again = 0;
        return;
    }
    if (!g_cfg.song_cover || !fm::subsonic_songs().owns(id)) {
        picture.clear();
        again = 0;
    } else if (picture.empty() && (again -= dt) <= 0) {
        again = 0.5;   // still downloading: look again in a moment
        fm::subsonic_cover(id, picture);
    }
    fm::cover_tile_tick(dt, picture);
}

void announce()
{
    const int i = g_engine.station_index();
    logf("custom-radio: station %d/%d: %s (volume %d)", g_engine.visible_pos(i) + 1, g_engine.visible_count(),
         narrow(g_engine.station_name(i)).c_str(), g_engine.volume());
}

// ---- the Bluetooth phone app (a separate phone-kit mod; see phone_app.hpp) ----
// What you pick on the phone plays on Custom's Phone source, added the first time, in the order picked.
int g_phone_station = -1;
std::string g_phone_name;   // what plays on it: the album or playlist picked on the phone

class RadioPlayer : public fm::phone::Player {
public:
    fm::phone::Now now() override
    {
        fm::phone::Now n;
        if (!g_engine_started) return n;
        const fm::NowPlaying np = g_engine.now_playing();
        const int i = g_engine.station_index();
        n.title = np.title.empty() ? np.text : np.title;
        n.artist = np.artist;
        n.track_id = np.id;
        n.pos_s = np.pos_s;
        n.len_s = np.len_s;
        n.source = i == g_phone_station ? g_phone_name : narrow(g_engine.station_name(i));
        n.playing = !g_user_paused;
        n.heard = g_custom_live;   // "Jacked in": in a vehicle with its radio on the station, not just near one
        return n;
    }
    bool queue(const std::string& name, std::vector<fm::YtTrack> songs, const std::string& start) override
    {
        if (!g_engine_started || songs.empty()) return false;
        if (g_phone_station < 0) {
            fm::Station s;
            s.name = L"Phone";
            s.url = "phone:";
            s.youtube = true;
            s.in_order = true;
            g_phone_station = can_add_nonlocal_source() ? g_engine.add_station(s) : -1;
            if (g_phone_station < 0) return false;
            source_ids[g_phone_station] = "phone";
            logf("phone: the Phone source is on Custom (what you pick in the Bluetooth app)");
        }
        const std::string first = start.empty() ? songs[0].id : start;
        logf("phone: playing '%s' (%zu songs)", name.c_str(), songs.size());
        g_phone_name = name;
        g_engine.set_tracks(g_phone_station, std::move(songs));
        g_engine.play_song(g_phone_station, first);
        resume_after_pause("picked on the phone");
        g_source_ms = GetTickCount64();
        return true;
    }
    bool control(const std::string& what) override
    {
        if (!g_engine_started) return false;
        if (what == "next") g_engine.next_track();
        else if (what == "prev") g_engine.prev_track();
        else if (g_user_paused) resume_after_pause("play on the phone");
        else { g_user_paused = true; logf("custom-radio: paused (on the phone)"); }
        return true;
    }
};
RadioPlayer g_phone_player;

// VISE's host event bus (ABI 1.3, VISE 0.5): phone-kit sends the app's calls as "phone_kit.call" and takes the
// answers as "phone_kit.reply". The SDK this builds with may be older: the table is read by its documented
// offsets (vise.h of VISE 0.5.2; the table only grows at its end).
using SubscribeEvent = vise_status_t (VISE_CALL*)(void*, vise_str_view_t, void (VISE_CALL*)(void*, vise_str_view_t, vise_str_view_t),
                                                  void*, vise_handle_t*);
using UnsubscribeEvent = vise_status_t (VISE_CALL*)(void*, vise_handle_t);
using EmitEvent = vise_status_t (VISE_CALL*)(void*, vise_str_view_t, vise_str_view_t, uint32_t);
constexpr size_t kSubscribeAt = 104, kUnsubscribeAt = 112, kEmitAt = 120;
const vise_host_api_v1* g_events_host = nullptr;
vise_handle_t g_phone_sub{};
bool g_phone_told = false;

template <typename Fn>
Fn host_slot(const vise_host_api_v1* h, size_t at)
{
    if (!h || h->abi_major != 1 || h->abi_minor < 3 || h->size < at + sizeof(void*)) return nullptr;
    Fn f;
    memcpy(&f, (const char*)h + at, sizeof f);
    return f;
}

void VISE_CALL on_phone_call(void*, vise_str_view_t, vise_str_view_t payload)
{
    using fm::json::Json;
    Json m;
    fm::json::JsonParser ps{payload.data, payload.data + payload.len};
    if (!payload.len || !ps.value(m) || m.kind != Json::Obj || m.s("app") != "bluetooth") return;
    const Json* id = m.get("id");
    const std::string fn = m.s("fn");
    if (!id || id->kind != Json::Num || fn.rfind("bt.", 0) != 0) return;
    if (!g_phone_told) { g_phone_told = true; logf("phone: the Bluetooth app is talking to the radio"); }
    static const Json none{Json::Arr};
    const Json* args = m.get("args");
    const fm::phone::Answer a = fm::phone::answer(g_phone_player, fn, args && args->kind == Json::Arr ? *args : none);
    char head[64];
    snprintf(head, sizeof head, "{\"id\":%.0f,\"ok\":%s,\"v\":", id->num, a.ok ? "true" : "false");
    const std::string reply = head + a.json + "}";
    if (const auto emit = host_slot<EmitEvent>(g_events_host, kEmitAt))
        emit(g_events_host->ctx, {"phone_kit.reply", 15}, {reply.data(), reply.size()}, 1u /* deferred */);
}

// phone-kit reads only XInput pads (vise.input.pad_*). While the Bluetooth app is open, buttons of a pad only
// this plugin reads (a PlayStation controller without DSX / DS4Windows) go to the app as phone-kit's own
// {"t":"pad"} lines, held d-pad buttons repeating like phone-kit's. A button XInput also sees is left to it.
std::atomic<bool> g_phone_open{false};
vise_handle_t g_phone_host_sub{};

void VISE_CALL on_phone_host(void*, vise_str_view_t, vise_str_view_t payload)
{
    const std::string_view m{payload.data, payload.len};
    if (m.find("\"t\":\"open\"") != std::string_view::npos)
        g_phone_open = m.find("\"app\":\"bluetooth\"") != std::string_view::npos;
    else if (m.find("\"t\":\"close\"") != std::string_view::npos)
        g_phone_open = false;
}

void phone_pad_tick()
{
    static uint16_t prev = 0;
    static unsigned long long repeat_at[4] = {};
    const uint16_t cur = g_pad_direct;
    const auto emit = host_slot<EmitEvent>(g_events_host, kEmitAt);
    if (!g_phone_open || !emit) { prev = cur; return; }   // a button held as the app opens is no press
    static const struct { uint16_t bit; const char* name; } kButtons[] = {
        {XINPUT_GAMEPAD_DPAD_UP, "up"}, {XINPUT_GAMEPAD_DPAD_DOWN, "down"}, {XINPUT_GAMEPAD_DPAD_LEFT, "left"},
        {XINPUT_GAMEPAD_DPAD_RIGHT, "right"}, {XINPUT_GAMEPAD_A, "a"}, {XINPUT_GAMEPAD_B, "b"},
        {XINPUT_GAMEPAD_X, "x"}, {XINPUT_GAMEPAD_Y, "y"}};
    const auto now = GetTickCount64();
    for (size_t i = 0; i < std::size(kButtons); ++i) {
        const bool down = cur & kButtons[i].bit, was = prev & kButtons[i].bit;
        bool repeat = false;
        if (!down) continue;
        if (was) {
            if (i >= 4 || now < repeat_at[i]) continue;
            repeat = true;
            repeat_at[i] = now + 70;
        } else if (i < 4) {
            repeat_at[i] = now + 350;
        }
        char line[64];
        const int n = snprintf(line, sizeof line, "{\"t\":\"pad\",\"b\":\"%s\"%s}", kButtons[i].name, repeat ? ",\"r\":true" : "");
        emit(g_events_host->ctx, {"phone_kit.to_host", 17}, {line, (size_t)n}, 1u /* deferred */);
    }
    prev = cur;
}

void phone_start(const vise_host_api_v1* host)
{
    const auto sub = host_slot<SubscribeEvent>(host, kSubscribeAt);
    if (!sub || !host_slot<EmitEvent>(host, kEmitAt)) {
        logf("phone: this VISE has no event bus (VISE 0.5 or later): the Bluetooth phone app can't reach the radio");
        return;
    }
    g_events_host = host;
    if (sub(host->ctx, {"phone_kit.call", 14}, &on_phone_call, nullptr, &g_phone_sub) != VISE_OK) {
        g_events_host = nullptr;
        logf("phone: VISE refused the phone app's events");
        return;
    }
    if (sub(host->ctx, {"phone_kit.to_host", 17}, &on_phone_host, nullptr, &g_phone_host_sub) != VISE_OK)
        logf("phone: PlayStation controller buttons won't reach the phone app");
}

void phone_stop()
{
    if (const auto unsub = host_slot<UnsubscribeEvent>(g_events_host, kUnsubscribeAt)) {
        unsub(g_events_host->ctx, g_phone_sub);
        unsub(g_events_host->ctx, g_phone_host_sub);
    }
    g_phone_open = false;
    g_events_host = nullptr;
}

int g_game_w = 0, g_game_h = 0;   // the game's output size (0 = unknown)

#include "menu_spotify_live.inc"
#include "menu_integration.inc"

void VISE_CALL on_tick(void*, double dt)
{
    flush_log_to_host();
    if (!g_engine_started) return;
    g_engine.heartbeat();

    const vise::game::NativeInvoker inv(g_host);

    // The game's output size: VISE's overlay draws in the game's picture, which can be bigger than the
    // window when a runner scales it down (Nerr: 3840x2160 shown in a smaller window). Checked every 2 s.
    {
        static double res_timer = 0.0;
        res_timer -= dt;
        if (res_timer <= 0.0) {
            res_timer = 2.0;
            alignas(16) int32_t w[4] = {}, h[4] = {};
            inv.call<void>(N::GRAPHICS::GET_ACTUAL_SCREEN_RESOLUTION, &w[0], &h[0]);
            const bool ok = w[0] >= 640 && h[0] >= 360 && w[0] <= 16384 && h[0] <= 16384;
            if ((ok ? w[0] : 0) != g_game_w || (ok ? h[0] : 0) != g_game_h) {
                g_game_w = ok ? w[0] : 0;
                g_game_h = ok ? h[0] : 0;
                const HWND gw = static_cast<HWND>(fm::overlay_game_window());
                RECT rc{};
                if (gw) GetClientRect(gw, &rc);
                logf("overlay: game picture %dx%d, game window %ldx%ld%s", w[0], h[0], rc.right, rc.bottom,
                     ok ? "" : " (picture size not usable: the bars follow the window)");
            }
        }
    }

    // Game paused? The game timer stops (and frame time drops to 0) while the pause menu is open.
    {
        const int32_t gt = inv.call<int32_t>(N::MISC::GET_GAME_TIMER);
        const float ft = inv.call<float>(N::MISC::GET_FRAME_TIME);
        if (gt + 5000 < g_last_game_timer) {   // game timer went back: a save was (re)loaded
            g_restore_pending = true;
            g_restore_wait = 0.0;
            logf("custom-radio: new game session detected");
        }
        if (gt == g_last_game_timer) g_timer_still += dt; else g_timer_still = 0.0;
        g_last_game_timer = gt;
        const bool paused = ft <= 0.0f || g_timer_still > 0.15;
        if (paused != g_game_paused) {
            g_game_paused = paused;
            logf("custom-radio: game %s (timer %d, frame time %.4f)", paused ? "paused" : "resumed", gt, ft);
        }
    }
    const bool focused = game_focused();
    poll_pad();
    phone_pad_tick();

    // Vehicle state through natives.
    vise::NativeHandle veh{};
    const auto ped = inv.call<vise::NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (ped.valid()) veh = inv.call<vise::NativeHandle>(N::PED::GET_VEHICLE_PED_IS_USING, ped, false);
    const bool in_vehicle = veh.valid();

    // Input.
    // Only the pause sidebar can enter Custom Radio Settings. The game
    // owns pause and navigation outside drafts. Sample editor input only while active.
    volume_saves.flush(GetTickCount64());
    const bool native = fm::pause_row::service(native_panel,g_menu.act,g_game_paused,focused);
    native_editor.tick(native && focused && fm::pause_row::active());
    // Still sample edges while paused so closing Settings cannot replay them.
    static PlaybackGate playback_gate;
    const bool input=playback_gate.sample(playback_input_allowed(focused,g_game_paused,native),g_pad_now);
    const bool k_toggle = (g_keys.pressed(g_cfg.key_toggle, focused) || pad_combo(g_cfg.pad_toggle)) && input;
    const bool k_next = (g_keys.pressed(g_cfg.key_next, focused) || pad_combo(g_cfg.pad_next)) && input;
    const bool k_prev = (g_keys.pressed(g_cfg.key_prev, focused) || pad_combo(g_cfg.pad_prev)) && input;
    const bool k_pause = (g_keys.pressed(g_cfg.key_pause, focused) || pad_combo(g_cfg.pad_pause)) && input;
    const bool k_ntrack = (g_keys.pressed(g_cfg.key_next_track, focused) || pad_combo(g_cfg.pad_next_track)) && input;
    const bool k_ptrack = (g_keys.pressed(g_cfg.key_prev_track, focused) || pad_combo(g_cfg.pad_prev_track)) && input;
    const bool k_up = (g_keys.pressed(g_cfg.key_vol_up, focused) || pad_combo(g_cfg.pad_vol_up)) && input;
    const bool k_down = (g_keys.pressed(g_cfg.key_vol_down, focused) || pad_combo(g_cfg.pad_vol_down)) && input;
    const bool k_shuffle = (g_keys.pressed(g_cfg.key_shuffle, focused) || pad_combo(g_cfg.pad_shuffle)) && input;
    check_youtube_txt();
    take_added_youtube();
    take_server_lists();
    cover_tick(dt);
    // The music folder got its first songs and Custom had no Local Music source: add it.
    if (!g_has_local && g_local_songs.load()) {
        fm::Station local;
        local.name = L"Local Music";
        if (int idx=g_engine.add_station(local); idx >= 0) {
            source_arrived(idx,"local");
            g_has_local = true;
            note("Local Music added to Custom");
            logf("custom-radio: the music folder got songs: Local Music added as a source");
        }
    }
    if (k_shuffle) {
        g_cfg.shuffle = !g_cfg.shuffle;
        g_engine.set_shuffle(g_cfg.shuffle);
        logf("custom-radio: shuffle %s", g_cfg.shuffle ? "on" : "off");
    }

    if (k_toggle && !g_cfg.radio_off_mode) {
        g_custom_on = !g_custom_on;
        logf("custom-radio: Custom radio %s", g_custom_on ? "ON" : "OFF");
        if (g_custom_on) announce();
    }
    if ((k_next || k_prev) && (g_custom_live || g_custom_here) && g_engine.visible_count() > 1) {
        if (k_next) g_engine.next_station(); else g_engine.prev_station();
        resume_after_pause("switched source");
        announce();
        remember_source();
        g_engine.request_media();
        g_source_ms = GetTickCount64();
        if (g_cfg.now_playing) { g_np_src_ms = g_source_ms; g_np_src_seq = g_engine.now_playing_seq(); }
    }
    // Song/pause buttons only while Custom is tuned AND the car radio is on (state from the last tick).
    // With game sound also while Custom plays from a speaker or a parked car near you (last tick).
    // (Custom tuned near you counts even while paused, so the same button resumes it.)
    const bool custom_selected_prev = g_custom_live || g_custom_here;

    if (k_pause && custom_selected_prev) { g_user_paused = !g_user_paused; logf("custom-radio: %s", g_user_paused ? "paused" : "playing"); }
    if (k_up!=k_down)
        volume_saves.adjust(true,k_up?5:-5,GetTickCount64());

    // Observe the game's wheel and speaker queries even if text replacement
    // is off. The observer returns the original labels in compatibility mode.
    if (g_cfg.wheel_mode && g_text_state == 0) fm::song_hook_install(&logf);
    if (g_cfg.wheel_mode && g_text_state == 0 && !g_cfg.custom_text) {
        g_text_state = 2;
        fm::wheel_set_label(kTemplateLabel);
        logf("custom-radio: custom_text=0, Custom uses a borrowed name");
    }
    if (g_cfg.wheel_mode && g_text_state == 0) {
        fm::meta_hook_install(&logf);
        g_text_state = fm::text_hook_install(&logf, kTemplateLabel) ? 1 : 2;
        fm::wheel_set_label(kTemplateLabel);   // fallback until our own label works
    }
    if (g_text_state == 1) {
        // Asking the game whether the model label exists makes it look the label up (read only).
        (void)inv.call<bool>(N::HUD::DOES_TEXT_LABEL_EXIST, kTemplateLabel);
        if (fm::text_hook_have_template()) {
            const std::string name = g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
            if (fm::text_hook_build(&logf, name)) {
                // Ask the game itself whether Custom's label now resolves; only use it if it does.
                const bool ok = inv.call<bool>(N::HUD::DOES_TEXT_LABEL_EXIST, fm::kCustomLabel);
                logf("custom-radio: Custom text label check: %s", ok ? "exists" : "MISSING, hook turned off");
                if (ok) fm::wheel_set_label(fm::kCustomLabel);
                else fm::text_hook_disable();
            }
            g_text_state = 2;
        } else if (++g_text_tries > 600) {
            logf("custom-radio: text model never looked up; Custom will show a borrowed name");
            g_text_state = 2;
        }
    }

    // Now playing: put the current song in Custom's wheel label when it changes.
    if (g_cfg.wheel_mode && (g_cfg.show_song || g_cfg.song_lines) && g_text_state == 2 && fm::text_hook_ready()) {
        const unsigned seq = g_engine.now_playing_seq();
        if (seq != g_song_seq) {
            g_song_seq = seq;
            const fm::NowPlaying np = g_engine.now_playing();
            if (g_cfg.show_song) {
                const std::string label = wheel_label(np);
                const bool ok = fm::text_hook_set(label);
                if (!g_song_logged || !ok) {
                    logf("custom-radio: wheel label %s \"%s\"", ok ? "now shows songs, e.g." : "could not be set to", label.c_str());
                    g_song_logged = true;
                }
            }
            if (g_cfg.song_lines) {
                const std::string title = np.text.empty() ? std::string() : cut_text(np.title);
                const std::string artist = np.text.empty() ? std::string() : cut_text(np.artist);
                fm::text_hook_set_song(title, artist);
            }
        }
    }
    fm::song_hook_report(&logf);

    // Game sound not hooked at startup (the game may not be fully loaded yet): try again once a second.
    if (g_game_sound_tries > 0 && (g_game_sound_retry -= dt) <= 0.0) {
        g_game_sound_retry = 1.0;
        --g_game_sound_tries;
        g_game_sound = fm::game_audio_install(&logf, g_dir + L"\\custom-index.lsix");
        if (g_game_sound) { g_game_sound_tries = 0; logf("game-sound: hooked on a later try"); }
        else if (g_game_sound_tries == 0) logf("game-sound: gave up; Custom uses the plugin's own player");
        fm::wheel_set_silence(g_cfg.silence_clone && !g_game_sound);
        fm::wheel_set_world_genre(g_game_sound ? g_cfg.world_genre.c_str() : "none");
        fm::world_mix_set_policy(&logf, g_game_sound ? g_cfg.world_genre.c_str() : "none", g_cfg.world_share,
                                 g_cfg.wheel_mode);
    }

    // Radio wheel: add Custom once the name is settled (retries a few times, then gives up). Waits while
    // game sound is still being hooked: the copied station is built differently with and without it.
    if (g_cfg.wheel_mode && g_text_state == 2 && g_wheel_fails < 5 && g_game_sound_tries == 0) {
        g_wheel_retry -= dt;
        if (g_wheel_retry <= 0.0) {
            g_wheel_retry = 2.0;
            fm::wheel_keep_genre(&logf);
            if (!fm::wheel_custom_on_wheel()) {
                if (fm::wheel_inject(&logf)) {
                    g_wheel_fails = 0;
                    fm::meta_hook_set_custom_settings(fm::wheel_custom_settings());
                }
                else if (in_vehicle && ++g_wheel_fails == 5)
                    logf("custom-radio: wheel unavailable; assign or use Toggle Custom Radio in Settings");
            }
        }
    }

    // First observing an already-tuned car (including a restored game) is
    // not a request to take control of an external player.
    static vise::NativeHandle previous_car{};
    const bool same_car = in_vehicle && same(veh,previous_car);
    previous_car = veh;
    const auto prior_station = g_last_station_hash;
    const bool radio_was_off = g_radio_on_last == 0;
    const bool was_custom = g_custom_live;
    const bool restoring = g_restore_pending;
    bool selected = false;
    if (g_cfg.wheel_mode) {
        if (in_vehicle) {
            const uint32_t h = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
            if (h != g_last_station_hash) {
                logf("custom-radio: game radio station %08X%s (wheel current=clone: %d)", h,
                     h == fm::kCustomHash ? " = Custom" : "", fm::wheel_custom_is_current() ? 1 : 0);
                g_last_station_hash = h;
            }
            // The car radio can be switched off with Custom still the tuned station: don't play then.
            const bool on = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, veh);
            if ((int)on != g_radio_on_last) {
                logf("custom-radio: car radio %s", on ? "on" : "off");
                if (on && g_radio_on_last == 0) resume_after_pause("car radio on");
                if (on && g_radio_on_last == 0 && g_cfg.now_playing) g_np_radio_ms = GetTickCount64();
                if (!on) g_np_radio_ms = 0;
                g_radio_on_last = on;
            }
            // Switched to another station (on the wheel, any station): its song too.
            if (on && h != 0 && h != g_np_station) {
                if (g_np_station != 0 && g_cfg.now_playing) g_np_radio_ms = GetTickCount64();
                g_np_station = h;
            }
            // "Now playing" card for the song on the radio just turned on: Custom's comes from the engine
            // (below, with the overlay), a game station's from the lines the game has for it. The game may
            // need a moment after the radio comes on; talk, ads or no song for 6 s: no card.
            if (g_np_radio_ms && on && h != 0 && h != fm::kCustomHash && fm::text_hook_ready()) {
                if (GetTickCount64() - g_np_radio_ms > 6000) {
                    g_np_radio_ms = 0;
                } else {
                    // Our own metadata lookup is not an open wheel.
                    const fm::SongLookupScope lookup;
                    const uint32_t ts = inv.call<uint32_t>(N::AUDIO::_FIND_ENTITY_RADIO_SONG_TEXT, veh);
                    const uint32_t ta = inv.call<uint32_t>(N::AUDIO::_FIND_ENTITY_RADIO_ARTIST_TEXT, veh);
                    const std::string title = ts ? fm::text_hook_lookup(ts) : std::string();
                    if (!title.empty()) {
                        g_np_title = np_cut(title);
                        g_np_artist = np_cut(ta ? fm::text_hook_lookup(ta) : std::string());
                        g_np_card_ms = GetTickCount64();
                        g_np_radio_ms = 0;
                        logf("custom-radio: now playing on the radio: %s%s%s", g_np_title.c_str(),
                             g_np_artist.empty() ? "" : " - ", g_np_artist.c_str());
                    }
                }
            }
            const bool radio_off = !on;
            selected = (h == fm::kCustomHash && !radio_off) || g_custom_on;
            // The wheel's song lines: only this vehicle, and only while its radio plays Custom.
            fm::song_hook_set_player_vehicle(veh.lo, veh.hi);
            if (h == fm::kCustomHash && !radio_off) fm::song_hook_set_vehicle(veh.lo, veh.hi);
            else fm::song_hook_set_vehicle(0, 0);
            // Remember the player's choice (0 = radio still starting / off: ignored).
            if (h != 0 && !g_restore_pending && (h == fm::kCustomHash) != g_last_custom) {
                g_last_custom = h == fm::kCustomHash;
                if (g_last_custom && pending_source.empty()) remember_source();
                else save_state();
            }
            // After a load: if Custom was the last choice, note whether the game brought it back.
            if (g_restore_pending) {
                if (!g_last_custom) {
                    g_restore_pending = false;
                } else if (fm::wheel_custom_on_wheel()) {
                    g_restore_wait += dt;
                    if (h == fm::kCustomHash) {
                        g_restore_pending = false;
                        logf("custom-radio: the game restored Custom by itself");
                    } else if (g_restore_wait > 1.5) {
                        // Don't force it with _CHANGE_ENTITY_RADIO_STATION: on 1.0.2.1 that call
                        // can fail and then crash the game a moment later (null write in a game
                        // thread). Leave the station alone; Custom is one pick away on the wheel.
                        logf("custom-radio: the game did not restore Custom after the load; pick it on the wheel");
                        g_restore_pending = false;
                    }
                }
            }

        }
    } else if (g_cfg.radio_off_mode) {
        if (in_vehicle) {
            const uint32_t h = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
            if (h != g_last_station_hash) {
                logf("custom-radio: game radio station hash %08X%s", h, h == kRadioOffHash ? " (OFF -> Custom)" : "");
                g_last_station_hash = h;
            }
            selected = h == kRadioOffHash;
        }
    } else {
        selected = g_custom_on;
    }

    g_custom_live = selected && in_vehicle;
    const auto seen=std::max(fm::song_hook_last_call_ms(),fm::text_hook_wheel_open_ms());
    const auto radio_seen=fm::song_hook_last_radio_answer_ms();
    const auto now=GetTickCount64();
    static auto bindings=WheelBindings::discover();
    bindings.update(now);
    auto& openers=bindings.keys;
    static WheelSession session;
    const auto menu_seen=in_vehicle?seen:radio_seen;
    const bool allowed=input && g_cfg.wheel_mode;
    const bool held_opener=in_vehicle && openers.held();
    const bool toggle_key=std::any_of(openers.toggles.begin(),openers.toggles.end(),WheelKeys::down);
    const bool recent=menu_seen && now>=menu_seen && now-menu_seen<WheelSession::input_ms;
    const bool toggle_pending=toggle_key || openers.pending || openers.latched;
    const bool read_hud=allowed && (toggle_pending || ((held_opener || !in_vehicle) && (session.first || recent)));
    const auto hud=read_hud ? fm::quick_select_hud() : fm::WheelHud::unknown;
    const bool toggled=openers.toggle(allowed && in_vehicle,toggle_key,hud,now);
    const bool opener_held=held_opener || toggled;
    const auto previous_edge=session.fade.edge;
    const bool was_exiting=session.fade.exiting;
    const bool menu_open=session.update(allowed,in_vehicle,opener_held,menu_seen,now,hud);
    if(session.fade.edge && (session.fade.edge!=previous_edge || was_exiting!=session.fade.exiting)){
        logf("radio HUD: %s %s, quick-select %s, last query %llu ms ago",
             in_vehicle?"car":"speaker",session.fade.exiting?"exit":"enter",
             hud==fm::WheelHud::shown?"shown":hud==fm::WheelHud::hidden?"hidden":"unknown",
             static_cast<unsigned long long>(now-menu_seen));
    }
    // A missing wheel signal and a missing renderer look identical to the player.
    // Log only a sustained mismatch, not ordinary taps or each song query.
    static uint64_t blocked_since=0;
    if(!allowed || !in_vehicle || !opener_held || session.visible)blocked_since=0;
    else if(!blocked_since)blocked_since=now;
    else if(now>=blocked_since+2000){
        logf("radio HUD: opener held but no car HUD; quick-select=%s, recent metadata=%d",
             hud==fm::WheelHud::shown?"shown":hud==fm::WheelHud::hidden?"hidden":"unknown",recent);
        blocked_since=now+28000;
    }
    const bool wheel_open=menu_open && in_vehicle;
    const bool speaker_input=menu_open && !in_vehicle;
    {
        const bool wheel=wheel_open && g_custom_live;
        const bool selected_for_skip=custom_selected_prev || speaker_input;
        const int step=track_step(k_ntrack && selected_for_skip,k_ptrack && selected_for_skip,
                                  wheel || speaker_input,menu_seen,now);
        const auto held_key=[&](int key){return focused && key && (GetAsyncKeyState(key)&0x8000);};
        const auto sample=seek_sample(session,in_vehicle,menu_open,g_custom_live,hud,menu_seen,now);
        const int seek=wheel_seek.poll(allowed && sample && g_active && !g_user_paused && !step,sample,now,g_lt,g_rt,
                                       held_key(g_cfg.key_scrub_fwd),held_key(g_cfg.key_scrub_back),g_cfg.scrub_step);
        if(step) {
            if(step>0)g_engine.next_track(); else g_engine.prev_track();
            g_np_skip_ms=now;
            logf("custom-radio: %s track",step>0?"next":"previous");
        }else if(seek)g_engine.seek_by(seek*1000);
    }

    // Out of the car: keep playing from it while its radio stays on (engine running) on Custom,
    // quieter with distance (the game's own car radio does the same).
    bool outside = false;
    float gain = 1.0f;
    int src_kind = 0;           // where Custom is heard from: 1 = the car (from outside), 2 = a radio object
    vise::Vec3 src_pos{};
    if (g_cfg.wheel_mode && in_vehicle) {
        // Remember the car while Custom plays in it. The game can switch the radio's on-flag off
        // while the player is still climbing out, so only forget it for another station / car.
        if (g_custom_live) { g_custom_veh = veh; g_outside_grace = 1.0; }
        else if (!same(g_custom_veh, veh) || (g_last_station_hash != 0 && g_last_station_hash != fm::kCustomHash))
            g_custom_veh = {};
    } else if (!g_game_sound && g_cfg.wheel_mode && g_cfg.play_outside && g_custom_veh.valid() && ped.valid()) {
        const bool exists = inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, g_custom_veh);
        const bool engine = exists && inv.call<bool>(N::VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING, g_custom_veh);
        const bool on = exists && inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, g_custom_veh);
        const uint32_t st = exists ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, g_custom_veh) : 0;
        const uint32_t tuned = exists ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_TUNED_RADIO_STATION, g_custom_veh) : 0;
        static int s_last_log = -1;
        const int key = int(exists) | engine << 1 | on << 2 | (st == fm::kCustomHash) << 3 | (tuned == fm::kCustomHash) << 4;
        if (key != s_last_log) {
            s_last_log = key;
            logf("custom-radio: out of the car: exists %d engine %d radio on %d station %08X tuned %08X", exists, engine,
                 on, st, tuned);
        }
        // The game's own "radio on" flag follows the car radio (it goes off with the engine);
        // GET_IS_VEHICLE_ENGINE_RUNNING reads 0 for a parked car with the engine left on.
        (void)engine;
        const bool radio = on && (st == fm::kCustomHash || tuned == fm::kCustomHash);
        if (radio) g_outside_grace = 1.0; else g_outside_grace -= dt;   // ride out a brief flicker
        if (g_outside_grace > 0.0) {
            src_pos = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, g_custom_veh, true);
            src_kind = 1;
            outside = true;
        } else {
            g_custom_veh = {};
        }
    } else if (!in_vehicle) {
        g_custom_veh = {};
    }
    // Radios in the world (portable speakers, stereos) tuned to Custom: play from the nearest one,
    // unless Custom already plays in the car you're in. Checked 4 times a second.
    const vise::Vec3 me = ped.valid() ? inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, ped, true) : vise::Vec3{};
    auto dist = [](const vise::Vec3& a, const vise::Vec3& b) {
        return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
    };
    // With game sound the game plays them itself; the scan then only tells the song-name hook which
    // radios are on Custom.
    if (g_cfg.wheel_mode && (g_game_sound || (g_cfg.play_from_radios && !g_custom_live)) && ped.valid()) {
        g_radio_scan -= dt;
        if (g_radio_scan <= 0.0) {
            g_radio_scan = 0.25;
            g_radio_found = false;
            std::vector<std::pair<uint64_t, uint64_t>> on_custom;
            bool custom_in_range = false;   // a speaker on Custom close enough to hear (game sound)
            static std::vector<std::pair<fm::RadioObject, long long>> s_seen;   // last state per object, for the log
            for (const fm::RadioObject& o : fm::radio_objects_list()) {
                const vise::NativeHandle h{o.lo, o.hi};
                long long key = 0;
                uint32_t st = 0;
                vise::Vec3 p{};
                if (!inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, h)) {
                    fm::radio_objects_forget(o);
                } else {
                    const bool on = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, h);
                    st = inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, h);
                    key = 1 | (on ? 2 : 0) | (st == fm::kCustomHash ? 4 : 0) | (long long)st << 8;
                    if (on && st == fm::kCustomHash) {
                        on_custom.push_back({o.lo, o.hi});
                        // Far-away speakers on Custom don't keep your music running.
                        if (g_game_sound && !custom_in_range &&
                            dist(me, inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, h, false)) <= kSpeakerHearing)
                            custom_in_range = true;
                    }
                    if (on && st == fm::kCustomHash && !g_game_sound) {
                        p = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, h, false);
                        const float d = dist(me, p);
                        if (!g_radio_found || d < g_radio_dist) { g_radio_found = true; g_radio_dist = d; g_radio_pos = p; }
                    }
                }
                auto it = std::find_if(s_seen.begin(), s_seen.end(), [&](const auto& e) { return e.first.lo == o.lo && e.first.hi == o.hi; });
                if (it == s_seen.end()) { s_seen.push_back({o, -1}); it = s_seen.end() - 1; }
                if (it->second != key) {
                    it->second = key;
                    if (key == 0) logf("radios: a radio object is gone");
                    else logf("radios: radio object %016llX: %s%s (station %08X)", (unsigned long long)o.hi, key & 2 ? "on" : "off",
                              key & 4 ? ", on Custom" : "", st);
                }
            }
            if (s_seen.size() > 64) s_seen.erase(s_seen.begin(), s_seen.begin() + 32);
            fm::song_hook_set_radios(on_custom);
            g_custom_speaker_near = custom_in_range;
        }
        if (g_radio_found) {
            const float range = std::max(5.0f, g_cfg.radio_range);
            const float d = dist(me, g_radio_pos);
            // Use the radio if it is the better-placed source (closer for its own range than the car).
            const bool use = src_kind == 0 ||
                             d / range < dist(me, src_pos) / std::max(5.0f, g_cfg.outside_range);
            if (use && d < range) { src_kind = 2; src_pos = g_radio_pos; outside = true; }
        }
    } else {
        g_radio_found = false;
    }

    // Heard from a source in the world: volume by distance, and where it comes from.
    fm::SpatialParams sp{};
    if (src_kind != 0 && ped.valid()) {
        const bool car = src_kind == 1;
        const float range = std::max(5.0f, car ? g_cfg.outside_range : g_cfg.radio_range);
        const float d = dist(me, src_pos);
        // Real sound: half as loud each time the distance doubles (from 1.5 m), then a gentle
        // fade to silence over the last 30% of the range.
        const float law = 1.5f / std::max(1.5f, d);
        const float edge = std::clamp((range - d) / (0.3f * range), 0.0f, 1.0f);
        gain = std::clamp(car ? g_cfg.outside_volume : g_cfg.radio_volume, 0.0f, 1.0f) * law * edge * edge;
        if (g_cfg.spatial_sound) {
            // Which way you face: from the camera to your character (third person); in first person
            // (camera on the character) from the camera's rotation, z = heading in radians.
            const vise::Vec3 cam = inv.call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_COORD);
            float fx = me.x - cam.x, fy = me.y - cam.y;
            float flen = std::sqrt(fx * fx + fy * fy);
            const char* how = "camera to you";
            if (flen < 0.4f) {
                const vise::Vec3 rot = inv.call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_ROT, 2);
                fx = -std::sin(rot.z); fy = std::cos(rot.z); flen = 1.0f;
                how = "camera rotation";
            }
            fx /= flen; fy /= flen;
            // Direction to the source from your character (the listener).
            float vx = src_pos.x - me.x, vy = src_pos.y - me.y;
            const float len = std::sqrt(vx * vx + vy * vy);
            float behind = 0.0f;
            if (len > 0.3f) {
                vx /= len; vy /= len;
                sp.pan = (vx * fy - vy * fx) * std::clamp(len / 1.0f, 0.0f, 1.0f);   // right = (fy, -fx)
                behind = std::max(0.0f, -(vx * fx + vy * fy));
            }
            sp.active = true;
            sp.point = std::clamp(0.7f + d / 4.0f, 0.0f, 1.0f);
            sp.device = car ? 0.4f : 1.0f;
            sp.muffle = std::min(1.0f, (car ? std::clamp(g_cfg.car_muffle, 0.0f, 1.0f) : 0.0f) + 0.25f * behind +
                                           0.25f * std::min(1.0f, d / range) + ((!car && in_vehicle) ? 0.4f : 0.0f));
            sp.room = d / (d + 4.0f);
            if ((g_spatial_log -= dt) <= 0.0) {
                g_spatial_log = 3.0;
                logf("custom-radio: 3D %s %.1f m: volume %.2f, pan %+.2f, behind %.2f, muffle %.2f, room %.2f (facing %.2f %.2f from %s)",
                     car ? "car" : "radio", d, gain, sp.pan, behind, sp.muffle, sp.room, fx, fy, how);
            }
        }
    }
    g_engine.set_spatial(sp);

    if (src_kind != g_outside_kind) {
        g_outside_kind = src_kind;
        g_spatial_log = 0.0;
        logf("custom-radio: %s", src_kind == 1 ? "out of the car, Custom keeps playing from it"
                                 : src_kind == 2 ? "Custom plays from a radio near you"
                                                 : "back to normal playback");
    }
    g_outside_last = outside;
    g_engine.set_gain(gain);

    // Wheel source feedback belongs to this menu, not the following drive.
    // Separate player notifications (e.g. added links) retain their own timer.
    static uint64_t menu_source_ms=0;
    if(!menu_open && !session.visible && menu_source_ms && menu_source_ms==g_source_ms)g_source_ms=0;
    // Controls never depend on whether any HUD elements are enabled.
    if (g_cfg.wheel_mode) {
        // Ignore extra bumpers to avoid matching a longer shortcut.
        const WORD shoulders = XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER;
        auto held = [&](WORD c) {
            return c && !(playback_gate.blocked & c) && (g_pad_now & c) == c && (g_pad_now & shoulders & ~c) == 0;
        };
        const bool wheel_controls = g_cfg.wheel_volume && menu_open;
        const bool up = wheel_controls && held(g_cfg.pad_wheel_vol_up);
        const bool down = wheel_controls && held(g_cfg.pad_wheel_vol_down);
        if (!menu_open && !session.visible) g_vol_ms = 0;   // the volume bar goes with the wheel
        // Next source on Custom: ignore extra bumpers here too.
        if (((wheel_open && g_custom_live) || speaker_input) && g_engine.visible_count() > 1 && pad_combo(g_cfg.pad_wheel_source) &&
            (g_pad_now & shoulders & ~g_cfg.pad_wheel_source) == 0) {
            g_engine.next_station();
            resume_after_pause("switched source");
            announce();
            remember_source();
            g_engine.request_media();
            menu_source_ms = g_source_ms = GetTickCount64();
            if (g_cfg.now_playing) { g_np_src_ms = g_source_ms; g_np_src_seq = g_engine.now_playing_seq(); }
        }
        const int dir = up == down ? 0 : (up ? 1 : -1);
        bool step_now = false;
        if (dir != g_vol_dir) { g_vol_dir = dir; step_now = dir != 0; g_vol_repeat = 0.45; }
        else if (dir != 0 && (g_vol_repeat -= dt) <= 0.0) { step_now = true; g_vol_repeat = 0.12; }
        if (step_now) {
            const int d = dir * std::clamp(g_cfg.volume_step,1,fm::menu::max_wheel_volume_step);
            g_vol_ms = GetTickCount64();
            g_vol_shown = volume_saves.adjust(g_custom_live || speaker_input,d,g_vol_ms);
        }
    }
    if (g_song_state == 0 && g_cfg.wheel_mode &&
        (g_cfg.song_bar || g_cfg.wheel_volume || g_cfg.show_controls || g_cfg.now_playing)) {
        fm::overlay_start(&logf);
        g_song_state = 1;
    }
    if (g_song_state == 1) {
        const bool wheel_visible = session.visible && in_vehicle;
        const bool speaker = session.visible && !in_vehicle;
        const fm::NowPlaying np = g_engine.now_playing();
        bool show = g_cfg.song_bar && g_custom_live && wheel_visible;
        // A speaker's menu showing Custom's song: the bar goes under its lines (own position).
        if (speaker && g_cfg.song_bar) show = true;
        if (show != g_bar_show_last) {
            g_bar_show_last = show;
            logf("bar: %s", show ? "shown" : "hidden");
        }
        fm::OverlayState o;
        if(session.visible)o.wheel_fade=session.fade;
        o.show = show;
        o.seek_prompts = show && (speaker || g_custom_live);
        o.pos_s = np.pos_s;
        o.len_s = np.len_s;
        o.x = speaker ? g_cfg.speaker_bar_x : g_cfg.bar_x;
        o.y = speaker ? g_cfg.speaker_bar_y : g_cfg.bar_y;
        o.w = g_cfg.bar_w;
        o.h = g_cfg.bar_h;
        o.text_size = g_cfg.bar_text;
        o.vol = g_vol_shown;
        o.vol_ms = session.visible ? g_vol_ms : 0;
        o.vol_hold_s = g_cfg.vol_bar_seconds;
        o.vol_h = g_cfg.vol_bar_height;
        // A note (e.g. a YouTube link being added) or the source just switched to, whichever is newer.
        if (g_note_ms > g_source_ms) o.source = g_note;
        else o.source = "Source: " + narrow(g_engine.station_name(g_engine.station_index()));
        o.xbox_names = xbox_names();
        o.game_w = g_game_w;
        o.game_h = g_game_h;
        o.wheel_open = g_cfg.show_controls && input && (wheel_visible || speaker);
        if (o.wheel_open) {
            o.controls = controls_list(g_custom_live,speaker);
            o.controls_title = (g_custom_live || speaker) ? "CUSTOM RADIO CONTROLS" : "RADIO CONTROLS";
        }
        o.source_ms = std::max(g_source_ms, g_note_ms);
        o.wheel_source=o.source_ms && o.source_ms==menu_source_ms;
        if(o.wheel_source && !session.visible)o.source_ms=0;
        // "Now playing" card: the song that comes after a skip (or any new song, now_playing=2).
        {
            const unsigned seq = g_engine.now_playing_seq();
            const unsigned long long now = GetTickCount64();
            if (g_np_skip_ms && now - g_np_skip_ms > 20000) g_np_skip_ms = 0;   // nothing came: stop waiting
            if (seq != g_np_seq) {
                g_np_seq = seq;
                const fm::NowPlaying cur = g_engine.now_playing();   // read after seq: at least that new
                const bool skipped = g_np_skip_ms != 0;
                g_np_skip_ms = 0;
                const bool want = g_cfg.now_playing == 2 ? g_custom_live : (g_cfg.now_playing == 1 && skipped);
                if (want && !cur.text.empty()) {
                    g_np_title = np_cut(cur.title.empty() ? cur.text : cur.title);
                    g_np_artist = np_cut(cur.title.empty() ? std::string() : cur.artist);
                    g_np_card_ms = now;
                }
            }
        }
        // The car radio just came on, on Custom: its song (once Custom has one).
        if (g_np_radio_ms && g_last_station_hash == fm::kCustomHash) {
            const fm::NowPlaying cur = g_engine.now_playing();
            if (!cur.text.empty()) {
                g_np_title = np_cut(cur.title.empty() ? cur.text : cur.title);
                g_np_artist = np_cut(cur.title.empty() ? std::string() : cur.artist);
                g_np_card_ms = GetTickCount64();
                g_np_radio_ms = 0;
            } else if (GetTickCount64() - g_np_radio_ms > 6000) {
                g_np_radio_ms = 0;
            }
        }
        // Custom's music source was just switched: the new source's song, once it has one (a YouTube song
        // may take a few seconds to start).
        if (g_np_src_ms) {
            const unsigned seq = g_engine.now_playing_seq();
            const fm::NowPlaying cur = g_engine.now_playing();
            if (seq != g_np_src_seq && !cur.text.empty()) {
                g_np_title = np_cut(cur.title.empty() ? cur.text : cur.title);
                g_np_artist = np_cut(cur.title.empty() ? std::string() : cur.artist);
                g_np_card_ms = GetTickCount64();
                g_np_src_ms = 0;
            } else if (GetTickCount64() - g_np_src_ms > 20000) {
                g_np_src_ms = 0;
            }
        }
        o.np_title = g_np_title;
        o.np_artist = g_np_artist;
        o.np_ms = g_cfg.now_playing ? g_np_card_ms : 0;
        o.np_hold_s = g_cfg.now_playing_seconds;
        o.np_x = g_cfg.now_playing_x;
        o.np_y = g_cfg.now_playing_y;
        // A card can start later in this tick than the wheel sample.
        // Track the real session even with Show Controls disabled, including
        // the exit animation, so no radar is inserted under a fading legend.
        const auto frame=GetTickCount64();
        const bool card=o.np_ms && !o.np_title.empty() &&
            (frame<=o.np_ms || frame-o.np_ms<(o.np_hold_s+.5f)*1000.f);
        static fm::hud::CornerTracker corners;
        const auto context=corners.update(frame,in_vehicle,same_car,menu_open || session.visible,card?o.np_ms:0);
        if(o.wheel_open || card)o.corners=visible_corners(frame,context);
        const uint32_t c = g_cfg.bar_color;
        o.fill[0] = (uint8_t)(c >> 24); o.fill[1] = (uint8_t)(c >> 16);
        o.fill[2] = (uint8_t)(c >> 8);  o.fill[3] = (uint8_t)c;
        fm::overlay_update(o);
    }
    // Game sound: song lengths for game_audio.cpp, and play whenever the game decodes Custom near you.
    if (g_game_sound) {
        float lens[32] = {};
        const size_t n = std::min<size_t>(fm::game_audio_station_count(), 32);
        for (size_t i = 0; i < n; ++i) lens[i] = inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_DURATION, fm::game_audio_station_hash(i));
        fm::game_audio_set_lengths(inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_DURATION, fm::kCustomHash), lens, n);
        g_engine.set_game_feed(true);
        // Custom: songs only, no DJ or ads (the copied station has its own). Repeated in case the game resets it.
        if ((g_music_only_timer -= dt) <= 0.0) {
            g_music_only_timer = 5.0;
            inv.call<void>(N::AUDIO::_SET_RADIO_STATION_MUSIC_ONLY, fm::kCustomHash, true);
            static bool s_logged = false;
            if (!s_logged) { s_logged = true; logf("game-sound: Custom set to songs only (no ads or talk segments)"); }
        }
    }
    const bool heard = g_game_sound && (fm::game_audio_custom_heard(1500) || (g_custom_speaker_near && !in_vehicle));
    const bool active = ((selected && in_vehicle) || outside || heard) && !g_user_paused && !g_game_paused &&
                        (focused || !g_cfg.pause_unfocused);
    g_engine.set_clock_running(!g_user_paused && !g_game_paused && (focused || !g_cfg.pause_unfocused));
    // Custom tuned near you (your car, or a speaker), whether playing or paused.
    // (A speaker or car radio on Custom within 40 m counts too, before its song is recognized.)
    g_custom_here = (selected && in_vehicle) || outside || heard || (g_game_sound && g_custom_speaker_near);
    if (g_game_sound) {
        // The DJ silencer only matches the DJ's own recordings, so it needs no dialogue check. It runs
        // whenever Custom is tuned near you, also while your music is paused.
        fm::game_audio_set_custom_playing(g_custom_here);
    }
    // A source switch is handled at its button above. A user can also
    // tune Custom with the game controls or explicitly resume playback.
    const bool tuned = same_car && g_custom_live && !was_custom &&
        ((!restoring && prior_station && prior_station != 0xFFFFFFFFu &&
          (prior_station != g_last_station_hash || radio_was_off)) || wheel_open || g_cfg.radio_off_mode);
    request_selected_player(input && (tuned || (k_toggle && g_custom_on) ||
        (k_pause && custom_selected_prev && !g_user_paused)));
    if (active != g_active) {
        g_active = active;
        g_engine.set_playing(active);
    }

    // Keep the car's own radio silent while Custom plays (hotkey mode).
    const bool want_mute = !g_game_sound && !g_cfg.radio_off_mode && g_cfg.mute_game_radio && selected && in_vehicle;
    if (g_muted_veh.valid() && (!want_mute || !same(g_muted_veh, veh))) {
        set_vehicle_radio_volume(inv, g_muted_veh, 1.0f);
        g_muted_veh = {};
    }
    // Game stations: their own volume on top of the Media slider (see radio_volume_hook.cpp).
    if (g_game_vol >= 0 && g_game_vol != g_game_vol_applied) {
        fm::radio_volume_set(g_game_vol / 100.0f);
        g_game_vol_applied = g_game_vol;
    }
    {
        int sl[6];
        static int last[6] = {-1, -1, -1, -1, -1, -1};
        if (fm::radio_volume_sliders(sl) && memcmp(sl, last, sizeof sl) != 0) {
            memcpy(last, sl, sizeof sl);
            logf("radiovol: game volume sliders %d %d %d %d %d %d", sl[0], sl[1], sl[2], sl[3], sl[4], sl[5]);
        }
    }
    if (want_mute) {
        g_mute_timer -= dt;
        if (!same(g_muted_veh, veh) || g_mute_timer <= 0.0) {
            set_vehicle_radio_volume(inv, veh, 0.0f);
            g_muted_veh = veh;
            g_mute_timer = 1.0;   // re-apply every second in case the game resets it
        }
    }
}

enum class LogoChoice { station, bundled, personal };

LogoChoice choose_logo(const Config& cfg, const std::wstring& file)
{
    if (!cfg.wheel_mode || cfg.custom_logo.empty()) return LogoChoice::station;
    const auto attr = GetFileAttributesW(file.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
        return LogoChoice::personal;
    // Also cover existing profiles with the former default slot (0). Respect
    // explicitly numbered game icons and custom filenames that are missing.
    if ((cfg.station_icon == -1 || cfg.station_icon == 0) && upper(cfg.custom_logo) == "LOGO.PNG")
        return LogoChoice::bundled;
    return LogoChoice::station;
}

std::wstring module_dir()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&module_dir), &self);
    wchar_t buf[MAX_PATH * 2] = {};
    GetModuleFileNameW(self, buf, (DWORD)std::size(buf));
    std::wstring p = buf;
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}

// A runner with an integrated script host keeps its profile outside the
// plugins subdirectory. Never start a second radio alongside its linked copy.
static bool integrated_radio_off(const std::string& ini){
    bool off=false;
    for_each_line(ini,[&](const std::string& line){
        const auto eq=line.find('=');
        if(eq==std::string::npos || trim(line.substr(0,eq))!="radio.custom")return;
        const auto val=upper(trim(line.substr(eq+1)));
        if(val=="0" || val=="OFF" || val=="FALSE")off=true;
    });
    return off;
}
// Match the installer's Get-RadioLayout before opening or migrating a profile.
enum class RadioHost { standalone, integrated, incomplete };
static bool frontier_build(const std::wstring& file){
    FILE* f=_wfopen(file.c_str(),L"rb");
    if(!f)return false;
    char line[1024];
    bool match=false;
    for(int n=0;n<2 && fgets(line,sizeof line,f);++n){
        std::string s=line;
        if(s.starts_with("\xef\xbb\xbf"))s.erase(0,3);
        s=upper(trim(s));
        if(s=="LARP-FRONTIER" || s.starts_with("LARP-FRONTIER ") ||
           s.starts_with("LARP-FRONTIER\t") || s.starts_with("(LARP FRONTIER;")){
            match=true;
            break;
        }
    }
    fclose(f);
    return match;
}
static RadioHost radio_host_layout(const std::wstring& bin){
    const auto host=bin+L"\\script-host";
    const DWORD attrs=GetFileAttributesW(host.c_str());
    if(attrs==INVALID_FILE_ATTRIBUTES){
        const DWORD error=GetLastError();
        if(error!=ERROR_FILE_NOT_FOUND && error!=ERROR_PATH_NOT_FOUND)return RadioHost::incomplete;
        if(frontier_build(bin+L"\\..\\BUILD.txt") || frontier_build(bin+L"\\BUILD.txt"))
            return RadioHost::incomplete;
        return RadioHost::standalone;
    }
    auto dir=[](const std::wstring& path){
        const auto a=GetFileAttributesW(path.c_str());
        return a!=INVALID_FILE_ATTRIBUTES && (a&FILE_ATTRIBUTE_DIRECTORY);
    };
    if(!(attrs&FILE_ATTRIBUTE_DIRECTORY) || !dir(host+L"\\profiles") ||
       !dir(host+L"\\gta6-custom-radio"))return RadioHost::incomplete;
    return RadioHost::integrated;
}
} // namespace


VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK) return status;
    if (const auto status = vise::fill_info(info, "gta6-custom-radio", "1.7.3", "based on GTA6-FM by mastersword64"); status != VISE_OK)
        return status;
    const std::wstring mdir = module_dir();
    wchar_t exe[4096]{};
    const auto n=GetModuleFileNameW(nullptr,exe,DWORD(std::size(exe)));
    if(!n || n>=std::size(exe))return VISE_OK;
    const std::wstring executable(exe,n);
    const auto bin=executable.substr(0,executable.find_last_of(L"\\/"));
    auto data_root=mdir;
    const auto layout=radio_host_layout(bin);
    if(layout==RadioHost::incomplete){
        api.log(VISE_LOG_WARN,"Custom Radio idle: incomplete Frontier script host. Repair the runner before using the radio.");
        return VISE_OK;
    }
    if(layout==RadioHost::integrated){
        const auto root=bin.substr(0,bin.find_last_of(L"\\/"));
        auto path=WheelBindings::env(L"BBC_MODS_INI");
        if(path.empty())path=root+L"\\mods.ini";
        std::string ini;
        const auto host_path=bin+L"\\script-host";
        if(_wcsicmp(mdir.c_str(),(host_path+L"\\plugins").c_str()) ||
           !read_text(path,ini) || !integrated_radio_off(ini) || !WheelBindings::env(L"GTA6CR_HOME").empty()){
            api.log(VISE_LOG_WARN,"Custom Radio idle: integrated host requires its plugins folder and built-in radio off.");
            return VISE_OK;
        }
        data_root=host_path;
    }
    g_host = api;
    const std::wstring dir = data_root + L"\\gta6-custom-radio";
    g_dir = dir;
    // An older install (GTA6-FM for VISE) used plugins\\gta6-fm: take its settings and music over.
    const std::wstring old_dir = mdir + L"\\gta6-fm";
    bool migrated = false;
    if (data_root == mdir && GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES &&
        (GetFileAttributesW(old_dir.c_str()) & FILE_ATTRIBUTE_DIRECTORY) &&
        GetFileAttributesW(old_dir.c_str()) != INVALID_FILE_ATTRIBUTES)
        migrated = MoveFileW(old_dir.c_str(), dir.c_str()) != 0;
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW((dir + L"\\music").c_str(), nullptr);
    write_text_if_missing(dir + L"\\radio.ini", kDefaultIni);
    add_missing_ini_keys(dir + L"\\radio.ini");
    g_log_file = start_radio_log(dir);
    logf("custom-radio: session started");

    if (migrated) logf("custom-radio: moved your settings and music from plugins\\gta6-fm to plugins\\gta6-custom-radio");
    // The old plugin file must not run at the same time (both would hook the same game functions).
    if (GetFileAttributesW((mdir + L"\\gta6-fm.asi").c_str()) != INVALID_FILE_ATTRIBUTES) {
        logf("custom-radio: the old plugins\\gta6-fm.asi is still installed. Delete it and restart; "
             "GTA6 Custom Radio stays off until then.");
        flush_log_to_host();
        return VISE_OK;
    }
    g_cfg = load_config(dir + L"\\radio.ini");
    volume_saves={};
    setup_radio_menu();
    fm::wheel_set_icon_slot(g_cfg.station_icon);
    // Game sound: the copied station keeps its songs, so the game streams them on Custom; their
    // decoded sound is then replaced with yours (game_audio.cpp). Without it, the copy stays silent.
    g_game_sound = g_cfg.wheel_mode && g_cfg.game_sound && fm::game_audio_install(&logf, dir + L"\\custom-index.lsix");
    g_game_sound_tries = (g_cfg.wheel_mode && g_cfg.game_sound && !g_game_sound) ? 30 : 0;   // retried once a second
    fm::wheel_set_silence(g_cfg.silence_clone && !g_game_sound);
    fm::wheel_set_world_genre(g_game_sound ? g_cfg.world_genre.c_str() : "none");
    fm::world_mix_set_policy(&logf, g_game_sound ? g_cfg.world_genre.c_str() : "none", g_cfg.world_share,
                             g_cfg.wheel_mode);

    std::vector<std::wstring> files;
    scan_music(dir + L"\\music", files);
    std::vector<fm::Station> stations;
    if (!files.empty()) stations.push_back({L"Local Music", ""});
    g_has_local = !files.empty();
    g_spotify_station = -1;
    if (g_cfg.spotify) {
        g_spotify_station = (int)stations.size();
        fm::Station sp;
        sp.name = L"Spotify";
        sp.media = 1;
        stations.push_back(std::move(sp));
    }
    if (g_cfg.apple_music) {
        fm::Station am;
        am.name = L"Apple Music";
        am.media = 2;
        stations.push_back(std::move(am));
    }
    write_text_if_missing(dir + L"\\youtube.txt", kDefaultYoutube);
    std::vector<std::string> yt_urls;
    std::vector<int> yt_station;
    g_data_dir = dir;
    g_yt_txt_time = file_time(dir + L"\\youtube.txt");
    const auto startup_source_limit = library_slot_limit();
    for (auto& s : load_youtube(dir + L"\\youtube.txt")) {
        if (stations.size() >= startup_source_limit) break;
        if (s.name.empty()) s.name = widen("YouTube " + std::to_string(yt_urls.size() + 1));
        const auto key=youtube_key(s.url);
        g_yt_known.push_back(key);
        g_yt_station[key] = (int)stations.size();
        yt_station.push_back((int)stations.size());
        yt_urls.push_back(s.url);
        stations.push_back(std::move(s));
    }
    // Plex: a source for each playlist named in plex.txt (and "library"); "*" adds the server's playlists
    // once they're read.
    write_text_if_missing(dir + L"\\plex.txt", kDefaultPlex);
    PlexSetup plex = load_plex(dir + L"\\plex.txt");
    std::vector<int> plex_station;   // per plex.sources entry: its station, or -1 ("*")
    if (plex.on()) {
        auto server=plex.cfg.server;
        while(!server.empty() && server.back()=='/')server.pop_back();
        if(server.find("://")==std::string::npos)server="http://"+server;
        plex_scope=source_key("plex:",server)+":";
        plex.cfg.dir = dir;
        for (const std::string& w : plex.sources) {
            if (w == "*") { plex_station.push_back(-1); continue; }
            if (stations.size() >= startup_source_limit) {
                plex_station.push_back(-1);
                continue;
            }
            fm::Station s;
            std::string lw = w;
            for (char& c : lw) c = (char)tolower((unsigned char)c);
            s.name = widen(lw == "library" ? std::string("Plex Library") : w);
            s.url = "plex:" + w;
            s.youtube = true;   // songs come in a list, like a YouTube playlist's
            plex_station.push_back((int)stations.size());
            stations.push_back(std::move(s));
        }
    } else if (!plex.cfg.server.empty() || !plex.cfg.token.empty()) {
        logf("plex: plex.txt needs both server= and token= filled in; Plex is off");
    }
    // Subsonic (Navidrome, Gonic, ...): the same, from subsonic.ini.
    write_text_if_missing(dir + L"\\subsonic.ini", fm::kDefaultSubsonicIni);
    fm::SubsonicConfig subsonic;
    if (std::string text; read_text(dir + L"\\subsonic.ini", text)) subsonic = fm::subsonic_parse(text);
    // Covers are for Custom's logo on the wheel: not downloaded without it. song_cover=0 at the start keeps
    // them downloading, so the setting can be turned on again in game.
    subsonic.covers = subsonic.covers && g_cfg.wheel_mode && !g_cfg.custom_logo.empty();
    const auto subsonic_wanted = fm::subsonic_sources(subsonic);
    std::vector<int> subsonic_station;   // per subsonic_wanted entry: its station, or -1 ("*", or no room)
    if (subsonic.on()) {
        subsonic_scope=source_key("subsonic:",subsonic.server)+":";
        subsonic.dir = dir;
        for (const auto& w : subsonic_wanted) {
            if (w.kind == fm::SubsonicSource::all_playlists || stations.size() >= startup_source_limit) {
                subsonic_station.push_back(-1);
                continue;
            }
            subsonic_station.push_back((int)stations.size());
            stations.push_back({widen(w.name), "subsonic:" + (w.key.empty() ? "name:" + w.name : w.key), true});
        }
    } else if (!subsonic.server.empty() || !subsonic.username.empty() || !subsonic.password.empty()) {
        logf("subsonic: subsonic.ini needs server=, username= and password= filled in; Subsonic is off");
    }

    logf("custom-radio: %zu music files, mode=%s, data folder %s", files.size(),
         g_cfg.wheel_mode ? "wheel" : g_cfg.radio_off_mode ? "radio_off" : "hotkey", narrow(dir).c_str());

    if (HMODULE xi = LoadLibraryW(L"xinput1_4.dll"))
        g_xinput = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xi, "XInputGetState"));
    fm::ds_pad_start(&logf);

    if (!api.has_natives()) {
        logf("custom-radio: host has no natives capability; plugin idle");
        flush_log_to_host();
        return VISE_OK;
    }
    if (!api.has_capability("script_tick")) {
        logf("custom-radio: host has no script_tick capability; plugin idle");
        flush_log_to_host();
        return VISE_OK;
    }
    if (stations.empty()) {
        // Nothing to play yet: Custom starts with an empty Local Music, which plays the songs put in the
        // music folder from now on (and YouTube links put in youtube.txt are added as they come).
        logf("custom-radio: no music files or YouTube links yet; songs put in %s\\music play a few seconds "
             "later, and links put in youtube.txt are added", narrow(dir).c_str());
        stations.push_back({L"Local Music", ""});
        g_has_local = true;
    }

    g_state_path = dir + L"\\state.ini";
    load_state();
    source_ids.fill({});
    for(size_t i=0;i<stations.size();++i){
        const auto& s=stations[i];
        if(s.media)source_ids[i]=s.media==1?"spotify":"apple";
        else if(s.url.empty())source_ids[i]="local";
        else if(s.url.starts_with("plex:")){
            const auto name=s.url.substr(5);
            source_ids[i]=upper(name)=="LIBRARY"?plex_id("library"):plex_scope+source_key("name:",name);
        }else if(s.url.starts_with("subsonic:")){
            const auto key=s.url.substr(9);
            source_ids[i]=key.starts_with("name:")?subsonic_scope+source_key("",key):subsonic_id(key);
        }else source_ids[i]=youtube_id(s.url);
    }
    const int start=initial_source(stations,plex.on() || subsonic.on());
    if(pending_source.empty() && g_saved_id.empty() && !g_saved_source.empty() &&
       narrow(stations[start].name)==g_saved_source)g_saved_id=source_ids[start];
    logf("custom-radio: Custom starts on its last source: %s", narrow(stations[start].name).c_str());
    fm::yt_cache_init(dir,g_cfg.yt_cache_mb);
    {
        fm::LevelConfig lc;
        lc.on = g_cfg.level_songs;
        lc.target = g_cfg.level_target;
        lc.album = g_cfg.level_album;
        fm::level_start(&logf, dir, lc, files);
    }
    {   // Watch the music folder for new songs (also when it's empty: then Local Music appears with them)
        CreateDirectoryW((dir + L"\\music").c_str(), nullptr);
        g_watch_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_watch = std::thread(watch_music, dir + L"\\music", files);
    }
    g_engine.start(&logf, std::move(stations), std::move(files), g_cfg.shuffle, g_cfg.volume, start);
    g_engine.set_radio_clock(g_cfg.radio_clock);
    {
        fm::SpotifyConfig sc;
        sc.player = g_cfg.spotify_player;
        sc.launch = g_cfg.spotify_launch;
        sc.apple_player = g_cfg.apple_music_player;
        sc.apple_launch = g_cfg.apple_music_launch;
        fm::spotify_set_available(g_cfg.spotify, g_cfg.apple_music);
        fm::spotify_start(&logf, sc);
        fm::spotcap_set_boost_db(g_cfg.spotify_boost);
        fm::game_feed_set_boost_db(g_cfg.music_boost);
    }
    if (!yt_urls.empty()) {
        fm::yt_start(&logf, yt_config(), yt_urls, [yt_station](int i, std::vector<fm::YtTrack> t) {
            if (i >= 0 && i < (int)yt_station.size()) g_engine.set_tracks(yt_station[i], std::move(t));
        });
    }
    if (plex.on()) {
        fm::plex_start(&logf, plex.cfg, plex.sources, server_list_sink("plex", plex_station, plex_id));
    }
    if (subsonic.on()) {
        fm::subsonic_start(&logf, subsonic, subsonic_wanted, server_list_sink("subsonic", subsonic_station, subsonic_id));
    }
    g_game_vol = g_cfg.game_radio_volume;
    if (g_cfg.media_slider >= 0 && g_cfg.media_slider < 6)
        fm::radio_volume_hook_install(&logf, fm::kSliderVars[g_cfg.media_slider]);
    if (g_cfg.wheel_mode && (g_cfg.play_from_radios || g_game_sound)) fm::radio_objects_install(&logf);
    logf("custom-radio: remembered: last choice %s", g_last_custom ? "Custom" : "another station");
    g_engine_started = true;

    // Custom's own logo: drawn into the hidden Thrillbilly station's logo slot (station_icon -1).
    if (g_cfg.wheel_mode && !g_cfg.custom_logo.empty()) {
        const std::wstring logo = dir + L"\\" + widen(g_cfg.custom_logo);
        const auto choice = choose_logo(g_cfg, logo);
        if (choice != LogoChoice::station) {
            const bool bundled = choice == LogoChoice::bundled;
            fm::wheel_set_icon_slot(-1);
            fm::custom_logo_start(&logf, bundled ? std::wstring{} : logo);
            logf("logo: using %s as Custom's logo", bundled ? "bundled CUSTOM artwork" : g_cfg.custom_logo.c_str());
            // Album covers in its place while songs play (set on and off in game with song_cover), and the
            // "off" picture while Custom isn't tuned in.
            if (!bundled) {
                const size_t dot = logo.find_last_of(L'.'), slash = logo.find_last_of(L"\\/");
                const std::wstring off = (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? logo.substr(0, dot) : logo) + L"-off.png";
                if (GetFileAttributesW(off.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    g_logo_off = off;
                    logf("logo: %s shows while Custom isn't tuned in", narrow(off.substr(off.find_last_of(L"\\/") + 1)).c_str());
                }
            }
            if ((subsonic.on() && subsonic.covers) || !g_logo_off.empty()) {
                fm::cover_tile_start(&logf);
                g_cover_tile = true;
            }
        }
    }

    if (api.register_tick(&on_tick, nullptr, &g_tick) == VISE_OK) {
        g_tick_registered = true;
        phone_start(host);   // answers the Bluetooth phone app, if it is installed
        // The wheel-open prompt is also an input signal when station text is borrowed.
        if (g_cfg.wheel_mode) fm::text_hook_install(&logf,kTemplateLabel);
        fm::pause_row::install(&logf,g_menu.act,host);
        logf("custom-radio: ready. %s", g_cfg.wheel_mode ? "Pick Custom on the radio wheel in a vehicle."
                                   : g_cfg.radio_off_mode ? "Set the radio wheel to OFF in a vehicle to hear Custom."
                                   : (g_cfg.key_toggle || g_cfg.pad_toggle) ? "In a vehicle use your assigned toggle."
                                   : "Hotkey mode: assign Toggle Custom Radio in Settings first.");
    }
    flush_log_to_host();
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (g_host.get() != host) return;
    phone_stop();
    if (g_tick_registered) g_host.unregister_tick(g_tick);
    g_tick_registered = false;
    native_panel.close();
    volume_saves.flush(GetTickCount64(),true);
    fm::pause_row::shutdown();
    if (g_muted_veh.valid()) {
        const vise::game::NativeInvoker inv(g_host);
        set_vehicle_radio_volume(inv, g_muted_veh, 1.0f);
        g_muted_veh = {};
    }
    fm::overlay_stop();
    fm::yt_stop();
    fm::plex_stop();
    if (g_cover_tile) fm::cover_tile_stop();
    fm::subsonic_stop();
    fm::custom_logo_stop();
    fm::radio_objects_uninstall();
    fm::world_mix_uninstall();
    fm::game_audio_uninstall();
    fm::ds_pad_stop();
    if (g_watch.joinable()) {   // before level_stop: the watch hands new songs to it
        SetEvent(g_watch_quit);
        g_watch.join();
    }
    if (g_watch_quit) { CloseHandle(g_watch_quit); g_watch_quit = nullptr; }
    fm::level_stop();
    if (g_engine_started) g_engine.stop();
    fm::spotify_stop(); // also releases capture before returning
    g_engine_started = false;
    flush_log_to_host();
    if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
    g_host = vise::Host(nullptr);
}
