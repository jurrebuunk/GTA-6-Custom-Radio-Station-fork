// picture.hpp  --  album covers made square for the wheel and the phone app (Windows Imaging; no game code).
#pragma once

#include <string>

namespace fm {

// The picture in `file` cut to a square from its middle (a cover that isn't 1:1 isn't squeezed), at most px wide,
// as JPEG bytes. Empty when it can't be read. Any thread.
std::string square_jpeg(const std::wstring& file, int px, float quality = 0.85f);

std::string base64(const std::string& bytes);

} // namespace fm
