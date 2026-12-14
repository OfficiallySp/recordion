#pragma once

#include <filesystem>

namespace rec::desktop {

// Installs (or updates) Recordion's .desktop file and icon under ~/.local/share, so the desktop
// can show its name and icon in the screen-sharing and shortcut dialogs, and list it in menus.
// Skipped when a system-wide install (a package) already provides them.
void installEntry();

// Adds or removes ~/.config/autostart/<app id>.desktop.
void setAutostart(bool enabled);

std::filesystem::path dataHome(); // $XDG_DATA_HOME or ~/.local/share

} // namespace rec::desktop
