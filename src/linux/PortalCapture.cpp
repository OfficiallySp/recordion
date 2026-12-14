#include "linux/PortalCapture.h"

#include "audio/PipeWireSource.h" // ensurePipeWireInit
#include "core/Clock.h"
#include "core/Log.h"
#include "core/Paths.h"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <pipewire/pipewire.h>
#include <poll.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>

namespace rec {
namespace {

constexpr const char* kDesktop = "org.freedesktop.portal.Desktop";
constexpr const char* kDesktopPath = "/org/freedesktop/portal/desktop";
constexpr const char* kScreenCast = "org.freedesktop.portal.ScreenCast";

constexpr uint32_t kSourceMonitor = 1;
constexpr uint32_t kCursorHidden = 1;
constexpr uint32_t kCursorEmbedded = 2;
constexpr uint32_t kPersistUntilRevoked = 2;

constexpr int kPortalTimeoutMs = 30'000;    // calls without a dialog
constexpr int kNegotiateTimeoutMs = 10'000; // from connecting to an agreed video format

struct FormatPair {
    spa_video_format spa;
    uint32_t drm;
};
// Formats the VA video processor takes (8-bit RGB; compositors use BGRx almost always).
constexpr FormatPair kDmaBufFormats[] = {{SPA_VIDEO_FORMAT_BGRx, DRM_FORMAT_XRGB8888},
                                         {SPA_VIDEO_FORMAT_BGRA, DRM_FORMAT_ARGB8888},
                                         {SPA_VIDEO_FORMAT_RGBx, DRM_FORMAT_XBGR8888},
                                         {SPA_VIDEO_FORMAT_RGBA, DRM_FORMAT_ABGR8888}};
// Shared memory is uploaded as BGRX.
constexpr spa_video_format kShmFormats[] = {SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA};

uint32_t drmFromSpa(uint32_t spa) {
    for (const auto& f : kDmaBufFormats)
        if (f.spa == spa) return f.drm;
    return 0;
}

std::filesystem::path tokenPath() { return paths::configDir() / "screencast-token"; }

std::string loadToken() {
    std::ifstream in(tokenPath());
    std::string token;
    std::getline(in, token);
    return token;
}

void saveToken(const std::string& token) {
    std::error_code ec;
    std::filesystem::create_directories(paths::configDir(), ec);
    std::ofstream out(tokenPath(), std::ios::trunc);
    out << token << '\n';
}

const spa_pod* formatPod(spa_pod_builder& b, uint32_t spaFormat, const uint64_t* modifiers, size_t count,
                         bool fixed) {
    spa_rectangle defSize{1920, 1080}, minSize{1, 1}, maxSize{16384, 16384};
    spa_fraction defRate{0, 1}, minRate{0, 1}, maxRate{1000, 1};
    spa_pod_frame f[2];
    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), 0);
    spa_pod_builder_add(&b, SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), 0);
    spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(spaFormat), 0);
    if (count > 0) {
        if (fixed) {
            spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_long(&b, static_cast<int64_t>(modifiers[0]));
        } else {
            // DONT_FIXATE: the compositor passes the whole intersection back and we pick (below).
            spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier,
                                 SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
            spa_pod_builder_push_choice(&b, &f[1], SPA_CHOICE_Enum, 0);
            spa_pod_builder_long(&b, static_cast<int64_t>(modifiers[0])); // the default
            for (size_t i = 0; i < count; ++i) spa_pod_builder_long(&b, static_cast<int64_t>(modifiers[i]));
            spa_pod_builder_pop(&b, &f[1]);
        }
    }
    spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&defSize, &minSize, &maxSize), 0);
    spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defRate, &minRate, &maxRate),
                        0);
    return static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &f[0]));
}

const char* formatName(uint32_t spa) {
    switch (spa) {
    case SPA_VIDEO_FORMAT_BGRx: return "BGRx";
    case SPA_VIDEO_FORMAT_BGRA: return "BGRA";
    case SPA_VIDEO_FORMAT_RGBx: return "RGBx";
    case SPA_VIDEO_FORMAT_RGBA: return "RGBA";
    default: return "?";
    }
}

