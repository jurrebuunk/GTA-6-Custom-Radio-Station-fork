// Tests the remote control's answers (src/remote_control.cpp) against a radio of its own: calls, errors, the
// pages of songs and the limits a Luau script has when it passes an answer on.
#include "../src/remote_control.hpp"

#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;
#define CHECK(expr) do { if (!(expr)) { std::cerr << "  FAIL line " << __LINE__ << ": " #expr "\n"; ++failures; } } while (0)

using fm::json::Json;

struct FakeRadio : fm::remote::Radio {
    fm::remote::Now state;
    std::vector<fm::remote::SourceInfo> list;
    std::vector<std::shared_ptr<std::vector<fm::remote::Song>>> songs_of;
    std::vector<std::string> did;   // what was asked of it
    bool running = true;

    fm::remote::Now now() override { return state; }
    std::vector<fm::remote::SourceInfo> sources() override { return list; }
    fm::remote::Songs songs(int i, unsigned& version) override
    {
        if (i < 0 || i >= (int)songs_of.size() || !songs_of[i]) return nullptr;
        version = 40 + i;
        return songs_of[i];
    }
    bool select(int i) override { did.push_back("select " + std::to_string(i)); return i >= 0 && i < (int)list.size(); }
    bool play(int i, const std::string& id) override
    {
        did.push_back("play " + std::to_string(i) + " " + id);
        return i >= 0 && i < (int)songs_of.size() && songs_of[i];
    }
    int queue(const std::string& name, const std::vector<std::string>& ids, const std::string& start) override
    {
        std::string all;
        for (const auto& id : ids) all += id + ",";
        did.push_back("queue " + name + " " + all + " " + start);
        return ids[0] == "unknown" ? -1 : 9;
    }
    bool control(const std::string& what, const Json* value) override
    {
        did.push_back("control " + what + (value && value->kind == Json::Num ? " " + std::to_string((int)value->num) : "") +
                      (value && value->kind == Json::Bool ? (value->num ? " true" : " false") : ""));
        return running;
    }
};

Json parse(const std::string& s)
{
    Json j;
    fm::json::JsonParser ps{s.data(), s.data() + s.size()};
    if (!ps.value(j)) j = Json{};
    return j;
}

// Values as vise.events.emit counts them (arrays and objects too), the longest string and the depth.
void measure(const Json& j, size_t& values, size_t& longest, int& depth, int at = 1)
{
    ++values;
    depth = std::max(depth, at);
    if (j.kind == Json::Str) longest = std::max(longest, j.str.size());
    for (const Json& e : j.arr) measure(e, values, longest, depth, at + 1);
    for (size_t i = 0; i < j.obj_vals.size(); ++i) {
        longest = std::max(longest, j.obj_keys[i].size());
        measure(j.obj_vals[i], values, longest, depth, at + 1);
    }
}

bool fits_luau(const std::string& reply)
{
    size_t values = 0, longest = 0;
    int depth = 0;
    measure(parse(reply), values, longest, depth);
    return values <= 512 && longest <= 4096 && depth <= 8 && reply.size() <= 32768;
}

Json call(FakeRadio& r, const std::string& payload) { return parse(fm::remote::answer(r, payload)); }

