// subsonic.hpp  --  music from a Subsonic-compatible server (Navidrome, Gonic, Airsonic, ...) on the Custom
// station (no game code here).
//
// The server's whole library, a shuffled selection of it and its playlists become music sources on Custom.
// Their songs are downloaded as they come up into cache\subsonic and play like local files (see
// server_music.hpp). Songs in a format the mod can't decode are converted to MP3 by the server.
//
// The lists are remembered in cache\subsonic-lists.json: at the next start Custom has them at once, while the
// server is asked again in the background. The library is read again only when the server's last scan
// changed, a playlist only when the server says it changed. Album covers come with the songs into
// cache\covers (256 x 256, the oldest go above 200 MB). subsonic_catalog() gives the lists to browse them.
#pragma once

#include <functional>
#include <memory>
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
    bool covers = true;     // download album covers (for the radio wheel)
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

// The lists as Custom has them, to browse (the phone app). A new snapshot each time a list changes; any thread.
struct SubsonicSong {
    std::string track_id;   // as on Custom ("subsonic-...")
    std::string title, artist, album, album_id;
    int number = 0;         // disc * 1000 + track, 0 = unknown
    double duration = 0;
};
struct SubsonicCatalog {
    struct List {
        std::string key;    // "library", "shuffle", "playlist:<server id>"
        std::string name;
        std::vector<SubsonicSong> songs;
    };
    unsigned version = 0;
    std::vector<std::shared_ptr<const List>> lists;
};
std::shared_ptr<const SubsonicCatalog> subsonic_catalog();

// The album cover of a Subsonic song (its track id), as a .jpg or .png file in cache\covers. False while it isn't
// there: it is then downloaded first (covers also come with each song that is downloaded), so ask again later.
// Also false for a song without a cover, and with covers off. Any thread.
bool subsonic_cover(const std::string& track_id, std::wstring& path);
// What a downloaded cover is, by its first bytes: ".jpg", ".png" or "" (not a picture the game can show).
std::string subsonic_image_type(const std::string& head);

// Subsonic's token: md5(password + salt) in lower case hex.
std::string subsonic_token(const std::string& password, const std::string& salt);
// What a downloaded file really is, by its first bytes: an extension the mod's decoders play, or "". A server
// can send something else than asked for (its own conversion settings, or an error message).
std::string subsonic_audio_type(const std::string& head);

} // namespace fm