const char* stateName(int s) { return pw_stream_state_as_string(static_cast<pw_stream_state>(s)); }

int onSessionClosed(sd_bus_message*, void* userdata, sd_bus_error*) {
    log::info("capture: the desktop closed the screen-sharing session");
    static_cast<std::atomic<bool>*>(userdata)->store(true, std::memory_order_release);
    return 0;
}

} // namespace

struct PortalCapture::Hooks {
    PortalCapture* self = nullptr;
    spa_hook streamListener{};
    spa_hook coreListener{};
};

namespace {

PortalCapture* selfOf(void* data) { return static_cast<PortalCapture::Hooks*>(data)->self; }

} // namespace

// The loop-thread callbacks are members; these forward to them.
struct PortalCaptureEvents {
    static void stateChanged(void* data, pw_stream_state old, pw_stream_state state, const char* error) {
        selfOf(data)->onStateChanged(old, state, error);
    }
    static void paramChanged(void* data, uint32_t id, const spa_pod* param) { selfOf(data)->onParamChanged(id, param); }
    static void removeBuffer(void* data, pw_buffer* buffer) { selfOf(data)->onRemoveBuffer(buffer); }
    static void process(void* data) { selfOf(data)->onProcess(); }
    static void coreError(void* data, uint32_t id, int, int res, const char* message) {
        if (id != PW_ID_CORE) return;
        log::warn("capture: PipeWire: {} ({})", message ? message : "?", std::strerror(-res));
        if (res == -EPIPE) selfOf(data)->lost_.store(true, std::memory_order_release);
    }

    static const pw_stream_events& stream() {
        static const pw_stream_events e = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.state_changed = stateChanged;
            e.param_changed = paramChanged;
            e.remove_buffer = removeBuffer;
            e.process = process;
            return e;
        }();
        return e;
    }
    static const pw_core_events& core() {
        static const pw_core_events e = [] {
            pw_core_events e{};
            e.version = PW_VERSION_CORE_EVENTS;
            e.error = coreError;
            return e;
        }();
        return e;
    }
};

PortalCapture::PortalCapture(const VaDevice& device, PortalCaptureOptions options)
    : device_(device), options_(options) {}

PortalCapture::~PortalCapture() { stop(); }

bool PortalCapture::start() {
    stop();
    error_.clear();
    lost_ = false;
    negotiated_ = false;
    int fd = -1;
    uint32_t node = 0;
    if (!openPortalSession(fd, node)) {
        closePortalSession();
        return false;
    }
    if (!connectStream(fd, node)) {
        stop();
        return false;
    }
    // Wait for the compositor and us to agree on a format, so a failure shows up as a failed start.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kNegotiateTimeoutMs);
    while (!negotiated_.load(std::memory_order_acquire) && !lost_.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            log::error("capture: no video format agreed with the compositor (stream {})", stateName(state_));
            error_ = "The screen-sharing stream didn't start.";
            stop();
            return false;
        }
        pollfd p{options_.cancelFd, POLLIN, 0};
        if (poll(&p, options_.cancelFd >= 0 ? 1 : 0, 20) > 0) { // the session is stopping
            stop();
            return false;
        }
    }
    if (lost_) {
        log::error("capture: the screen-cast stream closed while starting");
        stop();
        return false;
    }
    return true;
}

