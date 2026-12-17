// server_music.cpp  --  HTTP and the song cache shared by the music servers (see server_music.hpp).
#include "server_music.hpp"
#include "plex.hpp"
#include "subsonic.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwchar>

namespace fm {
namespace server {

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string lower(std::string s)
{
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string url_encode(const std::string& s)
{
    std::string out;
    char b[4];
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else { snprintf(b, sizeof b, "%%%02X", c); out += b; }
    }
    return out;
}

namespace {

// A server on this PC or the home network.
bool private_host(const std::wstring& h)
{
    if (h == L"localhost") return true;
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (swscanf(h.c_str(), L"%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    return a == 127 || a == 10 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31) ||
           (a == 169 && b == 254);
}

// A request's answers come on WinHTTP's threads, so that waiting for a server that doesn't answer can be
// given up at once when the game closes.
struct Call {
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);     // the step asked for has ended
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);    // WinHTTP is through with the request
    std::atomic<bool> ok{false};
    std::atomic<DWORD> read{0};
    const std::atomic<bool>* quit = nullptr;
    ~Call() { if (done) CloseHandle(done); if (closed) CloseHandle(closed); }

    static void CALLBACK event(HINTERNET, DWORD_PTR context, DWORD what, void*, DWORD length)
    {
        Call* c = reinterpret_cast<Call*>(context);
        if (!c) return;
        switch (what) {
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE: c->read = length; [[fallthrough]];
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE: c->ok = true; SetEvent(c->done); break;
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: c->ok = false; SetEvent(c->done); break;
        case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING: SetEvent(c->closed); break;
        }
    }
    // started: what the WinHTTP function returned. True when the step worked.
    bool wait(BOOL started)
    {
        if (!started) return false;
        while (WaitForSingleObject(done, 50) == WAIT_TIMEOUT)
            if (quit && quit->load()) return false;
        return ok;
    }
};

} // namespace

unsigned long http_get(const Get& get, std::string* body, const std::wstring& file)
{
    Call call;
    call.quit = get.quit;
    if (!call.done || !call.closed) return 0;
    const std::wstring w = widen(get.url);
    URL_COMPONENTS uc{sizeof uc};
    std::vector<wchar_t> host(256), path(8192), extra(8192);
    uc.lpszHostName = host.data(); uc.dwHostNameLength = (DWORD)host.size();
    uc.lpszUrlPath = path.data(); uc.dwUrlPathLength = (DWORD)path.size();
    uc.lpszExtraInfo = extra.data(); uc.dwExtraInfoLength = (DWORD)extra.size();
    if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc)) return 0;
    const std::wstring target = std::wstring(path.data()) + extra.data();
    HINTERNET ses = WinHttpOpen(get.agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, WINHTTP_FLAG_ASYNC);
    if (!ses) ses = WinHttpOpen(get.agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, WINHTTP_FLAG_ASYNC);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, 5000, 8000, 15000, get.receive_ms);
    HINTERNET con = WinHttpConnect(ses, host.data(), uc.nPort, 0);
    const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", target.c_str(), nullptr, nullptr, nullptr,
                                             https ? WINHTTP_FLAG_SECURE : 0)
                        : nullptr;
    unsigned long status = 0;
    std::vector<char> buf(1 << 16);   // WinHTTP can write to it until the request is closed
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&call);
    const bool ready = req && WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof context) &&
                       WinHttpSetStatusCallback(req, &Call::event, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) !=
                           WINHTTP_INVALID_STATUS_CALLBACK;
    if (ready) {
        if (https && get.lan_any_certificate && private_host(host.data())) {
            DWORD f = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
            WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof f);
        }
        const std::wstring hdr = L"Accept: application/json\r\n" + get.headers;
        if (call.wait(WinHttpSendRequest(req, hdr.c_str(), (DWORD)-1L, nullptr, 0, 0, context)) &&
            call.wait(WinHttpReceiveResponse(req, nullptr))) {
            DWORD sz = sizeof status;
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
            if (status == 200) {
                FILE* f = nullptr;
                if (!file.empty() && !(f = _wfopen(file.c_str(), L"wb"))) status = 0;
                bool ok = status == 200;
                unsigned long long received = 0;
                while (ok) {
                    if (!call.wait(WinHttpReadData(req, buf.data(), (DWORD)buf.size(), nullptr))) { ok = false; break; }
                    const DWORD got = call.read;
                    if (!got) break;
                    received += got;
                    if (f) ok = fwrite(buf.data(), 1, got, f) == got;
                    else body->append(buf.data(), got);
                    if (get.quit && get.quit->load()) ok = false;
                }
                // A connection that closes early can look like the end: compare with the announced length.
                wchar_t length[32] = {};
                DWORD lsz = sizeof length;
                if (ok && WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, length, &lsz, nullptr) &&
                    wcstoull(length, nullptr, 10) != received)
                    ok = false;
                if (f) {
                    if (fclose(f) != 0) ok = false;
                    if (!ok) DeleteFileW(file.c_str());
                }
                if (!ok) status = 0;
            }
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (ready) WaitForSingleObject(call.closed, INFINITE);   // until then it can use `call` and `buf`
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return status;
}

} // namespace server

