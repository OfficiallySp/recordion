#pragma once

#include <systemd/sd-bus.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace rec {

// Desktop notifications (org.freedesktop.Notifications). Clicking a "saved" notification opens
// the folder with the clip.
class Notifications {
public:
    enum class Kind { Info, Success, Error };

    ~Notifications() { destroy(); }
    bool create(sd_bus* bus);
    void destroy();

    // `open`: a file or folder to show when the notification is clicked.
    void show(const std::string& title, const std::string& body, Kind kind, bool sound,
              const std::filesystem::path& open = {});

private:
    static int onAction(sd_bus_message* m, void* userdata, sd_bus_error*);
    static int onClosed(sd_bus_message* m, void* userdata, sd_bus_error*);

    sd_bus* bus_ = nullptr;
    sd_bus_slot* actionSlot_ = nullptr;
    sd_bus_slot* closedSlot_ = nullptr;
    uint32_t lastId_ = 0; // replaced by the next one, so they don't pile up
    std::map<uint32_t, std::filesystem::path> targets_;
};

// Opens a file or folder with the desktop's default application.
void openWithDesktop(const std::filesystem::path& target);

} // namespace rec
