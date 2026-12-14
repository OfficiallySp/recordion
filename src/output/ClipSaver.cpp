#include "output/ClipSaver.h"

#include "core/Clock.h"
#include "core/Log.h"
#include "core/ThreadQos.h"
#include "core/Utf.h"
#include "mux/Mp4Writer.h"
#include "output/AsyncFileWriter.h"
#include "output/FileNaming.h"
#include "output/WallClock.h"

#include <algorithm>
#include <chrono>

namespace rec {
namespace {

// In-flight video frames take a frame or two to come out of the encoder; audio is mixed ~100 ms
// behind real time.
constexpr int64_t kWaitForEncoders100ns = 4'000'000;
// Two AAC frames before the first video frame: the decoder needs one to warm up.
constexpr int64_t kAudioPreroll100ns = 2 * 1024 * 10'000'000LL / 48000;

} // namespace

ClipSaver::ClipSaver(SaveCallback onSaved)
    : onSaved_(std::move(onSaved)), thread_([this](std::stop_token st) { run(st); }) {}

ClipSaver::~ClipSaver() {
    thread_.request_stop();
    cv_.notify_all();
}

void ClipSaver::enqueue(SaveJob job) {
    {
        std::scoped_lock lock(mutex_);
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
}

bool ClipSaver::busy() const {
    std::scoped_lock lock(mutex_);
    return working_ || !queue_.empty();
}

void ClipSaver::run(std::stop_token stop) {
    qos::setThreadName(L"clip saver");
    qos::BackgroundModeScope background; // low I/O and memory priority: the game comes first
    for (;;) {
        SaveJob job;
        {
            std::unique_lock lock(mutex_);
            if (!cv_.wait(lock, stop, [&] { return !queue_.empty(); })) return;
            job = std::move(queue_.front());
            queue_.pop_front();
            working_ = true;
        }
        auto result = std::make_unique<SaveResult>(save(job));
        {
            std::scoped_lock lock(mutex_);
            working_ = false;
        }
        onSaved_(std::move(result));
    }
}

SaveResult ClipSaver::save(const SaveJob& job) {
    SaveResult r;
    r.type = job.type;
    r.game = job.game;
    // Frames captured just before the hotkey are still in the encoder: give them a moment.
    const int64_t deadline = clock::now100ns() + kWaitForEncoders100ns;
    const auto info = job.buffer->segmentInfo(job.buffer->stats().newestSegment);
    const size_t audioTracks = info ? info->audio.size() : 0;
    auto caughtUp = [&] {
        if (job.buffer->newestPts(kVideoTrack) < job.to100ns) return false;
        for (size_t t = 1; t <= audioTracks; ++t)
            if (job.buffer->newestPts(static_cast<uint8_t>(t)) < job.to100ns) return false;
        return true;
    };
    while (!caughtUp() && clock::now100ns() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));

    const auto snap = job.buffer->snapshot(job.from100ns, job.to100ns, 0, kAudioPreroll100ns);
    if (!snap || !snap->info) {
        r.error = "Nothing has been recorded yet";
        return r;
    }

    Mp4ClipInput clip;
    clip.video = snap->info->video;
    clip.audio.resize(snap->info->audio.size());
    for (size_t t = 0; t < clip.audio.size(); ++t) clip.audio[t].track = snap->info->audio[t];
    for (const auto& p : snap->packets) {
        if (p.track == kVideoTrack) clip.videoSamples.push_back({snap->bytes(p), p.pts, p.keyframe});
        else if (p.track <= clip.audio.size()) clip.audio[p.track - 1].samples.push_back({snap->bytes(p), p.pts, true});
    }
    if (clip.videoSamples.empty()) {
        r.error = "Nothing has been recorded yet";
        return r;
    }
    const int64_t first = clip.videoSamples.front().time100ns;
    const int64_t last = clip.videoSamples.back().time100ns;
    // Unchanged frames aren't encoded, so the last one may have been on screen up to the hotkey.
    const int64_t frame100ns = clock::kTicksPerSecond * clip.video.fpsDen / clip.video.fpsNum;
    clip.videoEnd100ns = std::max(last + frame100ns, job.to100ns);
    r.seconds = clock::toSeconds(clip.videoEnd100ns - first);

    const WallTime startWall = wallclock::fromQpc(first, job.anchorQpc100ns, job.anchorWall);
    clip.title = job.game;
    clip.creationUnixTime = wallclock::toUnixSeconds(startWall);

    NamingContext naming;
    naming.game = job.game;
    naming.type = job.type;
    naming.localTime = wallclock::toLocal(startWall);
    naming.durationSeconds = static_cast<int64_t>(r.seconds + 0.5);
    r.path = makeOutputPath(job.root, job.fileTemplate, naming);

    AsyncFileWriter file;
    if (!file.open(r.path)) {
        r.error = "Could not create the file";
        return r;
    }
    if (!writeMp4Clip(clip, file) || file.failed()) {
        file.discard();
        r.error = "Writing the file failed (is the disk full?)";
        return r;
    }
    if (snap->aborted()) {
        // The buffer had to reclaim this data mid-save, so what we wrote may be inconsistent.
        file.discard();
        r.error = "The replay buffer overflowed while saving";
        return r;
    }
    r.bytes = file.position();
    if (!file.close(&startWall)) {
        r.error = "Finishing the file failed";
        return r;
    }
    r.ok = true;
    log::info("saved {:.1f} s replay to {} ({:.1f} MB)", r.seconds, pathToUtf8(r.path), r.bytes / 1048576.0);
    return r;
}

} // namespace rec
