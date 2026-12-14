#pragma once

#include <systemd/sd-event.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace rec {

// The app's main loop (sd-event): D-Bus, timers, signals and work posted from other threads all
// run on the thread that calls run().
class EventLoop {
public:
    EventLoop();
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    bool ok() const { return event_ != nullptr; }
    sd_event* get() const { return event_; }

    // Thread-safe: runs `fn` on the loop thread.
    void post(std::function<void()> fn);
    // One-shot timer; the id cancels it.
    uint64_t after(std::chrono::milliseconds delay, std::function<void()> fn);
    void cancel(uint64_t id);
    // Calls `fn` whenever `fd` is readable (until the loop ends).
    bool watchFd(int fd, std::function<void()> fn);
    // SIGINT and SIGTERM end the loop. Call before any thread starts (it blocks them).
    void exitOnSignals();

    int run();
    void exit(int code = 0);

private:
    struct Timer {
        EventLoop* loop = nullptr;
        uint64_t id = 0;
        sd_event_source* source = nullptr;
        std::function<void()> fn;
    };
    static int onPosted(sd_event_source*, int fd, uint32_t, void* self);
    static int onTimer(sd_event_source*, uint64_t, void* data);
    static int onFd(sd_event_source*, int, uint32_t, void* data);

    sd_event* event_ = nullptr;
    int wakeFd_ = -1;
    sd_event_source* wakeSource_ = nullptr;
    std::mutex mutex_;
    std::vector<std::function<void()>> posted_;
    std::map<uint64_t, std::unique_ptr<Timer>> timers_;
    uint64_t nextTimer_ = 1;
    std::vector<std::pair<sd_event_source*, std::function<void()>*>> fds_;
};

} // namespace rec
