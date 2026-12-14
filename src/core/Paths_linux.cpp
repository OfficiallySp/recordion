#include "core/Paths.h"

#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <string>

namespace rec::paths {
namespace {

std::filesystem::path home() {
    if (const char* h = std::getenv("HOME"); h && *h) return h;
    return "/tmp";
}

// $XDG_<NAME>_HOME, or the spec's default under $HOME.
std::filesystem::path xdgHome(const char* var, const char* fallback) {
    if (const char* v = std::getenv(var); v && *v == '/') return v;
    return home() / fallback;
}

// XDG_VIDEOS_DIR from user-dirs.dirs ("$HOME/Videos" style), or ~/Videos.
std::filesystem::path userVideosDir() {
    std::ifstream in(xdgHome("XDG_CONFIG_HOME", ".config") / "user-dirs.dirs");
    for (std::string line; std::getline(in, line);) {
        if (!line.starts_with("XDG_VIDEOS_DIR=")) continue;
        std::string v = line.substr(15);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        if (v.starts_with("$HOME")) return home() / v.substr(v.size() > 5 && v[5] == '/' ? 6 : 5);
        if (v.starts_with('/')) return v;
    }
    return home() / "Videos";
}

} // namespace

std::filesystem::path videosDir() { return userVideosDir(); }

std::filesystem::path defaultOutputDir() { return videosDir() / "Recordion"; }

std::filesystem::path configDir() { return xdgHome("XDG_CONFIG_HOME", ".config") / "recordion"; }

std::filesystem::path logDir() { return xdgHome("XDG_STATE_HOME", ".local/state") / "recordion" / "logs"; }

std::filesystem::path executablePath() {
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec);
}

} // namespace rec::paths
