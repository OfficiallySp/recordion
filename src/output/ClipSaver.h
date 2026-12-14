#pragma once

#include "buffer/ReplayBuffer.h"
#include "output/WallClock.h"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace rec {

struct SaveJob {
    std::shared_ptr<ReplayBuffer> buffer;
    int64_t from100ns = 0;  // QPC timeline
    int64_t to100ns = 0;
    std::filesystem::path root;
    std::string fileTemplate;
    std::string game;
    std::string type = "Replay";
    // The same instant on both clocks, to turn capture timestamps into a wall-clock file name.
    int64_t anchorQpc100ns = 0;
    WallTime anchorWall{};
};

struct SaveResult {
    std::string type = "Replay"; // or "Recording"
    bool ok = false;
    std::filesystem::path path;
    std::string game;
    std::string error;
    double seconds = 0;
    uint64_t bytes = 0;
};

// Called on the saving thread with each finished save (or recording file); the app hands it to its
// UI thread (Windows: PostMessage).
using SaveCallback = std::function<void(std::unique_ptr<SaveResult>)>;

// Writes replay clips on a background-priority thread and reports each through `onSaved`.
class ClipSaver {
public:
    explicit ClipSaver(SaveCallback onSaved);
    ~ClipSaver();
    ClipSaver(const ClipSaver&) = delete;
    ClipSaver& operator=(const ClipSaver&) = delete;

    void enqueue(SaveJob job);
    bool busy() const;

private:
    void run(std::stop_token stop);
    SaveResult save(const SaveJob& job);

    SaveCallback onSaved_;
    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::deque<SaveJob> queue_;
    bool working_ = false;
    std::jthread thread_;
};

} // namespace rec
