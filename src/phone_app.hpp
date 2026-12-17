// phone_app.hpp  --  answers the "Bluetooth" phone app (a phone-kit page on the in-game phone) from the radio
// (no game code here).
//
// The app is a separate, optional mod: it only browses and steers. The radio works the same without it. The
// page calls phone.call("bt.<fn>", ...); phone-kit passes that on as a VISE event, the plugin hands it to
// answer() and sends back what it returns (see plugin.cpp, phone_bridge). Every answer fits in one VISE
// event as phone-kit's script re-sends it (512 values, strings up to 4 KiB): long lists come in pages.
//
//   bt.hello()                       {version, songs, albums, artists, lists: [{key, name, count}]}
//   bt.albums(offset)                {items: [[key, name, artist, count, letter]...], next, total}
//   bt.artists(offset)               {items: [[name, albums, letter]...], next, total}
//   bt.artist(name)                  {items: [[key, name, artist, count, letter]...]}   that artist's albums
//   bt.songs(kind, key, offset)      {name, artist, items: [[track_id, title, artist, seconds]...], next, total}
//                                    kind "album" (key from bt.albums) or "list" (key from bt.hello)
//   bt.play(kind, key, track_id, shuffle)   plays the album or list on Custom's Phone source, from that song
//                                    (or the first; shuffle: in a random order). kind "all": the whole library
//   bt.now()                         {title, artist, album, track_id, pos, len, playing, heard, source}
//   bt.control(what)                 "toggle" (pause / play), "next", "prev"
//   bt.cover(track_id)               {url: ["data:image/jpeg;base64,...", "..."]} (join the parts) or
//                                    {pending: true} or {url: null}
//
// `next` is the offset of the next page, or -1 after the last one. Letters are "A".."Z" or "#".
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "json_lite.hpp"
#include "subsonic.hpp"

namespace fm::phone {

struct Now {
    std::string title, artist, track_id;
    std::string source;      // the source's name on Custom (for the Phone source: what was picked on the phone)
    double pos_s = 0, len_s = 0;
    bool playing = false;    // not paused by you
    bool heard = false;      // Custom is tuned in (in a car with the radio on, or near a speaker)
};

// What the radio does for the app (the plugin's side; tests use their own).
class Player {
public:
    virtual ~Player() = default;
    virtual Now now() = 0;
    // Plays these songs in this order on the Phone source, starting with start_id (empty: the first).
    virtual bool queue(const std::string& name, std::vector<YtTrack> songs, const std::string& start_id) = 0;
    virtual bool control(const std::string& what) = 0;
};

struct Answer {
    bool ok = false;
    std::string json;        // the value (ok) or a quoted message (not ok)
};

// One call from the app. args is the JSON array of its arguments. Any thread, one at a time.
Answer answer(Player& player, const std::string& fn, const json::Json& args);
// The same, with the catalog given (tests).
Answer answer(Player& player, const std::shared_ptr<const SubsonicCatalog>& catalog, const std::string& fn,
              const json::Json& args);

// A cover as a small square JPEG data URL (cut from its middle, px wide at most), or "" when it can't be read.
std::string picture_data_url(const std::wstring& file, int px);

std::string quote(const std::string& s);   // a JSON string

} // namespace fm::phone
