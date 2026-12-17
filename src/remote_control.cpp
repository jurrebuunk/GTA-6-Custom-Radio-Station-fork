// remote_control.cpp  --  answers other mods' calls (see remote_control.hpp).
#include "remote_control.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <cstdio>

namespace fm::remote {

namespace {

using json::Json;

// A Luau script that passes an answer on re-emits it with vise.events.emit: at most 512 values (arrays and
// objects count), strings up to 4 KiB. A page of songs stays well under both, and under VISE's 32 KiB.
constexpr size_t kPageValues = 470;
constexpr size_t kPageBytes = 16000;
constexpr size_t kMaxText = 1000;     // a title, artist or album longer than this is cut (at a whole character)
constexpr size_t kMaxQueue = 5000;

std::string clip(const std::string& s)
{
    if (s.size() <= kMaxText) return s;
    size_t n = kMaxText;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) --n;   // not in the middle of a character
    return s.substr(0, n);
}

std::string number(double v)
{
    char b[32];
    if (!std::isfinite(v)) v = 0;
    if (v == std::floor(v) && std::fabs(v) < 1e15) snprintf(b, sizeof b, "%.0f", v);
    else snprintf(b, sizeof b, "%.3f", v);
    return b;
}

std::string boolean(bool b) { return b ? "true" : "false"; }

struct Reply {
    bool ok = false;
    std::string v;   // JSON
    static Reply fail(const std::string& why) { return {false, quote(why)}; }
    static Reply value(std::string v) { return {true, std::move(v)}; }
};

// args[i] as a whole number, or false.
bool int_arg(const Json& args, size_t i, int& out)
{
    if (i >= args.arr.size() || args.arr[i].kind != Json::Num) return false;
    const double d = args.arr[i].num;
    if (d != std::floor(d) || d < -1e9 || d > 1e9) return false;
    out = (int)d;
    return true;
}

std::string str_arg(const Json& args, size_t i)
{
    return i < args.arr.size() && args.arr[i].kind == Json::Str ? args.arr[i].str : std::string();
}

Reply sources(Radio& radio)
{
    const auto all = radio.sources();
    std::string o = "{\"items\":[";
    for (size_t i = 0; i < all.size(); ++i) {
        const SourceInfo& s = all[i];
        o += std::string(i ? "," : "") + "[" + std::to_string(s.index) + "," + quote(clip(s.name)) + "," + quote(s.kind) + "," +
             std::to_string(s.songs) + "," + std::to_string(s.version) + "]";
    }
    return Reply::value(o + "]}");
}

Reply songs(Radio& radio, const Json& args)
{
    int source = 0, from = 0;
    if (!int_arg(args, 0, source)) return Reply::fail("radio.songs(index, from): index must be a number");
    if (args.arr.size() > 1 && !int_arg(args, 1, from)) return Reply::fail("radio.songs(index, from): from must be a number");
    unsigned version = 0;
    const Songs list = radio.songs(source, version);
    if (!list) return Reply::fail("not a song list, or still loading");
    const size_t total = list->size();
    size_t i = from < 0 ? 0 : std::min<size_t>((size_t)from, total);
    std::string items;
    for (size_t values = 4; i < total; ++i) {   // 4: the answer's object, its array and two of its numbers
        const Song& s = (*list)[i];
        const std::string one = "[" + quote(clip(s.id)) + "," + quote(clip(s.title)) + "," + quote(clip(s.artist)) + "," +
                                quote(clip(s.album)) + "," + number(std::round(s.seconds)) + "]";
        values += 6;
        if (!items.empty() && (values > kPageValues || items.size() + one.size() > kPageBytes)) break;
        items += (items.empty() ? "" : ",") + one;
    }
    return Reply::value("{\"version\":" + std::to_string(version) + ",\"total\":" + std::to_string(total) +
                        ",\"next\":" + (i < total ? std::to_string(i) : std::string("-1")) + ",\"items\":[" + items + "]}");
}

Reply queue(Radio& radio, const Json& args)
{
    const std::string name = str_arg(args, 0);
    if (args.arr.size() < 2 || args.arr[1].kind != Json::Arr) return Reply::fail("radio.queue(name, ids, start): ids must be a list");
    std::vector<std::string> ids;
    for (const Json& j : args.arr[1].arr) {
        if (j.kind != Json::Str || j.str.empty()) continue;
        ids.push_back(j.str);
        if (ids.size() >= kMaxQueue) break;
    }
    if (ids.empty()) return Reply::fail("radio.queue: no songs");
    const int i = radio.queue(clip(name.empty() ? std::string("Queue") : name), ids, str_arg(args, 2));
    if (i < 0) return Reply::fail("none of these songs are in a song list, or Custom has no room for the Queue source");
    return Reply::value(std::to_string(i));
}

Reply call(Radio& radio, const std::string& fn, const Json& args)
{
    int source = 0;
    if (fn == "radio.now") return Reply::value(now_json(radio.now()));
    if (fn == "radio.sources") return sources(radio);
    if (fn == "radio.songs") return songs(radio, args);
    if (fn == "radio.select") {
        if (!int_arg(args, 0, source)) return Reply::fail("radio.select(index): index must be a number");
        return radio.select(source) ? Reply::value("true") : Reply::fail("no such source");
    }
    if (fn == "radio.play") {
        const std::string id = str_arg(args, 1);
        if (!int_arg(args, 0, source) || id.empty()) return Reply::fail("radio.play(index, id): a source index and a song id");
        return radio.play(source, id) ? Reply::value("true") : Reply::fail("not a source with songs");
    }
    if (fn == "radio.queue") return queue(radio, args);
    if (fn == "radio.control") {
        const std::string what = str_arg(args, 0);
        static const char* const known[] = {"pause", "play", "toggle", "next", "prev", "seek", "volume", "shuffle"};
        if (std::find(std::begin(known), std::end(known), what) == std::end(known))
            return Reply::fail("radio.control(what): pause, play, toggle, next, prev, seek, volume or shuffle");
        const Json* value = args.arr.size() > 1 ? &args.arr[1] : nullptr;
        if ((what == "seek" || what == "volume") && (!value || value->kind != Json::Num))
            return Reply::fail("radio.control(\"" + what + "\", value): value must be a number");
        if (what == "shuffle" && (!value || value->kind != Json::Bool))
            return Reply::fail("radio.control(\"shuffle\", value): value must be true or false");
        return radio.control(what, value) ? Reply::value("true") : Reply::fail("Custom isn't running");
    }
    return Reply::fail("unknown function " + clip(fn));
}

} // namespace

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

