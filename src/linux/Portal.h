#pragma once

#include <systemd/sd-bus.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace rec::portal {

// Recordion's application id: the .desktop file name the desktop shows in its dialogs and settings,
// and the name host apps register with the portal under.
inline constexpr const char* kAppId = "io.github.OfficiallySp.Recordion";

struct BusUnref {
    void operator()(sd_bus* b) const { sd_bus_flush_close_unref(b); }
};
struct MessageUnref {
    void operator()(sd_bus_message* m) const { sd_bus_message_unref(m); }
};
using BusPtr = std::unique_ptr<sd_bus, BusUnref>;
using MessagePtr = std::unique_ptr<sd_bus_message, MessageUnref>;

// The session bus, registered with xdg-desktop-portal as kAppId (portals identify host apps by
// it; must happen before the connection's first portal call).
BusPtr openSessionBus();

// A portal method that answers through an org.freedesktop.portal.Request object.
struct Response {
    uint32_t code = 2;   // 0 success, 1 cancelled by the user, 2 failed
    MessagePtr results;  // positioned at the a{sv} results
};

// Appends the method's arguments; `token` must go into the options as "handle_token".
using AppendArgs = std::function<int(sd_bus_message* m, const std::string& token)>;

// Calls `method` and waits for its Response, or until `cancelFd` becomes readable (-1: never)
// or `timeoutMs` passes (-1: forever).
std::optional<Response> request(sd_bus* bus, const char* interface, const char* method, const AppendArgs& append,
                                int cancelFd = -1, int timeoutMs = -1);

// Starts a request without waiting: `done` is called (from sd_bus_process) with the Response.
// The returned slot keeps the match alive; keep it until `done` runs.
sd_bus_slot* requestAsync(sd_bus* bus, const char* interface, const char* method, const AppendArgs& append,
                          std::function<void(Response)> done);

// Reads the a{sv} at the message's position, calling fn(key, m) with the message at each value's
// variant; fn must consume the variant (or return false to have it skipped).
bool forEachDictEntry(sd_bus_message* m, const std::function<bool(const char* key, sd_bus_message* m)>& fn);

// Reads a variant holding a string or an object path.
std::optional<std::string> readStringVariant(sd_bus_message* m);

// Appends "{sv}" entries.
int appendString(sd_bus_message* m, const char* key, const std::string& value);
int appendUint(sd_bus_message* m, const char* key, uint32_t value);
int appendBool(sd_bus_message* m, const char* key, bool value);

std::string errorText(int r);

} // namespace rec::portal
