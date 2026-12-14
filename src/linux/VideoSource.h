#pragma once

#include "gpu/Size.h"

#include <va/va.h>

#include <cstdint>
#include <optional>
#include <string>

namespace rec {

// A captured frame as a VA surface (BGRX, full-range RGB) on the session's VA display.
struct VaFrame {
    VASurfaceID surface = VA_INVALID_SURFACE;
    Size content;          // the valid top-left region
    int64_t time100ns = 0; // shared timeline
};

// Linux counterpart of ICaptureSource.
class IVideoSource {
public:
    virtual ~IVideoSource() = default;

    virtual const char* name() const = 0;
    virtual bool start() = 0;
    virtual void stop() = 0;
    // The newest frame not returned before, or nullopt if nothing new arrived. The surface stays
    // valid (and its contents unchanged) until the next call or stop().
    virtual std::optional<VaFrame> acquireLatest() = 0;
    // True once the target is gone (the user stopped sharing, the compositor went away).
    virtual bool targetLost() const = 0;
    virtual uint64_t framesArrived() const = 0;
    // Why start() failed, for the user (empty: see the log).
    virtual std::string error() const { return {}; }
};

} // namespace rec
