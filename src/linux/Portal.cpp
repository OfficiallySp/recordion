#include "linux/Portal.h"

#include "core/Log.h"

#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <format>

namespace rec::portal {
namespace {

constexpr const char* kDesktop = "org.freedesktop.portal.Desktop";
constexpr const char* kDesktopPath = "/org/freedesktop/portal/desktop";

std::string newToken() {
    static std::atomic<uint32_t> counter{0};
    return std::format("recordion{}_{}", getpid(), ++counter);
}

std::string requestPath(sd_bus* bus, const std::string& token) {
    const char* unique = nullptr;
    sd_bus_get_unique_name(bus, &unique);
    std::string sender = unique ? unique + 1 : ""; // ":1.42" -> "1_42"
    for (auto& c : sender)
        if (c == '.') c = '_';
    return std::string(kDesktopPath) + "/request/" + sender + "/" + token;
}

struct Pending {
    bool done = false;
    Response response;
    std::function<void(Response)> callback; // async only
    sd_bus_slot* slot = nullptr;
};

int onResponse(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* p = static_cast<Pending*>(userdata);
    uint32_t code = 2;
    if (sd_bus_message_read(m, "u", &code) >= 0) {
        p->response.code = code;
        p->response.results.reset(sd_bus_message_ref(m));
    }
    p->done = true;
    if (p->callback) {
        auto cb = std::move(p->callback);
        sd_bus_slot* slot = p->slot;
        cb(std::move(p->response));
        delete p;
        sd_bus_slot_unref(slot); // the match is no longer needed
    }
    return 0;
}

// Sends the call; the Response match is installed first so a fast reply can't be missed.
bool call(sd_bus* bus, const char* interface, const char* method, const AppendArgs& append, Pending* p,
          sd_bus_slot** slot, std::string* requestPathOut = nullptr) {
    const std::string token = newToken();
    const std::string path = requestPath(bus, token);
    if (requestPathOut) *requestPathOut = path;
    int r = sd_bus_match_signal(bus, slot, kDesktop, path.c_str(), "org.freedesktop.portal.Request", "Response",
                                onResponse, p);
    if (r < 0) {
        log::error("portal: cannot watch for the {} response: {}", method, errorText(r));
        return false;
    }
    sd_bus_message* raw = nullptr;
    r = sd_bus_message_new_method_call(bus, &raw, kDesktop, kDesktopPath, interface, method);
    MessagePtr msg(raw);
    if (r >= 0) r = append(raw, token);
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = nullptr;
    if (r >= 0) r = sd_bus_call(bus, raw, 0, &error, &reply);
    if (r < 0) {
        log::error("portal: {}.{} failed: {}", interface, method, error.message ? error.message : errorText(r));
        sd_bus_error_free(&error);
        *slot = sd_bus_slot_unref(*slot);
        return false;
    }
    sd_bus_message_unref(reply);
    return true;
}

} // namespace

std::string errorText(int r) { return std::strerror(r < 0 ? -r : r); }

BusPtr openSessionBus() {
    sd_bus* raw = nullptr;
    const int r = sd_bus_open_user(&raw);
    if (r < 0) {
        log::error("portal: no session bus: {}", errorText(r));
        return nullptr;
    }
    BusPtr bus(raw);
    // xdg-desktop-portal 1.19+: tell it who we are (host apps have no sandbox metadata). Older
    // portals don't have it; they then identify us by our systemd unit, if any.
    sd_bus_error error = SD_BUS_ERROR_NULL;
    const int rr = sd_bus_call_method(raw, kDesktop, kDesktopPath, "org.freedesktop.host.portal.Registry", "Register",
                                      &error, nullptr, "sa{sv}", kAppId, 0);
    if (rr < 0) log::debug("portal: Registry.Register: {}", error.message ? error.message : errorText(rr));
    sd_bus_error_free(&error);
    return bus;
}

std::optional<Response> request(sd_bus* bus, const char* interface, const char* method, const AppendArgs& append,
                                int cancelFd, int timeoutMs) {
    Pending p;
    sd_bus_slot* slot = nullptr;
    std::string path;
    if (!call(bus, interface, method, append, &p, &slot, &path)) return std::nullopt;
    const uint64_t start = [] {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec) / 1'000'000;
    }();
    while (!p.done) {
        const int r = sd_bus_process(bus, nullptr);
        if (r < 0) {
            log::error("portal: lost the session bus: {}", errorText(r));
            break;
        }
        if (r > 0) continue; // more may be queued
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t now = static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec) / 1'000'000;
        int wait = 250;
        if (timeoutMs >= 0) {
            if (now - start >= static_cast<uint64_t>(timeoutMs)) break;
            wait = std::min<int>(wait, static_cast<int>(timeoutMs - (now - start)));
        }
        pollfd fds[2] = {{sd_bus_get_fd(bus), static_cast<short>(sd_bus_get_events(bus)), 0}, {cancelFd, POLLIN, 0}};
        poll(fds, cancelFd >= 0 ? 2 : 1, wait);
        if (cancelFd >= 0 && (fds[1].revents & POLLIN)) break;
    }
    sd_bus_slot_unref(slot);
    if (!p.done) {
        // Cancelled or timed out: take the dialog down.
        sd_bus_call_method(bus, kDesktop, path.c_str(), "org.freedesktop.portal.Request", "Close", nullptr, nullptr,
                           "");
        return std::nullopt;
    }
    return std::move(p.response);
}

sd_bus_slot* requestAsync(sd_bus* bus, const char* interface, const char* method, const AppendArgs& append,
                          std::function<void(Response)> done) {
    auto* p = new Pending;
    p->callback = std::move(done);
    if (!call(bus, interface, method, append, p, &p->slot)) {
        auto cb = std::move(p->callback);
        delete p;
        cb(Response{});
        return nullptr;
    }
    return p->slot;
}

bool forEachDictEntry(sd_bus_message* m, const std::function<bool(const char*, sd_bus_message*)>& fn) {
    if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0) return false;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char* key = nullptr;
        if (sd_bus_message_read(m, "s", &key) < 0) return false;
        if (!fn(key, m)) sd_bus_message_skip(m, "v");
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
    return true;
}

std::optional<std::string> readStringVariant(sd_bus_message* m) {
    // Always consumes the variant.
    char type = 0;
    const char* contents = nullptr;
    if (sd_bus_message_peek_type(m, &type, &contents) > 0 && type == 'v' && contents &&
        (std::strcmp(contents, "s") == 0 || std::strcmp(contents, "o") == 0)) {
        const char* value = nullptr;
        if (sd_bus_message_read(m, "v", contents, &value) >= 0 && value) return std::string(value);
        return std::nullopt;
    }
    sd_bus_message_skip(m, "v");
    return std::nullopt;
}

int appendString(sd_bus_message* m, const char* key, const std::string& value) {
    return sd_bus_message_append(m, "{sv}", key, "s", value.c_str());
}
int appendUint(sd_bus_message* m, const char* key, uint32_t value) {
    return sd_bus_message_append(m, "{sv}", key, "u", value);
}
int appendBool(sd_bus_message* m, const char* key, bool value) {
    return sd_bus_message_append(m, "{sv}", key, "b", static_cast<int>(value));
}

} // namespace rec::portal
