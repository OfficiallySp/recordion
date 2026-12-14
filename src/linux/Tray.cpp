#include "linux/Tray.h"

#include "core/Log.h"

#include <unistd.h>

#include <cmath>
#include <cstring>
#include <format>

namespace rec {
namespace {

constexpr const char* kItemPath = "/StatusNotifierItem";
constexpr const char* kItemInterface = "org.kde.StatusNotifierItem";
constexpr const char* kMenuPath = "/MenuBar";
constexpr const char* kMenuInterface = "com.canonical.dbusmenu";
constexpr const char* kWatcher = "org.kde.StatusNotifierWatcher";

struct Rgb {
    uint8_t r, g, b;
};

// The app icon (a record dot inside a ring, as on Windows), ARGB32 in network byte order as
// StatusNotifierItem wants it. The dot is grey while nothing is captured; the ring turns red while
// recording.
std::vector<uint8_t> renderIcon(int size, TrayState state) {
    constexpr int kSuper = 4;
    const Rgb ring = state == TrayState::Recording ? Rgb{230, 40, 50} : Rgb{235, 235, 240};
    const Rgb dot = state == TrayState::Idle ? Rgb{150, 150, 155} : Rgb{230, 40, 50};
    const double n = size * kSuper, c = (n - 1) / 2;
    const double outer = n * 0.48, inner = n * 0.38, radius = n * 0.27;
    std::vector<uint8_t> out(static_cast<size_t>(size * size * 4));
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            unsigned r = 0, g = 0, b = 0, covered = 0;
            for (int sy = 0; sy < kSuper; ++sy) {
                for (int sx = 0; sx < kSuper; ++sx) {
                    const double px = x * kSuper + sx, py = y * kSuper + sy;
                    const double d = std::hypot(px - c, py - c);
                    const Rgb* col = d <= radius ? &dot : (d >= inner && d <= outer) ? &ring : nullptr;
                    if (!col) continue;
                    r += col->r;
                    g += col->g;
                    b += col->b;
                    ++covered;
                }
            }
            uint8_t* p = &out[static_cast<size_t>((y * size + x) * 4)];
            if (covered) {
                p[0] = static_cast<uint8_t>(covered * 255 / (kSuper * kSuper));
                p[1] = static_cast<uint8_t>(r / covered);
                p[2] = static_cast<uint8_t>(g / covered);
                p[3] = static_cast<uint8_t>(b / covered);
            }
        }
    }
    return out;
}

int appendPixmaps(sd_bus_message* m, TrayState state) {
    int r = sd_bus_message_open_container(m, 'a', "(iiay)");
    for (int size : {16, 22, 24, 32, 48, 64}) {
        if (r < 0) break;
        const auto pixels = renderIcon(size, state);
        r = sd_bus_message_open_container(m, 'r', "iiay");
        if (r >= 0) r = sd_bus_message_append(m, "ii", size, size);
        if (r >= 0) r = sd_bus_message_append_array(m, 'y', pixels.data(), pixels.size());
        if (r >= 0) r = sd_bus_message_close_container(m);
    }
    if (r >= 0) r = sd_bus_message_close_container(m);
    return r;
}

} // namespace

struct Tray::Callbacks {
    static Tray* self(void* userdata) { return static_cast<Tray*>(userdata); }

