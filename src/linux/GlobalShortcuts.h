#pragma once

#include "core/Hotkey.h"

#include <systemd/sd-bus.h>

#include <functional>
#include <string>
#include <vector>

namespace rec {

// "Alt+F10" as the XDG shortcuts spec writes it ("ALT+F10"); empty if the key has no XKB name.
std::string xdgTrigger(const Hotkey& hotkey);

// System-wide hotkeys through xdg-desktop-portal's GlobalShortcuts (KDE Plasma 6, GNOME 48+,
// Hyprland). The desktop owns the final key choice: the first bind asks the user to confirm, and
// they can change the keys later in the desktop's shortcut settings.
class GlobalShortcuts {
public:
    struct Binding {
        std::string id;          // stable: the desktop remembers the user's keys by it
        std::string description; // shown in the desktop's shortcut settings
        std::string trigger;     // preferred keys (xdgTrigger), may be empty
    };
    struct Bound {
        std::string id;
        std::string trigger; // what the desktop actually assigned ("Alt+F10"); may be empty
    };

    ~GlobalShortcuts() { destroy(); }
    // False if the desktop has no GlobalShortcuts portal.
    bool available(sd_bus* bus) const;
    // Asynchronous: onBound reports the result.
    void bind(sd_bus* bus, std::vector<Binding> bindings);
    void destroy();

    std::function<void(const std::string& id)> onActivated;
    std::function<void(bool ok, const std::vector<Bound>& bound)> onBound;

private:
    static int onSignal(sd_bus_message* m, void* userdata, sd_bus_error*);
    void closeSession();

    sd_bus* bus_ = nullptr;
    std::string session_;
    sd_bus_slot* activatedSlot_ = nullptr;
    uint64_t generation_ = 0; // ignores responses for a session replaced since
};

} // namespace rec
