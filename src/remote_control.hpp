// remote_control.hpp  --  lets other mods steer Custom over VISE's host events (no game code here).
//
// Another mod (a script, a phone app, a stream deck bridge, ...) emits
//     custom_radio.call   {"id": 7, "fn": "radio.play", "args": [3, "plex-1234"]}
// and the radio answers on the next tick with
//     custom_radio.reply  {"id": 7, "ok": true, "v": <value>}       or  {"id": 7, "ok": false, "v": "why"}
// "id" comes back as it was sent (a number or a string), so callers can match answers. The radio also emits
//     custom_radio.now    <the value of radio.now>
// whenever the song, the source, pause, volume, shuffle or "tuned in" changes (not for the position alone).
//
//   radio.now()                    {source, source_name, title, artist, album, id, pos, len, paused, tuned,
//                                   volume, shuffle}
//                                   source: the index of the source on Custom. id: the song's id in that source
//                                   (see radio.songs), "" for a stream or an app. paused: by the pause button.
//                                   tuned: Custom is what plays (in a car with its radio on Custom, or near a
//                                   speaker playing it). pos, len: seconds, 0 = unknown.
//   radio.sources()                {items: [[index, name, kind, songs, version]...]}
//                                   kind: "local", "link" (YouTube or SoundCloud), "plex", "stream", "spotify",
//                                   "apple", "tidal", "queue" (see radio.queue), or another server's name.
//                                   songs: how many, -1 = not a song list (a stream or an app), -2 = still loading.
//                                   version: changes when the source's songs change.
//   radio.songs(index, from)       {version, total, next, items: [[id, title, artist, album, seconds]...]}
//                                   The songs from `from` on, a page at a time: `next` is where the next page
//                                   starts, -1 after the last. Local Music: id is the file's path in the music
//                                   folder, the title its name and the album its folder (tags aren't read here).
//   radio.select(index)            switches to that source
//   radio.play(index, id)          switches to that source and plays that song of it, then goes on from there
//   radio.queue(name, ids, start)  plays these songs (ids from any song list sources) in this order on Custom's
//                                   Queue source, starting with `start` (empty: the first). Songs of Local Music
//                                   can't be queued. Returns the Queue source's index.
//   radio.control(what[, value])   "pause", "play", "toggle", "next", "prev" (songs), "seek" (value: seconds,
//                                   negative = back), "volume" (value: 0..100), "shuffle" (value: true / false)
//
// Every answer fits in one event even when a Luau script passes it on with vise.events.emit (at most 512
// values, strings up to 4 KiB, nesting 8 deep): long lists come in pages.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "json_lite.hpp"

namespace fm::remote {

struct Now {
    int source = -1;
    std::string source_name, title, artist, album, id;
    double pos_s = 0, len_s = 0;
    bool paused = false, tuned = false, shuffle = false;
    int volume = 0;
};

struct SourceInfo {
    int index = -1;          // on Custom (sources taken off aren't listed, so not always the place in the list)
    std::string name, kind;
    int songs = -1;          // see radio.sources
    unsigned version = 0;
};

struct Song {
    std::string id, title, artist, album;
    double seconds = 0;
};
using Songs = std::shared_ptr<const std::vector<Song>>;

// What the radio does (the plugin's side; the tests have their own). Called on the thread that answers.
class Radio {
public:
    virtual ~Radio() = default;
    virtual Now now() = 0;
    virtual std::vector<SourceInfo> sources() = 0;
    virtual Songs songs(int source, unsigned& version) = 0;   // null = not a song list (or still loading)
    virtual bool select(int source) = 0;
    virtual bool play(int source, const std::string& id) = 0;
    // The songs with these ids, from the song lists (ids not found are left out), as a queue. -1 = can't.
    virtual int queue(const std::string& name, const std::vector<std::string>& ids, const std::string& start) = 0;
    // what: see radio.control. value: its JSON value, or null.
    virtual bool control(const std::string& what, const json::Json* value) = 0;
};

// Answers one custom_radio.call payload: the custom_radio.reply payload to send, or "" when it isn't a call
// (no id or no fn).
std::string answer(Radio& radio, const std::string& payload);

std::string now_json(const Now& now);   // radio.now's value
std::string quote(const std::string& s);   // a JSON string

} // namespace fm::remote
