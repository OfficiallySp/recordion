#pragma once

#include "gpu/Size.h"

#include <va/va.h>

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

namespace rec {

// One plane of a DMA-BUF image (as PipeWire hands them out).
struct DmaBufPlane {
    int fd = -1;
    uint32_t offset = 0;
    uint32_t stride = 0;
};

struct DmaBufImage {
    uint32_t drmFourcc = 0; // DRM_FORMAT_*
    uint64_t modifier = 0;  // DRM_FORMAT_MOD_*
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<DmaBufPlane> planes;
};

// A VA-API display on a DRM render node: the GPU that imports captured frames, converts them to
// YUV and encodes them. Calls are thread-safe (libva drivers lock internally), but Recordion keeps
// all video work on the capture pump thread anyway.
class VaDevice {
public:
    // `renderNode` empty: $RECORDION_RENDER_NODE, else the first render node with a VA-API encoder.
    static std::expected<std::unique_ptr<VaDevice>, std::string> open(const std::string& renderNode = {});
    ~VaDevice();
    VaDevice(const VaDevice&) = delete;
    VaDevice& operator=(const VaDevice&) = delete;

    VADisplay display() const { return display_; }
    const std::string& renderNode() const { return node_; }
    const std::string& driverName() const { return driver_; } // vaQueryVendorString
    bool isRadeonsi() const { return driver_.find("radeonsi") != std::string::npos; }
    bool canEncode(VAProfile profile) const;

    // Modifiers the GPU can import for `drmFourcc` (from EGL); empty if they can't be queried.
    std::vector<uint64_t> importModifiers(uint32_t drmFourcc) const;

    // A VA surface aliasing a DMA-BUF (no copy). VA_INVALID_SURFACE if the format or modifier
    // can't be imported. Destroy with destroySurface().
    VASurfaceID importDmaBuf(const DmaBufImage& image) const;
    // A BGRX surface the CPU can fill with upload() (shared-memory capture, synthetic frames).
    VASurfaceID createRgbSurface(Size size) const;
    bool upload(VASurfaceID surface, Size size, const uint8_t* bgrx, uint32_t stride) const;
    void destroySurface(VASurfaceID surface) const;

private:
    VaDevice() = default;

    int fd_ = -1;
    VADisplay display_ = nullptr;
    std::string node_;
    std::string driver_;
    std::vector<VAProfile> encodeProfiles_;
};

// BGRX (full-range RGB) -> NV12 / P010 (BT.709 limited range) with scaling and letterboxing, on
// the VA video processor.
class VaConverter {
public:
    ~VaConverter() { reset(); }
    bool init(const VaDevice& device, Size output);
    // Converts the top-left `content` of `input` into `output`, fitted and centred.
    bool convert(VASurfaceID input, Size content, VASurfaceID output);
    void reset();
    bool ready() const { return context_ != VA_INVALID_ID; }

private:
    VADisplay display_ = nullptr;
    VAConfigID config_ = VA_INVALID_ID;
    VAContextID context_ = VA_INVALID_ID;
    Size output_{};
};

// "VA-API error N (text)".
std::string vaErrorText(VAStatus status);

} // namespace rec
