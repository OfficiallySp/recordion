#pragma once

#include <systemd/sd-bus.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rec {

struct TrayMenuItem {
    int id = 0; // > 0; what onActivate receives
    std::string label;
    bool enabled = true;
    bool separator = false;
    int checked = -1; // -1: not a toggle; 0 / 1: unchecked / checked
};

enum class TrayState { Idle, Replay, Recording };

// The system-tray icon: a StatusNotifierItem (KDE Plasma, and GNOME with the AppIndicator
// extension) with a com.canonical.dbusmenu menu. Lives on the app's main-loop bus.
class Tray {
public:
    Tray() = default;
    ~Tray() { destroy(); }
    Tray(const Tray&) = delete;
    Tray& operator=(const Tray&) = delete;

    bool create(sd_bus* bus);
    void destroy();

    void setMenu(std::vector<TrayMenuItem> items);
    void setTooltip(const std::string& title, const std::string& detail);
    void setState(TrayState state);

    std::function<void(int id)> onActivate; // a menu item was clicked
    std::function<void()> onMenuOpening;    // refresh the menu (setMenu) before it shows

    // Implementation details for the D-Bus callbacks.
    struct Callbacks;
    friend struct Callbacks;

private:
    void registerWithWatcher();
    void emitSignal(const char* path, const char* interface, const char* member);

    sd_bus* bus_ = nullptr;
    std::string serviceName_;
    sd_bus_slot* itemSlot_ = nullptr;
    sd_bus_slot* menuSlot_ = nullptr;
    sd_bus_slot* watcherSlot_ = nullptr;
    std::vector<TrayMenuItem> items_;
    uint32_t revision_ = 1;
    std::string tooltipTitle_ = "Recordion";
    std::string tooltipDetail_;
    TrayState state_ = TrayState::Idle;
};

} // namespace rec
