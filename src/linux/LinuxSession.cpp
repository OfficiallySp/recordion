#include "linux/LinuxSession.h"

#include "core/Clock.h"
#include "core/FrameTimer.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/ThreadQos.h"
#include "linux/PortalCapture.h"
#include "linux/SyntheticSource.h"
#include "mux/Bitstream.h"
#include "output/ClipSaver.h"
#include "output/Recorder.h"
#include "output/WallClock.h"

#include <algorithm>

namespace rec {
namespace {

constexpr uint32_t kMaxConsecutiveErrors = 30;

} // namespace

// Turns encoder output into sample-format packets in the replay buffer (one per encoder
// configuration: a resolution change starts the next segment).
class LinuxSession::Segment {
public:
    Segment(ReplayBuffer& buffer, Codec codec, uint32_t segment, uint32_t fps, std::vector<Mp4AudioTrack> audio,
            std::atomic<uint64_t>& encoded)
        : buffer_(buffer), codec_(codec), segment_(segment), fps_(fps), audio_(std::move(audio)), encoded_(encoded) {
        scratch_.reserve(1 << 20);
    }

    void onPacket(std::span<const uint8_t> data, int64_t pts, bool keyframe) {
        if (!configured_) {
            if (!keyframe) return; // nothing before the first keyframe is decodable
            const auto info = bitstream::parseVideoConfig(codec_, data);
            if (!info) {
                log::error("session: no parameter sets in the first keyframe");
                return;
            }
            auto segment = std::make_shared<SegmentInfo>();
            segment->video = {codec_, info->width, info->height, fps_, 1, info->configRecord};
            segment->audio = audio_;
            buffer_.setSegmentInfo(segment_, std::move(segment));
            configured_ = true;
        }
        scratch_.clear();
        bitstream::appendSample(codec_, data, scratch_);
        buffer_.append(kVideoTrack, pts, keyframe, segment_, scratch_);
        encoded_.fetch_add(1, std::memory_order_relaxed);
    }

private:
    ReplayBuffer& buffer_;
    Codec codec_;
    uint32_t segment_;
    uint32_t fps_;
    std::vector<Mp4AudioTrack> audio_;
    std::atomic<uint64_t>& encoded_;
    bool configured_ = false;
    std::vector<uint8_t> scratch_;
};

LinuxSession::LinuxSession(LinuxSessionConfig config)
    : config_(std::move(config)), buffer_(std::make_shared<ReplayBuffer>()) {}

LinuxSession::~LinuxSession() { stop(); }

bool LinuxSession::prepare() {
    const auto& s = config_.settings;
    ReplayBuffer::Options o;
    o.capacityBytes = replayBufferBytes(s.replay.seconds, s.video.gopSeconds,
                                        std::max(s.video.maxBitrateKbps, s.video.bitrateKbps), s.audio.bitrateKbps * 3);
    o.maxDuration100ns = clock::secondsTo100ns(s.replay.seconds + s.video.gopSeconds + 1.0);
    o.storage = s.replay.storage;
    o.diskDirectory = paths::logDir().parent_path() / "buffer";
    if (!buffer_->init(o)) return false;

    // Audio first: its tracks are part of every segment's description.
    AudioConfig ac;
    ac.captureSystem = s.audio.captureSystem;
    ac.gamePid = config_.processId;
    ac.gameAudioOnly = s.audio.gameAudioOnly;
    ac.captureMic = s.audio.captureMic;
    ac.micDeviceId = s.audio.micDeviceId;
    ac.separateTracks = s.audio.separateTracks;
    ac.kbps = s.audio.bitrateKbps;
    ac.gameLabel = config_.processId ? "Game" : "Desktop";
    audioTracks_.clear();
    if ((ac.captureSystem || ac.captureMic) &&
        audio_.start(ac, [this](uint8_t track, int64_t pts, std::span<const uint8_t> frame) {
            buffer_->append(track, pts, true, currentSegment_.load(std::memory_order_relaxed), frame);
        })) {
        audioTracks_ = audio_.tracks();
    } else if (ac.captureSystem || ac.captureMic) {
        log::warn("session: no audio available; recording video only");
    }
    return true;
}

void LinuxSession::startAsync() {
    if (thread_.joinable()) return;
    stopEvent_.reset();
    startDone_.reset();
    if (!prepare()) {
        startDone_.set();
        emit(SessionEvent::StartFailed);
        return;
    }
    thread_ = std::thread([this] { run(); });
}

bool LinuxSession::start() {
    startAsync();
    if (!thread_.joinable()) return false;
    startDone_.wait();
    if (!startOk_) stop();
    return startOk_;
}

void LinuxSession::stop() {
    stopEvent_.set();
    if (thread_.joinable()) thread_.join();
    audio_.stop();
    running_ = false;
}

void LinuxSession::fail(const char* what) {
    log::error("session \"{}\": {}", config_.name, what);
    stopEvent_.set();
    emit(SessionEvent::Failed);
}

bool LinuxSession::initPipeline() {
    auto setError = [this](std::string e) {
        std::scoped_lock lock(encoderNameMutex_);
        startError_ = std::move(e);
    };
    auto va = VaDevice::open();
    if (!va) {
        log::error("session: {}", va.error());
        setError("No GPU with a VA-API video encoder was found.");
        return false;
    }
    va_ = std::move(*va);
    const auto& v = config_.settings.video;
    if (!VaapiEncoder::supported(*va_, v.codec, v.tenBit && v.codec != Codec::H264)) {
        log::error("session: {} can't encode {}{}", va_->driverName(), VaapiEncoder::codecLabel(v.codec),
                   v.tenBit ? " 10-bit" : "");
        setError(std::format("This GPU can't encode {}{}. Pick another codec in the settings.",
                             VaapiEncoder::codecLabel(v.codec), v.tenBit ? " 10-bit" : ""));
        return false;
    }
    if (config_.synthetic) {
        source_ = std::make_unique<SyntheticSource>(*va_, config_.syntheticSize);
    } else {
        PortalCaptureOptions po;
        po.cursor = config_.settings.capture.captureCursor;
        po.cancelFd = stopEvent_.fd();
        source_ = std::make_unique<PortalCapture>(*va_, po);
    }
    if (source_->start()) return true;
    setError(source_->error());
    return false;
}

bool LinuxSession::configureEncoder(Size captureSize) {
    const auto& s = config_.settings;
    if (encoder_) encoder_->flush(); // finish the old segment
    encoder_.reset();
    converter_.reset();

    outputSize_ = scaledOutputSize(captureSize, s.video.outputHeight);
    const VaEncoderConfig ec{.codec = s.video.codec,
                             .tenBit = s.video.tenBit && s.video.codec != Codec::H264,
                             .width = outputSize_.width,
                             .height = outputSize_.height,
                             .fps = s.video.fps,
                             .rateControl = s.video.rateControl,
                             .bitrateKbps = s.video.bitrateKbps,
                             .maxBitrateKbps = s.video.maxBitrateKbps,
                             .cqLevel = s.video.cqLevel,
                             // tick() forces keyframes by the clock; the encoder's own interval is
                             // only a backstop (in frames, it would stretch when frames are skipped).
                             .gopFrames = s.video.fps * std::max(1u, s.video.gopSeconds) * 4,
                             .preset = s.video.preset};

    ++segment_;
    currentSegment_ = segment_;
    segmentWriter_ = std::make_unique<Segment>(*buffer_, s.video.codec, segment_, s.video.fps, audioTracks_, framesEncoded_);
    auto enc = std::make_unique<VaapiEncoder>();
    Segment* writer = segmentWriter_.get();
    if (!enc->init(*va_, ec, [writer](std::span<const uint8_t> data, int64_t pts, bool key) { writer->onPacket(data, pts, key); }))
        return false;
    if (!converter_.init(*va_, outputSize_)) return false;
    encoder_ = std::move(enc);

    captureSize_ = captureSize;
    forceKeyframe_ = true;
    // Half a tick early, so timer rounding never pushes a keyframe to the following tick.
    keyframeInterval100ns_ = clock::secondsTo100ns(std::max(1u, s.video.gopSeconds)) -
                             clock::kTicksPerSecond / (2 * static_cast<int64_t>(s.video.fps));
    framesSubmitted_ = framesEncoded_.load(std::memory_order_relaxed); // the old encoder has been flushed
    statsWidth_ = outputSize_.width;
    statsHeight_ = outputSize_.height;
    {
        std::scoped_lock lock(encoderNameMutex_);
        encoderName_ = encoder_->name();
    }
    log::info("session \"{}\": {} {}x{} -> {}x{} via {}", config_.name, VaapiEncoder::codecLabel(s.video.codec),
              captureSize.width, captureSize.height, outputSize_.width, outputSize_.height, encoder_->name());
    return true;
}

void LinuxSession::tick(int64_t pts) {
    auto frame = source_->acquireLatest();
    bool ok = true;
    bool submitted = false;
    if (frame) {
        framesCaptured_.fetch_add(1, std::memory_order_relaxed);
        if (!encoder_ || frame->content != captureSize_) {
            if (!configureEncoder(frame->content)) {
                fail("could not configure the encoder");
                return;
            }
        }
    }
    // Keyframes follow the clock, so the replay buffer always holds one per gopSeconds however
    // many unchanged frames were skipped.
    const bool keyframe = forceKeyframe_ || pts - lastKeyframePts_ >= keyframeInterval100ns_;
    if (frame) {
        const VASurfaceID target = encoder_->acquireSurface();
        if (target == VA_INVALID_SURFACE) {
            droppedBusy_.fetch_add(1, std::memory_order_relaxed);
        } else {
            ok = converter_.convert(frame->surface, frame->content, target) && encoder_->encode(pts, keyframe);
            submitted = true;
        }
    } else if (encoder_ && encoder_->hasPrevious()) {
        if (keyframe || config_.settings.video.constantFrameRate) {
            // Nothing changed on screen: encode the previous picture again, as a keyframe when one
            // is due, or as a repeat to keep a constant frame rate.
            if (!keyframe) duplicates_.fetch_add(1, std::memory_order_relaxed);
            ok = encoder_->encodeRepeat(pts, keyframe);
            submitted = true;
        } else {
            // Variable frame rate: a repeat costs the encoder as much as a new frame, so skip it.
            unchanged_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    if (submitted && ok) {
        ++framesSubmitted_;
        if (keyframe) {
            forceKeyframe_ = false;
            lastKeyframePts_ = pts;
        }
    }
    if (!ok) {
        encodeErrors_.fetch_add(1, std::memory_order_relaxed);
        if (++consecutiveErrors_ >= kMaxConsecutiveErrors) {
            fail("the encoder keeps failing (GPU reset or driver update?)");
            return;
        }
    } else {
        consecutiveErrors_ = 0;
    }
    if (encoder_) encoder_->drain();
    // Once everything submitted has come out, an unchanged tick means the video is complete up to
    // now; saves then needn't wait for a frame that isn't coming.
    if (!submitted && encoder_ && framesSubmitted_ == framesEncoded_.load(std::memory_order_relaxed))
        buffer_->advanceVideoClock(pts);
}

void LinuxSession::run() {
    qos::setThreadName(L"capture pump");
    startOk_ = initPipeline();
    running_ = startOk_.load();
    startDone_.set();
    emit(startOk_ ? SessionEvent::Started : SessionEvent::StartFailed);
    if (!startOk_) {
        if (source_) source_->stop();
        source_.reset();
        va_.reset();
        return;
    }

    FrameTimer timer(config_.settings.video.fps);
    while (timer.waitNext(stopEvent_.fd()) && !source_->targetLost()) tick(timer.tickTime100ns());
    const bool lost = source_->targetLost() && !stopEvent_.isSet();
    if (lost) log::info("session \"{}\": capture target closed", config_.name);

    if (encoder_) encoder_->flush();
    encoder_.reset();
    segmentWriter_.reset();
    converter_.reset();
    source_->stop();
    source_.reset();
    va_.reset();
    running_ = false;
    if (lost) emit(SessionEvent::Ended);
}

void LinuxSession::saveReplay(ClipSaver& saver, uint32_t seconds) const {
    SaveJob job;
    job.buffer = buffer_;
    job.anchorQpc100ns = clock::now100ns();
    job.anchorWall = wallclock::now();
    job.to100ns = job.anchorQpc100ns;
    job.from100ns = job.anchorQpc100ns - clock::secondsTo100ns(seconds);
    job.root = config_.settings.outputRoot();
    job.fileTemplate = config_.settings.output.fileTemplate;
    job.game = config_.name;
    job.type = "Replay";
    saver.enqueue(std::move(job));
}

bool LinuxSession::startRecording(Recorder& recorder, uint32_t prerollSeconds) const {
    RecordJob job;
    job.buffer = buffer_;
    job.anchorQpc100ns = clock::now100ns();
    job.anchorWall = wallclock::now();
    job.from100ns = job.anchorQpc100ns - clock::secondsTo100ns(prerollSeconds);
    job.root = config_.settings.outputRoot();
    job.fileTemplate = config_.settings.output.fileTemplate;
    job.game = config_.name;
    return recorder.start(std::move(job));
}

SessionStats LinuxSession::stats() const {
    SessionStats s;
    s.framesCaptured = framesCaptured_.load(std::memory_order_relaxed);
    s.framesEncoded = framesEncoded_.load(std::memory_order_relaxed);
    s.duplicates = duplicates_.load(std::memory_order_relaxed);
    s.unchanged = unchanged_.load(std::memory_order_relaxed);
    s.droppedBusy = droppedBusy_.load(std::memory_order_relaxed);
    s.encodeErrors = encodeErrors_.load(std::memory_order_relaxed);
    s.audioTracks = audioTracks_.size();
    s.outputSize = {statsWidth_.load(std::memory_order_relaxed), statsHeight_.load(std::memory_order_relaxed)};
    {
        std::scoped_lock lock(encoderNameMutex_);
        s.encoder = encoderName_;
    }
    s.buffer = buffer_->stats();
    return s;
}

} // namespace rec
