#pragma once

#include <cstdint>

namespace rec {

struct Size {
    uint32_t width = 0;
    uint32_t height = 0;
    bool operator==(const Size&) const = default;
};

// Largest even size that fits `content` into `targetHeight` rows preserving aspect (0 = native).
Size scaledOutputSize(Size content, uint32_t targetHeight);

} // namespace rec
