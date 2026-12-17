// json_lite.hpp  --  a small JSON reader (enough for yt-dlp's, Plex's and Subsonic's answers).
#pragma once

#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <algorithm>

namespace fm::json {

struct Json {
    enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    // Object members, kept as parallel vectors: std::vector<std::pair<..., Json>> inside Json needs Json
    // to be complete, which libstdc++ (unlike MSVC's STL) rejects.
    std::vector<std::string> obj_keys;
    std::vector<Json> obj_vals;
    const Json* get(const char* k) const
    {
        for (size_t i = 0; i < obj_keys.size(); ++i) if (obj_keys[i] == k) return &obj_vals[i];
        return nullptr;
    }
    std::string s(const char* k) const { const Json* v = get(k); return v && v->kind == Str ? v->str : std::string(); }
    double n(const char* k) const { const Json* v = get(k); return v && v->kind == Num ? v->num : 0; }
};

struct JsonParser {
    const char* p;
    const char* e;
    int depth = 0;
    void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p; }
    bool str(std::string& out)
    {
        if (p >= e || *p != '"') return false;
        ++p;
        while (p < e && *p != '"') {
            if (*p == '\\' && p + 1 < e) {
                ++p;
                switch (*p) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': case 'b': case 'f': break;
                case 'u': {
                    if (e - p < 5) return false;
                    unsigned cp = strtoul(std::string(p + 1, 4).c_str(), nullptr, 16);
                    p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && e - p >= 7 && p[1] == '\\' && p[2] == 'u') {
                        const unsigned lo = strtoul(std::string(p + 3, 4).c_str(), nullptr, 16);
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 63)); }
                    else if (cp < 0x10000) { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
                    else { out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | (cp >> 12 & 63)); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
                    break;
                }
                default: out += *p;
                }
                ++p;
            } else {
                out += *p++;
            }
        }
        if (p >= e) return false;
        ++p;
        return true;
    }
    bool value(Json& v)
    {
        if (++depth > 64) return false;
        ws();
        if (p >= e) return false;
        bool ok = true;
        if (*p == '{') {
            v.kind = Json::Obj;
            ++p; ws();
            if (p < e && *p == '}') { ++p; }
            else for (;;) {
                std::string k;
                ws();
                if (!str(k)) { ok = false; break; }
                ws();
                if (p >= e || *p != ':') { ok = false; break; }
                ++p;
                v.obj_keys.emplace_back(std::move(k));
                v.obj_vals.emplace_back();
                if (!value(v.obj_vals.back())) { ok = false; break; }
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == '}') { ++p; break; }
                ok = false; break;
            }
        } else if (*p == '[') {
            v.kind = Json::Arr;
            ++p; ws();
            if (p < e && *p == ']') { ++p; }
            else for (;;) {
                v.arr.emplace_back();
                if (!value(v.arr.back())) { ok = false; break; }
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == ']') { ++p; break; }
                ok = false; break;
            }
        } else if (*p == '"') {
            v.kind = Json::Str;
            ok = str(v.str);
        } else if (!strncmp(p, "true", std::min<size_t>(4, e - p)) && e - p >= 4) { v.kind = Json::Bool; v.num = 1; p += 4; }
        else if (e - p >= 5 && !strncmp(p, "false", 5)) { v.kind = Json::Bool; p += 5; }
        else if (e - p >= 4 && !strncmp(p, "null", 4)) { p += 4; }
        else {
            char* end = nullptr;
            v.num = strtod(p, &end);
            if (end == p) ok = false;
            else { v.kind = Json::Num; p = end; }
        }
        --depth;
        return ok;
    }
};

} // namespace fm::json
