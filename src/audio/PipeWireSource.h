#pragma once

#include "audio/AudioRing.h"
#include "audio/AudioTimeline.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct pw_thread_loop;
struct pw_context;
struct pw_core;
struct pw_stream;

namespace rec {

// pw_init(), once per process (audio and screen capture both use PipeWire).
void ensurePipeWireInit();

// One PipeWire capture stream (48 kHz float stereo) placed on the shared timeline: the Linux
// counterpart of WasapiSource, with the same interface for AudioPipeline.
class PipeWireSource {
public:
    enum class Kind {
        SystemLoopback,  // everything playing on the default output device
        ProcessLoopback, // only this process tree (the game)
        Microphone,
    };

    PipeWireSource();
    ~PipeWireSource();
    PipeWireSource(const PipeWireSource&) = delete;
    PipeWireSource& operator=(const PipeWireSource&) = delete;

    // `pid` for ProcessLoopback; `deviceId` (a node name; empty = default) for Microphone.
    bool start(Kind kind, uint32_t pid = 0, const std::string& deviceId = {});
    void stop();

    // Moves everything captured since the last call into `ring`. Returns false if the stream was
    // lost (device gone, PipeWire restarted).
    bool read(const AudioTimeline& timeline, AudioRing& ring);
    Kind kind() const { return kind_; }

    struct Chunk {
        int64_t start100ns; // capture time of the chunk's first frame
        size_t frames;
        bool silent;        // no samples stored: silence
    };
    struct Shared; // state the PipeWire thread fills

private:
    Kind kind_ = Kind::SystemLoopback;
    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    std::unique_ptr<Shared> shared_;
    std::unique_ptr<struct PipeWireSourceHooks> hooks_;
    std::vector<float> samples_; // swapped with the PipeWire thread's buffer on each read
    std::vector<Chunk> chunks_;
    bool havePosition_ = false;
    int64_t nextPos_ = 0;
};

} // namespace rec
