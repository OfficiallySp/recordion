#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace rec {

std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view utf16);

// Paths to and from UTF-8 text (settings, game names, log lines). Windows paths are UTF-16; Linux
// paths are bytes, which Recordion treats as UTF-8.
inline std::filesystem::path pathFromUtf8(std::string_view utf8) {
#ifdef _WIN32
    return std::filesystem::path(widen(utf8));
#else
    return std::filesystem::path(std::string(utf8));
#endif
}

inline std::string pathToUtf8(const std::filesystem::path& path) {
#ifdef _WIN32
    return narrow(path.wstring());
#else
    return path.string();
#endif
}

} // namespace rec
