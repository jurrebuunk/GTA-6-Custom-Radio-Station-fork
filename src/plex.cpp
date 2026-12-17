// plex.cpp  --  music from a Plex Media Server (see plex.hpp).
//
// Plex's web API, as its own apps use it (answers asked for as JSON):
//   /library/sections                       the libraries (music ones have type "artist")
//   /library/sections/<key>/all?type=10      every song of a library
//   /playlists?playlistType=audio            the music playlists
//   /playlists/<ratingKey>/items             a playlist's songs
//   <a song's Media.Part.key>                the song's file, as it is on the server
//   /music/:/transcode/universal/start.mp3   the song converted to MP3 (formats the mod can't decode)
// Every request carries the token (X-Plex-Token).
#include "plex.hpp"
#include "json_lite.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace fm {
namespace {

using json::Json;
using json::JsonParser;
using server::lower;
using server::url_encode;
using server::widen;

LogFn g_log = nullptr;
PlexConfig g_cfg;
std::atomic<bool> g_quit{false};
std::thread g_lister;

struct Info {
    std::string part;    // the file's path on the server (Media.Part.key)
    std::string ext;     // ".mp3", ".flac", ... ; empty = have the server convert it to MP3
    std::string title;
};
std::mutex g_mu;
std::map<std::string, Info> g_info;   // by track id

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

// The server's address for a path on it, with the token.
std::string url_for(const std::string& path)
{
    std::string u = g_cfg.server + path;
    u += path.find('?') == std::string::npos ? '?' : '&';
    return u + "X-Plex-Token=" + url_encode(g_cfg.token);
}

// GET from the server: the answer into *body, or (file set) into that file. Returns the HTTP status.
// Plex's own certificate is made out to *.plex.direct, not to a home network address, so for https to such
// an address the name on the certificate isn't checked.
unsigned long http_get(const std::string& url, std::string* body, const std::wstring& file = {})
{
    server::Get get;
    get.url = url;
    get.agent = L"GTA6CustomRadio-Plex/1.0";
    get.headers = L"X-Plex-Product: GTA6 Custom Radio\r\n"
                  L"X-Plex-Client-Identifier: gta6-custom-radio\r\nX-Plex-Platform: Windows\r\n"
                  L"X-Plex-Token: " + widen(g_cfg.token) + L"\r\n";
    get.lan_any_certificate = true;
    get.quit = &g_quit;
    return server::http_get(get, body, file);
}

// GET a path as JSON: the MediaContainer object, or nullptr (and why, in the log, once per call site).
bool get_json(const std::string& path, Json& root, const Json*& mc, unsigned long* status = nullptr)
{
    std::string body;
    const unsigned long st = http_get(url_for(path), &body);
    if (status) *status = st;
    if (st != 200) return false;
    JsonParser ps{body.data(), body.data() + body.size()};
    if (!ps.value(root) || root.kind != Json::Obj) return false;
    mc = root.get("MediaContainer");
    return mc && mc->kind == Json::Obj;
}

// A string or a number in the JSON, as text (Plex sends ids as text, sizes as numbers).
std::string text(const Json& j, const char* k)
{
    const Json* v = j.get(k);
    if (!v) return {};
    if (v->kind == Json::Str) return v->str;
    if (v->kind == Json::Num) { char b[32]; snprintf(b, sizeof b, "%.0f", v->num); return b; }
    return {};
}

// What the mod's own decoders play, by Plex's container and codec names; empty = convert to MP3.
std::string extension_for(std::string container, std::string codec)
{
    container = lower(container);
    codec = lower(codec);
    if (container == "mp3") return ".mp3";
    if (container == "flac") return ".flac";
    if (container == "ogg") return codec == "vorbis" || codec.empty() ? ".ogg" : "";
    if (container == "wav") return ".wav";
    if (container == "mp4" || container == "m4a" || container == "m4b" || container == "mov") return ".m4a";
    if (container == "aac") return ".aac";
    if (container == "asf" || container == "wma") return ".wma";
    return "";
}

// Songs from a list answer (playlist items or a library's songs).
std::vector<YtTrack> tracks_from(const Json& mc)
{
    std::vector<YtTrack> out;
    const Json* md = mc.get("Metadata");
    if (!md || md->kind != Json::Arr) return out;
    std::lock_guard<std::mutex> lk(g_mu);
    for (const Json& m : md->arr) {
        if (m.kind != Json::Obj || (m.s("type") != "track" && !m.s("type").empty())) continue;
        const std::string rk = text(m, "ratingKey");
        const Json* media = m.get("Media");
        if (rk.empty() || !media || media->kind != Json::Arr || media->arr.empty()) continue;
        const Json& me = media->arr[0];
        const Json* parts = me.get("Part");
        if (!parts || parts->kind != Json::Arr || parts->arr.empty()) continue;
        const Json& pt = parts->arr[0];
        Info info;
        info.part = pt.s("key");
        if (info.part.empty()) continue;
        std::string container = pt.s("container");
        if (container.empty()) container = me.s("container");
        info.ext = extension_for(container, me.s("audioCodec"));
        if (me.n("audioChannels") > 2) info.ext.clear();   // surround: the server mixes it to stereo MP3
        YtTrack t;
        t.id = "plex-" + rk;
        t.title = m.s("title");
        t.artist = m.s("originalTitle");                    // the song's own artist, when not the album's
        if (t.artist.empty()) t.artist = m.s("grandparentTitle");
        t.duration = m.n("duration") / 1000.0;
        t.album = m.s("parentTitle");
        info.title = t.artist.empty() ? t.title : t.artist + " - " + t.title;
        g_info[t.id] = std::move(info);
        out.push_back(std::move(t));
    }
    return out;
}

bool reach_server(bool first)
{
    Json root;
    const Json* mc = nullptr;
    unsigned long st = 0;
    if (get_json("/library/sections", root, mc, &st)) return true;
    if (!first) return false;
    if (st == 401)
        L("plex: the server refused the token (HTTP 401): check token= in plex.txt");
    else if (st)
        L("plex: the server answered HTTP %lu; trying again every 30 s", st);
    else
        L("plex: can't reach the server at %s (is Plex running? is the address right?); trying again every 30 s",
          g_cfg.server.c_str());
    return false;
}

std::vector<YtTrack> library_tracks()
{
    std::vector<YtTrack> all;
    Json root;
    const Json* mc = nullptr;
    if (!get_json("/library/sections", root, mc)) return all;
    const Json* dirs = mc->get("Directory");
    if (!dirs || dirs->kind != Json::Arr) return all;
    for (const Json& d : dirs->arr) {
        if (d.kind != Json::Obj || d.s("type") != "artist" || g_quit) continue;
        Json r2;
        const Json* mc2 = nullptr;
        if (!get_json("/library/sections/" + text(d, "key") + "/all?type=10", r2, mc2)) {
            L("plex: couldn't read the library '%s'", d.s("title").c_str());
            continue;
        }
        auto t = tracks_from(*mc2);
        L("plex: library '%s': %zu song(s)", d.s("title").c_str(), t.size());
        all.insert(all.end(), std::make_move_iterator(t.begin()), std::make_move_iterator(t.end()));
    }
    return all;
}

struct Playlist { std::string name, key; };

std::vector<Playlist> playlists()
{
    std::vector<Playlist> out;
    Json root;
    const Json* mc = nullptr;
    if (!get_json("/playlists?playlistType=audio", root, mc)) return out;
    if (const Json* md = mc->get("Metadata"); md && md->kind == Json::Arr)
        for (const Json& m : md->arr)
            if (m.kind == Json::Obj && !text(m, "ratingKey").empty()) out.push_back({m.s("title"), text(m, "ratingKey")});
    return out;
}

std::vector<YtTrack> playlist_tracks(const Playlist& p)
{
    Json root;
    const Json* mc = nullptr;
    if (!get_json("/playlists/" + p.key + "/items", root, mc)) return {};
    return tracks_from(*mc);
}

void lister(std::vector<std::string> wanted, std::function<void(int, std::string, std::vector<YtTrack>, std::string)> on_list)
{
    for (bool first = true; !reach_server(first); first = false)
        for (int i = 0; i < 300 && !g_quit; ++i) Sleep(100);
    if (g_quit) return;
    L("plex: connected to %s", g_cfg.server.c_str());
    std::vector<Playlist> lists;
    bool have_lists = false;
    std::set<std::string> named;   // playlists asked for by name: "*" leaves them out
    for (const auto& w : wanted)
        if (w != "*" && lower(w) != "library") named.insert(lower(w));
    for (size_t i = 0; i < wanted.size() && !g_quit; ++i) {
        const std::string& w = wanted[i];
        if (lower(w) == "library") {
            on_list((int)i, w, library_tracks(), "library");
            continue;
        }
        if (!have_lists) {
            lists = playlists();
            have_lists = true;
            L("plex: %zu music playlist(s) on the server", lists.size());
        }
        if (w == "*") {
            for (const Playlist& p : lists) {
                if (named.count(lower(p.name)) || g_quit) continue;
                auto t = playlist_tracks(p);
                L("plex: playlist '%s': %zu song(s)", p.name.c_str(), t.size());
                if (!t.empty()) on_list(-1, p.name, std::move(t), p.key);
            }
            continue;
        }
        const auto it = std::find_if(lists.begin(), lists.end(), [&](const Playlist& p) { return lower(p.name) == lower(w); });
        if (it == lists.end()) {
            L("plex: there's no music playlist named '%s' on the server", w.c_str());
            on_list((int)i, w, {}, {});
            continue;
        }
        auto t = playlist_tracks(*it);
        L("plex: playlist '%s': %zu song(s)", it->name.c_str(), t.size());
        on_list((int)i, w, std::move(t), it->key);
    }
}

// Downloads a song for the cache (see SongCache::Fetch).
std::string fetch(const std::string& id, const std::wstring& file)
{
    Info info;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const auto it = g_info.find(id);
        if (it != g_info.end()) info = it->second;
    }
    if (info.part.empty()) return {};
    const ULONGLONG t0 = GetTickCount64();
    unsigned long st;
    std::string ext = info.ext;
    if (!ext.empty()) {
        st = http_get(url_for(info.part), nullptr, file);
    } else {
        ext = ".mp3";
        st = http_get(url_for("/music/:/transcode/universal/start.mp3?path=" +
                              url_encode("/library/metadata/" + id.substr(5)) +
                              "&mediaIndex=0&partIndex=0&protocol=http&directPlay=0&directStream=0&musicBitrate=320"),
                      nullptr, file);
    }
    if (st == 200) {
        L("plex: got %s (%s, %.1f s)", info.title.c_str(), ext.c_str() + 1, (GetTickCount64() - t0) / 1000.0);
        return ext;
    }
    if (!g_quit)
        L("plex: couldn't get %s from the server (%s, HTTP %lu)", info.title.c_str(),
          info.ext.empty() ? "converted to mp3" : "file", st);
    return {};
}

} // namespace

void plex_start(LogFn log, const PlexConfig& cfg, std::vector<std::string> wanted,
                std::function<void(int, std::string, std::vector<YtTrack>, std::string)> on_list)
{
    g_log = log;
    g_cfg = cfg;
    while (!g_cfg.server.empty() && g_cfg.server.back() == '/') g_cfg.server.pop_back();
    if (g_cfg.server.find("://") == std::string::npos) g_cfg.server = "http://" + g_cfg.server;
    CreateDirectoryW((cfg.dir + L"\\cache").c_str(), nullptr);
    g_quit = false;
    L("plex: server %s, %zu source(s) asked for in plex.txt", g_cfg.server.c_str(), wanted.size());
    plex_songs().start(log, cfg.dir + L"\\cache\\plex", g_cfg.cache_mb, fetch);
    g_lister = std::thread(lister, std::move(wanted), std::move(on_list));
}

void plex_stop()
{
    g_quit = true;
    if (g_lister.joinable()) g_lister.join();
    plex_songs().stop();
}

SongCache& plex_songs()
{
    static SongCache songs("plex-");
    return songs;
}

} // namespace fm