bool PortalCapture::openPortalSession(int& pipewireFd, uint32_t& nodeId) {
    bus_ = portal::openSessionBus();
    if (!bus_) return false;
    sd_bus* bus = bus_.get();

    uint32_t version = 0, cursorModes = 0, sourceTypes = 0;
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_get_property_trivial(bus, kDesktop, kDesktopPath, kScreenCast, "version", &error, 'u', &version);
    sd_bus_error_free(&error);
    if (version == 0) {
        log::error("capture: the desktop has no screen-cast portal (install xdg-desktop-portal with a backend: "
                   "-kde, -gnome, -wlr or -hyprland)");
        error_ = "This desktop has no screen-sharing portal.";
        return false;
    }
    sd_bus_get_property_trivial(bus, kDesktop, kDesktopPath, kScreenCast, "AvailableCursorModes", &error, 'u',
                                &cursorModes);
    sd_bus_error_free(&error);
    sd_bus_get_property_trivial(bus, kDesktop, kDesktopPath, kScreenCast, "AvailableSourceTypes", &error, 'u',
                                &sourceTypes);
    sd_bus_error_free(&error);
    if (!(sourceTypes & kSourceMonitor)) {
        log::error("capture: the screen-cast portal can't share screens (source types {})", sourceTypes);
        return false;
    }
    uint32_t cursorMode = 0;
    if (options_.cursor && (cursorModes & kCursorEmbedded)) cursorMode = kCursorEmbedded;
    else if (cursorModes & kCursorHidden) cursorMode = kCursorHidden;
    else if (cursorModes & kCursorEmbedded) cursorMode = kCursorEmbedded;

    // 1. CreateSession
    const std::string sessionToken = std::format("recordion_session{}", getpid());
    auto created = portal::request(
        bus, kScreenCast, "CreateSession",
        [&](sd_bus_message* m, const std::string& token) {
            int r = sd_bus_message_open_container(m, 'a', "{sv}");
            if (r >= 0) r = portal::appendString(m, "handle_token", token);
            if (r >= 0) r = portal::appendString(m, "session_handle_token", sessionToken);
            if (r >= 0) r = sd_bus_message_close_container(m);
            return r;
        },
        options_.cancelFd, kPortalTimeoutMs);
    if (!created || created->code != 0) {
        log::error("capture: the portal refused a screen-cast session (code {})", created ? created->code : 2);
        return false;
    }
    portal::forEachDictEntry(created->results.get(), [&](const char* key, sd_bus_message* m) {
        if (std::strcmp(key, "session_handle") != 0) return false;
        if (auto s = portal::readStringVariant(m)) sessionHandle_ = *s;
        return true;
    });
    if (sessionHandle_.empty()) {
        log::error("capture: the portal returned no session");
        return false;
    }
    sd_bus_match_signal(bus, &closedSlot_, kDesktop, sessionHandle_.c_str(), "org.freedesktop.portal.Session",
                        "Closed", onSessionClosed, &lost_);

    // 2. SelectSources: one screen, remembered until the user revokes it.
    const std::string restoreToken = version >= 4 ? loadToken() : std::string{};
    auto selected = portal::request(
        bus, kScreenCast, "SelectSources",
        [&](sd_bus_message* m, const std::string& token) {
            int r = sd_bus_message_append(m, "o", sessionHandle_.c_str());
            if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
            if (r >= 0) r = portal::appendString(m, "handle_token", token);
            if (r >= 0) r = portal::appendUint(m, "types", kSourceMonitor);
            if (r >= 0) r = portal::appendBool(m, "multiple", false);
            if (r >= 0 && cursorMode) r = portal::appendUint(m, "cursor_mode", cursorMode);
            if (r >= 0 && version >= 4) r = portal::appendUint(m, "persist_mode", kPersistUntilRevoked);
            if (r >= 0 && !restoreToken.empty()) r = portal::appendString(m, "restore_token", restoreToken);
            if (r >= 0) r = sd_bus_message_close_container(m);
            return r;
        },
        options_.cancelFd, kPortalTimeoutMs);
    if (!selected || selected->code != 0) {
        log::error("capture: the portal refused the screen selection (code {})", selected ? selected->code : 2);
        return false;
    }

    // 3. Start: shows the share dialog unless the restore token still matches a screen.
    if (restoreToken.empty()) log::info("capture: asking which screen to share");
    auto started = portal::request(
        bus, kScreenCast, "Start",
        [&](sd_bus_message* m, const std::string& token) {
            int r = sd_bus_message_append(m, "os", sessionHandle_.c_str(), "");
            if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
            if (r >= 0) r = portal::appendString(m, "handle_token", token);
            if (r >= 0) r = sd_bus_message_close_container(m);
            return r;
        },
        options_.cancelFd, -1);
    if (!started) return false; // cancelled by us (session stopping)
    if (started->code == 1) {
        log::warn("capture: screen sharing was declined");
        error_ = "Screen sharing was declined.";
        return false;
    }
    if (started->code != 0) {
        log::error("capture: screen sharing failed to start");
        error_ = "Screen sharing failed to start.";
        return false;
    }
    bool haveNode = false;
    std::string newToken;
    portal::forEachDictEntry(started->results.get(), [&](const char* key, sd_bus_message* m) {
        if (std::strcmp(key, "restore_token") == 0) {
            if (auto s = portal::readStringVariant(m)) newToken = *s;
            return true;
        }
        if (std::strcmp(key, "streams") != 0) return false;
        if (sd_bus_message_enter_container(m, 'v', "a(ua{sv})") < 0) return false;
        if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") >= 0) {
            while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
                uint32_t node = 0;
                sd_bus_message_read(m, "u", &node);
                int32_t w = 0, h = 0;
                portal::forEachDictEntry(m, [&](const char* k, sd_bus_message* mm) {
                    if (std::strcmp(k, "size") != 0) return false;
                    return sd_bus_message_read(mm, "v", "(ii)", &w, &h) >= 0;
                });
                if (!haveNode) {
                    nodeId = node;
                    haveNode = true;
                    log::info("capture: sharing a {}x{} screen (PipeWire node {})", w, h, node);
                }
                sd_bus_message_exit_container(m);
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
        return true;
    });
    if (!haveNode) {
        log::error("capture: the portal shared no screen");
        return false;
    }
    if (!newToken.empty()) saveToken(newToken); // tokens are single-use: keep the new one

    // 4. A PipeWire connection that can see the shared screen.
    sd_bus_message* reply = nullptr;
    const int r = sd_bus_call_method(bus, kDesktop, kDesktopPath, kScreenCast, "OpenPipeWireRemote", &error, &reply,
                                     "oa{sv}", sessionHandle_.c_str(), 0);
    portal::MessagePtr replyPtr(reply);
    int fd = -1;
    if (r < 0 || sd_bus_message_read(reply, "h", &fd) < 0 || fd < 0) {
        log::error("capture: OpenPipeWireRemote failed: {}", error.message ? error.message : portal::errorText(r));
        sd_bus_error_free(&error);
        return false;
    }
    pipewireFd = fcntl(fd, F_DUPFD_CLOEXEC, 3); // the message owns its copy
    if (pipewireFd < 0) {
        log::error("capture: cannot keep the PipeWire connection: {}", std::strerror(errno));
        return false;
    }
    return true;
}

