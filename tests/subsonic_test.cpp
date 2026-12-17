// Tests the Subsonic client, and the parts it shares with Plex, against a small HTTP server in this process.
// Only 127.0.0.1 is used. The answers follow what Navidrome, Gonic and older Subsonic servers send.
#include "../src/plex.hpp"
#include "../src/subsonic.hpp"
#include "../src/phone_app.hpp"
#include "../src/picture.hpp"

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

namespace {
int failures = 0;
#define CHECK(expr) do { if (!(expr)) { std::cerr << "  FAIL line " << __LINE__ << ": " #expr "\n"; ++failures; } } while (0)

std::mutex log_mu;
std::string log_text;
void log_line(const char* fmt, ...)
{
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(log_mu);
    log_text += std::string(b) + "\n";
}
std::string logged() { std::lock_guard<std::mutex> lk(log_mu); return log_text; }
bool in_log(const std::string& s) { return logged().find(s) != std::string::npos; }

struct Request {
    std::string method;                         // "/rest/ping.view" -> "ping"; another path as it is
    std::string raw;
    std::map<std::string, std::string> args;
    std::string operator[](const char* k) const { const auto it = args.find(k); return it == args.end() ? "" : it->second; }
};
struct Response {
    std::string body;
    int status = 200;
    size_t missing = 0;                         // bytes announced but not sent
};

std::string unescape(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) { out += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else out += s[i];
    }
    return out;
}

class Server {
public:
    std::function<Response(const Request&)> answer;
    explicit Server(std::function<Response(const Request&)> a, int at = 0) : answer(std::move(a))
    {
        listen_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons((u_short)at);
        if (bind(listen_, (sockaddr*)&sa, sizeof sa) || listen(listen_, 16)) { std::cerr << "no test port\n"; exit(2); }
        int n = sizeof sa;
        getsockname(listen_, (sockaddr*)&sa, &n);
        port = ntohs(sa.sin_port);
        thread_ = std::thread([this] { run(); });
    }
    ~Server() { closesocket(listen_); thread_.join(); }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    std::vector<Request> seen() { std::lock_guard<std::mutex> lk(mu_); return seen_; }
    size_t count(const std::string& method)
    {
        const auto s = seen();
        return std::count_if(s.begin(), s.end(), [&](const Request& r) { return r.method == method; });
    }
    int port = 0;

private:
    void run()
    {
        for (;;) {
            const SOCKET s = accept(listen_, nullptr, nullptr);
            if (s == INVALID_SOCKET) return;
            Request r;
            char b[4096];
            while (r.raw.find("\r\n\r\n") == std::string::npos) {
                const int n = recv(s, b, sizeof b, 0);
                if (n <= 0) break;
                r.raw.append(b, n);
            }
            const size_t from = r.raw.find(' ') + 1;
            const std::string target = r.raw.substr(from, r.raw.find(' ', from) - from);
            const size_t q = target.find('?');
            r.method = target.substr(0, q);
            const size_t rest = r.method.find("/rest/");
            if (rest != std::string::npos) r.method = r.method.substr(rest + 6, r.method.size() - rest - 6 - 5);   // .view
            for (size_t i = q; i != std::string::npos;) {
                const size_t e = target.find('&', i + 1);
                const std::string a = target.substr(i + 1, e == std::string::npos ? e : e - i - 1);
                r.args[a.substr(0, a.find('='))] = unescape(a.substr(std::min(a.size(), a.find('=') + 1)));
                i = e;
            }
            const Response res = answer(r);
            { std::lock_guard<std::mutex> lk(mu_); seen_.push_back(r); }
            const std::string out = "HTTP/1.1 " + std::to_string(res.status) + " X\r\nConnection: close\r\nContent-Length: " +
                                    std::to_string(res.body.size() + res.missing) + "\r\n\r\n" + res.body;
            send(s, out.data(), (int)out.size(), 0);
            shutdown(s, SD_SEND);
            closesocket(s);
        }
    }
    SOCKET listen_;
    std::thread thread_;
    std::mutex mu_;
    std::vector<Request> seen_;
};

Response ok(const std::string& inside = {})
{
    return {R"({"subsonic-response":{"status":"ok","version":"1.16.1")" + (inside.empty() ? "" : "," + inside) + "}}"};
}
Response error(int code)
{
    return {R"({"subsonic-response":{"status":"failed","version":"1.16.1","error":{"code":)" + std::to_string(code) +
            R"(,"message":"server text"}}})"};
}
std::string song(const std::string& id, const std::string& suffix = "mp3", const std::string& more = {})
{
    return R"({"id":")" + id + R"(","title":"Song )" + id + R"(","artist":"Band","duration":61,"suffix":")" + suffix + "\"" + more + "}";
}
std::string mp3() { return std::string("\xFF\xFB\x90\x00", 4) + std::string(400, 'm'); }
std::string ogg(const char* codec) { return "OggS" + std::string(24, '\0') + codec + std::string(60, '\0'); }

