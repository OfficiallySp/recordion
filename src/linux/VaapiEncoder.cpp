#include "linux/VaapiEncoder.h"

#include "core/Log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace rec {
namespace {

std::string avError(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(err, buf, sizeof(buf));
    return buf;
}

// libavcodec's messages go to Recordion's log (warnings and errors only).
void avLogCallback(void* avcl, int level, const char* fmt, va_list args) {
    if (level > AV_LOG_WARNING) return;
    char line[1024];
    int prefix = 1;
    av_log_format_line2(avcl, level, fmt, args, line, sizeof(line), &prefix);
    std::string text(line);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (text.empty()) return;
    if (level <= AV_LOG_ERROR) log::error("ffmpeg: {}", text);
    else log::warn("ffmpeg: {}", text);
}

void installLogCallback() {
    static std::once_flag once;
    std::call_once(once, [] { av_log_set_callback(avLogCallback); });
}

const char* encoderName(Codec c) {
    switch (c) {
    case Codec::H264: return "h264_vaapi";
    case Codec::HEVC: return "hevc_vaapi";
    case Codec::AV1: return "av1_vaapi";
    }
    return "";
}

VAProfile vaProfile(Codec c, bool tenBit) {
    switch (c) {
    case Codec::H264: return VAProfileH264High;
    case Codec::HEVC: return tenBit ? VAProfileHEVCMain10 : VAProfileHEVCMain;
    case Codec::AV1: return VAProfileAV1Profile0; // 8 and 10 bit
    }
    return VAProfileNone;
}

// VA-API quality levels. Mesa's radeonsi reads the level as bits: 1 = use these settings,
// 2-3 = VCN preset (0 speed, 1 balanced, 2 quality, 3 high quality), 8 = pre-encode, 16 = VBAQ.
// Other drivers count levels from 1 (best) to their maximum (fastest).
int qualityLevel(const VaDevice& device, QualityPreset preset, RateControl rc) {
    if (device.isRadeonsi()) {
        switch (preset) {
        case QualityPreset::Speed: return 1 | (0 << 1);
        case QualityPreset::Balanced: return 1 | (1 << 1);
        case QualityPreset::Quality: return 1 | (2 << 1);
        case QualityPreset::MaxQuality: return 1 | (3 << 1) | 8 | (rc == RateControl::CQP ? 0 : 16);
        }
    }
    switch (preset) {
    case QualityPreset::Speed: return 7;
    case QualityPreset::Balanced: return 4;
    case QualityPreset::Quality: return 2;
    case QualityPreset::MaxQuality: return 1;
    }
    return 0;
}

} // namespace

const char* VaapiEncoder::codecLabel(Codec c) { return c == Codec::H264 ? "H.264" : c == Codec::HEVC ? "HEVC" : "AV1"; }

bool VaapiEncoder::supported(const VaDevice& device, Codec codec, bool tenBit) {
    return device.canEncode(vaProfile(codec, tenBit)) && avcodec_find_encoder_by_name(encoderName(codec)) != nullptr;
}

VaapiEncoder::~VaapiEncoder() { release(); }

void VaapiEncoder::release() {
    av_frame_free(&pending_);
    av_frame_free(&previous_);
    av_packet_free(&packet_);
    avcodec_free_context(&ctx_);
    av_buffer_unref(&frames_);
    av_buffer_unref(&device_);
}

