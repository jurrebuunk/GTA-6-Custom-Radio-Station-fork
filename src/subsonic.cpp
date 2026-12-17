// subsonic.cpp  --  music from a Subsonic-compatible server (see subsonic.hpp).
//
// The Subsonic API (subsonic.org/pages/api.jsp, opensubsonic.netlify.app), answers asked for as JSON:
//   ping               is the server there, and is the login right?
//   search3            an empty search lists every song (Navidrome, Gonic, other OpenSubsonic servers)
//   getAlbumList2, getAlbum   the same by album, for servers whose empty search finds nothing
//   getRandomSongs     a random selection
//   getPlaylists, getPlaylist
//   getIndexes, getScanStatus   when the library last changed, for the remembered lists
//   stream             a song: format=raw as it is on the server, format=mp3 converted
//   getCoverArt        an album cover, 256 pixels
// Every request carries a token made from the password and a new random salt; the password itself is never
// sent. Version 1.13.0 is the oldest with tokens: asking for a newer one would shut out older servers.
//
// Nothing that comes with a login (addresses of requests, the server's own error texts) goes to the log, and
// nothing of the login goes into the remembered lists (the user name only as part of a hash).
#include "subsonic.hpp"
#include "json_lite.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace fm {

const char kDefaultSubsonicIni[] =
    "# GTA6 Custom Radio - Subsonic servers: Navidrome, Gonic, Airsonic and others\n"
    "#\n"
    "# Plays the music on your server on the Custom station. Fill in server=, username= and password=\n"
    "# below, then restart the game. Lines starting with # or ; are ignored.\n"
    "#\n"
    "# server: the address you open in a browser, with its port, e.g. http://192.168.1.20:4533\n"
    "#   Outside your home network use https://. The certificate must be one that Windows trusts.\n"
    "# password: never sent to the server as it is, and never written to the log. But it can be read here:\n"
    "#   keep this file to yourself, and use a separate account on the server if you can.\n"
    "#   If it begins or ends with a space, put it in \"quotes\".\n"
    "\n"
    "server=\n"
    "username=\n"
    "password=\n"
    "\n"
    "# What to add to Custom. library: all the music. shuffle: 500 random songs, new ones at every start.\n"
    "library=1\n"
    "shuffle=1\n"
    "# playlist: * for every playlist, or the name of one. For more, add a playlist= line for each.\n"
    "# Empty for none.\n"
    "playlist=*\n"
    "\n"
    "# max_bitrate: songs above this many kbit/s are converted to MP3 by the server (32 to 320).\n"
    "# 0 plays them as they are. Formats the mod can't play (like Opus) are always converted.\n"
    "max_bitrate=0\n"
    "# Songs are downloaded as they come up and kept in cache\\subsonic, up to cache_mb MB.\n"
    "cache_mb=2048\n"
    "# covers: 1 = download the album covers, for Custom's logo on the radio wheel (song_cover in radio.ini).\n"
    "covers=1\n";

