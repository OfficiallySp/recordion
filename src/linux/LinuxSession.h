#pragma once

#include "audio/AudioPipeline.h"
#include "buffer/ReplayBuffer.h"
#include "core/Event.h"
#include "core/Settings.h"
#include "gpu/Size.h"
#include "linux/VaDevice.h"
#include "linux/VaapiEncoder.h"
#include "linux/VideoSource.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace rec {

class ClipSaver;
class Recorder;

enum class SessionEvent {
    Started,     // capture and the encoder are running
    StartFailed, // couldn't start (no encoder, screen sharing refused...); see the log
    Failed,      // a fatal error after starting; the session has stopped
    Ended,       // the captured screen went away (or the user stopped sharing it)
};

struct LinuxSessionConfig {
    std::string name = "Desktop"; // game name; used for the output folder and file names
    uint32_t processId = 0;       // the game's process (game-only audio); 0 for the desktop
    Settings settings;            // snapshot taken when the session starts
    bool synthetic = false;       // render test frames instead of capturing (benchmarks/tests)
    Size syntheticSize{1920, 1080};
    // Called on the session's threads; hand it to the UI thread.
    std::function<void(SessionEvent)> onEvent;
};

struct SessionStats {
    uint64_t framesCaptured = 0;
    uint64_t framesEncoded = 0;
    uint64_t duplicates = 0; // repeats encoded for constant frame rate
    uint64_t unchanged = 0;  // ticks with nothing new on screen that cost the encoder nothing
    uint64_t droppedBusy = 0;
    uint64_t encodeErrors = 0;
    size_t audioTracks = 0;
    Size outputSize{};
    std::string encoder;
    ReplayBuffer::Stats buffer;
};

// One capture target (the screen shared through the desktop portal) encoded continuously into a
// replay buffer: the Linux counterpart of CaptureSession. All GPU and encoder work happens on the
// session's pump thread.
class LinuxSession {
public:
    explicit LinuxSession(LinuxSessionConfig config);
    ~LinuxSession();
    LinuxSession(const LinuxSession&) = delete;
    LinuxSession& operator=(const LinuxSession&) = delete;

    // Starts the pump thread and waits until capture and the encoder run (or failed). The first
    // time, the desktop asks the user which screen to share, so this can take a while.
    bool start();
    // Like start(), without waiting: onEvent reports Started or StartFailed.
    void startAsync();
    void stop();
    bool running() const { return running_.load(std::memory_order_acquire); }
    bool starting() const { return thread_.joinable() && !startDone_.isSet(); }

    // Queues a save of the last `seconds` up to now.
    void saveReplay(ClipSaver& saver, uint32_t seconds) const;
    // Starts recording from the keyframe at or before `prerollSeconds` ago.
    bool startRecording(Recorder& recorder, uint32_t prerollSeconds) const;

    SessionStats stats() const;
    // Why the start failed, for the user; empty if it didn't (or see the log).
    std::string startError() const {
        std::scoped_lock lock(encoderNameMutex_);
        return startError_;
    }
    const LinuxSessionConfig& config() const { return config_; }

private:
    class Segment;

    bool prepare(); // buffer + audio, on the caller's thread
    void run();
    bool initPipeline();
    bool configureEncoder(Size captureSize);
    void tick(int64_t pts);
    void fail(const char* what);
    void emit(SessionEvent e) const {
        if (config_.onEvent) config_.onEvent(e);
    }

    LinuxSessionConfig config_;
    std::shared_ptr<ReplayBuffer> buffer_;
    AudioPipeline audio_;
    std::vector<Mp4AudioTrack> audioTracks_;
    std::atomic<uint32_t> currentSegment_{0}; // read by the audio thread
    std::thread thread_;
    Event stopEvent_;
    Event startDone_;
    std::atomic<bool> running_{false};
    std::atomic<bool> startOk_{false};

    // Pump-thread state.
    std::unique_ptr<VaDevice> va_;
    std::unique_ptr<IVideoSource> source_;
    std::unique_ptr<VaapiEncoder> encoder_;
    std::unique_ptr<Segment> segmentWriter_;
    VaConverter converter_;
    Size captureSize_{};
    Size outputSize_{};
    uint32_t segment_ = 0;
    bool forceKeyframe_ = true;
    int64_t keyframeInterval100ns_ = 0;
    int64_t lastKeyframePts_ = 0;
    uint64_t framesSubmitted_ = 0;
    uint32_t consecutiveErrors_ = 0;

    std::atomic<uint64_t> framesCaptured_{0}, framesEncoded_{0}, duplicates_{0}, unchanged_{0}, droppedBusy_{0},
        encodeErrors_{0};
    std::atomic<uint32_t> statsWidth_{0}, statsHeight_{0};
    mutable std::mutex encoderNameMutex_;
    std::string encoderName_;
    std::string startError_; // guarded by encoderNameMutex_
};

} // namespace rec
