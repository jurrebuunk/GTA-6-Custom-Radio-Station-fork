// subsonic.hpp  --  music from a Subsonic-compatible server (Navidrome, Gonic, Airsonic, ...) on the Custom
// station (no game code here).
//
// The server's whole library, a shuffled selection of it and its playlists become music sources on Custom.
// Their songs are downloaded as they come up into cache\subsonic and play like local files (see
// server_music.hpp). Songs in a format the mod can't decode are converted to MP3 by the server.
//
// The lists are remembered in cache\subsonic-lists.json: at the next start Custom has them at once, while the
// server is asked again in the background. The library is read again only when the server's last scan
// changed, a playlist only when the server says it changed.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "server_music.hpp"

namespace fm {

struct SubsonicConfig {
    std::wstring dir;       // plugins\gta6-custom-radio (songs are kept in cache\subsonic)
    std::string server;     // e.g. http://192.168.1.20:4533, without a slash at the end
    std::string username;   // neither of these is ever written to the log
    std::string password;
    bool library = true;    // a source with all the music
    bool shuffle = true;    // a source with a random selection
    std::vector<std::string> playlists = {"*"};   // by name; "*" = every playlist
    int max_bitrate = 0;    // kbit/s; songs above it are converted to MP3 (0 = as they are on the server)
    int cache_mb = 2048;    // song cache size limit
    bool remember_lists = true;   // keep the lists for the next start (not in subsonic.ini)
    int retry_s = 30;       // between tries when the server doesn't answer (not in subsonic.ini)
    bool on() const { return !server.empty() && !username.empty() && !password.empty(); }
};

extern const char kDefaultSubsonicIni[];
SubsonicConfig subsonic_parse(const std::string& ini);   // the text of subsonic.ini

struct SubsonicSource {
    enum Kind { library, shuffle, playlist, all_playlists } kind;
    std::string name;       // shown on Custom
    std::string key;        // library, shuffle: the key on_list gives; empty for playlists
};
std::vector<SubsonicSource> subsonic_sources(const SubsonicConfig& cfg);

// on_list(index, name, tracks, key) runs on Subsonic's thread: index = the entry of `wanted` it answers, or -1
// for a playlist found through "*" (a new source to add); key = what stays the same when a playlist is
// renamed. An empty list = there's nothing to play, or the server refused the login.
void subsonic_start(LogFn log, const SubsonicConfig& cfg, std::vector<SubsonicSource> wanted,
                    std::function<void(int, std::string, std::vector<YtTrack>, std::string)> on_list);
void subsonic_stop();

// Subsonic songs share YouTube's track list type; their ids start with "subsonic-".
SongCache& subsonic_songs();

// Subsonic's token: md5(password + salt) in lower case hex.
std::string subsonic_token(const std::string& password, const std::string& salt);
// What a downloaded file really is, by its first bytes: an extension the mod's decoders play, or "". A server
// can send something else than asked for (its own conversion settings, or an error message).
std::string subsonic_audio_type(const std::string& head);

// The album cover of a Subsonic song (its track id), 256 pixels, as a .jpg or .png file in cache\covers (the oldest
// go above 200 MB). False while it isn't there: it is then downloaded, so ask again a moment later. Also false for
// a song without a cover. Any thread. (This fork only: for the Jacked phone app.)
bool subsonic_cover(const std::string& track_id, std::wstring& path);
// What a downloaded cover is, by its first bytes: ".jpg", ".png" or "" (not a picture that can be shown).
std::string subsonic_image_type(const std::string& head);

} // namespace fm