// The sources as plugin.cpp gets them.
struct Lists {
    struct One { int index; std::string name, key; std::vector<fm::YtTrack> tracks; };
    std::mutex mu;
    std::vector<One> got;
    auto sink()
    {
        return [this](int i, std::string n, std::vector<fm::YtTrack> t, std::string k) {
            std::lock_guard<std::mutex> lk(mu);
            got.push_back({i, std::move(n), std::move(k), std::move(t)});
        };
    }
    size_t size() { std::lock_guard<std::mutex> lk(mu); return got.size(); }
};
template <typename F> bool until(F f, int ms = 15000)
{
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < (ULONGLONG)ms) { if (f()) return true; Sleep(10); }
    return f();
}

const std::string kUser = "dj user&1", kPassword = "s\xC3\xA9same;#=%";
fs::path root;

fm::SubsonicConfig config(const Server& s, const std::string& sources)
{
    auto c = fm::subsonic_parse("server=" + s.url() + "\nusername=" + kUser + "\npassword=" + kPassword + "\n" + sources);
    c.dir = root.wstring();
    c.retry_s = 1;
    c.remember_lists = false;   // each test asks the server; remembered_lists() tests the remembering
    return c;
}
struct Session {
    Lists lists;
    explicit Session(const fm::SubsonicConfig& c) { fm::subsonic_start(&log_line, c, fm::subsonic_sources(c), lists.sink()); }
    ~Session() { fm::subsonic_stop(); }
};
std::string slurp(const std::wstring& p)
{
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
// Downloads a song: its path, or "" when that failed.
std::wstring get(const std::string& id)
{
    auto& songs = *fm::server_songs(id);
    std::wstring path;
    songs.fetch_now(id);
    until([&] { return songs.cached(id, path) || songs.failed(id); });
    until([&] { return !songs.downloading(id); });
    return path;
}

void settings()
{
    const auto def = fm::subsonic_parse(fm::kDefaultSubsonicIni);
    CHECK(!def.on() && def.library && def.shuffle && def.playlists == std::vector<std::string>{"*"});
    CHECK(def.max_bitrate == 0 && def.cache_mb == 2048);

    const auto c = fm::subsonic_parse("; note\r\nSERVER = music.example:4533/sub/rest/ \r\nusername=me\r\npassword= a ;b#c=d \r\n"
                                      "library=0\r\nplaylist=Road, Trip\r\nplaylist=*\r\nplaylist=*\r\nmax_bitrate=999\r\ncache_mb=512");
    CHECK(c.on() && c.server == "http://music.example:4533/sub" && c.password == "a ;b#c=d");
    CHECK(!c.library && c.max_bitrate == 320 && c.cache_mb == 512);
    CHECK((c.playlists == std::vector<std::string>{"Road, Trip", "*"}));
    CHECK(fm::subsonic_sources(c).size() == 3);
    CHECK(fm::subsonic_parse("password=\" x \"").password == " x ");
    CHECK(fm::subsonic_parse("playlist=").playlists.empty());
    CHECK(fm::subsonic_parse("server=https://me:secret@host/?u=me&p=secret").server == "https://host");
    CHECK(fm::subsonic_parse("server=https://").server.empty());

    CHECK(fm::subsonic_token("sesame", "c19b2d") == "26719a1196d2a940705a59634eb18eab");   // the API documentation's example
}

void audio_types()
{
    const auto type = [](std::string s) { return fm::subsonic_audio_type(s + std::string(20, '\0')); };
    CHECK(type("fLaC") == ".flac" && type("ID3") == ".mp3" && type("\xFF\xFB\x90") == ".mp3" && type("\xFF\xF1\x50") == ".aac");
    CHECK(type("RIFF1234WAVE") == ".wav" && type("1234ftypM4A ") == ".m4a" && type("\x30\x26\xB2\x75") == ".wma");
    CHECK(fm::subsonic_audio_type(ogg("\x01vorbis")) == ".ogg" && fm::subsonic_audio_type(ogg("OpusHead")).empty());
    CHECK(type("{\"subsonic-response\"").empty() && type("<html>").empty() && fm::subsonic_audio_type("").empty());
}

void sources_and_login()
{
    // 1100 songs in pages; after the end the last page again, as some servers do.
    Server s([](const Request& r) -> Response {
        if (r.method == "search3") {
            std::string out;
            const int from = std::min(atoi(r["songOffset"].c_str()), 1000);
            for (int i = from; i < std::min(from + 500, 1100); ++i) out += (out.empty() ? "" : ",") + song("s" + std::to_string(i));
            return ok(R"("searchResult3":{"song":[)" + out + "]}");
        }
        if (r.method == "getRandomSongs") return ok(R"("randomSongs":{"song":[)" + song("s7") + "," + song("s3") + "]}");
        if (r.method == "getPlaylists")
            return ok(R"("playlists":{"playlist":[{"id":"p1","name":"Road Trip"},{"id":2,"name":"Chill"},{"id":"p3","name":"Empty"}]})");
        if (r.method == "getPlaylist" && r["id"] == "p1")
            return ok(R"("playlist":{"entry":[{"id":12,"title":1979,"artist":"Old server","duration":266,"suffix":"flac"},)"
                      R"({"id":"v","title":"Clip","isVideo":true},)" + song("s1") + "]}");
        if (r.method == "getPlaylist" && r["id"] == "2") return ok(R"("playlist":{"entry":)" + song("only") + "}");   // a list of one
        if (r.method == "getPlaylist") return ok(R"("playlist":{})");
        return ok();
    });
    Session x(config(s, "playlist=road trip\nplaylist=Nowhere\nplaylist=*\n"));
    CHECK(until([&] { return x.lists.size() == 5; }));
    Sleep(100);
    CHECK(x.lists.size() == 5);
    const auto& g = x.lists.got;
    if (g.size() == 5) {
        CHECK(g[0].index == 0 && g[0].name == "Subsonic Library" && g[0].key == "library" && g[0].tracks.size() == 1100);
        CHECK(g[0].tracks[1].title == "Song s1" && g[0].tracks[1].artist == "Band" && g[0].tracks[1].duration == 61);
        CHECK(g[1].index == 1 && g[1].key == "shuffle" && g[1].tracks.size() == 2 && g[1].tracks[0].id == g[0].tracks[7].id);
        CHECK(g[2].index == 2 && g[2].key == "playlist:p1" && g[2].tracks.size() == 2 && g[2].tracks[0].title == "1979");
        CHECK(g[3].index == 3 && g[3].tracks.empty());                                    // Nowhere
        CHECK(g[4].index == -1 && g[4].name == "Chill" && g[4].key == "playlist:2" && g[4].tracks.size() == 1);
    }
    // Every request: the right token, a new salt, never the password.
    std::map<std::string, int> salts;
    for (const Request& r : s.seen()) {
        CHECK(r["u"] == kUser && r["f"] == "json" && r["v"] == "1.13.0" && !r["c"].empty());
        CHECK(r["s"].size() >= 6 && r["t"] == fm::subsonic_token(kPassword, r["s"]) && ++salts[r["s"]] == 1);
        CHECK(r["p"].empty() && unescape(r.raw).find(kPassword) == std::string::npos);
        CHECK(!in_log(r["t"]) && !in_log(r["s"]));
    }
}

void library_by_album()
{
    // An empty search finds nothing (original Subsonic) or is refused.
    for (const bool refused : {false, true}) {
        Server s([=](const Request& r) -> Response {
            if (r.method == "search3") return refused ? error(10) : ok(R"("searchResult3":{})");
            if (r.method == "getAlbumList2")
                return r["offset"] == "0" ? ok(R"("albumList2":{"album":[{"id":"a1"},{"id":"gone"},{"id":"a2"}]})") : ok(R"("albumList2":{})");
            if (r.method == "getAlbum" && r["id"] == "gone") return error(70);
            if (r.method == "getAlbum") return ok(R"("album":{"song":[)" + song(r["id"] + "x") + "," + song(r["id"] + "y") + "]}");
            return ok();
        });
        Session x(config(s, "shuffle=0\nplaylist=\n"));
        CHECK(until([&] { return x.lists.size() == 1; }));
        CHECK(x.lists.size() == 1 && x.lists.got[0].tracks.size() == 4);
    }
}

void songs()
{
    std::atomic<bool> broken{true};
    Server s([&](const Request& r) -> Response {
        if (r.method == "getRandomSongs")
            return ok(R"("randomSongs":{"song":[)" + song("aB") + "," + song("ab") + "," + song("../../evil", "flac") + "," +
                      song("opus", "opus") + "," + song("hiopus", "ogg") + "," + song("denied") + "," + song("cut") + "," +
                      song("stubborn", "ape") + "," + song("six", "flac", R"(,"channelCount":6)") + "]}");
        if (r.method != "stream") return ok();
        const std::string id = r["id"];
        const bool raw = r["format"] == "raw";
        if (id == "denied") return error(50);
        if (id == "cut") return broken ? Response{mp3(), 200, 1000} : Response{mp3()};
        if (id == "stubborn") return {ogg("OpusHead")};          // Gonic without an MP3 profile
        if (id == "../../evil") return {"fLaC" + std::string(50, 'f')};
        if (id == "hiopus" && raw) return {ogg("OpusHead")};     // an .ogg that isn't Vorbis
        if ((id == "opus" || id == "six") && raw) return {"", 500};
        return {mp3() + id};
    });
    Session x(config(s, "library=0\nplaylist=\n"));
    CHECK(until([&] { return x.lists.size() == 1; }));
    const auto t = x.lists.got.at(0).tracks;
    CHECK(t.size() == 9);
    if (t.size() != 9) return;
    CHECK(fm::server_songs(t[0].id) == &fm::subsonic_songs() && !fm::server_songs("dQw4w9WgXcQ") && fm::server_songs("plex-1") == &fm::plex_songs());

    // Ids that differ only in upper and lower case are different files.
    const auto a = get(t[0].id), b = get(t[1].id);
    CHECK(a != b && slurp(a) == mp3() + "aB" && slurp(b) == mp3() + "ab" && a.ends_with(L".mp3"));
    // An id can't lead out of the cache folder.
    const fs::path evil = get(t[2].id);
    CHECK(evil.parent_path() == root / "cache" / "subsonic" && evil.extension() == ".flac");
    CHECK(get(t[3].id).ends_with(L".mp3") && get(t[4].id).ends_with(L".mp3") && get(t[8].id).ends_with(L".mp3"));
    CHECK(get(t[5].id).empty() && in_log("the server refused Band - Song denied (error 50)"));
    CHECK(get(t[7].id).empty() && in_log("Turn on MP3 conversion"));
    // A download that breaks off isn't kept; asked for again, it works.
    CHECK(get(t[6].id).empty() && fm::subsonic_songs().failed(t[6].id));
    broken = false;
    CHECK(slurp(get(t[6].id)) == mp3());
    for (const auto& f : fs::directory_iterator(root / "cache" / "subsonic")) CHECK(f.path().extension() != ".download");

    // Only what comes up is fetched, once.
    const size_t before = s.count("stream");
    fm::subsonic_songs().prefetch({t[0].id, t[1].id, ""});
    CHECK(until([&] { return !fm::subsonic_songs().downloading(t[1].id); }) && s.count("stream") == before);
}

void bitrate_limit()
{
    Server s([](const Request& r) -> Response {
        if (r.method == "getRandomSongs")
            return ok(R"("randomSongs":{"song":[)" + song("low", "mp3", R"(,"bitRate":128)") + "," + song("high", "flac", R"(,"bitRate":900)") + "]}");
        return r.method == "stream" ? Response{mp3()} : ok();
    });
    Session x(config(s, "library=0\nplaylist=\nmax_bitrate=192\n"));
    CHECK(until([&] { return x.lists.size() == 1; }));
    for (const auto& t : x.lists.got.at(0).tracks) CHECK(!get(t.id).empty());
    for (const Request& r : s.seen()) {
        if (r["id"] == "low") CHECK(r["format"] == "raw");
        if (r["id"] == "high") CHECK(r["format"] == "mp3" && r["maxBitRate"] == "192");
    }
}

void refused_login()
{
    for (const int code : {40, 41}) {
        Server s([=](const Request&) { return error(code); });
        Session x(config(s, "playlist=Mix\n"));
        CHECK(until([&] { return x.lists.size() == 3; }));   // "no songs" for each source, not "checking" forever
        for (const auto& l : x.lists.got) CHECK(l.tracks.empty());
        Sleep(1500);
        CHECK(s.count("ping") == 1);                         // asking again could lock the account
        CHECK(!in_log("server text"));
    }
    CHECK(in_log("wrong username or password") && in_log("LDAP"));
}

void server_down_then_up()
{
    int port;
    { Server gone([](const Request&) { return ok(); }); port = gone.port; }
    auto c = fm::subsonic_parse("server=127.0.0.1:" + std::to_string(port) + "\nusername=u\npassword=pw\nshuffle=0\nplaylist=*\n");
    c.dir = root.wstring();
    c.retry_s = 1;
    const ULONGLONG t0 = GetTickCount64();
    Session x(c);
    CHECK(GetTickCount64() - t0 < 500);                      // starting never waits for the server
    CHECK(until([] { return in_log("no answer"); }));
    std::atomic<int> lists{0};
    Server s([&](const Request& r) -> Response {
        if (r.method == "search3") return ok(R"("searchResult3":{"song":[)" + song("s1") + "]}");
        if (r.method == "getPlaylists") return ok(R"("playlists":{"playlist":[{"id":"a","name":"A"},{"id":"b","name":"B"}]})");
        // B fails for longer than one round of tries: it comes later, and A isn't added twice.
        if (r.method == "getPlaylist" && r["id"] == "b" && ++lists <= 3) return {"", 503};
        if (r.method == "getPlaylist") return ok(R"("playlist":{"entry":[)" + song("s1") + "]}");
        return ok();
    }, port);
    CHECK(until([&] { return x.lists.size() == 3; }, 25000));
    CHECK(x.lists.size() == 3 && x.lists.got[0].key == "library" && x.lists.got[1].name == "A" && x.lists.got[2].name == "B");
}

// Closing the game doesn't wait for a server that has stopped answering, whatever it was asked for.
void hanging_server()
{
    for (const std::string hang : {"ping", "stream"}) {
        std::atomic<bool> over{false};
        Server s([&](const Request& r) -> Response {
            if (r.method == hang) for (int i = 0; i < 1000 && !over; ++i) Sleep(10);
            return r.method == "getRandomSongs" ? ok(R"("randomSongs":{"song":[)" + song("h") + "]}") : ok();
        });
        ULONGLONG t0;
        {
            Session x(config(s, "library=0\nplaylist=\n"));
            if (hang == "stream") {
                CHECK(until([&] { return x.lists.size() == 1; }));
                if (x.lists.size()) fm::subsonic_songs().fetch_now(x.lists.got[0].tracks.at(0).id);
            }
            Sleep(300);
            t0 = GetTickCount64();
        }
        CHECK(GetTickCount64() - t0 < 1000);
        over = true;
    }
}

void not_subsonic()
{
    Server s([](const Request&) { return Response{"<html>hello</html>"}; });
    const auto c = config(s, "");
    {
        Session x(c);
        CHECK(until([] { return in_log("isn't a Subsonic server"); }));
        CHECK(x.lists.size() == 0);
    }
    const ULONGLONG t0 = GetTickCount64();
    fm::subsonic_stop();                                     // again, and without a start: harmless
    CHECK(GetTickCount64() - t0 < 500);
}

// The lists are there at once at the next start, also with the server away; unchanged ones aren't read again.
void remembered_lists()
{
    const fs::path dir = root / "remember";
    fs::create_directories(dir);
    std::atomic<int> scan{7};
    std::atomic<bool> mix_changed{false};
    const auto answer = [&](const Request& r) -> Response {
        if (r.method == "search3") {
            const bool first = r["songOffset"] == "0";
            return ok(R"("searchResult3":{"song":[)" + (first ? song("s1") + "," + song("s2") : std::string()) + "]}");
        }
        if (r.method == "getScanStatus") return ok(R"("scanStatus":{"scanning":false,"count":)" + std::to_string(scan.load()) + "}");
        if (r.method == "getAlbumList2" && r["type"] == "newest") return ok(R"("albumList2":{"album":[{"id":"al-9","created":"2026-12-01"}]})");
        if (r.method == "getPlaylists")
            return ok(std::string(R"("playlists":{"playlist":[{"id":"p1","name":"Mix","songCount":1,"changed":")") +
                      (mix_changed ? "2026-12-15" : "2026-12-01") + R"("},{"id":"p2","name":"Calm","songCount":1,"changed":"2026-11-01"}]})");
        if (r.method == "getPlaylist") return ok(R"("playlist":{"entry":[)" + song(r["id"] == "p1" && mix_changed ? "s9" : "s2") + "]}");
        if (r.method == "getRandomSongs") return ok(R"("randomSongs":{"song":[)" + song("s1") + "]}");
        return ok();
    };
    int port;
    std::vector<Lists::One> first;
    {
        Server s(answer);
        port = s.port;
        auto c = config(s, "playlist=*\n");
        c.dir = dir.wstring();
        c.remember_lists = true;
        Session x(c);
        CHECK(until([&] { return x.lists.size() == 4; }));
        CHECK(until([&] { return fs::exists(dir / "cache" / "subsonic-lists.json"); }));
        first = x.lists.got;
    }
    const std::string saved = slurp((dir / "cache" / "subsonic-lists.json").wstring());
    CHECK(saved.find("Song s1") != std::string::npos && saved.find(kPassword) == std::string::npos &&
          saved.find(kUser) == std::string::npos);

    // The server away: the same lists, at once.
    {
        auto c = fm::subsonic_parse("server=127.0.0.1:" + std::to_string(port) + "\nusername=" + kUser + "\npassword=x\nplaylist=*\n");
        c.dir = dir.wstring();
        c.retry_s = 1;
        Session x(c);
        CHECK(until([&] { return x.lists.size() == 4; }, 2000));
        if (x.lists.size() == 4 && first.size() == 4)
            for (size_t i = 0; i < 4; ++i) {
                CHECK(x.lists.got[i].index == first[i].index && x.lists.got[i].key == first[i].key);
                CHECK(x.lists.got[i].tracks.size() == first[i].tracks.size() && x.lists.got[i].tracks[0].id == first[i].tracks[0].id);
            }
    }

    // The server back, one playlist changed: only that one is read and given again (and Shuffle, new each time).
    {
        mix_changed = true;
        Server s(answer, port);
        auto c = config(s, "playlist=*\n");
        c.dir = dir.wstring();
        c.remember_lists = true;
        Session x(c);
        CHECK(until([&] { return x.lists.size() >= 4 && in_log("'Subsonic Library': 2 song(s), unchanged"); }));
        CHECK(until([&] { return x.lists.size() == 5; }));
        Sleep(300);
        CHECK(x.lists.size() == 5 && s.count("search3") == 0 && s.count("getPlaylist") == 1);
        if (x.lists.size() == 5) {
            CHECK(x.lists.got[4].key == "playlist:p1" && x.lists.got[4].index == -1 && x.lists.got[4].tracks.at(0).title == "Song s9");
        }
    }

    // The library rescanned: read again.
    {
        scan = 8;
        Server s(answer, port);
        auto c = config(s, "playlist=\nshuffle=0\n");
        c.dir = dir.wstring();
        c.remember_lists = true;
        Session x(c);
        CHECK(until([&] { return s.count("search3") > 0; }));
    }
    // Another account's lists aren't used.
    {
        Server s([](const Request&) { return Response{"", 503}; }, port);
        auto c = fm::subsonic_parse("server=127.0.0.1:" + std::to_string(port) + "\nusername=other\npassword=x\nplaylist=*\n");
        c.dir = dir.wstring();
        c.retry_s = 1;
        Session x(c);
        Sleep(500);
        CHECK(x.lists.size() == 0);
    }
}