namespace {

using json::Json;
using json::JsonParser;
using server::lower;
using server::url_encode;
using OnList = std::function<void(int, std::string, std::vector<YtTrack>, std::string)>;

constexpr int kPage = 500;             // the most the API gives at once
constexpr size_t kMaxSongs = 100000;   // of a library
constexpr int kCoverPixels = 256;
constexpr unsigned long long kCoverBytes = 200ull << 20;

LogFn g_log = nullptr;
SubsonicConfig g_cfg;
std::atomic<bool> g_quit{false};
std::thread g_lister;

// A song as the server lists it.
struct Song {
    std::string id;       // the server's
    std::string ext;      // ".mp3", ".flac", ... ; empty = have the server convert it to MP3
    std::string title, artist;
    std::string cover;    // the server's id of its cover; empty = none
    double duration = 0;
    std::string album, album_id;   // for browsing on the phone
    int number = 0;       // disc * 1000 + track, 0 = unknown
};

// What a track id stands for, to download it.
struct Info {
    std::string id;       // the server's
    std::string ext;
    std::string title;    // for the log
    std::string cover;
};
std::mutex g_mu;
std::map<std::string, Info> g_info;   // by track id

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string trim(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string hex(const unsigned char* p, size_t n)
{
    std::string out;
    char b[3];
    for (size_t i = 0; i < n; ++i) { snprintf(b, sizeof b, "%02x", p[i]); out += b; }
    return out;
}

std::string md5(const std::string& s)
{
    unsigned char h[16];
    if (BCryptHash(BCRYPT_MD5_ALG_HANDLE, nullptr, 0, (PUCHAR)s.data(), (ULONG)s.size(), h, sizeof h) < 0) return {};
    return hex(h, sizeof h);
}

// The address as it is used and logged: with http:// or https://, and nothing but the host, port and path.
std::string clean_server(std::string s)
{
    if (s.empty()) return s;
    if (s.find("://") == std::string::npos) s = "http://" + s;
    s = s.substr(0, s.find_first_of("?#"));
    const size_t host = s.find("://") + 3;
    const size_t at = s.substr(0, s.find('/', host)).rfind('@');
    if (at != std::string::npos && at >= host) s.erase(host, at + 1 - host);   // a login in the address
    const auto strip = [&] { while (s.size() > host && s.back() == '/') s.pop_back(); };
    strip();
    if (s.size() > host + 5 && lower(s.substr(s.size() - 5)) == "/rest") s.resize(s.size() - 5);
    strip();
    return s.size() > host ? s : std::string();
}

// The address of a request, with the login. Empty = Windows couldn't make the token.
std::string url_for(const std::string& method, const std::string& args)
{
    unsigned char r[12];
    if (BCryptGenRandom(nullptr, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    const std::string salt = hex(r, sizeof r), token = subsonic_token(g_cfg.password, salt);
    if (token.empty()) return {};
    return g_cfg.server + "/rest/" + method + ".view?u=" + url_encode(g_cfg.username) + "&t=" + token + "&s=" + salt +
           "&v=1.13.0&c=GTA6CustomRadio&f=json" + (args.empty() ? "" : "&" + args);
}

unsigned long http_get(const std::string& url, std::string* body, const std::wstring& file = {})
{
    if (url.empty()) return 0;
    server::Get get;
    get.url = url;
    get.agent = L"GTA6CustomRadio-Subsonic/1.0";
    get.receive_ms = 30000;
    get.quit = &g_quit;
    return server::http_get(get, body, file);
}

void wait_s(int s)
{
    for (int i = 0; i < s * 10 && !g_quit; ++i) Sleep(100);
}

// A string or a number in the JSON, as text: servers differ in how they send ids, and older ones send a
// title like "1979" as a number.
std::string text(const Json& j, const char* k)
{
    const Json* v = j.get(k);
    if (!v) return {};
    if (v->kind == Json::Str) return v->str;
    if (v->kind == Json::Num) { char b[32]; snprintf(b, sizeof b, "%.15g", v->num); return b; }
    return {};
}

bool flag(const Json& j, const char* k)
{
    const Json* v = j.get(k);
    return v && v->kind == Json::Bool && v->num != 0;
}

// A list in an answer. Older servers send a list of one as the thing itself.
std::vector<const Json*> list(const Json* parent, const char* k)
{
    std::vector<const Json*> out;
    const Json* v = parent ? parent->get(k) : nullptr;
    if (v && v->kind == Json::Obj) out.push_back(v);
    if (v && v->kind == Json::Arr)
        for (const Json& e : v->arr)
            if (e.kind == Json::Obj) out.push_back(&e);
    return out;
}

// The error code in an answer; 0 = none, -1 = not an answer of a Subsonic server.
int answer_error(const std::string& body, Json& root, const Json*& answer)
{
    JsonParser ps{body.data(), body.data() + body.size()};
    answer = ps.value(root) && root.kind == Json::Obj ? root.get("subsonic-response") : nullptr;
    if (!answer || answer->kind != Json::Obj) return -1;
    if (answer->s("status") == "ok") return 0;
    const Json* e = answer->get("error");
    const int code = e ? atoi(text(*e, "code").c_str()) : 0;
    return code > 0 ? code : -1;
}

enum class Reply {
    ok,
    error,         // the server won't or can't: asking again gives the same
    refused,       // the login
    unreachable,   // no answer (now)
};
struct Answer {
    Reply reply = Reply::unreachable;
    unsigned long http = 0;
    int code = 0;                   // the API's error code
    Json root;
    const Json* body = nullptr;     // in root
    const Json* get(const char* k) const { return body ? body->get(k) : nullptr; }
};

void call(Answer& a, const std::string& method, const std::string& args = {}, int tries = 3)
{
    while (tries-- > 0 && !g_quit) {
        a = Answer{};
        std::string body;
        a.http = http_get(url_for(method, args), &body);
        if (a.http == 401 || a.http == 403) { a.reply = Reply::refused; return; }
        if (a.http == 200) {
            a.code = answer_error(body, a.root, a.body);
            a.reply = a.code == 0 ? Reply::ok : a.code >= 40 && a.code <= 44 ? Reply::refused : Reply::error;
            return;
        }
        if (a.http >= 400 && a.http < 500 && a.http != 408 && a.http != 429) { a.reply = Reply::error; return; }
        if (tries > 0) wait_s(2);   // no answer, or the server has trouble: maybe just for a moment
    }
}

// What the mod's own decoders play, by the file's extension on the server; empty = convert to MP3.
std::string extension_for(const Json& song)
{
    if (song.n("channelCount") > 2) return {};   // surround: the server mixes it to stereo MP3
    const std::string suffix = lower(text(song, "suffix"));
    if (suffix == "ogg" || suffix == "oga") return lower(text(song, "contentType")).find("opus") == std::string::npos ? ".ogg" : "";
    if (suffix == "mp4" || suffix == "m4b") return ".m4a";
    for (const char* e : {"mp3", "flac", "wav", "m4a", "aac", "wma"})
        if (suffix == e) return "." + suffix;
    return {};
}

std::vector<Song> songs_from(const std::vector<const Json*>& list)
{
    std::vector<Song> out;
    for (const Json* s : list) {
        Song song;
        song.id = text(*s, "id");
        if (song.id.empty() || flag(*s, "isDir") || flag(*s, "isVideo")) continue;
        song.ext = extension_for(*s);
        const double rate = s->n("bitRate");
        if (g_cfg.max_bitrate && (rate <= 0 || rate > g_cfg.max_bitrate)) song.ext.clear();
        song.title = text(*s, "title");
        song.artist = text(*s, "displayArtist");
        if (song.artist.empty()) song.artist = text(*s, "artist");
        song.duration = s->n("duration");
        song.cover = text(*s, "coverArt");
        song.album = text(*s, "album");
        song.album_id = text(*s, "albumId");
        if (song.album_id.empty() && !song.album.empty()) song.album_id = text(*s, "parent");
        song.number = (int)std::clamp(s->n("discNumber"), 0.0, 999.0) * 1000 + (int)std::clamp(s->n("track"), 0.0, 999.0);
        out.push_back(std::move(song));
    }
    return out;
}

// The songs as Custom plays them; each one's server id is kept for downloading it.
std::vector<YtTrack> tracks_for(const std::vector<Song>& songs, std::vector<SubsonicSong>* browse = nullptr)
{
    std::vector<YtTrack> out;
    out.reserve(songs.size());
    if (browse) browse->reserve(songs.size());
    std::lock_guard<std::mutex> lk(g_mu);
    for (const Song& s : songs) {
        // The server's id can have any characters, and upper and lower case can mean different songs: its hash
        // is the file's name in the cache. Another server or bitrate is another file.
        const std::string hash = md5(g_cfg.server + "\n" + s.id + "\n" +
                                     (s.ext.empty() ? "mp3 " + std::to_string(g_cfg.max_bitrate) : "raw"));
        if (hash.empty()) continue;
        YtTrack t;
        t.id = "subsonic-" + hash;
        t.title = s.title;
        t.artist = s.artist;
        t.duration = s.duration;
        g_info[t.id] = Info{s.id, s.ext, s.artist.empty() ? s.title : s.artist + " - " + s.title, s.cover};
        if (browse) browse->push_back({t.id, s.title, s.artist, s.album, s.album_id, s.number, s.duration});
        out.push_back(std::move(t));
    }
    return out;
}

// Adds a page to a list. False = nothing new in it: some servers repeat the last page instead of an empty one.
bool add_page(std::vector<Song>& all, std::set<std::string>& seen, std::vector<Song> page)
{
    const size_t before = all.size();
    for (Song& s : page)
        if (all.size() < kMaxSongs && seen.insert(s.id + "\n" + s.ext).second) all.push_back(std::move(s));
    return all.size() > before;
}

Reply library_by_album(std::vector<Song>& all)
{
    std::set<std::string> songs, albums;
    for (int offset = 0; !g_quit;) {
        Answer a;
        call(a, "getAlbumList2", "type=alphabeticalByName&size=" + std::to_string(kPage) + "&offset=" + std::to_string(offset));
        if (a.reply != Reply::ok) return a.reply;
        const auto page = list(a.get("albumList2"), "album");
        bool more = false;
        for (const Json* al : page) {
            const std::string id = text(*al, "id");
            if (id.empty() || !albums.insert(id).second) continue;
            more = true;
            Answer b;
            call(b, "getAlbum", "id=" + url_encode(id));
            if (b.reply == Reply::error) continue;   // this one can't be read
            if (b.reply != Reply::ok) return b.reply;
            add_page(all, songs, songs_from(list(b.get("album"), "song")));
            if (all.size() >= kMaxSongs) return Reply::ok;
        }
        if (!more) return Reply::ok;
        offset += (int)page.size();
    }
    return Reply::unreachable;
}

Reply library_songs(std::vector<Song>& all)
{
    std::set<std::string> seen;
    for (int offset = 0; !g_quit;) {
        Answer a;
        call(a, "search3", "query=&artistCount=0&albumCount=0&songCount=" + std::to_string(kPage) +
                               "&songOffset=" + std::to_string(offset));
        if (a.reply != Reply::ok && a.reply != Reply::error) return a.reply;
        const auto page = list(a.get("searchResult3"), "song");
        if (!offset && page.empty()) return library_by_album(all);
        if (a.reply == Reply::error) return a.reply;
        if (page.empty() || !add_page(all, seen, songs_from(page)) || all.size() >= kMaxSongs) return Reply::ok;
        offset += (int)page.size();
    }
    return Reply::unreachable;
}

Reply shuffled_songs(std::vector<Song>& all)
{
    Answer a;
    call(a, "getRandomSongs", "size=" + std::to_string(kPage));
    all = songs_from(list(a.get("randomSongs"), "song"));
    return a.reply;
}

struct Playlist { std::string name, id, changed; };

Reply playlists(std::vector<Playlist>& out)
{
    Answer a;
    call(a, "getPlaylists");
    for (const Json* p : list(a.get("playlists"), "playlist")) {
        if (text(*p, "id").empty()) continue;
        // When it was changed, and how many songs it has: both, as some servers don't update one of them.
        const std::string changed = text(*p, "changed");
        out.push_back({text(*p, "name"), text(*p, "id"), changed.empty() ? std::string() : changed + "/" + text(*p, "songCount")});
    }
    return a.reply;
}

Reply playlist_songs(const Playlist& p, std::vector<Song>& all)
{
    Answer a;
    call(a, "getPlaylist", "id=" + url_encode(p.id));
    all = songs_from(list(a.get("playlist"), "entry"));
    return a.reply;
}

// What changes when the library changes, as far as the server tells: when it was last scanned or changed,
// how many songs it has, and its newest album. Servers say different parts of it (Gonic: the count). Empty =
// it says too little, or it is scanning right now: the library is then read again. Edited tags that change
// none of these are read at the latest a day later (kListsDays).
std::string library_stamp()
{
    std::string stamp;
    Answer a;
    call(a, "getIndexes", {}, 1);
    if (const Json* ix = a.reply == Reply::ok ? a.get("indexes") : nullptr) {
        const std::string m = text(*ix, "lastModified");
        if (!m.empty() && m != "0") stamp += " modified=" + m;
    }
    Answer b;
    call(b, "getScanStatus", {}, 1);
    bool counted = false;
    if (const Json* st = b.reply == Reply::ok ? b.get("scanStatus") : nullptr) {
        if (flag(*st, "scanning")) return {};
        for (const char* k : {"count", "lastScan"}) {
            const std::string v = text(*st, k);
            if (!v.empty()) stamp += std::string(" ") + k + "=" + v;
        }
        counted = !text(*st, "count").empty();
    }
    Answer c;
    call(c, "getAlbumList2", "type=newest&size=1", 1);
    const auto newest = c.reply == Reply::ok ? list(c.get("albumList2"), "album") : std::vector<const Json*>{};
    if (!newest.empty()) stamp += " newest=" + text(*newest[0], "id") + "@" + text(*newest[0], "created");
    const bool enough = stamp.find(" modified=") != std::string::npos || stamp.find(" lastScan=") != std::string::npos ||
                        (counted && !newest.empty());
    return enough ? stamp : std::string();
}

// Why the server can't be used, for the log.
std::string problem(const Answer& a)
{
    if (a.code == 41)
        return "the server doesn't take tokens for this account (an LDAP account?): use an account made on the server itself";
    if (a.code >= 42 && a.code <= 44) return "the server doesn't take a user name and password from apps";
    if (a.code == 40) return "wrong username or password: check subsonic.ini";
    if (a.reply == Reply::refused)
        return "the server, or a proxy before it, refused the login (HTTP " + std::to_string(a.http) + "): check subsonic.ini";
    if (a.code == 20 || a.code == 30) return "the server and the mod don't speak the same Subsonic version";
    if (a.code > 0) return "the server answered with error " + std::to_string(a.code);
    if (a.http == 200) return "what answers there isn't a Subsonic server: check server= in subsonic.ini";
    if (a.http) return "the server answered HTTP " + std::to_string(a.http) + ": check server= in subsonic.ini";
    return "no answer (is the server running? is the address right? for https, does Windows trust its certificate?)";
}

// ---- the lists, remembered for the next start ------------------------------------------------------
struct List {
    std::string key;       // "library", "shuffle", "playlist:<id>"
    std::string name;
    std::string changed;   // a playlist's change stamp (see playlists())
    std::vector<Song> songs;
};
constexpr long long kListsDays = 1;   // the library is read again at least this often
struct Lists {
    std::string stamp;     // library_stamp() when the library was read
    long long library_day = 0;   // the day (since 1601) the library was last read from the server
    std::vector<List> lists;   // in the order they came
    const List* find(const std::string& key) const
    {
        for (const List& l : lists) if (l.key == key) return &l;
        return nullptr;
    }
    void put(List l)
    {
        for (List& o : lists) if (o.key == l.key) { o = std::move(l); return; }
        lists.push_back(std::move(l));
    }
};
Lists g_old;                               // read at the start (lister thread)
Lists g_new;                               // as the server gives them now; written when all are read
std::map<std::string, std::string> g_given;   // what each source got last: key -> fingerprint (lister thread)

// The lists for browsing (the phone app): a new snapshot each time one changes.
std::mutex g_catalog_mu;
std::shared_ptr<const SubsonicCatalog> g_catalog = std::make_shared<SubsonicCatalog>();
void publish(std::shared_ptr<const SubsonicCatalog::List> list)
{
    std::lock_guard<std::mutex> lk(g_catalog_mu);
    auto next = std::make_shared<SubsonicCatalog>(*g_catalog);
    next->version = g_catalog->version + 1;
    bool found = false;
    for (auto& l : next->lists)
        if (l->key == list->key) { l = list; found = true; }
    if (!found) next->lists.push_back(std::move(list));
    g_catalog = std::move(next);
}

std::wstring lists_file() { return g_cfg.dir + L"\\cache\\subsonic-lists.json"; }

long long today()
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (long long)(((unsigned long long)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 864000000000ull);
}

// The lists belong to this server, account and bitrate limit (the user name only goes in hashed).
std::string lists_owner() { return md5(g_cfg.server + "\n" + g_cfg.username + "\n" + std::to_string(g_cfg.max_bitrate)); }

std::string quote(const std::string& s)
{
    std::string o = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", (unsigned char)c); o += b; }
        else o += c;
    }
    return o + "\"";
}

bool save_lists(const Lists& r)
{
    std::string o = "{\"version\":2,\"owner\":" + quote(lists_owner()) + ",\"stamp\":" + quote(r.stamp) +
                    ",\"library_day\":" + std::to_string(r.library_day) + ",\"lists\":[";
    for (size_t i = 0; i < r.lists.size(); ++i) {
        const List& l = r.lists[i];
        o += std::string(i ? "," : "") + "\n{\"key\":" + quote(l.key) + ",\"name\":" + quote(l.name) +
             ",\"changed\":" + quote(l.changed) + ",\"songs\":[";
        for (size_t k = 0; k < l.songs.size(); ++k) {
            const Song& s = l.songs[k];
            char d[32];
            snprintf(d, sizeof d, "%.3f", s.duration);
            o += std::string(k ? "," : "") + "[" + quote(s.id) + "," + quote(s.ext) + "," + quote(s.title) + "," +
                 quote(s.artist) + "," + quote(s.cover) + "," + d + "," + quote(s.album) + "," + quote(s.album_id) + "," +
                 std::to_string(s.number) + "]";
        }
        o += "]}";
    }
    o += "\n]}\n";
    const std::wstring file = lists_file(), part = file + L".part";
    FILE* f = _wfopen(part.c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(o.data(), 1, o.size(), f) == o.size();
    if (fclose(f) != 0 || !ok || !MoveFileExW(part.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(part.c_str());
        return false;
    }
    return true;
}

bool load_lists(Lists& r)
{
    r = Lists{};
    std::string body;
    if (FILE* f = _wfopen(lists_file().c_str(), L"rb")) {
        char b[65536];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) body.append(b, n);
        fclose(f);
    }
    Json root;
    JsonParser ps{body.data(), body.data() + body.size()};
    if (body.empty() || !ps.value(root) || root.kind != Json::Obj || root.n("version") != 2 || root.s("owner") != lists_owner())
        return false;
    r.stamp = root.s("stamp");
    r.library_day = (long long)root.n("library_day");
    for (const Json* l : list(&root, "lists")) {
        List one{l->s("key"), l->s("name"), l->s("changed"), {}};
        if (const Json* songs = l->get("songs"); songs && songs->kind == Json::Arr)
            for (const Json& s : songs->arr) {
                if (s.kind != Json::Arr || s.arr.size() != 9 || s.arr[0].kind != Json::Str || s.arr[0].str.empty()) continue;
                Song song{s.arr[0].str, s.arr[1].str, s.arr[2].str, s.arr[3].str, s.arr[4].str, s.arr[5].num,
                          s.arr[6].str, s.arr[7].str, (int)s.arr[8].num};
                one.songs.push_back(std::move(song));
            }
        if (!one.key.empty() && !one.songs.empty()) r.lists.push_back(std::move(one));
    }
    return true;
}

std::string fingerprint(const std::vector<Song>& songs)
{
    std::string all;
    for (const Song& s : songs) {
        char d[32];
        snprintf(d, sizeof d, "%.3f", s.duration);
        all += s.id + '\x1f' + s.ext + '\x1f' + s.title + '\x1f' + s.artist + '\x1f' + s.cover + '\x1f' + d + '\x1f' + s.album +
               '\x1f' + s.album_id + '\x1f' + std::to_string(s.number) + '\x1e';
    }
    return md5(all) + ":" + std::to_string(songs.size());
}

// Gives a source its songs, unless it has these already.
void give(const OnList& on_list, int i, const std::string& name, const std::string& key, const std::vector<Song>& songs)
{
    const std::string what = key.empty() ? "#" + std::to_string(i) : key;
    const std::string fp = fingerprint(songs);
    const auto it = g_given.find(what);
    if (it != g_given.end() && it->second == fp) return;
    g_given[what] = fp;
    auto browse = std::make_shared<SubsonicCatalog::List>();
    browse->key = what;
    browse->name = name;
    auto tracks = tracks_for(songs, &browse->songs);
    publish(std::move(browse));
    on_list(i, name, std::move(tracks), key);
}

bool given(const std::string& key) { return g_given.count(key) != 0; }

bool is_playlist(const std::string& key) { return key.rfind("playlist:", 0) == 0; }

// At the start: the lists from last time, so Custom has them at once.
void give_remembered(const std::vector<SubsonicSource>& wanted, const OnList& on_list)
{
    if (!g_cfg.remember_lists || !load_lists(g_old)) return;
    std::set<std::string> named;
    for (const SubsonicSource& w : wanted)
        if (w.kind == SubsonicSource::playlist) named.insert(lower(w.name));
    size_t n = 0;
    for (int i = 0; i < (int)wanted.size(); ++i) {
        const SubsonicSource& w = wanted[i];
        if (w.kind == SubsonicSource::library || w.kind == SubsonicSource::shuffle) {
            if (const List* l = g_old.find(w.key)) { give(on_list, i, w.name, w.key, l->songs); ++n; }
        } else if (w.kind == SubsonicSource::playlist) {
            for (const List& l : g_old.lists)
                if (is_playlist(l.key) && lower(l.name) == lower(w.name)) { give(on_list, i, w.name, l.key, l.songs); ++n; break; }
        } else {
            for (const List& l : g_old.lists)
                if (is_playlist(l.key) && !named.count(lower(l.name)) && !given(l.key)) { give(on_list, -1, l.name, l.key, l.songs); ++n; }
        }
    }
    if (n) L("subsonic: %zu list(s) as they were last time, until the server has answered", n);
}

// One round over the sources still to be read. Those that couldn't be read for now stay in `todo`.
Reply read_sources(std::vector<int>& todo, const std::vector<SubsonicSource>& wanted, std::set<std::string>& added,
                   const OnList& on_list)
{
    std::set<std::string> named;   // playlists asked for by name: "*" leaves them out
    for (const SubsonicSource& w : wanted)
        if (w.kind == SubsonicSource::playlist) named.insert(lower(w.name));

    Reply lists_reply = Reply::ok;
    std::vector<Playlist> lists;
    std::vector<int> later;
    bool lists_read = false;
    // A playlist's songs: those remembered when the server says it hasn't changed, else asked for.
    const auto read_playlist = [&](const Playlist& p, std::vector<Song>& songs, bool& same) {
        const List* old = g_old.find("playlist:" + p.id);
        same = old && !p.changed.empty() && old->changed == p.changed;
        if (same) { songs = old->songs; return Reply::ok; }
        return playlist_songs(p, songs);
    };
    for (const int i : todo) {
        const SubsonicSource& w = wanted[i];
        std::vector<Song> songs;
        std::string key = w.key, changed;
        Reply r = Reply::ok;
        bool same = false;
        if (g_quit) return Reply::unreachable;
        if (w.kind >= SubsonicSource::playlist && !lists_read) {
            lists_reply = playlists(lists);
            lists_read = true;
            if (lists_reply == Reply::ok) L("subsonic: %zu playlist(s) on the server", lists.size());
        }
        if (w.kind == SubsonicSource::library) {
            const std::string stamp = g_cfg.remember_lists ? library_stamp() : std::string();
            const List* old = g_old.find("library");
            same = old && !stamp.empty() && stamp == g_old.stamp && today() - g_old.library_day < kListsDays;
            if (same) songs = old->songs;
            else r = library_songs(songs);
            if (r == Reply::ok) {
                g_new.stamp = stamp;
                g_new.library_day = same ? g_old.library_day : today();
            }
        } else if (w.kind == SubsonicSource::shuffle) {
            r = shuffled_songs(songs);
        } else if (lists_reply != Reply::ok) {
            r = lists_reply;
        } else if (w.kind == SubsonicSource::all_playlists) {
            for (const Playlist& p : lists) {
                if (named.count(lower(p.name)) || added.count(p.id) || g_quit) continue;
                std::vector<Song> one_songs;
                bool one_same = false;
                const Reply one = read_playlist(p, one_songs, one_same);
                if (one == Reply::refused) return one;
                if (one == Reply::unreachable) { r = one; continue; }
                added.insert(p.id);
                const std::string one_key = "playlist:" + p.id;
                if (one == Reply::error && given(one_key)) continue;   // keep what it has
                if (!one_same) L("subsonic: playlist '%s': %zu song(s)", p.name.c_str(), one_songs.size());
                if (!one_songs.empty()) g_new.put({one_key, p.name, p.changed, one_songs});
                if (!one_songs.empty() || given(one_key)) give(on_list, -1, p.name, one_key, one_songs);
            }
            if (r == Reply::unreachable) later.push_back(i);
            continue;
        } else {
            const auto it = std::find_if(lists.begin(), lists.end(), [&](const Playlist& p) { return lower(p.name) == lower(w.name); });
            if (it == lists.end()) {
                L("subsonic: there's no playlist named '%s' on the server", w.name.c_str());
            } else {
                r = read_playlist(*it, songs, same);
                key = "playlist:" + it->id;
                changed = it->changed;
            }
        }
        if (r == Reply::refused) return r;
        if (r == Reply::unreachable) { later.push_back(i); continue; }
        if (w.kind == SubsonicSource::all_playlists) continue;   // the list of playlists couldn't be read
        if (r == Reply::error) {
            L("subsonic: the server couldn't give the songs of '%s'", w.name.c_str());
            if (given(key.empty() ? "#" + std::to_string(i) : key)) continue;   // keep what it has
        } else if (same) {
            L("subsonic: '%s': %zu song(s), unchanged", w.name.c_str(), songs.size());
        } else {
            L("subsonic: '%s': %zu song(s)", w.name.c_str(), songs.size());
        }
        if (r == Reply::ok && !songs.empty() && !key.empty()) g_new.put({key, w.name, changed, songs});
        give(on_list, i, w.name, key, songs);
    }
    todo.swap(later);
    return todo.empty() ? Reply::ok : Reply::unreachable;
}

void lister(const std::vector<SubsonicSource>& wanted, const OnList& on_list)
{
    give_remembered(wanted, on_list);
    std::vector<int> todo;
    for (int i = 0; i < (int)wanted.size(); ++i) todo.push_back(i);
    std::set<std::string> added;   // playlists found through "*"
    std::string told;      // what the log says last, so it doesn't repeat itself
    size_t told_left = 0;
    for (; !todo.empty() && !g_quit; wait_s(g_cfg.retry_s)) {
        Answer ping;
        call(ping, "ping", {}, 1);
        if (g_quit) return;
        Reply r = ping.reply;
        std::string why = r == Reply::ok ? std::string() : problem(ping);
        if (r == Reply::ok) {
            if (told != "connected") L("subsonic: connected to %s", g_cfg.server.c_str());
            told = "connected";
            r = read_sources(todo, wanted, added, on_list);
            if (g_quit) return;
            if (r == Reply::refused) why = "the server refused the login";
        }
        if (r == Reply::refused) {   // asking again and again could get the account locked
            L("subsonic: %s; off until the game restarts", why.c_str());
            for (const int i : todo)
                if (wanted[i].kind != SubsonicSource::all_playlists) on_list(i, wanted[i].name, {}, wanted[i].key);
            return;
        }
        if (todo.empty()) break;
        if (why.empty()) {
            if (todo.size() != told_left) L("subsonic: %zu source(s) couldn't be read; trying again every %d s", todo.size(), g_cfg.retry_s);
            told_left = todo.size();
        } else if (why != told) {
            L("subsonic: %s: %s; trying again every %d s", g_cfg.server.c_str(), why.c_str(), g_cfg.retry_s);
            told = why;
        }
    }
    if (todo.empty() && !g_quit && g_cfg.remember_lists && !save_lists(g_new))
        L("subsonic: couldn't write cache\\subsonic-lists.json (the lists are read from the server again next time)");
}

// ---- covers -------------------------------------------------------------------------------------
std::mutex g_cover_mu;
std::condition_variable g_cover_cv;
std::deque<std::string> g_cover_queue;   // server cover ids, the most wanted first
std::set<std::string> g_cover_failed;    // not to be asked for again this session
bool g_cover_quit = false;
std::thread g_cover_thread;
std::atomic<bool> g_covers_on{false};

std::wstring cover_dir() { return g_cfg.dir + L"\\cache\\covers"; }

// The cover's file name without the extension: a hash, like the songs' (any characters can be in its id).
std::wstring cover_base(const std::string& cover)
{
    const std::string h = md5(g_cfg.server + "\ncover " + std::to_string(kCoverPixels) + "\n" + cover);
    return h.empty() ? std::wstring() : cover_dir() + L"\\" + server::widen(h);
}

bool cover_file(const std::string& cover, std::wstring& path)
{
    const std::wstring base = cover_base(cover);
    if (base.empty()) return false;
    for (const wchar_t* e : {L".jpg", L".png"}) {
        const DWORD a = GetFileAttributesW((base + e).c_str());
        if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) { path = base + e; return true; }
    }
    return false;
}

// Marks a cover as just used: the oldest are deleted first.
void touch(const std::wstring& path)
{
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(h, nullptr, nullptr, &now);
    CloseHandle(h);
}

void prune_covers()
{
    struct F { std::wstring path; unsigned long long size; FILETIME used; };
    std::vector<F> files;
    unsigned long long total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((cover_dir() + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const unsigned long long sz = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        files.push_back({cover_dir() + L"\\" + fd.cFileName, sz, fd.ftLastWriteTime});
        total += sz;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return CompareFileTime(&a.used, &b.used) < 0; });
    for (const F& f : files) {
        if (total <= kCoverBytes) break;
        if (DeleteFileW(f.path.c_str())) total -= f.size;
    }
}

void queue_cover(const std::string& cover, bool first)
{
    if (cover.empty() || !g_covers_on) return;
    {
        std::lock_guard<std::mutex> lk(g_cover_mu);
        if (g_cover_failed.count(cover)) return;
        const auto it = std::find(g_cover_queue.begin(), g_cover_queue.end(), cover);
        if (it != g_cover_queue.end()) {
            if (!first) return;
            g_cover_queue.erase(it);
        }
        if (first) g_cover_queue.push_front(cover);
        else g_cover_queue.push_back(cover);
    }
    g_cover_cv.notify_one();
}

void cover_loader()
{
    for (;;) {
        std::string cover;
        {
            std::unique_lock<std::mutex> lk(g_cover_mu);
            g_cover_cv.wait(lk, [] { return g_cover_quit || !g_cover_queue.empty(); });
            if (g_cover_quit) return;
            cover = g_cover_queue.front();
            g_cover_queue.pop_front();
        }
        std::wstring have;
        if (cover_file(cover, have)) continue;
        const std::wstring base = cover_base(cover), part = base + L".download";
        if (base.empty()) continue;
        const unsigned long st =
            http_get(url_for("getCoverArt", "id=" + url_encode(cover) + "&size=" + std::to_string(kCoverPixels)), nullptr, part);
        if (g_quit) { DeleteFileW(part.c_str()); return; }
        std::string head(16, '\0');
        if (FILE* f = st == 200 ? _wfopen(part.c_str(), L"rb") : nullptr) {
            head.resize(fread(head.data(), 1, head.size(), f));
            fclose(f);
        }
        const std::string ext = st == 200 ? subsonic_image_type(head) : std::string();
        if (!ext.empty() && MoveFileExW(part.c_str(), (base + server::widen(ext)).c_str(), MOVEFILE_REPLACE_EXISTING)) {
            prune_covers();
            continue;
        }
        DeleteFileW(part.c_str());
        // No cover (404, an error answer), or a picture the game can't show: not again this session. Without an
        // answer at all it may come later.
        std::lock_guard<std::mutex> lk(g_cover_mu);
        if (st != 0) g_cover_failed.insert(cover);
    }
}

void covers_start()
{
    g_cover_quit = false;
    g_cover_queue.clear();
    g_cover_failed.clear();
    g_covers_on = g_cfg.covers;
    if (!g_cfg.covers) return;
    CreateDirectoryW(cover_dir().c_str(), nullptr);
    g_cover_thread = std::thread([] {
        try { cover_loader(); } catch (...) { L("subsonic: covers stopped (out of memory?)"); }
    });
}

void covers_stop()
{
    {
        std::lock_guard<std::mutex> lk(g_cover_mu);
        g_cover_quit = true;
    }
    g_cover_cv.notify_all();
    if (g_cover_thread.joinable()) g_cover_thread.join();
    g_covers_on = false;
}

// ---- songs ------------------------------------------------------------------------------------
std::string head_of(const std::wstring& file)
{
    std::string s(4096, '\0');
    FILE* f = _wfopen(file.c_str(), L"rb");
    s.resize(f ? fread(s.data(), 1, s.size(), f) : 0);
    if (f) fclose(f);
    return s;
}

// Downloads a song for the cache (see SongCache::Fetch).
std::string fetch(const std::string& id, const std::wstring& file)
{
    Info info;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const auto it = g_info.find(id);
        if (it == g_info.end()) return {};
        info = it->second;
    }
    queue_cover(info.cover, false);   // a song is downloaded when it comes up: its cover is wanted soon too
    const ULONGLONG t0 = GetTickCount64();
    const std::string song = "id=" + url_encode(info.id);
    for (const bool raw : {true, false}) {
        if (raw && info.ext.empty()) continue;
        const int rate = g_cfg.max_bitrate ? g_cfg.max_bitrate : 320;
        const unsigned long st =
            http_get(url_for("stream", song + (raw ? "&format=raw" : "&format=mp3&maxBitRate=" + std::to_string(rate))), nullptr, file);
        if (g_quit) return {};
        if (st != 200) {
            L("subsonic: couldn't get %s from the server (HTTP %lu)", info.title.c_str(), st);
            return {};
        }
        const std::string head = head_of(file);
        std::string ext = subsonic_audio_type(head);
        // A tag can come before any kind of song, and an MP3 can start with something else than sound.
        if (raw && !ext.empty() && head.compare(0, 3, "ID3") == 0) ext = info.ext;
        Json root;
        const Json* answer = nullptr;
        const int code = ext.empty() ? answer_error(head, root, answer) : 0;
        if (raw && ext.empty() && !answer && !head.empty() && head[0] != '<' && info.ext == ".mp3") ext = info.ext;
        if (!ext.empty()) {
            L("subsonic: got %s (%s, %.1f s)", info.title.c_str(), ext.c_str() + 1, (GetTickCount64() - t0) / 1000.0);
            return ext;
        }
        if (answer) {
            L("subsonic: the server refused %s (error %d)", info.title.c_str(), code);
            return {};
        }
        if (!raw)
            L("subsonic: the server sent %s in a format the mod can't play, not as MP3. Turn on MP3 conversion for "
              "the app GTA6CustomRadio on the server", info.title.c_str());
    }
    return {};
}

} // namespace

std::shared_ptr<const SubsonicCatalog> subsonic_catalog()
{
    std::lock_guard<std::mutex> lk(g_catalog_mu);
    return g_catalog;
}

std::string subsonic_token(const std::string& password, const std::string& salt) { return md5(password + salt); }

std::string subsonic_audio_type(const std::string& h)
{
    const auto at = [&](size_t i, const char* s) { return h.compare(i, strlen(s), s) == 0; };
    if (h.size() < 12) return {};
    if (at(0, "fLaC")) return ".flac";
    if (at(0, "ID3")) return ".mp3";
    if (at(0, "RIFF") && at(8, "WAVE")) return ".wav";
    if (at(0, "OggS")) return h.substr(0, 64).find("\x01vorbis") != std::string::npos ? ".ogg" : "";   // not Opus
    if (at(4, "ftyp")) return ".m4a";
    if (at(0, "\x30\x26\xB2\x75")) return ".wma";
    const unsigned char a = (unsigned char)h[0], b = (unsigned char)h[1];
    if (a == 0xFF && (b & 0xF6) == 0xF0) return ".aac";
    if (a == 0xFF && (b & 0xE0) == 0xE0 && (b & 0x06)) return ".mp3";
    return {};
}

std::string subsonic_image_type(const std::string& h)
{
    if (h.size() >= 3 && h.compare(0, 3, "\xFF\xD8\xFF") == 0) return ".jpg";
    if (h.size() >= 8 && h.compare(0, 8, "\x89PNG\r\n\x1A\n") == 0) return ".png";
    return {};
}

SubsonicConfig subsonic_parse(const std::string& ini)
{
    SubsonicConfig c;
    bool own_playlists = false;
    for (size_t pos = 0; pos < ini.size();) {
        const size_t e = std::min(ini.find('\n', pos), ini.size());
        const std::string line = trim(ini.substr(pos, e - pos));
        pos = e + 1;
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == ';' || eq == std::string::npos) continue;
        const std::string key = lower(trim(line.substr(0, eq)));
        std::string val = trim(line.substr(eq + 1));   // a # or ; in it belongs to it: passwords have them
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
        if (key == "server") c.server = clean_server(val);
        else if (key == "username") c.username = val;
        else if (key == "password") c.password = val;
        else if (key == "library") c.library = atoi(val.c_str()) != 0;
        else if (key == "shuffle") c.shuffle = atoi(val.c_str()) != 0;
        else if (key == "max_bitrate") c.max_bitrate = atoi(val.c_str()) <= 0 ? 0 : std::clamp(atoi(val.c_str()), 32, 320);
        else if (key == "cache_mb") c.cache_mb = atoi(val.c_str());
        else if (key == "covers") c.covers = atoi(val.c_str()) != 0;
        else if (key == "playlist") {
            if (!own_playlists) c.playlists.clear();
            own_playlists = true;
            if (!val.empty() && std::find(c.playlists.begin(), c.playlists.end(), val) == c.playlists.end())
                c.playlists.push_back(val);
        }
    }
    return c;
}