std::string now_json(const Now& n)
{
    return "{\"source\":" + std::to_string(n.source) + ",\"source_name\":" + quote(clip(n.source_name)) +
           ",\"title\":" + quote(clip(n.title)) + ",\"artist\":" + quote(clip(n.artist)) + ",\"album\":" + quote(clip(n.album)) +
           ",\"id\":" + quote(clip(n.id)) + ",\"pos\":" + number(std::round(n.pos_s * 10) / 10) +
           ",\"len\":" + number(std::round(n.len_s * 10) / 10) + ",\"paused\":" + boolean(n.paused) +
           ",\"tuned\":" + boolean(n.tuned) + ",\"volume\":" + std::to_string(n.volume) + ",\"shuffle\":" + boolean(n.shuffle) + "}";
}

std::string answer(Radio& radio, const std::string& payload)
{
    Json m;
    json::JsonParser ps{payload.data(), payload.data() + payload.size()};
    if (payload.empty() || !ps.value(m) || m.kind != Json::Obj) return {};
    const Json* id = m.get("id");
    const std::string fn = m.s("fn");
    if (!id || (id->kind != Json::Num && id->kind != Json::Str) || fn.empty()) return {};
    static const Json none{Json::Arr};
    const Json* args = m.get("args");
    Reply r;
    try {
        r = call(radio, fn, args && args->kind == Json::Arr ? *args : none);
    } catch (...) {   // out of memory: this call fails, the game goes on
        r = Reply::fail("the radio couldn't answer");
    }
    const std::string id_json = id->kind == Json::Num ? number(id->num) : quote(clip(id->str));
    return "{\"id\":" + id_json + ",\"ok\":" + boolean(r.ok) + ",\"v\":" + r.v + "}";
}

} // namespace fm::remote
