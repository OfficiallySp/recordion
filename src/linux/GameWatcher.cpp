#include "linux/GameWatcher.h"

#include "core/Log.h"
#include "detect/Vdf.h"

#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace rec {
namespace {

std::string readFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::vector<std::string> readCmdline(uint32_t pid) {
    const std::string raw = readFile(std::format("/proc/{}/cmdline", pid));
    std::vector<std::string> args;
    size_t start = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\0') {
            args.emplace_back(raw.substr(start, i - start));
            start = i + 1;
        }
    }
    if (start < raw.size()) args.emplace_back(raw.substr(start));
    return args;
}

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// The last path component, for both '/' and '\' (Wine) separators.
std::string baseName(std::string_view path) {
    const auto slash = path.find_last_of("/\\");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string stem(std::string name) {
    const auto dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) name.resize(dot);
    return name;
}

} // namespace

std::optional<uint32_t> steamAppIdFromCmdline(std::span<const std::string> args) {
    if (args.size() < 3 || baseName(args[0]) != "reaper") return std::nullopt;
    bool launch = false;
    for (const auto& a : args) {
        if (a == "--") break; // the game's own arguments follow
        if (a == "SteamLaunch") launch = true;
        if (launch && a.starts_with("AppId=")) {
            char* end = nullptr;
            const unsigned long id = std::strtoul(a.c_str() + 6, &end, 10);
            if (end && *end == '\0' && id > 0 && id <= 0xFFFFFFFFul) return static_cast<uint32_t>(id);
        }
    }
    return std::nullopt;
}

std::string programNameFromCmdline(std::span<const std::string> args) {
    // The last argument that names a program: Windows executables first (Proton launches), then
    // anything after the last "--".
    for (auto it = args.rbegin(); it != args.rend(); ++it) {
        const std::string l = lower(*it);
        if (l.ends_with(".exe") && !l.ends_with("\\proton.exe")) return stem(baseName(*it));
    }
    size_t lastDashes = std::string::npos;
    for (size_t i = 0; i < args.size(); ++i)
        if (args[i] == "--") lastDashes = i;
    if (lastDashes != std::string::npos && lastDashes + 1 < args.size()) {
        for (size_t i = lastDashes + 1; i < args.size(); ++i) {
            const std::string b = baseName(args[i]);
            // Skip wrappers Steam and launch scripts put in front of the game.
            if (b.empty() || b == "proton" || b == "steam-launch-wrapper" || b.starts_with("_v2-entry-point") ||
                b == "SteamLinuxRuntime" || b == "run" || b == "waitforexitandrun" || b == "--" || b.starts_with("-"))
                continue;
            if (args[i].find('/') != std::string::npos || args[i].find('\\') != std::string::npos) return stem(b);
        }
    }
    return {};
}

std::vector<std::filesystem::path> SteamLibrary::defaultRoots() {
    std::vector<std::filesystem::path> roots;
    const char* home = std::getenv("HOME");
    if (!home) return roots;
    const std::filesystem::path h(home);
    std::error_code ec;
    for (const auto& candidate : {h / ".local/share/Steam", h / ".steam/steam", h / ".steam/root",
                                  h / ".var/app/com.valvesoftware.Steam/.local/share/Steam",
                                  h / "snap/steam/common/.local/share/Steam"}) {
        if (!std::filesystem::is_directory(candidate / "steamapps", ec)) continue;
        const auto canonical = std::filesystem::weakly_canonical(candidate, ec);
        const auto& p = ec ? candidate : canonical;
        if (std::ranges::find(roots, p) == roots.end()) roots.push_back(p);
    }
    return roots;
}

void SteamLibrary::addRoot(const std::filesystem::path& steamRoot) {
    rootsSet_ = true;
    roots_.push_back(steamRoot);
    manifests_.clear();
}

void SteamLibrary::scan() {
    if (!rootsSet_) {
        roots_ = defaultRoots();
        rootsSet_ = true;
    }
    manifests_.clear();
    std::vector<std::filesystem::path> libraries;
    std::error_code ec;
    for (const auto& root : roots_) {
        libraries.push_back(root);
        for (const auto& [key, value] : parseVdf(readFile(root / "steamapps" / "libraryfolders.vdf")))
            if (key.ends_with("/path")) libraries.emplace_back(value);
    }
    for (const auto& lib : libraries) {
        for (const auto& entry : std::filesystem::directory_iterator(lib / "steamapps", ec)) {
            const std::string file = entry.path().filename().string();
            if (!file.starts_with("appmanifest_") || !file.ends_with(".acf")) continue;
            const unsigned long id = std::strtoul(file.c_str() + 12, nullptr, 10);
            if (id) manifests_.emplace(static_cast<uint32_t>(id), entry.path());
        }
    }
}

