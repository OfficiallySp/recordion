#pragma once

#include "linux/Portal.h"
#include "linux/VaDevice.h"
#include "linux/VideoSource.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct pw_thread_loop;
struct pw_context;
struct pw_core;
struct pw_stream;
struct pw_buffer;
struct spa_pod;
struct spa_pod_builder;

namespace rec {

struct PortalCaptureOptions {
    bool cursor = true; // draw the pointer into the frames
    int cancelFd = -1;  // readable: give up waiting for the share dialog
};

// The screen the user shares through xdg-desktop-portal's ScreenCast, received from PipeWire as
// DMA-BUFs that the GPU imports without a copy (shared memory as a fallback). The portal
// remembers the choice (a restore token), so the dialog only shows the first time.
class PortalCapture final : public IVideoSource {
public:
    PortalCapture(const VaDevice& device, PortalCaptureOptions options);
    ~PortalCapture() override;

    const char* name() const override { return "screen cast"; }
    bool start() override;
    void stop() override;
    std::optional<VaFrame> acquireLatest() override;
    bool targetLost() const override { return lost_.load(std::memory_order_acquire); }
    uint64_t framesArrived() const override { return arrived_.load(std::memory_order_relaxed); }
    std::string error() const override { return error_; }

    struct Hooks; // PipeWire callbacks
    friend struct PortalCaptureEvents;

private:
    bool openPortalSession(int& pipewireFd, uint32_t& nodeId);
    void closePortalSession();
    bool connectStream(int pipewireFd, uint32_t nodeId);
    // EnumFormat params: DMA-BUF formats (with the modifiers still usable) first, then shared memory.
    std::vector<const spa_pod*> buildFormats(spa_pod_builder& b, uint64_t fixedModifier, bool fixate);
    void updateFormats(uint64_t fixedModifier, bool fixate); // loop lock held
    void dropModifier(uint32_t drmFourcc, uint64_t modifier); // loop lock held

    // Loop-thread callbacks.
    void onStateChanged(int oldState, int state, const char* error);
    void onParamChanged(uint32_t id, const spa_pod* param);
    void onRemoveBuffer(pw_buffer* buffer);
    void onProcess();

    const VaDevice& device_;
    PortalCaptureOptions options_;

    portal::BusPtr bus_;
    std::string sessionHandle_;
    sd_bus_slot* closedSlot_ = nullptr;

    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    std::unique_ptr<Hooks> hooks_;

    // Guarded by the loop lock.
    struct Format {
        bool valid = false;
        bool dmabuf = false;
        uint32_t spaFormat = 0;
        uint32_t drmFourcc = 0;
        uint64_t modifier = 0;
        Size size{};
    } format_;
    std::unordered_map<uint32_t, std::vector<uint64_t>> modifiers_; // per DRM fourcc, still usable
    pw_buffer* pending_ = nullptr; // newest frame not yet handed out
    pw_buffer* held_ = nullptr;    // the frame handed out last
    std::unordered_map<pw_buffer*, VASurfaceID> imported_;
    std::vector<VASurfaceID> retired_; // imports of removed buffers, destroyed on the pump thread
    bool renegotiate_ = false;

    // Pump thread only.
    VASurfaceID shmSurface_ = VA_INVALID_SURFACE;
    Size shmSize_{};

    std::string error_; // set by start()
    std::atomic<int> state_{0};
    std::atomic<bool> negotiated_{false};
    std::atomic<bool> lost_{false};
    std::atomic<uint64_t> arrived_{0};
};

} // namespace rec
