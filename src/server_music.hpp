// server_music.hpp  --  what the music servers (Plex, Subsonic) have in common (no game code here).
//
// Songs on a server are downloaded as they come up (the playing one and the next) into a cache folder of
// that server and play like local files: same decoders, same loudness evening-out, same sound through the
// game. A server's own code only lists its songs and fetches one when asked (SongCache::Fetch).
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "youtube.hpp"   // YtTrack, LogFn

namespace fm {

namespace server {

std::wstring widen(const std::string& s);
std::string lower(std::string s);
std::string url_encode(const std::string& s);

struct Get {
    std::string url;
    const wchar_t* agent = L"GTA6CustomRadio/1.0";
    std::wstring headers;                       // "Name: value\r\n" lines
    bool lan_any_certificate = false;           // https to a home network address: don't check the certificate
    int receive_ms = 60000;                     // longest wait for the server to send something
    const std::atomic<bool>* quit = nullptr;    // gives up when set
};
// GET: the answer into *body, or (file set) into that file. Returns the HTTP status (0 = no answer, or it
// broke off). Never logs: addresses can hold credentials.
unsigned long http_get(const Get& get, std::string* body, const std::wstring& file = {});

} // namespace server

// A server's song cache and the thread that fills it. Song ids are the cache's prefix ("plex-") and a name
// that is safe as a file name.
class SongCache {
public:
    // Downloads a song into `file`. Returns the extension it should have (".mp3"), or "" when that failed.
    using Fetch = std::function<std::string(const std::string& id, const std::wstring& file)>;

    explicit SongCache(const char* prefix) : prefix_(prefix) {}
    void start(LogFn log, const std::wstring& dir, int cache_mb, Fetch fetch);
    void stop();

    bool owns(const std::string& id) const { return id.rfind(prefix_, 0) == 0; }
    bool cached(const std::string& id, std::wstring& path) const;   // downloaded already
    bool downloading(const std::string& id);                  // being downloaded, or waits its turn
    bool failed(const std::string& id);                       // its download failed
    void prefetch(const std::vector<std::string>& ids);       // queue songs for download
    void fetch_now(const std::string& id);                    // download this one first

private:
    void loader();
    void prune() const;
    std::wstring base(const std::string& id) const;

    const std::string prefix_;
    LogFn log_ = nullptr;
    std::wstring dir_;
    int cache_mb_ = 2048;
    Fetch fetch_;
    std::thread thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool quit_ = false;
    std::deque<std::string> queue_;   // songs waiting to be downloaded
    std::string loading_;             // the song being downloaded right now
    std::string now_;                 // the song that should play now (fetch_now)
    std::set<std::string> failed_;
};

// The cache of the server a song comes from; nullptr = not from a server (YouTube).
SongCache* server_songs(const std::string& id);

} // namespace fm