std::vector<SubsonicSource> subsonic_sources(const SubsonicConfig& cfg)
{
    std::vector<SubsonicSource> out;
    if (cfg.library) out.push_back({SubsonicSource::library, "Subsonic Library", "library"});
    if (cfg.shuffle) out.push_back({SubsonicSource::shuffle, "Subsonic Shuffle", "shuffle"});
    for (const std::string& p : cfg.playlists)
        out.push_back({p == "*" ? SubsonicSource::all_playlists : SubsonicSource::playlist, p, {}});
    return out;
}

void subsonic_start(LogFn log, const SubsonicConfig& cfg, std::vector<SubsonicSource> wanted, OnList on_list)
{
    g_log = log;
    g_cfg = cfg;
    g_quit = false;
    g_old = Lists{};
    g_new = Lists{};
    g_given.clear();
    {
        std::lock_guard<std::mutex> lk(g_catalog_mu);
        g_catalog = std::make_shared<SubsonicCatalog>();
    }
    CreateDirectoryW((cfg.dir + L"\\cache").c_str(), nullptr);
    L("subsonic: server %s, %zu source(s) asked for in subsonic.ini", g_cfg.server.c_str(), wanted.size());
    subsonic_songs().start(log, cfg.dir + L"\\cache\\subsonic", cfg.cache_mb, fetch);
    covers_start();
    g_lister = std::thread([wanted = std::move(wanted), on_list = std::move(on_list)] {
        // An exception on this thread would end the game.
        try { lister(wanted, on_list); } catch (...) { L("subsonic: couldn't read the server's music (out of memory?)"); }
    });
}

void subsonic_stop()
{
    g_quit = true;
    if (g_lister.joinable()) g_lister.join();
    covers_stop();
    subsonic_songs().stop();
}

SongCache& subsonic_songs()
{
    static SongCache songs("subsonic-");
    return songs;
}

bool subsonic_cover(const std::string& track_id, std::wstring& path)
{
    if (!g_covers_on) return false;
    std::string cover;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const auto it = g_info.find(track_id);
        if (it == g_info.end()) return false;
        cover = it->second.cover;
    }
    if (cover.empty()) return false;
    if (cover_file(cover, path)) { touch(path); return true; }
    queue_cover(cover, true);
    return false;
}

} // namespace fm
