#include "linux/GlobalShortcuts.h"

#include "core/Log.h"
#include "core/VirtualKeys.h"
#include "linux/Portal.h"

#include <unistd.h>

#include <cstring>
#include <format>
#include <memory>

namespace rec {
namespace {

constexpr const char* kDesktop = "org.freedesktop.portal.Desktop";
constexpr const char* kDesktopPath = "/org/freedesktop/portal/desktop";
constexpr const char* kInterface = "org.freedesktop.portal.GlobalShortcuts";

std::string keysym(uint32_t vk) {
    if (vk >= 'A' && vk <= 'Z') return std::string(1, static_cast<char>(vk - 'A' + 'a'));
    if (vk >= '0' && vk <= '9') return std::string(1, static_cast<char>(vk));
    if (vk >= VK_F1 && vk <= VK_F24) return std::format("F{}", vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD0 + 9) return std::format("KP_{}", vk - VK_NUMPAD0);
    switch (vk) {
    case VK_SPACE: return "space";
    case VK_TAB: return "Tab";
    case VK_RETURN: return "Return";
    case VK_BACK: return "BackSpace";
    case VK_INSERT: return "Insert";
    case VK_DELETE: return "Delete";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "Prior";
    case VK_NEXT: return "Next";
    case VK_UP: return "Up";
    case VK_DOWN: return "Down";
    case VK_LEFT: return "Left";
    case VK_RIGHT: return "Right";
    case VK_SNAPSHOT: return "Print";
    case VK_PAUSE: return "Pause";
    case VK_SCROLL: return "Scroll_Lock";
    case VK_MULTIPLY: return "KP_Multiply";
    case VK_ADD: return "KP_Add";
    case VK_SUBTRACT: return "KP_Subtract";
    case VK_DECIMAL: return "KP_Decimal";
    case VK_DIVIDE: return "KP_Divide";
    case VK_OEM_3: return "grave";
    case VK_OEM_MINUS: return "minus";
    case VK_OEM_PLUS: return "equal";
    case VK_OEM_4: return "bracketleft";
    case VK_OEM_6: return "bracketright";
    case VK_OEM_5: return "backslash";
    case VK_OEM_1: return "semicolon";
    case VK_OEM_7: return "apostrophe";
    case VK_OEM_COMMA: return "comma";
    case VK_OEM_PERIOD: return "period";
    case VK_OEM_2: return "slash";
    default: return {};
    }
}

} // namespace

std::string xdgTrigger(const Hotkey& hotkey) {
    if (!hotkey.bound()) return {};
    const std::string key = keysym(hotkey.vk);
    if (key.empty()) return {};
    std::string out;
    if (hotkey.modifiers & MOD_CONTROL) out += "CTRL+";
    if (hotkey.modifiers & MOD_ALT) out += "ALT+";
    if (hotkey.modifiers & MOD_SHIFT) out += "SHIFT+";
    if (hotkey.modifiers & MOD_WIN) out += "LOGO+";
    return out + key;
}

bool GlobalShortcuts::available(sd_bus* bus) const {
    uint32_t version = 0;
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_get_property_trivial(bus, kDesktop, kDesktopPath, kInterface, "version", &error, 'u', &version);
    sd_bus_error_free(&error);
    return version > 0;
}

void GlobalShortcuts::closeSession() {
    activatedSlot_ = sd_bus_slot_unref(activatedSlot_);
    if (bus_ && !session_.empty())
        sd_bus_call_method(bus_, kDesktop, session_.c_str(), "org.freedesktop.portal.Session", "Close", nullptr,
                           nullptr, "");
    session_.clear();
}

void GlobalShortcuts::destroy() {
    ++generation_;
    closeSession();
    bus_ = nullptr;
}

void GlobalShortcuts::bind(sd_bus* bus, std::vector<Binding> bindings) {
    // A fresh session for every bind: portals differ on whether a session can be bound twice.
    closeSession();
    bus_ = bus;
    const uint64_t generation = ++generation_;
    auto shared = std::make_shared<std::vector<Binding>>(std::move(bindings));
    const std::string sessionToken = std::format("recordion_keys{}_{}", getpid(), generation);

    auto fail = [this](const char* what) {
        log::warn("hotkeys: {}", what);
        if (onBound) onBound(false, {});
    };

    portal::requestAsync(
        bus, kInterface, "CreateSession",
        [sessionToken](sd_bus_message* m, const std::string& token) {
            int r = sd_bus_message_open_container(m, 'a', "{sv}");
            if (r >= 0) r = portal::appendString(m, "handle_token", token);
            if (r >= 0) r = portal::appendString(m, "session_handle_token", sessionToken);
            if (r >= 0) r = sd_bus_message_close_container(m);
            return r;
        },
        [this, generation, shared, fail](portal::Response created) {
            if (generation != generation_) return;
            if (created.code != 0) return fail("the desktop refused a shortcuts session");
            portal::forEachDictEntry(created.results.get(), [&](const char* key, sd_bus_message* m) {
                if (std::strcmp(key, "session_handle") != 0) return false;
                if (auto s = portal::readStringVariant(m)) session_ = *s;
                return true;
            });
            if (session_.empty()) return fail("the desktop returned no shortcuts session");
            sd_bus_match_signal(bus_, &activatedSlot_, kDesktop, kDesktopPath, kInterface, "Activated",
                                &GlobalShortcuts::onSignal, this);

            portal::requestAsync(
                bus_, kInterface, "BindShortcuts",
                [this, shared](sd_bus_message* m, const std::string& token) {
                    int r = sd_bus_message_append(m, "o", session_.c_str());
                    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "(sa{sv})");
                    for (const auto& b : *shared) {
                        if (r >= 0) r = sd_bus_message_open_container(m, 'r', "sa{sv}");
                        if (r >= 0) r = sd_bus_message_append(m, "s", b.id.c_str());
                        if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
                        if (r >= 0) r = portal::appendString(m, "description", b.description);
                        if (r >= 0 && !b.trigger.empty()) r = portal::appendString(m, "preferred_trigger", b.trigger);
                        if (r >= 0) r = sd_bus_message_close_container(m);
                        if (r >= 0) r = sd_bus_message_close_container(m);
                    }
                    if (r >= 0) r = sd_bus_message_close_container(m);
                    if (r >= 0) r = sd_bus_message_append(m, "s", ""); // parent window
                    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
                    if (r >= 0) r = portal::appendString(m, "handle_token", token);
                    if (r >= 0) r = sd_bus_message_close_container(m);
                    return r;
                },
                [this, generation, fail](portal::Response bound) {
                    if (generation != generation_) return;
                    if (bound.code == 1) return fail("the shortcuts were declined");
                    if (bound.code != 0) return fail("the desktop couldn't bind the shortcuts");
                    std::vector<Bound> result;
                    portal::forEachDictEntry(bound.results.get(), [&](const char* key, sd_bus_message* m) {
                        if (std::strcmp(key, "shortcuts") != 0) return false;
                        if (sd_bus_message_enter_container(m, 'v', "a(sa{sv})") < 0) return false;
                        if (sd_bus_message_enter_container(m, 'a', "(sa{sv})") >= 0) {
                            while (sd_bus_message_enter_container(m, 'r', "sa{sv}") > 0) {
                                const char* id = nullptr;
                                sd_bus_message_read(m, "s", &id);
                                Bound b;
                                b.id = id ? id : "";
                                portal::forEachDictEntry(m, [&](const char* k, sd_bus_message* mm) {
                                    if (std::strcmp(k, "trigger_description") != 0) return false;
                                    if (auto s = portal::readStringVariant(mm)) b.trigger = *s;
                                    return true;
                                });
                                result.push_back(std::move(b));
                                sd_bus_message_exit_container(m);
                            }
                            sd_bus_message_exit_container(m);
                        }
                        sd_bus_message_exit_container(m);
                        return true;
                    });
                    if (onBound) onBound(true, result);
                });
        });
}

int GlobalShortcuts::onSignal(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* self = static_cast<GlobalShortcuts*>(userdata);
    const char *session = nullptr, *id = nullptr;
    if (sd_bus_message_read(m, "os", &session, &id) < 0 || !session || !id) return 0;
    if (self->session_ != session) return 0;
    const std::string shortcut = id;
    if (self->onActivated) self->onActivated(shortcut);
    return 0;
}

} // namespace rec
