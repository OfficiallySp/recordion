#include "audio/PipeWireSource.h"

#include "core/Log.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace rec {
namespace {

constexpr int64_t kResyncFrames = 960; // >20 ms off: jump (gap, discontinuity)
constexpr int64_t kNudgeFrames = 48;   // >1 ms off: drift, correct one sample at a time
constexpr size_t kMaxQueuedFrames = AudioTimeline::kRate * 2; // the audio thread stalled: drop

const char* kindName(PipeWireSource::Kind k) {
    switch (k) {
    case PipeWireSource::Kind::SystemLoopback: return "system audio";
    case PipeWireSource::Kind::ProcessLoopback: return "game audio";
    case PipeWireSource::Kind::Microphone: return "microphone";
    }
    return "?";
}

} // namespace

void ensurePipeWireInit() {
    static std::once_flag once;
    std::call_once(once, [] { pw_init(nullptr, nullptr); });
}

// Filled on the PipeWire thread, emptied by read() on the audio thread.
struct PipeWireSource::Shared {
    std::mutex mutex;
    std::vector<float> samples;
    std::vector<Chunk> chunks;
    size_t queuedFrames = 0;
    std::atomic<bool> lost{false};
    std::atomic<bool> streaming{false};
    pw_stream* stream = nullptr;
};

struct PipeWireSourceHooks {
    spa_hook streamListener{};
};

namespace {

void onProcess(void* data) {
    auto* s = static_cast<PipeWireSource::Shared*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(s->stream);
    if (!b) return;
    const spa_buffer* buf = b->buffer;
    if (buf->n_datas > 0 && buf->datas[0].chunk) {
        const spa_data& d = buf->datas[0];
        const uint32_t offset = std::min(d.chunk->offset, d.maxsize);
        const uint32_t size = std::min(d.chunk->size, d.maxsize - offset);
        const size_t frames = size / (sizeof(float) * 2);
        if (frames > 0) {
            pw_time t{};
            pw_stream_get_time_n(s->stream, &t, sizeof(t));
            // t.now: this graph cycle (CLOCK_MONOTONIC, ns). The buffer's audio ends `delay` before
            // it (capture and processing latency on the way here).
            int64_t delayNs = 0;
            if (t.rate.denom) delayNs = t.delay * 1'000'000'000LL * t.rate.num / t.rate.denom;
            const int64_t end100ns = (t.now - delayNs) / 100;
            const int64_t start100ns = end100ns - static_cast<int64_t>(frames) * 10'000'000 / AudioTimeline::kRate;
            const bool silent = !d.data || (d.chunk->flags & SPA_CHUNK_FLAG_EMPTY);
            std::scoped_lock lock(s->mutex);
            if (s->queuedFrames + frames <= kMaxQueuedFrames) {
                s->chunks.push_back({start100ns, frames, silent});
                if (!silent) {
                    const auto* f = reinterpret_cast<const float*>(static_cast<const uint8_t*>(d.data) + offset);
                    s->samples.insert(s->samples.end(), f, f + frames * 2);
                }
                s->queuedFrames += frames;
            }
        }
    }
    pw_stream_queue_buffer(s->stream, b);
}

void onStateChanged(void* data, pw_stream_state, pw_stream_state state, const char* error) {
    auto* s = static_cast<PipeWireSource::Shared*>(data);
    if (state == PW_STREAM_STATE_STREAMING) s->streaming = true;
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
        if (error) log::warn("audio: stream ended: {}", error);
        s->lost = true;
    }
}

const pw_stream_events kStreamEvents = [] {
    pw_stream_events e{};
    e.version = PW_VERSION_STREAM_EVENTS;
    e.state_changed = onStateChanged;
    e.process = onProcess;
    return e;
}();

} // namespace

PipeWireSource::PipeWireSource() = default;
PipeWireSource::~PipeWireSource() { stop(); }

