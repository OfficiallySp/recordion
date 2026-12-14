#include "linux/LinuxBench.h"

#include "core/Clock.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "linux/LinuxSession.h"
#include "output/ClipSaver.h"
#include "output/Recorder.h"

#include <dirent.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <print>
#include <sstream>
#include <thread>

namespace rec {
namespace {

struct BenchOptions {
    double seconds = 10;
    uint32_t fps = 60;
    uint32_t height = 0;
    bool tenBit = false;
    bool cursor = true;
    Codec codec = Codec::HEVC;
    RateControl rc = RateControl::VBR;
    uint32_t bitrateKbps = 50'000;
    uint32_t peakKbps = 0;
    uint32_t cqLevel = 23;
    uint32_t gopSeconds = 2;
    QualityPreset preset = QualityPreset::Balanced;
    bool constantFrameRate = false;
    bool synthetic = false;
    Size syntheticSize{1920, 1080};
    uint32_t replaySeconds = 30;
    double recordSeconds = 0;
    bool noAudio = false;
    bool micOnly = false;
    std::string outDir;
    double startTimeout = 120; // the share dialog: closed if nobody answers
};

void usage() {
    std::println("usage: recordion --bench --session [--synthetic [--synthetic-size WxH]] [--seconds N] [--fps N]\n"
                 "                 [--height N] [--10bit] [--no-cursor] [--codec h264|hevc|av1] [--bitrate KBPS]\n"
                 "                 [--peak KBPS] [--rc vbr|cbr|cqp] [--cq N] [--gop SECONDS]\n"
                 "                 [--preset speed|balanced|quality|max] [--cfr] [--mic | --no-audio]\n"
                 "                 [--replay N] [--record N] [--out-dir DIR] [--start-timeout SECONDS]");
}

std::optional<BenchOptions> parse(const std::vector<std::string>& args) {
    BenchOptions o;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--bench" || a == "--session") continue;
        if (a == "--10bit") { o.tenBit = true; continue; }
        if (a == "--no-cursor") { o.cursor = false; continue; }
        if (a == "--synthetic") { o.synthetic = true; continue; }
        if (a == "--cfr") { o.constantFrameRate = true; continue; }
        if (a == "--no-audio") { o.noAudio = true; continue; }
        if (a == "--mic") { o.micOnly = true; continue; }
        if (i + 1 >= args.size()) {
            std::println("error: {} needs a value", a);
            return std::nullopt;
        }
        const std::string& v = args[++i];
        try {
            if (a == "--seconds") o.seconds = std::stod(v);
            else if (a == "--fps") o.fps = static_cast<uint32_t>(std::stoul(v));
            else if (a == "--height") o.height = static_cast<uint32_t>(std::stoul(v));
            else if (a == "--bitrate") o.bitrateKbps = static_cast<uint32_t>(std::stoul(v));
            else if (a == "--peak") o.peakKbps = static_cast<uint32_t>(std::stoul(v));
            else if (a == "--cq") o.cqLevel = static_cast<uint32_t>(std::stoul(v));
            else if (a == "--gop") o.gopSeconds = static_cast<uint32_t>(std::stoul(v));
            else if (a == "--replay") o.replaySeconds = static_cast<uint32_t>(std::stoul(v));
            else if (a == "--record") o.recordSeconds = std::stod(v);
            else if (a == "--out-dir") o.outDir = v;
            else if (a == "--start-timeout") o.startTimeout = std::stod(v);
            else if (a == "--synthetic-size") {
                const auto x = v.find('x');
                if (x == std::string::npos) return std::nullopt;
                o.syntheticSize = {static_cast<uint32_t>(std::stoul(v.substr(0, x))),
                                   static_cast<uint32_t>(std::stoul(v.substr(x + 1)))};
            } else if (a == "--codec") {
                if (v == "h264") o.codec = Codec::H264;
                else if (v == "hevc") o.codec = Codec::HEVC;
                else if (v == "av1") o.codec = Codec::AV1;
                else return std::nullopt;
            } else if (a == "--rc") {
                if (v == "vbr") o.rc = RateControl::VBR;
                else if (v == "cbr") o.rc = RateControl::CBR;
                else if (v == "cqp") o.rc = RateControl::CQP;
                else return std::nullopt;
            } else if (a == "--preset") {
                if (v == "speed") o.preset = QualityPreset::Speed;
                else if (v == "balanced") o.preset = QualityPreset::Balanced;
                else if (v == "quality") o.preset = QualityPreset::Quality;
                else if (v == "max") o.preset = QualityPreset::MaxQuality;
                else return std::nullopt;
            } else {
                std::println("error: unknown option {}", a);
                return std::nullopt;
            }
        } catch (const std::exception&) {
            std::println("error: bad value for {}: {}", a, v);
            return std::nullopt;
        }
    }
    return o;
}

// CPU time (user + system, in clock ticks) of each thread of this process, by thread name.
struct ThreadCpu {
    std::string name;
    uint64_t ticks = 0;
};

std::map<int, ThreadCpu> threadCpuSnapshot() {
    std::map<int, ThreadCpu> out;
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return out;
    while (dirent* e = readdir(dir)) {
        if (e->d_name[0] == '.') continue;
        const int tid = std::atoi(e->d_name);
        std::ifstream f(std::format("/proc/self/task/{}/stat", tid));
        std::string line;
        std::getline(f, line);
        // pid (comm) state ... : comm may contain spaces, so split after the last ')'.
        const auto open = line.find('('), close = line.rfind(')');
        if (open == std::string::npos || close == std::string::npos) continue;
        ThreadCpu tc;
        tc.name = line.substr(open + 1, close - open - 1);
        std::istringstream rest(line.substr(close + 2));
        std::string field;
        for (int i = 3; i <= 15 && rest >> field; ++i) {
            if (i == 14 || i == 15) tc.ticks += std::stoull(field); // utime, stime
        }
        out[tid] = tc;
    }
    closedir(dir);
    return out;
}

void printThreadCpu(const std::map<int, ThreadCpu>& before, const std::map<int, ThreadCpu>& after, double wall) {
    const double hz = static_cast<double>(sysconf(_SC_CLK_TCK));
    std::map<std::string, double> byName;
    for (const auto& [tid, a] : after) {
        uint64_t t0 = 0;
        if (auto it = before.find(tid); it != before.end()) t0 = it->second.ticks;
        byName[a.name] += static_cast<double>(a.ticks - std::min(a.ticks, t0)) / hz;
    }
    std::vector<std::pair<std::string, double>> sorted(byName.begin(), byName.end());
    std::ranges::sort(sorted, [](const auto& x, const auto& y) { return x.second > y.second; });
    std::println("CPU by thread (% of one core, from /proc at {:.0f} Hz):", hz);
    for (const auto& [name, cpu] : sorted)
        if (cpu > 0) std::println("  {:<16} {:6.2f}%", name, 100 * cpu / wall);
}

double processCpuSeconds() {
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return static_cast<double>(u.ru_utime.tv_sec + u.ru_stime.tv_sec) +
           static_cast<double>(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

uint64_t residentBytes() {
    std::ifstream f("/proc/self/statm");
    uint64_t size = 0, resident = 0;
    f >> size >> resident;
    return resident * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
}

// Collects SaveResults from the saving threads.
class SaveInbox {
public:
    SaveCallback callback() {
        return [this](std::unique_ptr<SaveResult> r) {
            std::scoped_lock lock(mutex_);
            results_.push_back(std::move(*r));
            cv_.notify_all();
        };
    }
    std::optional<SaveResult> wait(std::chrono::seconds timeout) {
        std::unique_lock lock(mutex_);
        if (!cv_.wait_for(lock, timeout, [&] { return !results_.empty(); })) return std::nullopt;
        SaveResult r = std::move(results_.front());
        results_.erase(results_.begin());
        return r;
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<SaveResult> results_;
};

void sleepSeconds(double s) {
    if (s > 0) std::this_thread::sleep_for(std::chrono::duration<double>(s));
}

int runSession(const BenchOptions& o) {
    LinuxSessionConfig cfg;
    cfg.name = o.synthetic ? "Synthetic Test" : "Desktop";
    cfg.synthetic = o.synthetic;
    cfg.syntheticSize = o.syntheticSize;
    auto& v = cfg.settings.video;
    v.codec = o.codec;
    v.tenBit = o.tenBit;
    v.fps = o.fps;
    v.outputHeight = o.height;
    v.rateControl = o.rc;
    v.bitrateKbps = o.bitrateKbps;
    v.maxBitrateKbps = o.peakKbps ? o.peakKbps : o.bitrateKbps * 3 / 2;
    v.cqLevel = o.cqLevel;
    v.gopSeconds = o.gopSeconds;
    v.preset = o.preset;
    v.constantFrameRate = o.constantFrameRate;
    cfg.settings.capture.captureCursor = o.cursor;
    cfg.settings.replay.seconds = o.replaySeconds;
    if (!o.outDir.empty()) cfg.settings.output.folder = o.outDir;
    if (o.noAudio || o.micOnly) cfg.settings.audio.captureSystem = false;
    if (o.micOnly) cfg.settings.audio.captureMic = true;

    LinuxSession session(cfg);
    SaveInbox inbox;
    // Asynchronously, so an unanswered share dialog can time out (stop() closes it).
    session.startAsync();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(o.startTimeout);
    while (session.starting() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!session.running()) {
        const bool timedOut = session.starting();
        const std::string why = session.startError();
        session.stop();
        std::println("error: session failed to start: {}", timedOut ? "timed out waiting for screen sharing"
                                                           : why.empty() ? "see the log" : why);
        return 1;
    }
    const int64_t t0 = clock::now100ns();
    // Steady state only: thread start-up and encoder init are left out.
    sleepSeconds(1.0);
    const double cpu0 = processCpuSeconds();
    const int64_t steady0 = clock::now100ns();
    const auto threads0 = threadCpuSnapshot();

    std::optional<SaveResult> recording;
    if (o.recordSeconds > 0) {
        Recorder recorder(inbox.callback());
        sleepSeconds(1.0);
        session.startRecording(recorder, 0);
        sleepSeconds(o.recordSeconds);
        recorder.stop(clock::now100ns());
        recording = inbox.wait(std::chrono::seconds(60));
    }
    sleepSeconds(o.seconds - clock::toSeconds(clock::now100ns() - t0));
    const double wall = clock::toSeconds(clock::now100ns() - t0);
    const double steadyWall = clock::toSeconds(clock::now100ns() - steady0);
    const double cpu = processCpuSeconds() - cpu0;
    const auto threads1 = threadCpuSnapshot();

    ClipSaver saver(inbox.callback());
    const int64_t saveStart = clock::now100ns();
    session.saveReplay(saver, o.replaySeconds);
    const auto result = inbox.wait(std::chrono::seconds(60));
    const double saveMs = clock::toSeconds(clock::now100ns() - saveStart) * 1000;
    const auto st = session.stats();
    const bool wasRunning = session.running();
    session.stop();

    std::println("--- session {:.1f} s ---", wall);
    std::println("output:               {}x{} via {}", st.outputSize.width, st.outputSize.height, st.encoder);
    std::println("captured/encoded:     {} / {} ({} unchanged skipped, {} duplicates, {} dropped busy, {} errors)",
                 st.framesCaptured, st.framesEncoded, st.unchanged, st.duplicates, st.droppedBusy, st.encodeErrors);
    std::println("audio tracks:         {}", st.audioTracks);
    std::println("replay buffer:        {:.1f} MB held, {:.1f} MB committed, {:.1f} MB reserved",
                 st.buffer.usedBytes / 1048576.0, st.buffer.committedBytes / 1048576.0,
                 st.buffer.capacityBytes / 1048576.0);
    std::println("process memory:       {:.1f} MB resident", residentBytes() / 1048576.0);
    std::println("CPU (whole process):  {:.2f}% of one core (steady state, last {:.1f} s)", 100 * cpu / steadyWall,
                 steadyWall);
    printThreadCpu(threads0, threads1, steadyWall);
    if (!wasRunning) std::println("warning: the session had stopped before the save (see log)");
    if (recording) {
        if (recording->ok)
            std::println("recording:            {:.2f} s, {:.1f} MB -> {}", recording->seconds,
                         recording->bytes / 1048576.0, pathToUtf8(recording->path));
        else
            std::println("recording FAILED:     {}", recording->error);
    }
    if (!result || !result->ok) {
        std::println("save FAILED: {}", result ? result->error : std::string("timed out"));
        return 1;
    }
    std::println("saved:                {:.2f} s clip, {:.1f} MB in {:.0f} ms", result->seconds,
                 result->bytes / 1048576.0, saveMs);
    std::println("file:                 {}", pathToUtf8(result->path));
    return 0;
}

} // namespace

int runLinuxBench(const std::vector<std::string>& args) {
    if (std::ranges::find(args, "--help") != args.end() || std::ranges::find(args, "--session") == args.end()) {
        usage();
        return std::ranges::find(args, "--help") != args.end() ? 0 : 2;
    }
    const auto o = parse(args);
    if (!o) {
        usage();
        return 2;
    }
    return runSession(*o);
}

} // namespace rec
