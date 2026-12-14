#pragma once

#include "core/Settings.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace rec {

struct LinuxGame {
    uint32_t pid = 0;   // the launch's root process (Steam's reaper, or the matched process)
    uint32_t appId = 0; // Steam app id; 0 if not launched by Steam
    std::string name;
};

// The Steam app id in a process's command line if it is Steam's launch wrapper
// ("reaper SteamLaunch AppId=N -- ..."); nullopt otherwise.
std::optional<uint32_t> steamAppIdFromCmdline(std::span<const std::string> args);
// A display name for a launch Steam knows no manifest for (a non-Steam shortcut): the target
// program's name ("C:\Games\Foo\foo.exe" -> "foo").
std::string programNameFromCmdline(std::span<const std::string> args);

// Steam's installed games: app id -> name, from every library's appmanifest files (native,
// Flatpak and Snap Steam).
class SteamLibrary {
public:
    std::optional<std::string> name(uint32_t appId); // rescans when an id is unknown
    void addRoot(const std::filesystem::path& steamRoot); // tests
    static std::vector<std::filesystem::path> defaultRoots();

private:
    void scan();
    std::vector<std::filesystem::path> roots_;
    bool rootsSet_ = false;
    std::unordered_map<uint32_t, std::filesystem::path> manifests_; // app id -> appmanifest file
};

// Polls /proc for games: Steam launches, and the user's "always record" programs. Runs on the
// main loop; only new processes are looked at, so a poll costs a directory listing.
class GameWatcher {
public:
    void setSettings(const DetectionSettings& settings);
    void poll();

    std::function<void(const LinuxGame&)> onStarted;
    std::function<void(uint32_t pid)> onEnded;

private:
    bool matches(const std::vector<std::string>& list, const std::string& name, uint32_t appId,
                 const std::string& exe, const std::string& argv0) const;

    DetectionSettings settings_;
    SteamLibrary steam_;
    std::unordered_map<uint32_t, bool> seen_; // pid -> was looked at (true: is the current game)
    std::optional<LinuxGame> game_;
};

} // namespace rec
