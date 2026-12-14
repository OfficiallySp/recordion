// The Linux tray app: the counterpart of app/App.cpp. Everything here runs on the main loop
// (sd-event); sessions, saves and recordings report back by posting to it.
#include "core/Clock.h"
#include "core/Hotkey.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "linux/DesktopIntegration.h"
#include "linux/EventLoop.h"
#include "linux/GameWatcher.h"
#include "linux/GlobalShortcuts.h"
#include "linux/LinuxSession.h"
#include "linux/Notifications.h"
#include "linux/Portal.h"
#include "linux/Tray.h"
#include "output/ClipSaver.h"
#include "output/Recorder.h"

#include <nlohmann/json.hpp>
#include <fcntl.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <format>
#include <fstream>
#include <map>
#include <print>
#include <sstream>
#include <thread>

namespace rec {
namespace {

using namespace std::chrono_literals;

constexpr const char* kObjectPath = "/io/github/OfficiallySp/Recordion";
constexpr const char* kInterface = "io.github.OfficiallySp.Recordion";

constexpr auto kRestartDelay = 2000ms;
// A restarted capture that fails again this soon has a lasting problem: stop retrying.
constexpr int64_t kRestartGrace100ns = 30 * clock::kTicksPerSecond;
constexpr auto kGamePollInterval = 2000ms;

enum MenuId : int {
    kMenuToggleReplay = 1,
    kMenuSaveReplay,
    kMenuToggleRecording,
    kMenuOpenFolder,
    kMenuSettings,
    kMenuQuit,
};

// Shortcut ids the desktop remembers the user's keys by: never change them.
struct ShortcutInfo {
    const char* id;
    const char* description;
};
constexpr ShortcutInfo kShortcuts[] = {
    {"save-replay", "Save instant replay"},
    {"toggle-recording", "Start or stop recording"},
    {"toggle-replay", "Turn instant replay on or off"},
};

struct Command {
    const char* flag;
    const char* method;
    const char* help;
};
constexpr Command kCommands[] = {
    {"--save-replay", "SaveReplay", "save the instant replay"},
    {"--toggle-recording", "ToggleRecording", "start or stop recording"},
    {"--toggle-replay", "ToggleReplay", "turn instant replay on or off"},
    {"--show", "Show", "show what Recordion is doing"},
    {"--quit", "Quit", "quit Recordion"},
};

std::string formatClipLength(double seconds) {
    const int s = static_cast<int>(seconds + 0.5);
    return s < 60 ? std::format("{} s", s) : std::format("{}:{:02}", s / 60, s % 60);
}

std::string readFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

class LinuxApp {
public:
    int run();

private:
    struct Announcement {
        std::string title, body;
    };

    bool claimInstance();
    void exportControl();
    void loadSettings();
    void watchSettingsFile();
    void onSettingsFileEvent();
    void reloadSettings();
    void applySettings(const Settings& s);
    void applyHotkeys();
    std::string hotkeyLabel(const char* id, const std::string& fallback) const;

    void onShortcut(const std::string& id);
    void toggleReplay();
    void toggleRecording();
    bool replayOn() const { return session_ && session_->running(); }
    void startReplay(std::optional<Announcement> announce);
    void stopReplay();
    void saveReplay();
    bool recording() const { return recorder_ && recorder_->active(); }
    void startRecording();
    void beginRecording();
    void stopRecording();
    void scheduleRestart();
    void onSessionEvent(uint64_t generation, SessionEvent e);
    void onSaved(const SaveResult& r);
    void onGameStarted(const LinuxGame& g);
    void onGameEnded(uint32_t pid);
    void pollGames();
    void watchSleep();
    void takeSleepLock();
    void onPrepareForSleep(bool sleeping);
    void showStatus();
    void refreshMenu();
    void updateTray();
    void toast(const std::string& title, const std::string& body, Notifications::Kind kind,
               const std::filesystem::path& open = {});