void PortalCapture::closePortalSession() {
    if (bus_ && !sessionHandle_.empty())
        sd_bus_call_method(bus_.get(), kDesktop, sessionHandle_.c_str(), "org.freedesktop.portal.Session", "Close",
                           nullptr, nullptr, "");
    sessionHandle_.clear();
    closedSlot_ = sd_bus_slot_unref(closedSlot_);
    bus_.reset();
}

bool PortalCapture::connectStream(int pipewireFd, uint32_t nodeId) {
    ensurePipeWireInit();
    hooks_ = std::make_unique<Hooks>();
    hooks_->self = this;
    loop_ = pw_thread_loop_new("recordion-video", nullptr);
    if (!loop_ || pw_thread_loop_start(loop_) != 0) {
        ::close(pipewireFd);
        log::error("capture: cannot start a PipeWire loop");
        return false;
    }
    pw_thread_loop_lock(loop_);
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    core_ = context_ ? pw_context_connect_fd(context_, pipewireFd, nullptr, 0) : nullptr; // takes the fd
    if (!context_) ::close(pipewireFd);
    bool ok = core_ != nullptr;
    if (ok) {
        pw_core_add_listener(core_, &hooks_->coreListener, &PortalCaptureEvents::core(), hooks_.get());
        stream_ = pw_stream_new(core_, "Recordion",
                                pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                  PW_KEY_MEDIA_ROLE, "Screen", nullptr));
        ok = stream_ != nullptr;
    }
    if (ok) {
        pw_stream_add_listener(stream_, &hooks_->streamListener, &PortalCaptureEvents::stream(), hooks_.get());
        modifiers_.clear();
        for (const auto& f : kDmaBufFormats) {
            auto mods = device_.importModifiers(f.drm);
            if (mods.empty()) mods.push_back(DRM_FORMAT_MOD_LINEAR);
            mods.push_back(DRM_FORMAT_MOD_INVALID); // the buffer's own (implicit) layout, as a last resort
            modifiers_[f.drm] = std::move(mods);
        }
        std::vector<uint8_t> storage(64 * 1024);
        spa_pod_builder b = SPA_POD_BUILDER_INIT(storage.data(), static_cast<uint32_t>(storage.size()));
        auto params = buildFormats(b, 0, false);
        ok = pw_stream_connect(stream_, PW_DIRECTION_INPUT, nodeId,
                               static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
                               params.data(), static_cast<uint32_t>(params.size())) == 0;
    }
    pw_thread_loop_unlock(loop_);
    if (!ok) log::error("capture: cannot connect to the screen-cast stream");
    return ok;
}

