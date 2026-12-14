#pragma once

#include "buffer/ReplayBuffer.h"
#include "output/ClipSaver.h"
#include "output/WallClock.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace rec {

struct RecordJob {
    std::shared_ptr<ReplayBuffer> buffer;
    int64_t from100ns = 0; // start at the keyframe at or before this time (pre-roll)
    std::filesystem::path root;
    std::string fileTemplate;
    std::string game;
    int64_t anchorQpc100ns = 0; // the same instant on both clocks, for wall-clock file names
    WallTime anchorWall{};
};

// Streams a recording from the replay buffer into a hybrid MP4 (see Mp4FragmentedWriter) on a
// background-priority thread. Each finished file is reported through `onSaved` as a SaveResult
// of type "Recording".
class Recorder {
public:
    explicit Recorder(SaveCallback onSaved);
    ~Recorder();
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    bool start(RecordJob job);
    // Finishes with everything captured up to `at100ns` (QPC timeline); returns immediately.
    void stop(int64_t at100ns);
    bool active() const { return active_.load(std::memory_order_acquire); }
    double seconds() const { return seconds_.load(std::memory_order_relaxed); }

private:
    void run();
    void post(SaveResult result);
    bool waitForStop(std::chrono::milliseconds timeout); // true once stop() was called

    SaveCallback onSaved_;
    RecordJob job_;
    std::thread thread_;
    std::mutex stopMutex_;
    std::condition_variable stopCv_;
    bool stopRequested_ = false;
    std::atomic<int64_t> stopAt_{INT64_MAX};
    std::atomic<bool> active_{false};
    std::atomic<double> seconds_{0};
};

} // namespace rec
