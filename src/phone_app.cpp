// phone_app.cpp  --  answers the Bluetooth phone app (see phone_app.hpp).
#include "phone_app.hpp"
#include "picture.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <unordered_map>

namespace fm::phone {

namespace {

using json::Json;

// phone-kit's script passes each answer on with vise.events.emit, which takes at most 512 values, strings of
// at most 4 KiB and nesting 8 deep. A page stays under all of them (and VISE's 32 KiB for an event).
constexpr size_t kPageBytes = 16000;
constexpr size_t kPageValues = 400;   // values in a page's items, the rest of the answer included in the margin
constexpr size_t kChunkBytes = 3800;  // a cover's data URL comes in parts this long
constexpr size_t kMaxLists = 100;     // lists bt.hello names (4 values each)
constexpr int kCoverPixels = 180;      // the cover on the phone (shown at 2x on a 345 px wide page)

struct Album {
    std::string key, name, artist, sort;
    char letter = '#';
    std::vector<const SubsonicSong*> songs;
};
struct Artist {
    std::string name, sort;
    char letter = '#';
    std::vector<size_t> albums;   // into Index::albums, A to Z
};
struct Index {
    std::shared_ptr<const SubsonicCatalog> catalog;   // keeps the songs the pointers below point at
    std::vector<Album> albums;   // A to Z
    std::map<std::string, size_t> album_at;
    std::vector<Artist> artists;   // A to Z
    std::map<std::string, size_t> artist_at;   // by lower case name
    std::unordered_map<std::string, const SubsonicSong*> song_at;   // by track id
    std::vector<const SubsonicSong*> all;   // every song once
};

std::mutex g_mu;
std::shared_ptr<const Index> g_index;

std::string lower(std::string s)
{
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}

// How a name is put in A to Z order: without "The " in front, case left out.
std::string sort_key(const std::string& name)
{
    std::string s = lower(name);
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\'' || s[i] == '"' || s[i] == '(' || s[i] == '[' || s[i] == '.')) ++i;
    s.erase(0, i);
    if (s.rfind("the ", 0) == 0 && s.size() > 4) s.erase(0, 4);
    return s;
}

char letter_of(const std::string& sort) { return !sort.empty() && sort[0] >= 'a' && sort[0] <= 'z' ? char(sort[0] - 'a' + 'A') : '#'; }

// "#" first, then A to Z.
bool before(const std::string& a_sort, char a_letter, const std::string& b_sort, char b_letter, const std::string& a_name,
            const std::string& b_name)
{
    if ((a_letter == '#') != (b_letter == '#')) return a_letter == '#';
    if (a_sort != b_sort) return a_sort < b_sort;
    return a_name < b_name;
}

std::shared_ptr<const Index> build(const std::shared_ptr<const SubsonicCatalog>& catalog)
{
    auto x = std::make_shared<Index>();
    x->catalog = catalog;
    // The library first: its songs are all there are; playlists can add songs it doesn't have (no library source).
    std::vector<const SubsonicCatalog::List*> lists;
    for (const auto& l : catalog->lists) if (l->key == "library") lists.push_back(l.get());
    for (const auto& l : catalog->lists) if (l->key != "library" && l->key != "shuffle") lists.push_back(l.get());
    for (const auto& l : catalog->lists) if (l->key == "shuffle") lists.push_back(l.get());
    std::map<std::string, Album> albums;
    for (const auto* l : lists)
        for (const SubsonicSong& s : l->songs) {
            if (!x->song_at.emplace(s.track_id, &s).second) continue;
            x->all.push_back(&s);
            const std::string key = !s.album_id.empty() ? "a:" + s.album_id : "n:" + lower(s.album) + "\x1f" + lower(s.artist);
            Album& a = albums[key];
            if (a.key.empty()) {
                a.key = key;
                a.name = s.album.empty() ? "Unknown album" : s.album;
            }
            a.songs.push_back(&s);
        }
    for (auto& [key, a] : albums) {
        std::map<std::string, int> by;
        for (const SubsonicSong* s : a.songs) ++by[s->artist];
        a.artist = by.size() == 1 ? a.songs[0]->artist : "Various Artists";
        if (a.artist.empty()) a.artist = "Unknown artist";
        a.sort = sort_key(a.name);
        a.letter = letter_of(a.sort);
        std::stable_sort(a.songs.begin(), a.songs.end(), [](const SubsonicSong* p, const SubsonicSong* q) {
            if (p->number != q->number) return p->number < q->number;
            return p->title < q->title;
        });
        x->albums.push_back(std::move(a));
    }
    std::sort(x->albums.begin(), x->albums.end(),
              [](const Album& a, const Album& b) { return before(a.sort, a.letter, b.sort, b.letter, a.name, b.name); });
    std::map<std::string, Artist> artists;
    for (size_t i = 0; i < x->albums.size(); ++i) {
        x->album_at[x->albums[i].key] = i;
        std::set<std::string> on;   // an album counts once for each artist on it
        for (const SubsonicSong* s : x->albums[i].songs) {
            const std::string name = s->artist.empty() ? "Unknown artist" : s->artist;
            if (!on.insert(lower(name)).second) continue;
            Artist& a = artists[lower(name)];
            if (a.name.empty()) a.name = name;
            a.albums.push_back(i);
        }
    }
    for (auto& [k, a] : artists) {
        a.sort = sort_key(a.name);
        a.letter = letter_of(a.sort);
        x->artists.push_back(std::move(a));
    }
    std::sort(x->artists.begin(), x->artists.end(),
              [](const Artist& a, const Artist& b) { return before(a.sort, a.letter, b.sort, b.letter, a.name, b.name); });
    for (size_t i = 0; i < x->artists.size(); ++i) x->artist_at[lower(x->artists[i].name)] = i;
    return x;
}