std::vector<const spa_pod*> PortalCapture::buildFormats(spa_pod_builder& b, uint64_t fixedModifier, bool fixate) {
    std::vector<const spa_pod*> out;
    if (fixate) out.push_back(formatPod(b, format_.spaFormat, &fixedModifier, 1, true));
    for (const auto& f : kDmaBufFormats) {
        const auto& mods = modifiers_[f.drm];
        if (!mods.empty()) out.push_back(formatPod(b, f.spa, mods.data(), mods.size(), false));
    }
    for (auto f : kShmFormats) out.push_back(formatPod(b, f, nullptr, 0, false));
    return out;
}

void PortalCapture::updateFormats(uint64_t fixedModifier, bool fixate) {
    std::vector<uint8_t> storage(64 * 1024);
    spa_pod_builder b = SPA_POD_BUILDER_INIT(storage.data(), static_cast<uint32_t>(storage.size()));
    auto params = buildFormats(b, fixedModifier, fixate);
    pw_stream_update_params(stream_, params.data(), static_cast<uint32_t>(params.size()));
}

void PortalCapture::dropModifier(uint32_t drmFourcc, uint64_t modifier) {
    auto& mods = modifiers_[drmFourcc];
    std::erase(mods, modifier);
    bool any = false;
    for (const auto& [fourcc, list] : modifiers_) any |= !list.empty();
    log::warn("capture: the GPU can't import modifier 0x{:x}; {}", modifier,
              any ? "trying another" : "falling back to shared memory (slower)");
    format_.valid = false;
    negotiated_ = false;
    updateFormats(0, false);
}

void PortalCapture::onStateChanged(int oldState, int state, const char* error) {
    state_ = state;
    log::debug("capture: stream {} -> {}", stateName(oldState), stateName(state));
    if (state == PW_STREAM_STATE_ERROR) {
        log::error("capture: stream error: {}", error ? error : "?");
        lost_.store(true, std::memory_order_release);
    } else if (state == PW_STREAM_STATE_UNCONNECTED && oldState != PW_STREAM_STATE_UNCONNECTED) {
        lost_.store(true, std::memory_order_release);
    }
}