bool VaapiEncoder::init(const VaDevice& device, const VaEncoderConfig& c, VideoPacketFn onPacket) {
    release();
    installLogCallback();
    onPacket_ = std::move(onPacket);
    flushed_ = false;
    name_ = std::string(encoderName(c.codec)) + " (" + device.driverName() + ")";

    const AVCodec* codec = avcodec_find_encoder_by_name(encoderName(c.codec));
    if (!codec) {
        log::error("encode: this FFmpeg has no {} encoder", encoderName(c.codec));
        return false;
    }
    if (!device.canEncode(vaProfile(c.codec, c.tenBit))) {
        log::error("encode: the GPU can't encode {}{}", codecLabel(c.codec), c.tenBit ? " 10-bit" : "");
        return false;
    }

    // Wrap the existing display; FFmpeg must not terminate it.
    device_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI);
    auto* hw = reinterpret_cast<AVHWDeviceContext*>(device_->data);
    static_cast<AVVAAPIDeviceContext*>(hw->hwctx)->display = device.display();
    int err = av_hwdevice_ctx_init(device_);
    if (err < 0) {
        log::error("encode: VA-API device: {}", avError(err));
        return false;
    }

    frames_ = av_hwframe_ctx_alloc(device_);
    auto* fc = reinterpret_cast<AVHWFramesContext*>(frames_->data);
    fc->format = AV_PIX_FMT_VAAPI;
    fc->sw_format = c.tenBit ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    fc->width = static_cast<int>(c.width);
    fc->height = static_cast<int>(c.height);
    fc->initial_pool_size = 0; // grows on demand
    if ((err = av_hwframe_ctx_init(frames_)) < 0) {
        log::error("encode: VA-API surfaces: {}", avError(err));
        return false;
    }

    ctx_ = avcodec_alloc_context3(codec);
    ctx_->width = static_cast<int>(c.width);
    ctx_->height = static_cast<int>(c.height);
    ctx_->pix_fmt = AV_PIX_FMT_VAAPI;
    ctx_->sw_pix_fmt = fc->sw_format;
    ctx_->hw_frames_ctx = av_buffer_ref(frames_);
    ctx_->time_base = {1, 10'000'000}; // timestamps are the shared 100 ns timeline
    ctx_->framerate = {static_cast<int>(c.fps), 1};
    ctx_->gop_size = static_cast<int>(c.gopFrames);
    ctx_->max_b_frames = 0;
    ctx_->color_primaries = AVCOL_PRI_BT709;
    ctx_->color_trc = AVCOL_TRC_BT709;
    ctx_->colorspace = AVCOL_SPC_BT709;
    ctx_->color_range = AVCOL_RANGE_MPEG;
    ctx_->chroma_sample_location = AVCHROMA_LOC_LEFT;
    ctx_->compression_level = qualityLevel(device, c.preset, c.rateControl);
    switch (c.codec) {
    case Codec::H264: ctx_->profile = AV_PROFILE_H264_HIGH; break;
    case Codec::HEVC: ctx_->profile = c.tenBit ? AV_PROFILE_HEVC_MAIN_10 : AV_PROFILE_HEVC_MAIN; break;
    case Codec::AV1: ctx_->profile = AV_PROFILE_AV1_MAIN; break;
    }

    const int64_t bitrate = int64_t{c.bitrateKbps} * 1000;
    const int64_t peak = int64_t{std::max(c.maxBitrateKbps, c.bitrateKbps)} * 1000;
    const char* rcMode = "VBR";
    if (c.rateControl == RateControl::CQP) {
        rcMode = "CQP";
        // AV1 counts quantisers 0-255; the setting uses the H.264/HEVC 0-51 scale.
        ctx_->global_quality = c.codec == Codec::AV1 ? std::clamp<int>(static_cast<int>(c.cqLevel) * 255 / 51, 1, 255)
                                                     : static_cast<int>(c.cqLevel);
        av_opt_set_int(ctx_->priv_data, "qp", ctx_->global_quality, 0); // H.264/HEVC; absent for AV1
    } else if (c.rateControl == RateControl::CBR) {
        rcMode = "CBR";
        ctx_->bit_rate = ctx_->rc_max_rate = bitrate;
        ctx_->rc_buffer_size = static_cast<int>(std::min<int64_t>(bitrate, INT32_MAX));
    } else {
        ctx_->bit_rate = bitrate;
        ctx_->rc_max_rate = peak;
        ctx_->rc_buffer_size = static_cast<int>(std::min<int64_t>(peak, INT32_MAX));
    }
    av_opt_set(ctx_->priv_data, "rc_mode", rcMode, 0);
    // One frame in flight: every frame comes out within its own tick, so when the screen stops
    // changing nothing is left waiting inside the encoder (a save would otherwise wait for it).
    av_opt_set_int(ctx_->priv_data, "async_depth", 1, 0);
    av_opt_set_int(ctx_->priv_data, "aud", 0, 0);
    if (c.codec == Codec::H264) av_opt_set_int(ctx_->priv_data, "sei", 0, 0); // no encoder banner SEI

    if ((err = avcodec_open2(ctx_, codec, nullptr)) < 0) {
        log::error("encode: opening {} failed: {}", encoderName(c.codec), avError(err));
        return false;
    }
    packet_ = av_packet_alloc();
    return true;
}