    // --- org.kde.StatusNotifierItem ---
    static int string(sd_bus*, const char*, const char*, const char* property, sd_bus_message* reply, void* userdata,
                      sd_bus_error*) {
        Tray* t = self(userdata);
        const char* value = "";
        if (!std::strcmp(property, "Category")) value = "ApplicationStatus";
        else if (!std::strcmp(property, "Id")) value = "recordion";
        else if (!std::strcmp(property, "Title")) value = "Recordion";
        else if (!std::strcmp(property, "Status")) value = t->state_ == TrayState::Recording ? "NeedsAttention" : "Active";
        return sd_bus_message_append(reply, "s", value);
    }
    static int windowId(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*) {
        return sd_bus_message_append(reply, "i", 0);
    }
    static int itemIsMenu(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*,
                          sd_bus_error*) {
        return sd_bus_message_append(reply, "b", 1);
    }
    static int menuPath(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*, sd_bus_error*) {
        return sd_bus_message_append(reply, "o", kMenuPath);
    }
    static int iconPixmap(sd_bus*, const char*, const char*, const char* property, sd_bus_message* reply,
                          void* userdata, sd_bus_error*) {
        Tray* t = self(userdata);
        if (!std::strcmp(property, "IconPixmap")) return appendPixmaps(reply, t->state_);
        if (!std::strcmp(property, "AttentionIconPixmap")) return appendPixmaps(reply, TrayState::Recording);
        return sd_bus_message_append(reply, "a(iiay)", 0); // OverlayIconPixmap
    }
    static int toolTip(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void* userdata,
                       sd_bus_error*) {
        Tray* t = self(userdata);
        int r = sd_bus_message_open_container(reply, 'r', "sa(iiay)ss");
        if (r >= 0) r = sd_bus_message_append(reply, "s", "");
        if (r >= 0) r = appendPixmaps(reply, t->state_);
        if (r >= 0) r = sd_bus_message_append(reply, "ss", t->tooltipTitle_.c_str(), t->tooltipDetail_.c_str());
        if (r >= 0) r = sd_bus_message_close_container(reply);
        return r;
    }
    static int ignore(sd_bus_message* m, void*, sd_bus_error*) { return sd_bus_reply_method_return(m, ""); }

    // --- com.canonical.dbusmenu ---
    static int menuVersion(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*,
                           sd_bus_error*) {
        return sd_bus_message_append(reply, "u", 3u);
    }
    static int menuString(sd_bus*, const char*, const char*, const char* property, sd_bus_message* reply, void*,
                          sd_bus_error*) {
        return sd_bus_message_append(reply, "s", !std::strcmp(property, "TextDirection") ? "ltr" : "normal");
    }
    static int menuThemePath(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply, void*,
                             sd_bus_error*) {
        return sd_bus_message_append(reply, "as", 0);
    }

    static int appendProperties(sd_bus_message* m, const TrayMenuItem* item) {
        int r = sd_bus_message_open_container(m, 'a', "{sv}");
        if (!item) { // the root
            if (r >= 0) r = sd_bus_message_append(m, "{sv}", "children-display", "s", "submenu");
        } else if (item->separator) {
            if (r >= 0) r = sd_bus_message_append(m, "{sv}", "type", "s", "separator");
        } else {
            if (r >= 0) r = sd_bus_message_append(m, "{sv}", "label", "s", item->label.c_str());
            if (r >= 0) r = sd_bus_message_append(m, "{sv}", "enabled", "b", static_cast<int>(item->enabled));
            if (r >= 0 && item->checked >= 0) {
                r = sd_bus_message_append(m, "{sv}", "toggle-type", "s", "checkmark");
                if (r >= 0) r = sd_bus_message_append(m, "{sv}", "toggle-state", "i", item->checked);
            }
        }
        if (r >= 0) r = sd_bus_message_close_container(m);
        return r;
    }
    static int appendItem(sd_bus_message* m, int id, const TrayMenuItem* item, const std::vector<TrayMenuItem>* children) {
        int r = sd_bus_message_open_container(m, 'r', "ia{sv}av");
        if (r >= 0) r = sd_bus_message_append(m, "i", id);
        if (r >= 0) r = appendProperties(m, item);
        if (r >= 0) r = sd_bus_message_open_container(m, 'a', "v");
        if (children) {
            for (const auto& child : *children) {
                if (r < 0) break;
                r = sd_bus_message_open_container(m, 'v', "(ia{sv}av)");
                if (r >= 0) r = appendItem(m, child.id, &child, nullptr);
                if (r >= 0) r = sd_bus_message_close_container(m);
            }
        }
        if (r >= 0) r = sd_bus_message_close_container(m);
        if (r >= 0) r = sd_bus_message_close_container(m);
        return r;
    }