void covers()
{
    const std::string jpeg = "\xFF\xD8\xFF\xE0" + std::string(300, 'j');
    Server s([&](const Request& r) -> Response {
        if (r.method == "getRandomSongs")
            return ok(R"("randomSongs":{"song":[)" + song("a", "mp3", R"(,"coverArt":"al-1")") + "," +
                      song("b", "mp3", R"(,"coverArt":"al-1")") + "," + song("c", "mp3", R"(,"coverArt":"al-gone")") + "," +
                      song("d") + "," + song("e", "mp3", R"(,"coverArt":"al-2")") + "]}");
        if (r.method == "getCoverArt" && r["id"] == "al-1") return {jpeg};
        if (r.method == "getCoverArt" && r["id"] == "al-2") return {"\x89PNG\r\n\x1A\n" + std::string(100, 'p')};
        if (r.method == "getCoverArt") return error(70);
        if (r.method == "stream") return {mp3()};
        return ok();
    });
    Session x(config(s, "library=0\nplaylist=\n"));
    CHECK(until([&] { return x.lists.size() == 1; }));
    const auto t = x.lists.got.at(0).tracks;
    if (t.size() != 5) { CHECK(t.size() == 5); return; }
    std::wstring a, b, c, d;
    CHECK(until([&] { return fm::subsonic_cover(t[0].id, a); }));
    CHECK(fs::path(a).parent_path() == root / "cache" / "covers" && a.ends_with(L".jpg") && slurp(a) == jpeg);
    CHECK(fm::subsonic_cover(t[1].id, b) && a == b);              // one album, one cover
    CHECK(!fm::subsonic_cover(t[3].id, d));                       // no cover
    for (int i = 0; i < 20; ++i) { fm::subsonic_cover(t[2].id, c); Sleep(20); }
    CHECK(c.empty() && s.count("getCoverArt") == 2);               // no cover there: asked once
    for (const Request& r : s.seen())
        if (r.method == "getCoverArt") CHECK(r["size"] == "256");
    // A song's cover comes along when the song is downloaded.
    get(t[4].id);
    CHECK(until([&] { return fm::subsonic_cover(t[4].id, d); }) && d.ends_with(L".png"));
    for (const auto& f : fs::directory_iterator(root / "cache" / "covers")) CHECK(f.path().extension() != ".download");

    CHECK(fm::subsonic_image_type("\xFF\xD8\xFF\xDB") == ".jpg" && fm::subsonic_image_type("\x89PNG\r\n\x1A\n....") == ".png");
    CHECK(fm::subsonic_image_type("RIFF....WEBP").empty() && fm::subsonic_image_type("{\"subsonic-response\"").empty());
    CHECK(!fm::subsonic_parse("covers=0").covers && fm::subsonic_parse("").covers);
}