void PortalCapture::onParamChanged(uint32_t id, const spa_pod* param) {
    if (id != SPA_PARAM_Format || !param) return;
    uint32_t mediaType = 0, mediaSubtype = 0;
    if (spa_format_parse(param, &mediaType, &mediaSubtype) < 0 || mediaType != SPA_MEDIA_TYPE_video ||
        mediaSubtype != SPA_MEDIA_SUBTYPE_raw)
        return;
    spa_video_info_raw info{};
    if (spa_format_video_raw_parse(param, &info) < 0) return;

    Format f;
    f.spaFormat = info.format;
    f.drmFourcc = drmFromSpa(info.format);
    f.size = {info.size.width, info.size.height};
    f.modifier = info.modifier;
    const spa_pod_prop* modProp = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier);
    f.dmabuf = modProp != nullptr;

    if (modProp && (modProp->flags & SPA_POD_PROP_FLAG_DONT_FIXATE)) {
        // The modifiers both sides support: pick ours in order of preference (the driver lists its
        // best first), then announce that one fixed so the compositor allocates with it.
        const spa_pod* value = &modProp->value;
        const uint64_t* values = nullptr;
        uint32_t n = 0;
        if (value->type == SPA_TYPE_Choice) {
            values = static_cast<const uint64_t*>(SPA_POD_CHOICE_VALUES(value));
            n = SPA_POD_CHOICE_N_VALUES(value);
        } else if (value->type == SPA_TYPE_Long) {
            values = static_cast<const uint64_t*>(SPA_POD_BODY_CONST(value));
            n = 1;
        }
        if (!values || n == 0) return;
        uint64_t chosen = values[0];
        bool found = false;
        for (uint64_t mine : modifiers_[f.drmFourcc]) {
            for (uint32_t i = 0; i < n && !found; ++i)
                if (values[i] == mine) {
                    chosen = mine;
                    found = true;
                }
            if (found) break;
        }
        format_ = f;
        format_.modifier = chosen;
        format_.valid = false;
        log::debug("capture: fixating modifier 0x{:x} of {}", chosen, n);
        updateFormats(chosen, true);
        return;
    }

    format_ = f;
    format_.valid = true;
    uint8_t storage[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    const int dataTypes = f.dmabuf ? (1 << SPA_DATA_DmaBuf) : ((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr));
    const spa_pod* params[2];
    params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
        SPA_POD_CHOICE_RANGE_Int(4, 2, 16), SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(dataTypes)));
    params[1] = static_cast<const spa_pod*>(
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
                                   SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size,
                                   SPA_POD_Int(sizeof(spa_meta_header))));
    pw_stream_update_params(stream_, params, 2);
    log::info("capture: {}x{} {} via {}{}", f.size.width, f.size.height,
              formatName(f.spaFormat),
              f.dmabuf ? "DMA-BUF" : "shared memory",
              f.dmabuf ? std::format(" (modifier 0x{:x})", f.modifier) : std::string{});
    negotiated_.store(true, std::memory_order_release);
}

void PortalCapture::onRemoveBuffer(pw_buffer* buffer) {
    if (auto it = imported_.find(buffer); it != imported_.end()) {
        retired_.push_back(it->second);
        imported_.erase(it);
    }
    if (pending_ == buffer) pending_ = nullptr;
    if (held_ == buffer) held_ = nullptr;
}

void PortalCapture::onProcess() {
    pw_buffer* newest = nullptr;
    while (pw_buffer* b = pw_stream_dequeue_buffer(stream_)) {
        if (newest) pw_stream_queue_buffer(stream_, newest);
        newest = b;
    }
    if (!newest) return;
    const spa_buffer* sb = newest->buffer;
    const auto* header =
        static_cast<const spa_meta_header*>(spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(spa_meta_header)));
    const bool usable = format_.valid && sb->n_datas > 0 && sb->datas[0].chunk->size > 0 &&
                        !(sb->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) &&
                        !(header && (header->flags & SPA_META_HEADER_FLAG_CORRUPTED));
    if (!usable) { // a cursor-only or damaged update: nothing new to show
        pw_stream_queue_buffer(stream_, newest);
        return;
    }
    if (pending_) pw_stream_queue_buffer(stream_, pending_);
    pending_ = newest;
    arrived_.fetch_add(1, std::memory_order_relaxed);
}