void calls()
{
    FakeRadio r;
    r.list = {{0, "Local Music", "local", 3, 41}, {2, "Plex Library", "plex", 2, 42}};
    r.songs_of = {std::make_shared<std::vector<fm::remote::Song>>(std::vector<fm::remote::Song>{{"a.mp3", "a", "", "", 0}}), nullptr,
                  std::make_shared<std::vector<fm::remote::Song>>(std::vector<fm::remote::Song>{{"plex-1", "One", "Band", "LP", 61.4}})};
    r.state.source = 2;
    r.state.title = "One";
    r.state.paused = true;
    r.state.volume = 80;

    // Not calls: no answer at all.
    CHECK(fm::remote::answer(r, "").empty());
    CHECK(fm::remote::answer(r, "not json").empty());
    CHECK(fm::remote::answer(r, R"({"fn":"radio.now"})").empty());
    CHECK(fm::remote::answer(r, R"({"id":1})").empty());
    CHECK(fm::remote::answer(r, R"({"id":[1],"fn":"radio.now"})").empty());

    // The id comes back as it was sent.
    Json a = call(r, R"({"id":7,"fn":"radio.now"})");
    CHECK(a.n("id") == 7 && a.get("ok") && a.get("ok")->num == 1);
    const Json* v = a.get("v");
    CHECK(v && v->n("source") == 2 && v->s("title") == "One" && v->get("paused")->num == 1 && v->n("volume") == 80);
    a = call(r, R"({"id":"x-1","fn":"radio.now","args":[]})");
    CHECK(a.s("id") == "x-1" && a.get("ok")->num == 1);

    a = call(r, R"({"id":1,"fn":"radio.sources"})");
    v = a.get("v") ? a.get("v")->get("items") : nullptr;
    CHECK(v && v->arr.size() == 2 && v->arr[1].arr[0].num == 2 && v->arr[1].arr[1].str == "Plex Library" &&
          v->arr[1].arr[2].str == "plex" && v->arr[1].arr[3].num == 2 && v->arr[1].arr[4].num == 42);

    a = call(r, R"({"id":2,"fn":"radio.songs","args":[2]})");
    v = a.get("v");
    CHECK(v && v->n("total") == 1 && v->n("next") == -1 && v->n("version") == 42);
    CHECK(v && v->get("items")->arr[0].arr[0].str == "plex-1" && v->get("items")->arr[0].arr[3].str == "LP" &&
          v->get("items")->arr[0].arr[4].num == 61);
    a = call(r, R"({"id":3,"fn":"radio.songs","args":[1]})");
    CHECK(a.get("ok")->num == 0 && a.s("v") == "not a song list, or still loading");
    a = call(r, R"({"id":3,"fn":"radio.songs","args":["2"]})");
    CHECK(a.get("ok")->num == 0);

    CHECK(call(r, R"({"id":4,"fn":"radio.select","args":[1]})").get("ok")->num == 1);
    CHECK(call(r, R"({"id":4,"fn":"radio.select","args":[5]})").get("ok")->num == 0);
    CHECK(call(r, R"({"id":4,"fn":"radio.select","args":[1.5]})").get("ok")->num == 0);
    CHECK(call(r, R"({"id":5,"fn":"radio.play","args":[2,"plex-1"]})").get("ok")->num == 1);
    CHECK(call(r, R"({"id":5,"fn":"radio.play","args":[2]})").get("ok")->num == 0);   // no song
    CHECK(call(r, R"({"id":5,"fn":"radio.play","args":[1,"x"]})").get("ok")->num == 0);   // not a list

    a = call(r, R"({"id":6,"fn":"radio.queue","args":["Album",["plex-1","",3,"plex-2"],"plex-2"]})");
    CHECK(a.get("ok")->num == 1 && a.get("v")->num == 9);
    CHECK(call(r, R"({"id":6,"fn":"radio.queue","args":["",["plex-1"]]})").get("ok")->num == 1);
    CHECK(call(r, R"({"id":6,"fn":"radio.queue","args":["A",[]]})").get("ok")->num == 0);
    CHECK(call(r, R"({"id":6,"fn":"radio.queue","args":["A","plex-1"]})").get("ok")->num == 0);
    CHECK(call(r, R"({"id":6,"fn":"radio.queue","args":["A",["unknown"]]})").get("ok")->num == 0);

    for (const char* ok : {R"(["pause"])", R"(["play"])", R"(["toggle"])", R"(["next"])", R"(["prev"])", R"(["seek",-10])",
                           R"(["volume",55])", R"(["shuffle",false])"})
        CHECK(call(r, std::string(R"({"id":8,"fn":"radio.control","args":)") + ok + "}").get("ok")->num == 1);
    for (const char* bad : {R"([])", R"(["louder"])", R"(["seek"])", R"(["volume","55"])", R"(["shuffle",1])"})
        CHECK(call(r, std::string(R"({"id":8,"fn":"radio.control","args":)") + bad + "}").get("ok")->num == 0);
    r.running = false;
    CHECK(call(r, R"({"id":8,"fn":"radio.control","args":["next"]})").get("ok")->num == 0);

    a = call(r, R"({"id":9,"fn":"radio.explode"})");
    CHECK(a.get("ok")->num == 0 && a.s("v").find("unknown function") == 0);

    const std::vector<std::string> want = {
        "select 1", "select 5", "play 2 plex-1", "play 1 x", "queue Album plex-1,plex-2, plex-2", "queue Queue plex-1, ",
        "queue A unknown, ", "control pause", "control play", "control toggle", "control next", "control prev",
        "control seek -10", "control volume 55", "control shuffle false", "control next"};
    CHECK(r.did == want);
    if (r.did != want)
        for (const auto& d : r.did) std::cerr << "    did: " << d << "\n";
}

