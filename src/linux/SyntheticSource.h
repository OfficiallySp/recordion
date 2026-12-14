#pragma once

#include "linux/VaDevice.h"
#include "linux/VideoSource.h"

#include <vector>

namespace rec {

// Test frames for benchmarks and tests: a few pre-rendered pictures (moving bars, a sliding box,
// known colours in the corners), handed out in turn as if a game drew a new frame every tick.
class SyntheticSource final : public IVideoSource {
public:
    SyntheticSource(const VaDevice& device, Size size, uint32_t frameCount = 8);
    ~SyntheticSource() override { stop(); }

    const char* name() const override { return "synthetic"; }
    bool start() override;
    void stop() override;
    std::optional<VaFrame> acquireLatest() override;
    bool targetLost() const override { return false; }
    uint64_t framesArrived() const override { return next_; }

    // The colour of the 64x64 top-left corner (BGRX), for colour-conversion checks.
    static constexpr uint32_t kCornerBgrx = 0x00'20'80'E0; // R=0x20 G=0x80 B=0xE0

private:
    const VaDevice& device_;
    Size size_;
    uint32_t count_;
    std::vector<VASurfaceID> surfaces_;
    uint64_t next_ = 0;
};

} // namespace rec
