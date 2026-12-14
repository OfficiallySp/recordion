#include "linux/SyntheticSource.h"

#include "core/Clock.h"
#include "core/Log.h"

#include <cstring>

namespace rec {

SyntheticSource::SyntheticSource(const VaDevice& device, Size size, uint32_t frameCount)
    : device_(device), size_(size), count_(frameCount) {}

bool SyntheticSource::start() {
    std::vector<uint32_t> pixels(size_t{size_.width} * size_.height);
    for (uint32_t f = 0; f < count_; ++f) {
        const VASurfaceID s = device_.createRgbSurface(size_);
        if (s == VA_INVALID_SURFACE) return false;
        surfaces_.push_back(s);
        const uint32_t shift = f * size_.width / count_;
        for (uint32_t y = 0; y < size_.height; ++y) {
            uint32_t* row = &pixels[size_t{y} * size_.width];
            for (uint32_t x = 0; x < size_.width; ++x) {
                const uint32_t r = ((x + shift) * 255 / size_.width) & 0xff;
                const uint32_t g = (y * 255 / size_.height) & 0xff;
                const uint32_t b = (((x + shift) / 64 + y / 64) & 1) ? 0xc0 : 0x40;
                row[x] = (r << 16) | (g << 8) | b;
            }
        }
        // A sliding white box, and a flat corner of known colour.
        const uint32_t bx = (f * (size_.width - 200)) / count_, by = size_.height / 2 - 100;
        for (uint32_t y = by; y < by + 200 && y < size_.height; ++y)
            for (uint32_t x = bx; x < bx + 200 && x < size_.width; ++x) pixels[size_t{y} * size_.width + x] = 0xffffff;
        for (uint32_t y = 0; y < 64 && y < size_.height; ++y)
            for (uint32_t x = 0; x < 64 && x < size_.width; ++x) pixels[size_t{y} * size_.width + x] = kCornerBgrx;
        if (!device_.upload(s, size_, reinterpret_cast<const uint8_t*>(pixels.data()), size_.width * 4)) {
            log::error("synthetic: upload failed");
            return false;
        }
    }
    return true;
}

void SyntheticSource::stop() {
    for (VASurfaceID s : surfaces_) device_.destroySurface(s);
    surfaces_.clear();
}

std::optional<VaFrame> SyntheticSource::acquireLatest() {
    if (surfaces_.empty()) return std::nullopt;
    const VASurfaceID s = surfaces_[next_ % surfaces_.size()];
    ++next_;
    return VaFrame{s, size_, clock::now100ns()};
}

} // namespace rec