// The phone app's calls (phone_app.hpp), on lists read from a server.
struct FakePlayer : fm::phone::Player {
    std::string name, start;
    std::vector<fm::YtTrack> songs;
    std::vector<std::string> controls;
    fm::phone::Now playing;
    fm::phone::Now now() override { return playing; }
    bool queue(const std::string& n, std::vector<fm::YtTrack> s, const std::string& st) override
    {
        name = n; songs = std::move(s); start = st;
        return true;
    }
    bool control(const std::string& w) override { controls.push_back(w); return true; }
};

fm::json::Json parse(const std::string& text)
{
    fm::json::Json j;
    fm::json::JsonParser ps{text.data(), text.data() + text.size()};
    if (!ps.value(j) || ps.p != text.data() + text.size()) { ps.ws(); }
    return j;
}

void phone_app()
{
    const auto al = [](const char* album, const char* id, int track, const char* artist = "Band") {
        return std::string(R"(,"album":")") + album + R"(","albumId":")" + id + R"(","track":)" + std::to_string(track) +
               R"(,"discNumber":1,"displayArtist":")" + artist + "\"";
    };
    Server s([&](const Request& r) -> Response {
        if (r.method == "search3")
            return ok(R"("searchResult3":{"song":[)" +
                      (r["songOffset"] == "0"
                           ? song("t2", "mp3", al("The Zebra", "z", 2)) + "," + song("t1", "mp3", al("The Zebra", "z", 1)) + "," +
                                 song("a1", "mp3", al("apples", "a", 1, "Other")) + "," + song("n1", "mp3", al("99 Ways", "n", 1)) +
                                 "," + song("m1", "mp3", al("Mixed", "m", 1, "X \xC3\xA9 \\\"q\\\"")) + "," +
                                 song("m2", "mp3", al("Mixed", "m", 2, "Y"))
                           : std::string()) +
                      "]}");
        if (r.method == "getPlaylists") return ok(R"("playlists":{"playlist":[{"id":"p1","name":"Road","songCount":2,"changed":"x"}]})");
        if (r.method == "getPlaylist") return ok(R"("playlist":{"entry":[)" + song("a1", "mp3", al("apples", "a", 1, "Other")) + "," +
                                                 song("t2", "mp3", al("The Zebra", "z", 2)) + "]}");
        return ok();
    });
    Session x(config(s, "shuffle=0\nplaylist=Road\n"));
    CHECK(until([&] { return x.lists.size() == 2; }));
    const auto cat = fm::subsonic_catalog();
    CHECK(cat && cat->lists.size() == 2);
    FakePlayer pl;
    const auto call = [&](const std::string& fn, const std::string& args) {
        const auto a = fm::phone::answer(pl, cat, fn, parse(args));
        const auto j = parse(a.json);
        if (!a.ok) std::cerr << "    " << fn << ": " << a.json << "\n";
        return std::make_pair(a.ok, j);
    };
    auto [hok, hello] = call("bt.hello", "[]");
    CHECK(hok && hello.n("songs") == 6 && hello.n("albums") == 4 && hello.n("artists") == 4);
    const auto* lists = hello.get("lists");
    CHECK(lists && lists->arr.size() == 1 && lists->arr[0].s("key") == "playlist:p1" && lists->arr[0].n("count") == 2);

    auto [aok, albums] = call("bt.albums", "[0]");
    const auto* items = albums.get("items");
    CHECK(aok && items && items->arr.size() == 4 && albums.n("next") == -1 && albums.n("total") == 4);
    if (items && items->arr.size() == 4) {
        // "#" first, then A to Z without "The"; one artist or "Various Artists"
        CHECK(items->arr[0].arr[1].str == "99 Ways" && items->arr[0].arr[4].str == "#");
        CHECK(items->arr[1].arr[1].str == "apples" && items->arr[1].arr[2].str == "Other" && items->arr[1].arr[4].str == "A");
        CHECK(items->arr[2].arr[1].str == "Mixed" && items->arr[2].arr[2].str == "Various Artists");
        CHECK(items->arr[3].arr[1].str == "The Zebra" && items->arr[3].arr[4].str == "Z" && items->arr[3].arr[3].num == 2);
        const std::string zebra = items->arr[3].arr[0].str;
        auto [sok, songs] = call("bt.songs", "[\"album\"," + fm::phone::quote(zebra) + ",0]");
        const auto* t = songs.get("items");
        CHECK(sok && songs.s("name") == "The Zebra" && t && t->arr.size() == 2 && t->arr[0].arr[1].str == "Song t1");
        // play from its second song, in order
        CHECK(call("bt.play", "[\"album\"," + fm::phone::quote(zebra) + "," + fm::phone::quote(t->arr[1].arr[0].str) + ",false]").first);
        CHECK(pl.name == "The Zebra" && pl.songs.size() == 2 && pl.songs[0].title == "Song t1" && pl.start == t->arr[1].arr[0].str);
        CHECK(pl.songs[0].id.rfind("subsonic-", 0) == 0);
    }
    auto [rok, artists] = call("bt.artists", "[0]");
    const auto* ar = artists.get("items");
    CHECK(rok && ar && ar->arr.size() == 4 && ar->arr[0].arr[0].str == "Band" && ar->arr[0].arr[1].num == 2);
    CHECK(ar && ar->arr.back().arr[0].str == "Y");
    auto [bok, band] = call("bt.artist", "[\"band\"]");
    CHECK(bok && band.get("items") && band.get("items")->arr.size() == 2);
    // a name that isn't plain text stays valid JSON
    const std::string odd = R"(["X \u00e9 \"q\""])";
    CHECK(call("bt.artist", odd).first);
    CHECK(fm::phone::quote(std::string("a\xFF" "b\xC3")) == "\"a?b?\"");

    CHECK(call("bt.play", "[\"list\",\"playlist:p1\",\"\",true]").first && pl.name == "Road" && pl.songs.size() == 2 && pl.start.empty());
    CHECK(call("bt.play", "[\"all\",\"\",\"\",false]").first && pl.songs.size() == 6);
    CHECK(!call("bt.play", "[\"album\",\"nope\",\"\",false]").first);
    CHECK(call("bt.control", "[\"next\"]").first && !call("bt.control", "[\"rm -rf\"]").first && pl.controls.size() == 1);
    pl.playing.title = "Song t1";
    pl.playing.track_id = pl.songs.empty() ? "" : pl.songs[0].id;
    for (const auto& t : pl.songs) if (t.title == "Song t1") pl.playing.track_id = t.id;
    auto [nok, now] = call("bt.now", "[]");
    CHECK(nok && now.s("title") == "Song t1" && now.s("album") == "The Zebra");
    CHECK(!call("bt.unknown", "[]").first && !call("bt.songs", "[1,2]").first);

    // pages: a long list comes in parts that fit a VISE event
    std::vector<fm::SubsonicSong> many;
    for (int i = 0; i < 3000; ++i)
        many.push_back({"subsonic-" + std::to_string(i), "Title number " + std::to_string(i), "Artist " + std::to_string(i % 70),
                        "Album " + std::to_string(i / 3), "id" + std::to_string(i / 3), i % 3 + 1, 100});
    auto big = std::make_shared<fm::SubsonicCatalog>();
    auto lib = std::make_shared<fm::SubsonicCatalog::List>();
    lib->key = "library";
    lib->songs = many;
    big->lists.push_back(lib);
    size_t seen = 0, pages = 0;
    for (long long off = 0; off >= 0 && pages < 100; ++pages) {
        const auto a = fm::phone::answer(pl, big, "bt.albums", parse("[" + std::to_string(off) + "]"));
        CHECK(a.ok && a.json.size() < 24000);
        const auto j = parse(a.json);
        seen += j.get("items") ? j.get("items")->arr.size() : 0;
        off = (long long)j.n("next");
    }
    CHECK(seen == 1000 && pages > 1);

    // The cover on the phone: a small JPEG that fits an event.
    fs::path png = fs::current_path() / "src" / "custom-default.png";
    for (fs::path d = fs::current_path(); !fs::exists(png) && d.has_parent_path() && d != d.parent_path(); d = d.parent_path())
        png = d / "src" / "custom-default.png";
    const std::string url = fm::phone::picture_data_url(png.wstring(), 180);
    CHECK(url.rfind("data:image/jpeg;base64,/9j/", 0) == 0 && url.size() < 26000);
    CHECK(fm::phone::picture_data_url((root / "nothing.png").wstring(), 180).empty());

    // A cover that isn't 1:1 is cut square from its middle, not squeezed: 300 x 200, left third red, the rest blue.
    {
        const int w = 300, h = 200, stride = w * 3;
        std::string bmp(54 + stride * h, '\0');
        const auto put = [&](size_t at, uint32_t v) { memcpy(&bmp[at], &v, 4); };
        bmp[0] = 'B'; bmp[1] = 'M';
        put(2, (uint32_t)bmp.size()); put(10, 54); put(14, 40); put(18, w); put(22, h);
        bmp[26] = 1; bmp[28] = 24; put(34, stride * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                char* px = &bmp[54 + y * stride + x * 3];
                px[0] = x < 100 ? 0 : (char)255; px[2] = x < 100 ? (char)255 : 0;   // B, G, R
            }
        const fs::path wide = root / "wide.bmp";
        std::ofstream(wide, std::ios::binary) << bmp;
        const std::string jpeg = fm::square_jpeg(wide.wstring(), 256);
        int jw = 0, jh = 0;
        for (size_t i = 2; i + 9 < jpeg.size(); ++i)
            if ((unsigned char)jpeg[i] == 0xFF && (unsigned char)jpeg[i + 1] == 0xC0) {
                jh = (unsigned char)jpeg[i + 5] << 8 | (unsigned char)jpeg[i + 6];
                jw = (unsigned char)jpeg[i + 7] << 8 | (unsigned char)jpeg[i + 8];
                break;
            }
        CHECK(jw == 200 && jh == 200);   // the middle 200 x 200 (not made bigger)
        CHECK(fm::square_jpeg(wide.wstring(), 64).size() < jpeg.size());
    }
}

