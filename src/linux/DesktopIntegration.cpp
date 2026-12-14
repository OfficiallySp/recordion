#include "linux/DesktopIntegration.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "linux/Portal.h"

#include <cstdlib>
#include <format>
#include <fstream>
#include <sstream>

namespace rec::desktop {
namespace {

// The record dot in a ring, as on Windows (scripts/make_icon.py), with a dark backdrop so the
// light ring reads on light themes too.
constexpr const char* kIconSvg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
  <circle cx="128" cy="128" r="124" fill="#1d1f24"/>
  <circle cx="128" cy="128" r="110" fill="none" stroke="#ebebf0" stroke-width="24"/>
  <circle cx="128" cy="128" r="69" fill="#e62832"/>
</svg>
)";

std::filesystem::path configHome() {
    if (const char* x = std::getenv("XDG_CONFIG_HOME"); x && *x == '/') return x;
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home ? home : "/tmp") / ".config";
}

std::string quoteExec(const std::filesystem::path& exe) {
    // Desktop Entry spec: quote the argument and escape ", `, $ and \ inside it.
    std::string out = "\"";
    for (char c : exe.string()) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

std::string entry(bool autostart) {
    std::string s = std::format("[Desktop Entry]\n"
                                "Type=Application\n"
                                "Name=Recordion\n"
                                "GenericName=Game Recorder\n"
                                "Comment=Instant replay and recording for games and the desktop\n"
                                "Exec={}\n"
                                "Icon={}\n"
                                "Terminal=false\n"
                                "Categories=AudioVideo;Video;Recorder;\n"
                                "Keywords=replay;clip;record;capture;screen;game;\n"
                                "StartupNotify=false\n"
                                "SingleMainWindow=true\n",
                                quoteExec(paths::executablePath()), portal::kAppId);
    if (autostart) s += "X-GNOME-Autostart-enabled=true\nX-KDE-autostart-phase=2\n";
    return s;
}

std::string readFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

bool writeIfChanged(const std::filesystem::path& p, const std::string& content) {
    if (readFile(p) == content) return false;
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    const auto tmp = p.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << content;
        if (!out) return false;
    }
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        log::warn("desktop: cannot write {}: {}", p.string(), ec.message());
        return false;
    }
    return true;
}

bool systemWide() {
    const char* dirs = std::getenv("XDG_DATA_DIRS");
    std::string list = dirs && *dirs ? dirs : "/usr/local/share:/usr/share";
    std::stringstream ss(list);
    std::string dir;
    std::error_code ec;
    while (std::getline(ss, dir, ':'))
        if (!dir.empty() &&
            std::filesystem::exists(std::filesystem::path(dir) / "applications" / (std::string(portal::kAppId) + ".desktop"), ec))
            return true;
    return false;
}

} // namespace

std::filesystem::path dataHome() {
    if (const char* x = std::getenv("XDG_DATA_HOME"); x && *x == '/') return x;
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home ? home : "/tmp") / ".local/share";
}

void installEntry() {
    if (systemWide()) return;
    const std::string id = portal::kAppId;
    const auto desktopFile = dataHome() / "applications" / (id + ".desktop");
    const auto iconFile = dataHome() / "icons/hicolor/scalable/apps" / (id + ".svg");
    const bool icon = writeIfChanged(iconFile, kIconSvg);
    const bool file = writeIfChanged(desktopFile, entry(false));
    if (icon || file) log::info("desktop: installed {}", desktopFile.string());
}

void setAutostart(bool enabled) {
    const auto file = configHome() / "autostart" / (std::string(portal::kAppId) + ".desktop");
    std::error_code ec;
    if (enabled) {
        if (writeIfChanged(file, entry(true))) log::info("desktop: starting on login ({})", file.string());
    } else if (std::filesystem::remove(file, ec)) {
        log::info("desktop: no longer starting on login");
    }
}

} // namespace rec::desktop
