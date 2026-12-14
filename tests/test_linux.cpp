// Linux-only pieces: hotkeys for the shortcuts portal, and Steam game detection.
#include "core/Hotkey.h"
#include "linux/GameWatcher.h"
#include "linux/GlobalShortcuts.h"

#include <doctest/doctest.h>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

std::string trigger(const char* combo) {
    auto hk = rec::parseHotkey(combo);
    REQUIRE(hk.has_value());
    return rec::xdgTrigger(*hk);
}

} // namespace

TEST_CASE("hotkeys become XDG shortcut triggers") {
    CHECK(trigger("Alt+F10") == "ALT+F10");
    CHECK(trigger("Alt+Shift+F10") == "ALT+SHIFT+F10");
    CHECK(trigger("Ctrl+Alt+Win+R") == "CTRL+ALT+LOGO+r");
    CHECK(trigger("Ctrl+PageUp") == "CTRL+Prior");
    CHECK(trigger("Ctrl+Num5") == "CTRL+KP_5");
    CHECK(trigger("Ctrl+-") == "CTRL+minus");
    CHECK(trigger("PrintScreen") == "Print");
    CHECK(trigger("F24") == "F24");
    CHECK(rec::xdgTrigger({}).empty());
}

TEST_CASE("Steam launches are recognised by the reaper command line") {
    using V = std::vector<std::string>;
    const V launch{"/home/u/.local/share/Steam/ubuntu12_32/reaper",
                   "SteamLaunch",
                   "AppId=1245620",
                   "--",
                   "/home/u/.local/share/Steam/ubuntu12_32/steam-launch-wrapper",
                   "--",
                   "/home/u/.local/share/Steam/steamapps/common/SteamLinuxRuntime_sniper/_v2-entry-point",
                   "--verb=waitforexitandrun",
                   "--",
                   "/home/u/.local/share/Steam/steamapps/common/Proton - Experimental/proton",
                   "waitforexitandrun",
                   "/home/u/.local/share/Steam/steamapps/common/ELDEN RING/Game/start_protected_game.exe"};
    CHECK(rec::steamAppIdFromCmdline(launch) == 1245620u);
    CHECK(rec::programNameFromCmdline(launch) == "start_protected_game");

    // An AppId after "--" belongs to the game's own arguments.
    CHECK_FALSE(rec::steamAppIdFromCmdline(V{"/x/reaper", "--", "AppId=5"}).has_value());
    CHECK_FALSE(rec::steamAppIdFromCmdline(V{"/usr/bin/steam", "SteamLaunch", "AppId=5"}).has_value());
    CHECK_FALSE(rec::steamAppIdFromCmdline(V{"/x/reaper", "SteamLaunch", "AppId=abc", "--"}).has_value());
    CHECK_FALSE(rec::steamAppIdFromCmdline(V{}).has_value());

    // A native Linux game added as a non-Steam shortcut.
    const V shortcut{"/x/reaper", "SteamLaunch", "AppId=3141592653", "--", "/x/steam-launch-wrapper", "--",
                     "/opt/games/Foo/foo.x86_64", "-fullscreen"};
    CHECK(rec::steamAppIdFromCmdline(shortcut) == 3141592653u);
    CHECK(rec::programNameFromCmdline(shortcut) == "foo");
}

TEST_CASE("Steam game names come from every library's app manifests") {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("recordion-steam-test-" + std::to_string(getpid()));
    const fs::path second = root / "second-library";
    fs::create_directories(root / "steamapps");
    fs::create_directories(second / "steamapps");
    std::ofstream(root / "steamapps" / "libraryfolders.vdf") << "\"libraryfolders\"\n{\n"
                                                                "  \"0\" { \"path\" \"" + root.string() + "\" }\n"
                                                                "  \"1\" { \"path\" \"" + second.string() + "\" }\n}\n";
    std::ofstream(root / "steamapps" / "appmanifest_10.acf") << "\"AppState\"\n{\n \"appid\" \"10\"\n \"name\" \"Counter-Strike\"\n}\n";
    rec::SteamLibrary lib;
    lib.addRoot(root);
    CHECK(lib.name(10) == "Counter-Strike");
    CHECK_FALSE(lib.name(20).has_value());
    // Installed after the first scan, in the other library: found by the rescan.
    std::ofstream(second / "steamapps" / "appmanifest_20.acf") << "\"AppState\" { \"name\" \"Team Fortress Classic\" }";
    CHECK(lib.name(20) == "Team Fortress Classic");
    fs::remove_all(root);
}