    static int getLayout(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Tray* t = self(userdata);
        int32_t parent = 0, depth = 0;
        sd_bus_message_read(m, "ii", &parent, &depth);
        sd_bus_message* reply = nullptr;
        int r = sd_bus_message_new_method_return(m, &reply);
        if (r >= 0) r = sd_bus_message_append(reply, "u", t->revision_);
        if (r >= 0) {
            if (parent == 0) {
                r = appendItem(reply, 0, nullptr, &t->items_);
            } else {
                const TrayMenuItem* item = nullptr;
                for (const auto& i : t->items_)
                    if (i.id == parent) item = &i;
                r = appendItem(reply, parent, item, nullptr);
            }
        }
        if (r >= 0) r = sd_bus_send(nullptr, reply, nullptr);
        sd_bus_message_unref(reply);
        return r;
    }
    static int getGroupProperties(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Tray* t = self(userdata);
        std::vector<int32_t> ids;
        if (sd_bus_message_enter_container(m, 'a', "i") >= 0) {
            int32_t id = 0;
            while (sd_bus_message_read(m, "i", &id) > 0) ids.push_back(id);
            sd_bus_message_exit_container(m);
        }
        sd_bus_message* reply = nullptr;
        int r = sd_bus_message_new_method_return(m, &reply);
        if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "(ia{sv})");
        for (int32_t id : ids) {
            const TrayMenuItem* item = nullptr;
            for (const auto& i : t->items_)
                if (i.id == id) item = &i;
            if (id != 0 && !item) continue;
            if (r >= 0) r = sd_bus_message_open_container(reply, 'r', "ia{sv}");
            if (r >= 0) r = sd_bus_message_append(reply, "i", id);
            if (r >= 0) r = appendProperties(reply, item);
            if (r >= 0) r = sd_bus_message_close_container(reply);
        }
        if (r >= 0) r = sd_bus_message_close_container(reply);
        if (r >= 0) r = sd_bus_send(nullptr, reply, nullptr);
        sd_bus_message_unref(reply);
        return r;
    }
    static int getProperty(sd_bus_message* m, void* userdata, sd_bus_error* error) {
        Tray* t = self(userdata);
        int32_t id = 0;
        const char* name = nullptr;
        sd_bus_message_read(m, "is", &id, &name);
        for (const auto& i : t->items_) {
            if (i.id != id || !name) continue;
            if (!std::strcmp(name, "label")) return sd_bus_reply_method_return(m, "v", "s", i.label.c_str());
            if (!std::strcmp(name, "enabled")) return sd_bus_reply_method_return(m, "v", "b", static_cast<int>(i.enabled));
        }
        return sd_bus_error_set(error, "com.canonical.dbusmenu.Error", "no such item or property");
    }
    static void dispatch(Tray* t, int32_t id, const char* eventId) {
        if (eventId && !std::strcmp(eventId, "clicked") && id > 0 && t->onActivate) t->onActivate(id);
    }
    static int event(sd_bus_message* m, void* userdata, sd_bus_error*) {
        int32_t id = 0;
        const char* eventId = nullptr;
        sd_bus_message_read(m, "is", &id, &eventId);
        const std::string ev = eventId ? eventId : "";
        int r = sd_bus_reply_method_return(m, "");
        dispatch(self(userdata), id, ev.c_str()); // after replying: the action may take a while
        return r;
    }
    static int eventGroup(sd_bus_message* m, void* userdata, sd_bus_error*) {
        std::vector<std::pair<int32_t, std::string>> events;
        if (sd_bus_message_enter_container(m, 'a', "(isvu)") >= 0) {
            while (sd_bus_message_enter_container(m, 'r', "isvu") > 0) {
                int32_t id = 0;
                const char* eventId = nullptr;
                sd_bus_message_read(m, "is", &id, &eventId);
                sd_bus_message_skip(m, "vu");
                events.emplace_back(id, eventId ? eventId : "");
                sd_bus_message_exit_container(m);
            }
            sd_bus_message_exit_container(m);
        }
        int r = sd_bus_reply_method_return(m, "ai", 0);
        for (const auto& [id, ev] : events) dispatch(self(userdata), id, ev.c_str());
        return r;
    }
    static int aboutToShow(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Tray* t = self(userdata);
        const uint32_t before = t->revision_;
        if (t->onMenuOpening) t->onMenuOpening();
        return sd_bus_reply_method_return(m, "b", static_cast<int>(t->revision_ != before));
    }
    static int aboutToShowGroup(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Tray* t = self(userdata);
        const uint32_t before = t->revision_;
        if (t->onMenuOpening) t->onMenuOpening();
        if (t->revision_ != before) return sd_bus_reply_method_return(m, "aiai", 1, 0, 0);
        return sd_bus_reply_method_return(m, "aiai", 0, 0);
    }

    static int watcherChanged(sd_bus_message* m, void* userdata, sd_bus_error*) {
        const char *name = nullptr, *oldOwner = nullptr, *newOwner = nullptr;
        if (sd_bus_message_read(m, "sss", &name, &oldOwner, &newOwner) < 0) return 0;
        if (name && !std::strcmp(name, kWatcher) && newOwner && *newOwner) self(userdata)->registerWithWatcher();
        return 0;
    }

    static const sd_bus_vtable* itemVtable() {
        static const sd_bus_vtable v[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_PROPERTY("Category", "s", string, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("Id", "s", string, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("Title", "s", string, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("Status", "s", string, 0, 0),
            SD_BUS_PROPERTY("WindowId", "i", windowId, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("IconName", "s", string, 0, 0),
            SD_BUS_PROPERTY("IconPixmap", "a(iiay)", iconPixmap, 0, 0),
            SD_BUS_PROPERTY("OverlayIconName", "s", string, 0, 0),
            SD_BUS_PROPERTY("OverlayIconPixmap", "a(iiay)", iconPixmap, 0, 0),
            SD_BUS_PROPERTY("AttentionIconName", "s", string, 0, 0),
            SD_BUS_PROPERTY("AttentionIconPixmap", "a(iiay)", iconPixmap, 0, 0),
            SD_BUS_PROPERTY("AttentionMovieName", "s", string, 0, 0),
            SD_BUS_PROPERTY("IconThemePath", "s", string, 0, 0),
            SD_BUS_PROPERTY("ToolTip", "(sa(iiay)ss)", toolTip, 0, 0),
            SD_BUS_PROPERTY("ItemIsMenu", "b", itemIsMenu, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("Menu", "o", menuPath, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_METHOD("ContextMenu", "ii", "", ignore, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("Activate", "ii", "", ignore, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("SecondaryActivate", "ii", "", ignore, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("Scroll", "is", "", ignore, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("ProvideXdgActivationToken", "s", "", ignore, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_SIGNAL("NewTitle", "", 0),
            SD_BUS_SIGNAL("NewIcon", "", 0),
            SD_BUS_SIGNAL("NewAttentionIcon", "", 0),
            SD_BUS_SIGNAL("NewOverlayIcon", "", 0),
            SD_BUS_SIGNAL("NewToolTip", "", 0),
            SD_BUS_SIGNAL("NewStatus", "s", 0),
            SD_BUS_VTABLE_END,
        };
        return v;
    }
    static const sd_bus_vtable* menuVtable() {
        static const sd_bus_vtable v[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_PROPERTY("Version", "u", menuVersion, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("TextDirection", "s", menuString, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("Status", "s", menuString, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_PROPERTY("IconThemePath", "as", menuThemePath, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_METHOD("GetLayout", "iias", "u(ia{sv}av)", getLayout, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("GetGroupProperties", "aias", "a(ia{sv})", getGroupProperties, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("GetProperty", "is", "v", getProperty, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("Event", "isvu", "", event, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("EventGroup", "a(isvu)", "ai", eventGroup, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("AboutToShow", "i", "b", aboutToShow, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_METHOD("AboutToShowGroup", "ai", "aiai", aboutToShowGroup, SD_BUS_VTABLE_UNPRIVILEGED),
            SD_BUS_SIGNAL("ItemsPropertiesUpdated", "a(ia{sv})a(ias)", 0),
            SD_BUS_SIGNAL("LayoutUpdated", "ui", 0),
            SD_BUS_SIGNAL("ItemActivationRequested", "iu", 0),
            SD_BUS_VTABLE_END,
        };
        return v;
    }
};

bool Tray::create(sd_bus* bus) {
    bus_ = bus;
    int r = sd_bus_add_object_vtable(bus, &itemSlot_, kItemPath, kItemInterface, Callbacks::itemVtable(), this);
    if (r >= 0) r = sd_bus_add_object_vtable(bus, &menuSlot_, kMenuPath, kMenuInterface, Callbacks::menuVtable(), this);
    if (r < 0) {
        log::error("tray: cannot export the tray icon: {}", std::strerror(-r));
        destroy();
        return false;
    }
    serviceName_ = std::format("org.kde.StatusNotifierItem-{}-1", getpid());
    r = sd_bus_request_name(bus, serviceName_.c_str(), 0);
    if (r < 0) log::warn("tray: cannot own {}: {}", serviceName_, std::strerror(-r));
    // Plasma restarting (or starting after us) brings a new watcher: register again then.
    sd_bus_match_signal(bus, &watcherSlot_, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                        "NameOwnerChanged", Callbacks::watcherChanged, this);
    registerWithWatcher();
    return true;
}

void Tray::registerWithWatcher() {
    sd_bus_error error = SD_BUS_ERROR_NULL;
    const int r = sd_bus_call_method(bus_, kWatcher, "/StatusNotifierWatcher", kWatcher, "RegisterStatusNotifierItem",
                                     &error, nullptr, "s", serviceName_.c_str());
    if (r < 0)
        log::warn("tray: no system tray to show the icon in ({})", error.message ? error.message : std::strerror(-r));
    sd_bus_error_free(&error);
}

void Tray::destroy() {
    if (bus_ && !serviceName_.empty()) sd_bus_release_name(bus_, serviceName_.c_str());
    itemSlot_ = sd_bus_slot_unref(itemSlot_);
    menuSlot_ = sd_bus_slot_unref(menuSlot_);
    watcherSlot_ = sd_bus_slot_unref(watcherSlot_);
    serviceName_.clear();
    bus_ = nullptr;
}

void Tray::emitSignal(const char* path, const char* interface, const char* member) {
    if (bus_) sd_bus_emit_signal(bus_, path, interface, member, "");
}

void Tray::setMenu(std::vector<TrayMenuItem> items) {
    bool same = items.size() == items_.size();
    for (size_t i = 0; same && i < items.size(); ++i) {
        const auto &a = items[i], &b = items_[i];
        same = a.id == b.id && a.label == b.label && a.enabled == b.enabled && a.separator == b.separator &&
               a.checked == b.checked;
    }
    if (same) return;
    items_ = std::move(items);
    ++revision_;
    if (bus_) sd_bus_emit_signal(bus_, kMenuPath, kMenuInterface, "LayoutUpdated", "ui", revision_, 0);
}

void Tray::setTooltip(const std::string& title, const std::string& detail) {
    if (title == tooltipTitle_ && detail == tooltipDetail_) return;
    tooltipTitle_ = title;
    tooltipDetail_ = detail;
    emitSignal(kItemPath, kItemInterface, "NewToolTip");
}

void Tray::setState(TrayState state) {
    if (state == state_) return;
    state_ = state;
    emitSignal(kItemPath, kItemInterface, "NewIcon");
    if (bus_)
        sd_bus_emit_signal(bus_, kItemPath, kItemInterface, "NewStatus", "s",
                           state == TrayState::Recording ? "NeedsAttention" : "Active");
}

} // namespace rec