// ---- song cache -----------------------------------------------------------------------------
void SongCache::start(LogFn log, const std::wstring& dir, int cache_mb, Fetch fetch)
{
    log_ = log;
    dir_ = dir;
    cache_mb_ = cache_mb;
    fetch_ = std::move(fetch);
    quit_ = false;
    queue_.clear();
    now_.clear();
    failed_.clear();
    CreateDirectoryW(dir_.c_str(), nullptr);
    thread_ = std::thread([this] { loader(); });
}

void SongCache::stop()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

std::wstring SongCache::base(const std::string& id) const   // "plex-123" -> <dir>\123
{
    return dir_ + L"\\" + server::widen(id.substr(prefix_.size()));
}

void SongCache::prune() const
{
    struct F { std::wstring path; unsigned long long size; FILETIME used; };
    std::vector<F> files;
    unsigned long long total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir_ + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const unsigned long long sz = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        files.push_back({dir_ + L"\\" + fd.cFileName, sz, fd.ftLastWriteTime});
        total += sz;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    const unsigned long long limit = (unsigned long long)std::max(256, cache_mb_) << 20;
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return CompareFileTime(&a.used, &b.used) < 0; });
    for (const F& f : files) {
        if (total <= limit) break;
        if (DeleteFileW(f.path.c_str())) total -= f.size;   // a song that plays is open: not deleted
    }
}

void SongCache::loader()
{
    for (;;) {
        std::string id;
        {
            std::unique_lock<std::mutex> lk(mu_);
            loading_.clear();
            cv_.wait(lk, [this] { return quit_ || !queue_.empty(); });
            if (quit_) return;
            id = queue_.front();
            queue_.pop_front();
            loading_ = id;
        }
        std::wstring have;
        if (cached(id, have)) continue;
        const std::wstring tmp = base(id) + L".download";
        std::string ext;
        // An exception on this thread would end the game.
        try { ext = fetch_(id, tmp); } catch (...) { ext.clear(); }
        bool ok = !ext.empty();
        if (ok && !MoveFileExW(tmp.c_str(), (base(id) + server::widen(ext)).c_str(), MOVEFILE_REPLACE_EXISTING)) {
            if (log_) log_("custom-radio: couldn't save a downloaded song in the cache (error %lu)", GetLastError());
            ok = false;
        }
        if (ok) {
            prune();
            continue;
        }
        DeleteFileW(tmp.c_str());
        std::lock_guard<std::mutex> lk(mu_);
        if (!quit_) failed_.insert(id);
        loading_.clear();
    }
}

bool SongCache::cached(const std::string& id, std::wstring& path) const
{
    if (!owns(id) || dir_.empty()) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((base(id) + L".*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    do {
        const std::wstring n = fd.cFileName;
        if (n.size() > 9 && n.compare(n.size() - 9, 9, L".download") == 0) continue;
        if (fd.nFileSizeLow == 0 && fd.nFileSizeHigh == 0) continue;
        path = dir_ + L"\\" + n;
        ok = true;
    } while (!ok && FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

bool SongCache::downloading(const std::string& id)
{
    std::lock_guard<std::mutex> lk(mu_);
    return loading_ == id || std::find(queue_.begin(), queue_.end(), id) != queue_.end();
}

bool SongCache::failed(const std::string& id)
{
    std::lock_guard<std::mutex> lk(mu_);
    return failed_.count(id) != 0;
}

void SongCache::prefetch(const std::vector<std::string>& ids)
{
    // Only what's asked for now (the playing song and the next): songs skipped past meanwhile drop out.
    std::lock_guard<std::mutex> lk(mu_);
    std::deque<std::string> q;
    if (!queue_.empty() && queue_.front() == now_) q.push_back(now_);
    for (const auto& id : ids)
        if (owns(id) && !failed_.count(id) && id != loading_ && std::find(q.begin(), q.end(), id) == q.end())
            q.push_back(id);
    queue_.swap(q);
    cv_.notify_all();
}

void SongCache::fetch_now(const std::string& id)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!owns(id) || id == loading_) return;
    failed_.erase(id);   // asked for again: try once more
    queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
    queue_.push_front(id);
    now_ = id;
    cv_.notify_all();
}

SongCache* server_songs(const std::string& id)
{
    for (SongCache* c : {&plex_songs(), &subsonic_songs()})
        if (c->owns(id)) return c;
    return nullptr;
}

} // namespace fm