std::shared_ptr<const Index> index_for(const std::shared_ptr<const SubsonicCatalog>& catalog)
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_index || g_index->catalog != catalog) g_index = build(catalog);
    return g_index;
}

const Json* arg(const Json& args, size_t i) { return args.kind == Json::Arr && i < args.arr.size() ? &args.arr[i] : nullptr; }
std::string arg_s(const Json& args, size_t i) { const Json* a = arg(args, i); return a && a->kind == Json::Str ? a->str : std::string(); }
size_t arg_n(const Json& args, size_t i)
{
    const Json* a = arg(args, i);
    return a && a->kind == Json::Num && a->num > 0 && a->num < 1e9 ? (size_t)a->num : 0;
}
bool arg_b(const Json& args, size_t i) { const Json* a = arg(args, i); return a && a->kind == Json::Bool && a->num != 0; }

std::string num(double v)
{
    char b[32];
    snprintf(b, sizeof b, "%.0f", v);
    return b;
}

std::string letter(char c) { return quote(std::string(1, c)); }

// Items from `from` on, as many as fit a page: {"items":[...],"next":n,"total":t}
// values: how many VISE values one item takes (the array and its fields).
template <typename Item>
std::string page(size_t total, size_t from, size_t values, Item item, const std::string& extra = {})
{
    std::string o = "{" + extra + "\"items\":[";
    size_t i = std::min(from, total);
    const size_t most = std::max<size_t>(1, kPageValues / values);
    for (size_t n = 0; i < total && (n == 0 || (o.size() < kPageBytes && n < most)); ++i, ++n) o += (n ? "," : "") + item(i);
    return o + "],\"next\":" + (i < total ? std::to_string(i) : std::string("-1")) + ",\"total\":" + std::to_string(total) + "}";
}

std::string album_item(const Album& a)
{
    return "[" + quote(a.key) + "," + quote(a.name) + "," + quote(a.artist) + "," + std::to_string(a.songs.size()) + "," +
           letter(a.letter) + "]";
}

std::string song_item(const SubsonicSong& s)
{
    return "[" + quote(s.track_id) + "," + quote(s.title) + "," + quote(s.artist) + "," + num(s.duration) + "]";
}

Answer fail(const std::string& why) { return {false, quote(why)}; }
Answer ok(std::string v) { return {true, std::move(v)}; }

// The songs of an album or list, and what to call them.
bool songs_of(const Index& x, const std::string& kind, const std::string& key, std::vector<const SubsonicSong*>& out,
              std::string& name, std::string& artist)
{
    if (kind == "album") {
        const auto it = x.album_at.find(key);
        if (it == x.album_at.end()) return false;
        const Album& a = x.albums[it->second];
        out = a.songs;
        name = a.name;
        artist = a.artist;
        return true;
    }
    if (kind == "list") {
        for (const auto& l : x.catalog->lists)
            if (l->key == key) {
                for (const SubsonicSong& s : l->songs) out.push_back(&s);
                name = l->name;
                return true;
            }
        return false;
    }
    if (kind == "all") {
        out = x.all;
        name = "All songs";
        return true;
    }
    return false;
}

std::mutex g_cover_mu;
std::map<std::wstring, std::string> g_covers;   // the last few, by file

} // namespace

std::string quote(const std::string& s)
{
    std::string o = "\"";
    o.reserve(s.size() + 2);
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else if (c < 0x80) o += (char)c;
        else {   // whole UTF-8 sequences only: a broken one would make the page's JSON fail
            const int n = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
            bool good = n && i + n <= s.size();
            for (int k = 1; good && k < n; ++k) good = ((unsigned char)s[i + k] & 0xC0) == 0x80;
            if (good) { o.append(s, i, n); i += n - 1; }
            else o += '?';
        }
    }
    return o + "\"";
}

Answer answer(Player& player, const std::string& fn, const Json& args)
{
    return answer(player, subsonic_catalog(), fn, args);
}