VASurfaceID VaapiEncoder::acquireSurface() {
    if (!ctx_) return VA_INVALID_SURFACE;
    if (!pending_) {
        pending_ = av_frame_alloc();
        const int err = av_hwframe_get_buffer(frames_, pending_, 0);
        if (err < 0) {
            log::error("encode: no free surface: {}", avError(err));
            av_frame_free(&pending_);
            return VA_INVALID_SURFACE;
        }
    }
    return static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(pending_->data[3]));
}

bool VaapiEncoder::send(AVFrame* frame) {
    for (int attempt = 0; attempt < 100; ++attempt) {
        const int err = avcodec_send_frame(ctx_, frame);
        if (err == 0) return true;
        if (err != AVERROR(EAGAIN)) {
            log::error("encode: {}", avError(err));
            return false;
        }
        // The encoder's queue is full: collect finished packets (blocking on the oldest) first.
        const int r = avcodec_receive_packet(ctx_, packet_);
        if (r == 0) {
            onPacket_({packet_->data, static_cast<size_t>(packet_->size)}, packet_->pts,
                      (packet_->flags & AV_PKT_FLAG_KEY) != 0);
            av_packet_unref(packet_);
        } else if (r != AVERROR(EAGAIN)) {
            log::error("encode: {}", avError(r));
            return false;
        }
    }
    return false;
}

bool VaapiEncoder::encode(int64_t pts100ns, bool keyframe) {
    if (!ctx_ || !pending_ || flushed_) return false;
    pending_->pts = pts100ns;
    pending_->pict_type = keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE; // I forces an IDR
    const bool ok = send(pending_);
    av_frame_free(&previous_);
    previous_ = pending_; // our reference keeps the surface out of the pool for repeats
    pending_ = nullptr;
    return ok;
}

bool VaapiEncoder::encodeRepeat(int64_t pts100ns, bool keyframe) {
    if (!ctx_ || !previous_ || flushed_) return false;
    AVFrame* again = av_frame_clone(previous_);
    if (!again) return false;
    again->pts = pts100ns;
    again->pict_type = keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    const bool ok = send(again);
    av_frame_free(&again);
    return ok;
}

void VaapiEncoder::drain() {
    if (!ctx_) return;
    // With one frame in flight, this waits for the frame just submitted (a few ms of GPU time).
    while (avcodec_receive_packet(ctx_, packet_) == 0) {
        onPacket_({packet_->data, static_cast<size_t>(packet_->size)}, packet_->pts,
                  (packet_->flags & AV_PKT_FLAG_KEY) != 0);
        av_packet_unref(packet_);
    }
}

void VaapiEncoder::flush() {
    if (!ctx_ || flushed_) return;
    flushed_ = true;
    avcodec_send_frame(ctx_, nullptr);
    while (avcodec_receive_packet(ctx_, packet_) == 0) {
        onPacket_({packet_->data, static_cast<size_t>(packet_->size)}, packet_->pts,
                  (packet_->flags & AV_PKT_FLAG_KEY) != 0);
        av_packet_unref(packet_);
    }
}

} // namespace rec