bool PipeWireSource::start(Kind kind, uint32_t pid, const std::string& deviceId) {
    stop();
    kind_ = kind;
    if (kind == Kind::ProcessLoopback) {
        // Per-application capture isn't implemented yet; AudioPipeline falls back to system audio.
        log::info("audio: game-only audio isn't available on Linux yet (pid {}); capturing system audio", pid);
        return false;
    }
    ensurePipeWireInit();
    shared_ = std::make_unique<Shared>();
    hooks_ = std::make_unique<PipeWireSourceHooks>();
    havePosition_ = false;

    loop_ = pw_thread_loop_new("recordion-audio", nullptr);
    if (!loop_ || pw_thread_loop_start(loop_) != 0) {
        log::warn("audio: cannot start a PipeWire loop");
        stop();
        return false;
    }
    pw_thread_loop_lock(loop_);
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    core_ = context_ ? pw_context_connect(context_, nullptr, 0) : nullptr;
    bool ok = core_ != nullptr;
    if (ok) {
        pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                 PW_KEY_MEDIA_ROLE, "Production", PW_KEY_APP_NAME, "Recordion",
                                                 PW_KEY_NODE_NAME,
                                                 kind == Kind::Microphone ? "recordion-mic" : "recordion-system",
                                                 PW_KEY_NODE_DESCRIPTION,
                                                 kind == Kind::Microphone ? "Recordion (microphone)"
                                                                          : "Recordion (system audio)",
                                                 nullptr);
        // The monitor of the default output; PipeWire follows the default device by itself.
        if (kind == Kind::SystemLoopback) pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
        if (kind == Kind::Microphone && !deviceId.empty()) pw_properties_set(props, PW_KEY_TARGET_OBJECT, deviceId.c_str());
        pw_properties_set(props, PW_KEY_NODE_LATENCY, "1024/48000"); // ~21 ms cycles are plenty
        stream_ = pw_stream_new(core_, "Recordion", props);
        shared_->stream = stream_;
        ok = stream_ != nullptr;
    }
    if (ok) {
        pw_stream_add_listener(stream_, &hooks_->streamListener, &kStreamEvents, shared_.get());
        uint8_t buffer[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = AudioTimeline::kRate;
        info.channels = 2;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        ok = pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                               static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                            PW_STREAM_FLAG_RT_PROCESS),
                               params, 1) == 0;
    }
    pw_thread_loop_unlock(loop_);
    if (!ok) {
        log::warn("audio: {} unavailable (is PipeWire running?)", kindName(kind));
        stop();
        return false;
    }
    log::info("audio: capturing {}", kindName(kind));
    return true;
}

void PipeWireSource::stop() {
    if (loop_) pw_thread_loop_lock(loop_);
    if (stream_) pw_stream_destroy(stream_);
    stream_ = nullptr;
    if (core_) pw_core_disconnect(core_);
    core_ = nullptr;
    if (context_) pw_context_destroy(context_);
    context_ = nullptr;
    if (loop_) {
        pw_thread_loop_unlock(loop_);
        pw_thread_loop_stop(loop_);
        pw_thread_loop_destroy(loop_);
    }
    loop_ = nullptr;
    hooks_.reset();
    shared_.reset();
}

bool PipeWireSource::read(const AudioTimeline& timeline, AudioRing& ring) {
    if (!shared_) return false;
    if (shared_->lost) return false;
    samples_.clear();
    chunks_.clear();
    {
        std::scoped_lock lock(shared_->mutex);
        std::swap(samples_, shared_->samples);
        std::swap(chunks_, shared_->chunks);
        shared_->queuedFrames = 0;
    }
    const float* next = samples_.data();
    for (const Chunk& c : chunks_) {
        const int64_t measured = timeline.toSample(c.start100ns);
        int64_t pos = measured;
        if (havePosition_) {
            const int64_t error = measured - nextPos_;
            if (std::llabs(error) <= kResyncFrames) {
                // Contiguous: ignore timestamp jitter, but follow slow clock drift a sample at a time.
                pos = nextPos_ + (error > kNudgeFrames ? 1 : error < -kNudgeFrames ? -1 : 0);
            }
            // else: a real gap (the output went idle) or a stall: resync.
        }
        const float* samples = c.silent ? nullptr : next;
        if (!c.silent) next += c.frames * 2;
        size_t count = c.frames;
        if (pos < 0) { // captured before the session's timeline began
            const size_t skip = std::min<size_t>(count, static_cast<size_t>(-pos));
            if (samples) samples += skip * 2;
            count -= skip;
            pos += static_cast<int64_t>(skip);
        }
        ring.write(pos, samples, count);
        nextPos_ = pos + static_cast<int64_t>(count);
        havePosition_ = true;
    }
    return true;
}

} // namespace rec
