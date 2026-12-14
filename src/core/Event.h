#pragma once

#include <cstdint>

namespace rec {

// A manual-reset event on an eventfd (Linux): set() wakes every waiter until reset(). The fd can
// also be polled together with others (FrameTimer, PipeWire, sd-event).
class Event {
public:
    Event();
    ~Event();
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;

    void set();
    void reset();
    bool isSet() const;
    // True if set within `timeoutMs` (-1 = forever).
    bool wait(int timeoutMs = -1) const;
    int fd() const { return fd_; }

private:
    int fd_ = -1;
};

} // namespace rec