void plex()
{
    Server s([](const Request& r) -> Response {
        if (r.raw.find("X-Plex-Token: plextoken") == std::string::npos) return {"", 401};
        if (r.method == "/library/sections") return {R"({"MediaContainer":{"Directory":[]}})"};
        if (r.method == "/playlists") return {R"({"MediaContainer":{"Metadata":[{"title":"Mix","ratingKey":"9"}]}})"};
        if (r.method == "/playlists/9/items")
            return {R"({"MediaContainer":{"Metadata":[)"
                    R"({"type":"track","ratingKey":"11","title":"One","grandparentTitle":"Band","duration":61000,"Media":[{"container":"mp3","Part":[{"key":"/file/11"}]}]},)"
                    R"({"type":"track","ratingKey":"12","title":"Two","Media":[{"container":"ogg","audioCodec":"opus","Part":[{"key":"/file/12"}]}]}]}})"};
        if (r.method == "/file/11") return {"eleven"};
        if (r.method == "/music/:/transcode/universal/start.mp3") return {"converted " + r["path"]};
        return {"", 404};
    });
    Lists lists;
    fm::PlexConfig c;
    c.dir = root.wstring();
    c.server = s.url() + "/";
    c.token = "plextoken";
    fm::plex_start(&log_line, c, {"*"}, lists.sink());
    CHECK(until([&] { return lists.size() == 1; }));
    CHECK(lists.got.at(0).name == "Mix" && lists.got[0].key == "9" && lists.got[0].tracks.size() == 2);
    CHECK(get("plex-11") == (root / "cache" / "plex" / "11.mp3").wstring() && slurp(get("plex-11")) == "eleven");
    CHECK(slurp(get("plex-12")) == "converted /library/metadata/12");
    CHECK(get("plex-404").empty());
    fm::plex_stop();
    CHECK(!in_log("plextoken"));
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2 || !fs::create_directories(argv[1])) {
        std::cerr << "Supply a fresh fixture directory.\n";
        return 2;
    }
    root = fs::absolute(argv[1]);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 2;
    const std::pair<const char*, void (*)()> tests[] = {
        {"settings and token", settings}, {"audio types", audio_types}, {"sources and login", sources_and_login},
        {"library by album", library_by_album}, {"songs", songs}, {"bitrate limit", bitrate_limit},
        {"refused login", refused_login}, {"server down, then up", server_down_then_up},
        {"hanging server", hanging_server}, {"not a Subsonic server", not_subsonic},
        {"remembered lists", remembered_lists}, {"covers", covers}, {"phone app", phone_app}, {"Plex on the shared cache", plex}};
    for (const auto& [name, test] : tests) {
        const int before = failures;
        test();
        std::cout << ' ' << name << (failures == before ? ": PASS\n" : ": FAIL\n");
    }
    // Nothing that can be used to log in is ever in the log.
    CHECK(!in_log(kPassword) && !in_log(kUser) && !in_log("&t=") && !in_log("stream.view"));
    if (failures) std::cerr << logged();
    WSACleanup();
    return failures ? 1 : 0;
}