std::optional<std::string> SteamLibrary::name(uint32_t appId) {
    if (!manifests_.contains(appId)) scan(); // installed since the last scan, or the first lookup
    auto it = manifests_.find(appId);
    if (it == manifests_.end()) return std::nullopt;
    for (const auto& [key, value] : parseVdf(readFile(it->second)))
        if (key == "appstate/name" && !value.empty()) return value;
    return std::nullopt;
}

void GameWatcher::setSettings(const DetectionSettings& settings) {
    settings_ = settings;
    seen_.clear(); // re-evaluate everything against the new lists
    if (game_) seen_[game_->pid] = true;
}

bool GameWatcher::matches(const std::vector<std::string>& list, const std::string& name, uint32_t appId,
                          const std::string& exe, const std::string& argv0) const {
    for (const auto& entry : list) {
        if (entry.empty()) continue;
        const std::string e = lower(entry);
        if (appId && (e == std::format("steam:{}", appId) || e == std::to_string(appId))) return true;
        if (!name.empty() && e == lower(name)) return true;
        if (!exe.empty() && (e == lower(exe) || e == lower(baseName(exe)))) return true;
        if (!argv0.empty() && (e == lower(argv0) || lower(baseName(e)) == lower(baseName(argv0)))) return true;
    }
    return false;
}

void GameWatcher::poll() {
    if (!settings_.enabled) {
        if (game_) {
            const uint32_t pid = game_->pid;
            game_.reset();
            if (onEnded) onEnded(pid);
        }
        return;
    }
    std::unordered_map<uint32_t, bool> alive;
    DIR* dir = opendir("/proc");
    if (!dir) return;
    const uint32_t self = static_cast<uint32_t>(getpid());
    while (dirent* e = readdir(dir)) {
        char* end = nullptr;
        const unsigned long pid = std::strtoul(e->d_name, &end, 10);
        if (!end || *end || pid == 0 || pid == self) continue;
        const auto it = seen_.find(static_cast<uint32_t>(pid));
        if (it != seen_.end()) {
            alive.emplace(static_cast<uint32_t>(pid), it->second);
            continue;
        }
        bool isGame = false;
        if (!game_) {
            const auto args = readCmdline(static_cast<uint32_t>(pid));
            if (!args.empty()) {
                LinuxGame g;
                g.pid = static_cast<uint32_t>(pid);
                std::error_code ec;
                const std::string exe = std::filesystem::read_symlink(std::format("/proc/{}/exe", pid), ec).string();
                if (const auto appId = steamAppIdFromCmdline(args)) {
                    g.appId = *appId;
                    g.name = steam_.name(*appId).value_or(programNameFromCmdline(args));
                    if (g.name.empty()) g.name = std::format("Steam app {}", *appId);
                    isGame = !matches(settings_.neverRecord, g.name, g.appId, {}, {});
                } else if (matches(settings_.alwaysRecord, {}, 0, exe, args[0])) {
                    g.name = stem(baseName(args[0]));
                    isGame = !matches(settings_.neverRecord, g.name, 0, exe, args[0]);
                }
                if (isGame) {
                    game_ = g;
                    log::info("detect: {} started (pid {}{})", g.name, g.pid,
                              g.appId ? std::format(", Steam app {}", g.appId) : std::string{});
                    if (onStarted) onStarted(g);
                }
            }
        }
        // While a game runs, new processes aren't examined (one game at a time, as on Windows);
        // they are once it ends.
        if (game_ && !isGame) continue;
        alive.emplace(static_cast<uint32_t>(pid), isGame);
    }
    closedir(dir);
    seen_ = std::move(alive);
    if (game_ && !seen_.contains(game_->pid)) {
        const uint32_t pid = game_->pid;
        log::info("detect: {} ended", game_->name);
        game_.reset();
        if (onEnded) onEnded(pid);
    }
}

} // namespace rec
