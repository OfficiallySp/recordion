#include "gpu/Size.h"

#include <cmath>

namespace rec {

Size scaledOutputSize(Size content, uint32_t targetHeight) {
    Size out = content;
    if (targetHeight != 0 && targetHeight < content.height && content.height != 0) {
        out.height = targetHeight;
        out.width = static_cast<uint32_t>(std::lround(static_cast<double>(content.width) * targetHeight / content.height));
    }
    out.width &= ~1u; // 4:2:0 needs even dimensions
    out.height &= ~1u;
    return out;
}

} // namespace rec