std::optional<VaFrame> PortalCapture::acquireLatest() {
    if (bus_) // Session.Closed
        while (sd_bus_process(bus_.get(), nullptr) > 0) {
        }
    if (!loop_) return std::nullopt;

    pw_thread_loop_lock(loop_);
    for (VASurfaceID s : retired_) device_.destroySurface(s);
    retired_.clear();
    if (!pending_ || !format_.valid) {
        pw_thread_loop_unlock(loop_);
        return std::nullopt;
    }
    if (held_) pw_stream_queue_buffer(stream_, held_);
    held_ = pending_;
    pending_ = nullptr;

    const Format f = format_;
    const spa_buffer* sb = held_->buffer;
    std::optional<VaFrame> out;
    if (sb->datas[0].type == SPA_DATA_DmaBuf) {
        VASurfaceID surface = VA_INVALID_SURFACE;
        if (auto it = imported_.find(held_); it != imported_.end()) {
            surface = it->second;
        } else {
            DmaBufImage image{f.drmFourcc, f.modifier, f.size.width, f.size.height, {}};
            for (uint32_t i = 0; i < sb->n_datas; ++i)
                image.planes.push_back({static_cast<int>(sb->datas[i].fd), sb->datas[i].chunk->offset,
                                        static_cast<uint32_t>(sb->datas[i].chunk->stride)});
            surface = device_.importDmaBuf(image);
            if (surface != VA_INVALID_SURFACE) imported_[held_] = surface;
        }
        if (surface != VA_INVALID_SURFACE) {
            out = VaFrame{surface, f.size, clock::now100ns()};
        } else {
            pw_stream_queue_buffer(stream_, held_);
            held_ = nullptr;
            dropModifier(f.drmFourcc, f.modifier);
        }
    } else if (sb->datas[0].data) {
        if (shmSurface_ == VA_INVALID_SURFACE || shmSize_ != f.size) {
            if (shmSurface_ != VA_INVALID_SURFACE) device_.destroySurface(shmSurface_);
            shmSurface_ = device_.createRgbSurface(f.size);
            shmSize_ = f.size;
        }
        const spa_data& d = sb->datas[0];
        const uint32_t stride = d.chunk->stride > 0 ? static_cast<uint32_t>(d.chunk->stride) : f.size.width * 4;
        const uint64_t needed = static_cast<uint64_t>(stride) * f.size.height;
        if (shmSurface_ != VA_INVALID_SURFACE && d.chunk->offset + needed <= d.maxsize &&
            device_.upload(shmSurface_, f.size, static_cast<const uint8_t*>(d.data) + d.chunk->offset, stride))
            out = VaFrame{shmSurface_, f.size, clock::now100ns()};
        // Copied: the compositor can have the buffer back right away.
        pw_stream_queue_buffer(stream_, held_);
        held_ = nullptr;
    } else {
        pw_stream_queue_buffer(stream_, held_);
        held_ = nullptr;
    }
    pw_thread_loop_unlock(loop_);
    return out;
}

void PortalCapture::stop() {
    if (loop_) {
        pw_thread_loop_lock(loop_);
        if (stream_) {
            spa_hook_remove(&hooks_->streamListener);
            pw_stream_destroy(stream_);
        }
        stream_ = nullptr;
        pending_ = held_ = nullptr;
        if (core_) {
            spa_hook_remove(&hooks_->coreListener);
            pw_core_disconnect(core_);
        }
        core_ = nullptr;
        pw_thread_loop_unlock(loop_);
        pw_thread_loop_stop(loop_);
        if (context_) pw_context_destroy(context_);
        context_ = nullptr;
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
    }
    for (const auto& [buffer, surface] : imported_) device_.destroySurface(surface);
    imported_.clear();
    for (VASurfaceID s : retired_) device_.destroySurface(s);
    retired_.clear();
    if (shmSurface_ != VA_INVALID_SURFACE) device_.destroySurface(shmSurface_);
    shmSurface_ = VA_INVALID_SURFACE;
    hooks_.reset();
    format_ = {};
    closePortalSession();
}

} // namespace rec
