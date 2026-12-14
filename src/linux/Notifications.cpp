#include "linux/Notifications.h"

#include "core/Log.h"
#include "linux/Portal.h"

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <thread>

extern char** environ;

namespace rec {
namespace {

constexpr const char* kService = "org.freedesktop.Notifications";
constexpr const char* kPath = "/org/freedesktop/Notifications";

} // namespace

bool Notifications::create(sd_bus* bus) {
    bus_ = bus;
    sd_bus_match_signal(bus, &actionSlot_, kService, kPath, kService, "ActionInvoked", &Notifications::onAction, this);
    sd_bus_match_signal(bus, &closedSlot_, kService, kPath, kService, "NotificationClosed", &Notifications::onClosed,
                        this);
    return true;
}

void Notifications::destroy() {
    actionSlot_ = sd_bus_slot_unref(actionSlot_);
    closedSlot_ = sd_bus_slot_unref(closedSlot_);
    bus_ = nullptr;
}

void Notifications::show(const std::string& title, const std::string& body, Kind kind, bool sound,
                         const std::filesystem::path& open) {
    if (!bus_) return;
    sd_bus_message* m = nullptr;
    int r = sd_bus_message_new_method_call(bus_, &m, kService, kPath, kService, "Notify");
    portal::MessagePtr msg(m);
    const char* icon = kind == Kind::Error ? "dialog-error" : kind == Kind::Success ? "media-record" : "media-record";
    if (r >= 0) r = sd_bus_message_append(m, "susss", "Recordion", lastId_, icon, title.c_str(), body.c_str());
    // Actions: "default" is a click on the notification itself.
    if (r >= 0) {
        if (!open.empty()) r = sd_bus_message_append(m, "as", 2, "default", "Show in folder");
        else r = sd_bus_message_append(m, "as", 0);
    }
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = sd_bus_message_append(m, "{sv}", "desktop-entry", "s", portal::kAppId);
    if (r >= 0) r = sd_bus_message_append(m, "{sv}", "urgency", "y", static_cast<uint8_t>(kind == Kind::Error ? 2 : 1));
    if (r >= 0 && sound)
        r = sd_bus_message_append(m, "{sv}", "sound-name", "s",
                                  kind == Kind::Error ? "dialog-warning" : "message-new-instant");
    if (r >= 0 && !sound) r = sd_bus_message_append(m, "{sv}", "suppress-sound", "b", 1);
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r >= 0) r = sd_bus_message_append(m, "i", kind == Kind::Error ? 10'000 : 4'000);
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = nullptr;
    if (r >= 0) r = sd_bus_call(bus_, m, 2'000'000, &error, &reply);
    portal::MessagePtr replyPtr(reply);
    uint32_t id = 0;
    if (r < 0 || sd_bus_message_read(reply, "u", &id) < 0) {
        log::warn("notify: \"{}\" not shown: {}", title, error.message ? error.message : std::strerror(-r));
        sd_bus_error_free(&error);
        return;
    }
    targets_.erase(lastId_);
    lastId_ = id;
    if (!open.empty()) targets_[id] = open;
}

int Notifications::onAction(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* self = static_cast<Notifications*>(userdata);
    uint32_t id = 0;
    const char* action = nullptr;
    if (sd_bus_message_read(m, "us", &id, &action) < 0) return 0;
    auto it = self->targets_.find(id);
    if (it == self->targets_.end()) return 0;
    // A clip: open its folder (file managers can't select a file through xdg-open).
    std::filesystem::path target = it->second;
    if (!std::filesystem::is_directory(target)) target = target.parent_path();
    openWithDesktop(target);
    return 0;
}

int Notifications::onClosed(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* self = static_cast<Notifications*>(userdata);
    uint32_t id = 0;
    if (sd_bus_message_read(m, "u", &id) >= 0) self->targets_.erase(id);
    return 0;
}

void openWithDesktop(const std::filesystem::path& target) {
    const std::string path = target.string();
    char* argv[] = {const_cast<char*>("xdg-open"), const_cast<char*>(path.c_str()), nullptr};
    pid_t pid = 0;
    if (posix_spawnp(&pid, "xdg-open", nullptr, nullptr, argv, environ) != 0) {
        log::warn("app: cannot run xdg-open for {}", path);
        return;
    }
    // xdg-open returns once the handler is launched; reap it off the main thread's way.
    std::thread([pid] {
        int status = 0;
        waitpid(pid, &status, 0);
    }).detach();
}

} // namespace rec
