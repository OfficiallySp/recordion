#pragma once

#include "core/Settings.h"
#include "linux/VaDevice.h"

#include <va/va.h>

#include <cstdint>
#include <functional>
#include <span>
#include <string>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace rec {

struct VaEncoderConfig {
    Codec codec = Codec::HEVC;
    bool tenBit = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    RateControl rateControl = RateControl::VBR;
    uint32_t bitrateKbps = 50'000;
    uint32_t maxBitrateKbps = 75'000;
    uint32_t cqLevel = 23; // H.264/HEVC QP scale (0-51); mapped for AV1
    uint32_t gopFrames = 120;
    QualityPreset preset = QualityPreset::Balanced;
};

// Annex-B (H.264/HEVC) or low-overhead OBUs (AV1), timestamped on the shared timeline.
using VideoPacketFn = std::function<void(std::span<const uint8_t> data, int64_t pts100ns, bool keyframe)>;

// Hardware encoding through libavcodec's VA-API encoders (h264_vaapi, hevc_vaapi, av1_vaapi) on
// Recordion's own VA display. Input surfaces are NV12/P010 from the encoder's pool, filled by the
// VA video processor: frames never leave the GPU.
class VaapiEncoder {
public:
    VaapiEncoder() = default;
    ~VaapiEncoder();
    VaapiEncoder(const VaapiEncoder&) = delete;
    VaapiEncoder& operator=(const VaapiEncoder&) = delete;

    // Whether this GPU's driver can encode `codec` (8-bit, or 10-bit if asked).
    static bool supported(const VaDevice& device, Codec codec, bool tenBit);
    static const char* codecLabel(Codec codec);

    bool init(const VaDevice& device, const VaEncoderConfig& config, VideoPacketFn onPacket);
    // A free input surface to convert the next frame into, or VA_INVALID_SURFACE.
    VASurfaceID acquireSurface();
    // Encodes the surface from acquireSurface(); afterwards it is also "the previous frame".
    bool encode(int64_t pts100ns, bool keyframe);
    // Encodes the previous frame again (unchanged screen: a repeat, or a keyframe when one is due).
    bool encodeRepeat(int64_t pts100ns, bool keyframe);
    bool hasPrevious() const { return previous_ != nullptr; }
    // Delivers every packet that is ready.
    void drain();
    // End of stream: delivers everything still in flight.
    void flush();

    const std::string& name() const { return name_; }

private:
    bool send(AVFrame* frame);
    void release();

    AVBufferRef* device_ = nullptr;
    AVBufferRef* frames_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame* pending_ = nullptr;  // acquired, not yet encoded
    AVFrame* previous_ = nullptr; // the last frame encoded (a reference keeps its surface)
    AVPacket* packet_ = nullptr;
    VideoPacketFn onPacket_;
    std::string name_;
    bool flushed_ = false;
};

} // namespace rec