    static int onControl(sd_bus_message* m, void* userdata, sd_bus_error*);
    static int onSleepSignal(sd_bus_message* m, void* userdata, sd_bus_error*);

    EventLoop loop_;
    portal::BusPtr bus_;
    portal::BusPtr systemBus_;
    sd_bus_slot* controlSlot_ = nullptr;
    sd_bus_slot* sleepSlot_ = nullptr;
    int sleepLock_ = -1;
    Tray tray_;
    Notifications notes_;
    GlobalShortcuts shortcuts_;
    std::map<std::string, std::string> boundTriggers_; // shortcut id -> keys the desktop assigned
    GameWatcher games_;

    std::filesystem::path settingsFile_;
    Settings settings_;
    std::string settingsText_; // what was last loaded or written, to ignore our own writes
    int inotifyFd_ = -1;
    uint64_t reloadTimer_ = 0;

    std::unique_ptr<ClipSaver> saver_;
    std::unique_ptr<Recorder> recorder_;
    std::unique_ptr<LinuxSession> session_;
    uint64_t sessionGeneration_ = 0;
    std::optional<Announcement> announce_; // shown once the starting session runs
    std::optional<LinuxGame> game_;
    bool sessionOnlyForRecording_ = false; // instant replay is off; capture runs for a recording
    bool pendingRecording_ = false;        // start recording once the starting session runs
    bool restartPending_ = false;
    int64_t restartedAt_ = 0; // when the last automatic restart started capture (0: not restarted)
    bool resumeReplay_ = false;
};

int LinuxApp::run() {
    if (!loop_.ok()) return 1;
    loop_.exitOnSignals(); // before any thread starts
    // Before the first portal call: the portal identifies us by this .desktop file.
    desktop::installEntry();
    bus_ = portal::openSessionBus();
    if (!bus_) {
        std::println(stderr, "Recordion needs a D-Bus session (run it inside your desktop session).");
        return 1;
    }
    if (!claimInstance()) return 0;
    sd_bus_attach_event(bus_.get(), loop_.get(), SD_EVENT_PRIORITY_NORMAL);
    loadSettings();
    desktop::setAutostart(settings_.general.startWithWindows);

    // Finished saves and recordings arrive on their threads.
    auto postSaved = [this](std::unique_ptr<SaveResult> r) {
        std::shared_ptr<SaveResult> shared(std::move(r));
        loop_.post([this, shared] { onSaved(*shared); });
    };
    saver_ = std::make_unique<ClipSaver>(postSaved);
    recorder_ = std::make_unique<Recorder>(postSaved);

    exportControl();
    notes_.create(bus_.get());
    tray_.onActivate = [this](int id) {
        switch (id) {
        case kMenuToggleReplay: toggleReplay(); break;
        case kMenuSaveReplay: saveReplay(); break;
        case kMenuToggleRecording: toggleRecording(); break;
        case kMenuOpenFolder: {
            const auto dir = settings_.outputRoot();
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            openWithDesktop(dir);
            break;
        }
        case kMenuSettings: openWithDesktop(settingsFile_); break;
        case kMenuQuit: loop_.exit(0); break;
        }
        updateTray();
    };
    tray_.onMenuOpening = [this] { refreshMenu(); };
    refreshMenu();
    tray_.create(bus_.get());
    shortcuts_.onActivated = [this](const std::string& id) { onShortcut(id); };
    shortcuts_.onBound = [this](bool ok, const std::vector<GlobalShortcuts::Bound>& bound) {
        boundTriggers_.clear();
        if (!ok) {
            toast("Hotkeys aren't available",
                  "Bind \"recordion --save-replay\" (and --toggle-recording, --toggle-replay) to keys in your "
                  "desktop's shortcut settings instead.",
                  Notifications::Kind::Error);
            return;
        }
        std::string summary;
        for (const auto& b : bound) {
            boundTriggers_[b.id] = b.trigger;
            summary += std::format("{}={} ", b.id, b.trigger.empty() ? "(none)" : b.trigger);
        }
        log::info("hotkeys: {}", summary);
        refreshMenu();
    };
    applyHotkeys();
    watchSettingsFile();
    watchSleep();
    games_.onStarted = [this](const LinuxGame& g) { onGameStarted(g); };
    games_.onEnded = [this](uint32_t pid) { onGameEnded(pid); };
    games_.setSettings(settings_.detection);
    pollGames();

    log::info("Recordion started; output folder {}", pathToUtf8(settings_.outputRoot()));
    if (settings_.replay.desktopAlwaysOn && !game_) startReplay(std::nullopt);
    updateTray();

    const int rc = loop_.run();

    if (recording()) recorder_->stop(clock::now100ns());
    recorder_.reset(); // finishes the recording's file
    stopReplay();
    saver_.reset(); // finishes the save in progress
    shortcuts_.destroy();
    tray_.destroy();
    notes_.destroy();
    controlSlot_ = sd_bus_slot_unref(controlSlot_);
    sleepSlot_ = sd_bus_slot_unref(sleepSlot_);
    if (sleepLock_ >= 0) ::close(sleepLock_);
    if (inotifyFd_ >= 0) ::close(inotifyFd_);
    log::info("Recordion exited");
    return rc < 0 ? 1 : 0;
}

bool LinuxApp::claimInstance() {
    const int r = sd_bus_request_name(bus_.get(), portal::kAppId, 0);
    if (r >= 0) return true;
    if (r == -EEXIST) {
        // Already running: let that instance show itself.
        sd_bus_call_method(bus_.get(), portal::kAppId, kObjectPath, kInterface, "Show", nullptr, nullptr, "");
        std::println("Recordion is already running.");
        return false;
    }
    log::warn("app: cannot own {} ({}); running anyway", portal::kAppId, portal::errorText(r));
    return true;
}

void LinuxApp::exportControl() {
    static const sd_bus_vtable vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("SaveReplay", "", "", &LinuxApp::onControl, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("ToggleRecording", "", "", &LinuxApp::onControl, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("ToggleReplay", "", "", &LinuxApp::onControl, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Show", "", "", &LinuxApp::onControl, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Quit", "", "", &LinuxApp::onControl, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_VTABLE_END,
    };
    sd_bus_add_object_vtable(bus_.get(), &controlSlot_, kObjectPath, kInterface, vtable, this);
}

int LinuxApp::onControl(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* app = static_cast<LinuxApp*>(userdata);
    const std::string member = sd_bus_message_get_member(m);
    const int r = sd_bus_reply_method_return(m, "");
    // After replying: a toggle may take a moment (stopping capture finishes files).
    app->loop_.post([app, member] {
        if (member == "SaveReplay") app->saveReplay();
        else if (member == "ToggleRecording") app->toggleRecording();
        else if (member == "ToggleReplay") app->toggleReplay();
        else if (member == "Show") app->showStatus();
        else if (member == "Quit") app->loop_.exit(0);
        app->updateTray();
    });
    return r;
}

// --- settings ---

void LinuxApp::loadSettings() {
    settingsFile_ = paths::configDir() / "settings.json";
    settings_ = Settings::load(settingsFile_);
    // Write back so new fields appear in the file for hand-editing.
    settings_.save(settingsFile_);
    settingsText_ = readFile(settingsFile_);
}

void LinuxApp::watchSettingsFile() {
    inotifyFd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotifyFd_ < 0) return;
    // The directory: editors and Settings::save replace the file rather than write it in place.
    if (inotify_add_watch(inotifyFd_, settingsFile_.parent_path().c_str(), IN_CLOSE_WRITE | IN_MOVED_TO) < 0) {
        ::close(inotifyFd_);
        inotifyFd_ = -1;
        return;
    }
    loop_.watchFd(inotifyFd_, [this] { onSettingsFileEvent(); });
}

void LinuxApp::onSettingsFileEvent() {
    alignas(inotify_event) char buffer[4096];
    bool ours = false;
    for (;;) {
        const ssize_t n = ::read(inotifyFd_, buffer, sizeof(buffer));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n;) {
            const auto* e = reinterpret_cast<const inotify_event*>(buffer + i);
            if (e->len && std::string_view(e->name) == settingsFile_.filename().string()) ours = true;
            i += static_cast<ssize_t>(sizeof(inotify_event) + e->len);
        }
    }
    if (!ours) return;
    // Editors save in steps; settle first.
    loop_.cancel(reloadTimer_);
    reloadTimer_ = loop_.after(300ms, [this] {
        reloadTimer_ = 0;
        reloadSettings();
    });
}

void LinuxApp::reloadSettings() {
    const std::string text = readFile(settingsFile_);
    if (text == settingsText_) return;
    settingsText_ = text;
    if (!nlohmann::json::accept(text)) {
        toast("Settings not applied", "settings.json has a syntax error; fix it and save again.",
              Notifications::Kind::Error);
        return;
    }
    log::info("settings: reloading {}", pathToUtf8(settingsFile_));
    applySettings(Settings::fromJson(text));
}

void LinuxApp::applySettings(const Settings& s) {
    const auto sessionPart = [](const Settings& x) {
        // What a running capture session was built from.
        Settings only;
        only.video = x.video;
        only.audio = x.audio;
        only.capture = x.capture;
        only.replay.seconds = x.replay.seconds;
        only.replay.storage = x.replay.storage;
        return only.toJson();
    };
    const bool sessionChanged = sessionPart(s) != sessionPart(settings_);
    const bool hotkeysChanged = s.hotkeys.saveReplay != settings_.hotkeys.saveReplay ||
                                s.hotkeys.toggleRecording != settings_.hotkeys.toggleRecording ||
                                s.hotkeys.toggleReplayBuffer != settings_.hotkeys.toggleReplayBuffer;
    settings_ = s;
    if (hotkeysChanged) applyHotkeys();
    games_.setSettings(settings_.detection);
    desktop::setAutostart(settings_.general.startWithWindows);

    std::string message = "Your changes are in effect.";
    if (sessionChanged && session_) {
        if (recording()) {
            message = "Video and audio changes apply after the current recording.";
        } else {
            const bool onlyForRecording = sessionOnlyForRecording_;
            stopReplay();
            if (!onlyForRecording) startReplay(std::nullopt);
            message = "Capture restarted with the new settings.";
        }
    } else if (!session_ && !game_ && settings_.replay.desktopAlwaysOn) {
        startReplay(std::nullopt);
    }
    toast("Settings applied", message, Notifications::Kind::Info);
    updateTray();
}

void LinuxApp::applyHotkeys() {
    if (!shortcuts_.available(bus_.get())) {
        log::warn("hotkeys: the desktop has no GlobalShortcuts portal");
        toast("Hotkeys aren't available on this desktop",
              "Bind \"recordion --save-replay\" (and --toggle-recording, --toggle-replay) to keys in your "
              "desktop's shortcut settings instead.",
              Notifications::Kind::Info);
        return;
    }
    const std::string* combos[] = {&settings_.hotkeys.saveReplay, &settings_.hotkeys.toggleRecording,
                                    &settings_.hotkeys.toggleReplayBuffer};
    std::vector<GlobalShortcuts::Binding> bindings;
    for (size_t i = 0; i < std::size(kShortcuts); ++i) {
        GlobalShortcuts::Binding b{kShortcuts[i].id, kShortcuts[i].description, {}};
        if (auto hk = parseHotkey(*combos[i])) b.trigger = xdgTrigger(*hk);
        else log::warn("hotkeys: {} \"{}\": {}", kShortcuts[i].id, *combos[i], hk.error());
        bindings.push_back(std::move(b));
    }
    shortcuts_.bind(bus_.get(), std::move(bindings));
}

std::string LinuxApp::hotkeyLabel(const char* id, const std::string& fallback) const {
    if (auto it = boundTriggers_.find(id); it != boundTriggers_.end() && !it->second.empty()) return it->second;
    return fallback;
}

// --- actions ---

void LinuxApp::onShortcut(const std::string& id) {
    if (id == "save-replay") saveReplay();
    else if (id == "toggle-recording") toggleRecording();
    else if (id == "toggle-replay") toggleReplay();
    updateTray();
}

void LinuxApp::toggleReplay() {
    if (session_ && recording() && !sessionOnlyForRecording_) {
        sessionOnlyForRecording_ = true; // the recording keeps the capture running until it stops
        toast("Instant replay off", "Recording continues", Notifications::Kind::Info);
    } else if (session_ && sessionOnlyForRecording_) {
        sessionOnlyForRecording_ = false; // already capturing for a recording: just keep it
        toast("Instant replay on", "", Notifications::Kind::Info);
    } else if (session_) {
        stopReplay();
        toast("Instant replay off", "", Notifications::Kind::Info);
    } else {
        startReplay(Announcement{"Instant replay on",
                                 std::format("Press {} to save the last {}",
                                             hotkeyLabel("save-replay", settings_.hotkeys.saveReplay),
                                             formatClipLength(settings_.replay.seconds))});
    }
    updateTray();
}

void LinuxApp::toggleRecording() {
    if (recording()) {
        stopRecording();
    } else if (pendingRecording_) {
        pendingRecording_ = false; // pressed again while capture was still starting
        if (sessionOnlyForRecording_) stopReplay();
        toast("Recording cancelled", "", Notifications::Kind::Info);
    } else {
        startRecording();
    }
    updateTray();
}

void LinuxApp::startReplay(std::optional<Announcement> announce) {
    if (session_) return;
    LinuxSessionConfig cfg;
    cfg.name = game_ ? game_->name : "Desktop";
    cfg.processId = game_ ? game_->pid : 0;
    cfg.settings = settings_;
    const uint64_t generation = ++sessionGeneration_;
    cfg.onEvent = [this, generation](SessionEvent e) { loop_.post([this, generation, e] { onSessionEvent(generation, e); }); };
    announce_ = std::move(announce);
    session_ = std::make_unique<LinuxSession>(std::move(cfg));
    session_->startAsync(); // the first time, the desktop asks which screen to share
    updateTray();
}

void LinuxApp::stopReplay() {
    if (!session_) return;
    session_->stop();
    session_.reset();
    sessionOnlyForRecording_ = false;
    pendingRecording_ = false;
    announce_.reset();
    updateTray();
}

void LinuxApp::scheduleRestart() {
    restartPending_ = true;
    loop_.after(kRestartDelay, [this] {
        restartPending_ = false;
        if (session_) return;
        startReplay(std::nullopt);
        restartedAt_ = clock::now100ns();
        log::info("capture restarting");
    });
}

void LinuxApp::onSessionEvent(uint64_t generation, SessionEvent e) {
    if (generation != sessionGeneration_ || !session_) return; // from a session stopped since
    switch (e) {
    case SessionEvent::Started:
        if (pendingRecording_) {
            pendingRecording_ = false;
            beginRecording();
        } else if (announce_) {
            toast(announce_->title, announce_->body, Notifications::Kind::Info);
        }
        announce_.reset();
        break;
    case SessionEvent::StartFailed: {
        std::string why = session_->startError();
        const bool forRecording = pendingRecording_;
        stopReplay();
        if (why.empty()) why = "See the log for details.";
        toast(forRecording ? "Recording couldn't start" : "Instant replay couldn't start", why,
              Notifications::Kind::Error);
        break;
    }
    case SessionEvent::Failed:
    case SessionEvent::Ended: {
        const bool failed = e == SessionEvent::Failed;
        const bool wanted = !sessionOnlyForRecording_ || game_;
        const bool failedAgain = failed && restartedAt_ && clock::now100ns() - restartedAt_ < kRestartGrace100ns;
        if (recording()) recorder_->stop(clock::now100ns()); // keeps what was captured
        stopReplay();
        if (!failed) {
            // The user stopped sharing the screen (or it went away): respect that.
            toast("Screen sharing stopped",
                  std::format("Instant replay is off. {} turns it back on.",
                              hotkeyLabel("toggle-replay", settings_.hotkeys.toggleReplayBuffer)),
                  Notifications::Kind::Info);
        } else if (wanted && !restartPending_ && !failedAgain) {
            scheduleRestart(); // a GPU reset or driver update: try again once, shortly
        } else {
            toast("Instant replay stopped", "Capture keeps failing. Check the log for details.",
                  Notifications::Kind::Error);
        }
        break;
    }
    }
    updateTray();
}

void LinuxApp::saveReplay() {
    if (replayOn() && !sessionOnlyForRecording_) {
        session_->saveReplay(*saver_, settings_.replay.seconds);
    } else if (session_ && !sessionOnlyForRecording_) {
        toast("Instant replay is starting", "Try again in a moment.", Notifications::Kind::Info);
    } else {
        toast("Instant replay is off",
              std::format("Turn it on with {}", hotkeyLabel("toggle-replay", settings_.hotkeys.toggleReplayBuffer)),
              Notifications::Kind::Info);
    }
}

void LinuxApp::startRecording() {
    if (replayOn()) {
        beginRecording();
        return;
    }
    pendingRecording_ = true; // once capture runs
    if (!session_) {
        startReplay(std::nullopt);
        sessionOnlyForRecording_ = true;
    }
}

void LinuxApp::beginRecording() {
    if (!session_->startRecording(*recorder_, 0)) {
        toast("Recording couldn't start", "See the log for details.", Notifications::Kind::Error);
        if (sessionOnlyForRecording_) stopReplay();
        return;
    }
    toast("Recording started",
          std::format("Press {} to stop", hotkeyLabel("toggle-recording", settings_.hotkeys.toggleRecording)),
          Notifications::Kind::Info);
    updateTray();
}

void LinuxApp::stopRecording() {
    recorder_->stop(clock::now100ns()); // the file is finished on the recorder thread; onSaved reports it
    updateTray();
}

void LinuxApp::onSaved(const SaveResult& r) {
    if (r.ok && r.error.empty()) {
        toast(r.type + " saved", std::format("{} · {}", r.game, formatClipLength(r.seconds)),
              Notifications::Kind::Success, r.path);
    } else if (r.ok) {
        toast(r.type + " saved, but cut short", r.error, Notifications::Kind::Error, r.path);
    } else {
        toast(r.type + " not saved", r.error, Notifications::Kind::Error);
    }
    if (r.type == "Recording" && !recording() && sessionOnlyForRecording_) stopReplay();
    updateTray();
}

// --- games ---

void LinuxApp::pollGames() {
    games_.poll();
    loop_.after(kGamePollInterval, [this] { pollGames(); });
}

void LinuxApp::onGameStarted(const LinuxGame& g) {
    game_ = g;
    if (!settings_.replay.enabledInGames) {
        updateTray();
        return;
    }
    if (recording()) {
        // Don't cut a recording in progress; the game gets its own session when it stops.
        toast(g.name, "Detected. Your recording continues.", Notifications::Kind::Info);
        updateTray();
        return;
    }
    stopReplay(); // the desktop session, if one was running
    startReplay(Announcement{g.name, std::format("Instant replay on · {} saves the last {}",
                                                 hotkeyLabel("save-replay", settings_.hotkeys.saveReplay),
                                                 formatClipLength(settings_.replay.seconds))});
}

void LinuxApp::onGameEnded(uint32_t pid) {
    if (!game_ || game_->pid != pid) return;
    game_.reset();
    if (session_ && session_->config().processId == pid) {
        if (recording()) recorder_->stop(clock::now100ns()); // the file keeps everything up to now
        stopReplay();
        if (settings_.replay.desktopAlwaysOn) startReplay(std::nullopt);
    }
    updateTray();
}

// --- sleep ---

void LinuxApp::watchSleep() {
    sd_bus* raw = nullptr;
    if (sd_bus_open_system(&raw) < 0) return;
    systemBus_.reset(raw);
    sd_bus_attach_event(raw, loop_.get(), SD_EVENT_PRIORITY_NORMAL);
    sd_bus_match_signal(raw, &sleepSlot_, "org.freedesktop.login1", "/org/freedesktop/login1",
                        "org.freedesktop.login1.Manager", "PrepareForSleep", &LinuxApp::onSleepSignal, this);
    takeSleepLock();
}

void LinuxApp::takeSleepLock() {
    // A delay lock: logind waits (briefly) for us to finish files before the system sleeps.
    if (!systemBus_ || sleepLock_ >= 0) return;
    sd_bus_message* reply = nullptr;
    if (sd_bus_call_method(systemBus_.get(), "org.freedesktop.login1", "/org/freedesktop/login1",
                           "org.freedesktop.login1.Manager", "Inhibit", nullptr, &reply, "ssss", "sleep", "Recordion",
                           "Finishing clips and recordings", "delay") < 0)
        return;
    portal::MessagePtr r(reply);
    int fd = -1;
    if (sd_bus_message_read(reply, "h", &fd) >= 0 && fd >= 0) sleepLock_ = fcntl(fd, F_DUPFD_CLOEXEC, 3);
}

int LinuxApp::onSleepSignal(sd_bus_message* m, void* userdata, sd_bus_error*) {
    int sleeping = 0;
    if (sd_bus_message_read(m, "b", &sleeping) >= 0) static_cast<LinuxApp*>(userdata)->onPrepareForSleep(sleeping);
    return 0;
}

void LinuxApp::onPrepareForSleep(bool sleeping) {
    if (sleeping) {
        // Finish files and release the GPU and the screen cast before sleep.
        resumeReplay_ = session_ && (!sessionOnlyForRecording_ || game_);
        if (recording()) recorder_->stop(clock::now100ns());
        stopReplay();
        // logind waits up to its InhibitDelayMaxSec (5 s by default) for the lock to go.
        for (int i = 0; i < 45 && (recording() || saver_->busy()); ++i) std::this_thread::sleep_for(100ms);
        if (sleepLock_ >= 0) ::close(sleepLock_);
        sleepLock_ = -1;
    } else {
        takeSleepLock();
        if (resumeReplay_) {
            resumeReplay_ = false;
            scheduleRestart();
        }
    }
}

// --- UI ---

void LinuxApp::showStatus() {
    std::vector<std::string> lines;
    lines.push_back(game_ ? std::format("Game: {}", game_->name) : std::string("No game detected"));
    if (!replayOn()) {
        lines.push_back(session_ ? "Capture is starting." : "Not capturing.");
    } else {
        const auto st = session_->stats();
        const auto& v = session_->config().settings.video;
        lines.push_back(std::format("Capturing at {}x{}, {} fps, {}{}", st.outputSize.width, st.outputSize.height, v.fps,
                                    VaapiEncoder::codecLabel(v.codec), v.tenBit ? " 10-bit" : ""));
        const double held = st.buffer.oldestVideoKeyframePts
                                ? (st.buffer.newestPts[0] - st.buffer.oldestVideoKeyframePts) / 1e7
                                : 0;
        lines.push_back(std::format("Replay buffer: {:.0f} s held, {:.0f} of {:.0f} MB", held,
                                    st.buffer.usedBytes / 1048576.0, st.buffer.capacityBytes / 1048576.0));
        if (recording()) lines.push_back(std::format("Recording: {}", formatClipLength(recorder_->seconds())));
    }
    std::string body;
    for (const auto& l : lines) body += l + "\n";
    toast("Recordion is running", body, Notifications::Kind::Info);
}

void LinuxApp::refreshMenu() {
    const bool on = session_ && !sessionOnlyForRecording_;
    std::vector<TrayMenuItem> items;
    items.push_back({kMenuToggleReplay, replayOn() || !session_ ? "Instant replay" : "Instant replay (starting…)", true,
                     false, on ? 1 : 0});
    items.push_back({kMenuSaveReplay,
                     std::format("Save replay ({})", hotkeyLabel("save-replay", settings_.hotkeys.saveReplay)),
                     replayOn() && on});
    std::string record = recording() ? std::format("Stop recording ({})", formatClipLength(recorder_->seconds()))
                         : pendingRecording_ ? std::string("Recording starts when capture is ready…")
                                             : std::string("Start recording");
    items.push_back({kMenuToggleRecording, record});
    items.push_back({0, "", true, true});
    items.push_back({kMenuOpenFolder, "Open videos folder"});
    items.push_back({kMenuSettings, "Settings…"});
    items.push_back({0, "", true, true});
    items.push_back({kMenuQuit, "Quit"});
    // Separators need distinct ids.
    int sep = 1000;
    for (auto& i : items)
        if (i.separator) i.id = sep++;
    tray_.setMenu(std::move(items));
}

void LinuxApp::updateTray() {
    refreshMenu();
    tray_.setState(recording() ? TrayState::Recording : (session_ && !sessionOnlyForRecording_) ? TrayState::Replay
                                                                                                 : TrayState::Idle);
    std::string detail;
    if (game_) detail = game_->name + " · ";
    if (recording()) detail += "recording";
    else if (replayOn() && !sessionOnlyForRecording_) detail += "instant replay on";
    else if (session_) detail += "starting capture";
    else detail += "instant replay off";
    tray_.setTooltip("Recordion", detail);
}

void LinuxApp::toast(const std::string& title, const std::string& body, Notifications::Kind kind,
                     const std::filesystem::path& open) {
    log::info("notify: {}{}{}", title, body.empty() ? "" : " - ", body);
    notes_.show(title, body, kind, settings_.general.notificationSound, open);
}

// Sends a command to the running instance.
int sendCommand(const Command& c) {
    sd_bus* raw = nullptr;
    if (sd_bus_open_user(&raw) < 0) {
        std::println(stderr, "No D-Bus session.");
        return 1;
    }
    portal::BusPtr bus(raw);
    sd_bus_error error = SD_BUS_ERROR_NULL;
    const int r = sd_bus_call_method(raw, portal::kAppId, kObjectPath, kInterface, c.method, &error, nullptr, "");
    if (r < 0) {
        std::println(stderr, "Recordion isn't running ({}).", error.message ? error.message : portal::errorText(r));
        sd_bus_error_free(&error);
        return 1;
    }
    return 0;
}

} // namespace

int runLinuxApp(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (a == "--help" || a == "-h") {
            std::println("usage: recordion            run the tray app\n"
                         "       recordion --bench --help\n"
                         "Commands for the running app (bind them to keys if your desktop has no shortcut portal):");
            for (const auto& c : kCommands) std::println("       recordion {:<20} {}", c.flag, c.help);
            return 0;
        }
        for (const auto& c : kCommands)
            if (a == c.flag) return sendCommand(c);
        std::println(stderr, "unknown option {} (see --help)", a);
        return 2;
    }
#ifdef NDEBUG
    log::init(paths::logDir(), log::Level::Info);
#else
    log::init(paths::logDir(), log::Level::Debug);
#endif
    int rc = 0;
    {
        LinuxApp app;
        rc = app.run();
    }
    log::shutdown();
    return rc;
}

} // namespace rec