// A big library comes in pages that each fit what a Luau script can pass on, and together give every song once.
void pages()
{
    FakeRadio r;
    auto big = std::make_shared<std::vector<fm::remote::Song>>();
    for (int i = 0; i < 2345; ++i)
        big->push_back({"subsonic-" + std::to_string(i), "Song " + std::to_string(i) + std::string(i % 7 ? 10 : 300, 'x'),
                        "Artist \"" + std::to_string(i % 13) + "\"", "Album\n" + std::to_string(i / 11), 200.0 + i});
    // One song with names far longer than a Luau string may be: cut, at a whole character.
    std::string long_name;
    for (int i = 0; i < 3000; ++i) long_name += "\xC3\xA9";   // é
    big->push_back({"long", long_name, long_name, long_name, 1});
    r.songs_of = {big};
    size_t from = 0, seen = 0, page_count = 0;
    bool ok = true;
    for (;;) {
        const std::string reply = fm::remote::answer(r, R"({"id":1,"fn":"radio.songs","args":[0,)" + std::to_string(from) + "]}");
        ok = ok && fits_luau(reply);
        const Json a = parse(reply);
        const Json* v = a.get("v");
        if (!v || !v->get("items")) { ok = false; break; }
        for (const Json& s : v->get("items")->arr) {
            ok = ok && s.arr.size() == 5 && s.arr[0].str == (*big)[seen].id;
            if (s.arr[0].str == "long") ok = ok && s.arr[1].str.size() <= 1000 && s.arr[1].str.size() % 2 == 0;
            ++seen;
        }
        ++page_count;
        if (v->n("next") < 0) break;
        ok = ok && (size_t)v->n("next") == seen;
        from = (size_t)v->n("next");
        if (page_count > 1000) { ok = false; break; }
    }
    CHECK(ok);
    CHECK(seen == big->size());
    CHECK(page_count > 20 && page_count < 60);   // pages are neither tiny nor too big
    // Past the end: an empty last page.
    const Json a = call(r, R"({"id":1,"fn":"radio.songs","args":[0,99999]})");
    CHECK(a.get("v") && a.get("v")->get("items")->arr.empty() && a.get("v")->n("next") == -1);
}

void now_and_quoting()
{
    fm::remote::Now n;
    n.source = 3;
    n.title = "Quote \" back \\ slash\ttab";
    n.pos_s = 12.345;
    n.len_s = 200;
    n.tuned = true;
    n.shuffle = true;
    const Json j = parse(fm::remote::now_json(n));
    CHECK(j.kind == Json::Obj && j.s("title") == n.title && j.n("pos") == 12.3 && j.n("len") == 200);
    CHECK(j.get("tuned")->num == 1 && j.get("paused")->num == 0 && j.get("shuffle")->num == 1 && j.s("id").empty());
    CHECK(fits_luau(fm::remote::now_json(n)));
}

} // namespace

int main()
{
    const std::pair<const char*, void (*)()> tests[] = {{"calls", calls}, {"pages", pages}, {"now and quoting", now_and_quoting}};
    for (const auto& [name, test] : tests) {
        const int before = failures;
        test();
        std::cout << ' ' << name << (failures == before ? ": PASS\n" : ": FAIL\n");
    }
    return failures ? 1 : 0;
}
