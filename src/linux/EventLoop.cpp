#include "linux/EventLoop.h"

#include "core/Log.h"

#include <signal.h>

#include <algorithm>
#include <sys/eventfd.h>
#include <unistd.h>

namespace rec {

EventLoop::EventLoop() {
    if (sd_event_new(&event_) < 0) {
        event_ = nullptr;
        log::error("app: cannot create the main loop");
        return;
    }
    wakeFd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wakeFd_ >= 0) sd_event_add_io(event_, &wakeSource_, wakeFd_, EPOLLIN, &EventLoop::onPosted, this);
}

EventLoop::~EventLoop() {
    for (auto& [id, t] : timers_) sd_event_source_unref(t->source);
    for (auto& [source, fn] : fds_) {
        sd_event_source_unref(source);
        delete fn;
    }
    sd_event_source_unref(wakeSource_);
    if (wakeFd_ >= 0) ::close(wakeFd_);
    sd_event_unref(event_);
}

void EventLoop::post(std::function<void()> fn) {
    {
        std::scoped_lock lock(mutex_);
        posted_.push_back(std::move(fn));
    }
    const uint64_t one = 1;
    [[maybe_unused]] auto n = ::write(wakeFd_, &one, sizeof(one));
}

int EventLoop::onPosted(sd_event_source*, int fd, uint32_t, void* self) {
    auto* loop = static_cast<EventLoop*>(self);
    uint64_t count = 0;
    [[maybe_unused]] auto n = ::read(fd, &count, sizeof(count));
    std::vector<std::function<void()>> work;
    {
        std::scoped_lock lock(loop->mutex_);
        work.swap(loop->posted_);
    }
    for (auto& fn : work) fn();
    return 0;
}

uint64_t EventLoop::after(std::chrono::milliseconds delay, std::function<void()> fn) {
    auto t = std::make_unique<Timer>();
    t->loop = this;
    t->id = nextTimer_++;
    t->fn = std::move(fn);
    const uint64_t usec = static_cast<uint64_t>(std::max<int64_t>(0, delay.count())) * 1000;
    if (sd_event_add_time_relative(event_, &t->source, CLOCK_MONOTONIC, usec, 10'000, &EventLoop::onTimer, t.get()) < 0)
        return 0;
    const uint64_t id = t->id;
    timers_[id] = std::move(t);
    return id;
}

void EventLoop::cancel(uint64_t id) {
    auto it = timers_.find(id);
    if (it == timers_.end()) return;
    sd_event_source_unref(it->second->source);
    timers_.erase(it);
}

int EventLoop::onTimer(sd_event_source*, uint64_t, void* data) {
    auto* t = static_cast<Timer*>(data);
    EventLoop* loop = t->loop;
    auto fn = std::move(t->fn);
    loop->cancel(t->id); // frees t
    fn();
    return 0;
}

bool EventLoop::watchFd(int fd, std::function<void()> fn) {
    auto* holder = new std::function<void()>(std::move(fn));
    sd_event_source* source = nullptr;
    if (sd_event_add_io(event_, &source, fd, EPOLLIN, &EventLoop::onFd, holder) < 0) {
        delete holder;
        return false;
    }
    fds_.emplace_back(source, holder);
    return true;
}

int EventLoop::onFd(sd_event_source*, int, uint32_t, void* data) {
    (*static_cast<std::function<void()>*>(data))();
    return 0;
}

void EventLoop::exitOnSignals() {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
    sd_event_add_signal(event_, nullptr, SIGINT, nullptr, nullptr);  // default handler: exit the loop
    sd_event_add_signal(event_, nullptr, SIGTERM, nullptr, nullptr);
}

int EventLoop::run() { return sd_event_loop(event_); }

void EventLoop::exit(int code) { sd_event_exit(event_, code); }

} // namespace rec