Answer answer(Player& player, const std::shared_ptr<const SubsonicCatalog>& catalog, const std::string& fn, const Json& args)
{
    if (fn == "bt.now") {
        const Now n = player.now();
        std::string album;
        if (!n.track_id.empty() && catalog) {
            const auto x = index_for(catalog);
            if (const auto it = x->song_at.find(n.track_id); it != x->song_at.end()) album = it->second->album;
        }
        return ok("{\"title\":" + quote(n.title) + ",\"artist\":" + quote(n.artist) + ",\"album\":" + quote(album) +
                  ",\"track_id\":" + quote(n.track_id) + ",\"pos\":" + num(n.pos_s) + ",\"len\":" + num(n.len_s) +
                  ",\"playing\":" + (n.playing ? "true" : "false") + ",\"heard\":" + (n.heard ? "true" : "false") +
                  ",\"source\":" + quote(n.source) + "}");
    }
    if (fn == "bt.control") {
        const std::string what = arg_s(args, 0);
        if (what != "toggle" && what != "next" && what != "prev") return fail("unknown control");
        return player.control(what) ? ok("true") : fail("the radio isn't ready");
    }
    if (fn == "bt.cover") {
        const std::string id = arg_s(args, 0);
        std::wstring file;
        if (!subsonic_songs().owns(id)) return ok("{\"url\":null}");
        if (!subsonic_cover(id, file)) return ok("{\"pending\":true}");
        std::string url;
        {
            std::lock_guard<std::mutex> lk(g_cover_mu);
            if (const auto it = g_covers.find(file); it != g_covers.end()) url = it->second;
        }
        if (url.empty()) {
            url = picture_data_url(file, kCoverPixels);
            std::lock_guard<std::mutex> lk(g_cover_mu);
            if (g_covers.size() >= 8) g_covers.clear();
            g_covers[file] = url;
        }
        if (url.empty()) return ok("{\"url\":null}");
        std::string parts;   // the URL in parts (the page joins them): one string can't be longer than 4 KiB
        for (size_t at = 0; at < url.size(); at += kChunkBytes)
            parts += (at ? "," : "") + quote(url.substr(at, kChunkBytes));
        return ok("{\"url\":[" + parts + "]}");
    }
    if (!catalog) return fail("no music server");
    const auto x = index_for(catalog);
    if (fn == "bt.hello") {
        std::string lists;
        size_t named = 0;
        for (const auto& l : catalog->lists) {
            if (l->key == "library" || l->songs.empty() || named++ >= kMaxLists) continue;
            lists += (lists.empty() ? "" : ",") + std::string("{\"key\":") + quote(l->key) + ",\"name\":" + quote(l->name) +
                     ",\"count\":" + std::to_string(l->songs.size()) + "}";
        }
        return ok("{\"version\":1,\"songs\":" + std::to_string(x->all.size()) + ",\"albums\":" +
                  std::to_string(x->albums.size()) + ",\"artists\":" + std::to_string(x->artists.size()) +
                  ",\"catalog\":" + std::to_string(catalog->version) + ",\"lists\":[" + lists + "]}");
    }
    if (fn == "bt.albums")
        return ok(page(x->albums.size(), arg_n(args, 0), 6, [&](size_t i) { return album_item(x->albums[i]); }));
    if (fn == "bt.artists")
        return ok(page(x->artists.size(), arg_n(args, 0), 4, [&](size_t i) {
            const Artist& a = x->artists[i];
            return "[" + quote(a.name) + "," + std::to_string(a.albums.size()) + "," + letter(a.letter) + "]";
        }));
    if (fn == "bt.artist") {
        const auto it = x->artist_at.find(lower(arg_s(args, 0)));
        if (it == x->artist_at.end()) return fail("no such artist");
        const Artist& a = x->artists[it->second];
        return ok(page(a.albums.size(), arg_n(args, 1), 6, [&](size_t i) { return album_item(x->albums[a.albums[i]]); }));
    }
    if (fn == "bt.songs" || fn == "bt.play") {
        std::vector<const SubsonicSong*> songs;
        std::string name, artist;
        if (!songs_of(*x, arg_s(args, 0), arg_s(args, 1), songs, name, artist)) return fail("not found");
        if (fn == "bt.songs")
            return ok(page(songs.size(), arg_n(args, 2), 5, [&](size_t i) { return song_item(*songs[i]); },
                           "\"name\":" + quote(name) + ",\"artist\":" + quote(artist) + ","));
        if (songs.empty()) return fail("nothing to play");
        std::string start = arg_s(args, 2);
        if (arg_b(args, 3) || arg_s(args, 0) == "all") {
            std::mt19937 rng{std::random_device{}()};
            std::shuffle(songs.begin(), songs.end(), rng);
            if (!start.empty())   // that song first, the rest shuffled
                for (auto& s : songs) if (s->track_id == start) { std::swap(s, songs[0]); break; }
            start.clear();
        }
        std::vector<YtTrack> tracks;
        tracks.reserve(songs.size());
        for (const SubsonicSong* s : songs) tracks.push_back({s->track_id, s->title, s->artist, s->duration});
        return player.queue(name, std::move(tracks), start) ? ok("true") : fail("Custom can't take another source");
    }
    return fail("unknown call");
}

std::string picture_data_url(const std::wstring& file, int px)
{
    for (const float quality : {0.8f, 0.6f}) {
        const std::string jpeg = square_jpeg(file, px, quality);
        if (jpeg.empty()) return {};
        std::string url = "data:image/jpeg;base64," + base64(jpeg);
        if (url.size() < 24000) return url;   // room in one event
    }
    return {};
}

} // namespace fm::phone
