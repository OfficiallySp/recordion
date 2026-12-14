#include "core/FrameTimer.h"

#include "core/Clock.h"

#include <poll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>

namespace rec {

FrameTimer::FrameTimer(uint32_t fpsNum, uint32_t fpsDen) : fpsNum_(fpsNum), fpsDen_(fpsDen) {
    timer_ = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    start100ns_ = clock::now100ns();
}

FrameTimer::~FrameTimer() {
    if (timer_ >= 0) close(timer_);
}

int64_t FrameTimer::interval100ns() const { return clock::kTicksPerSecond * fpsDen_ / fpsNum_; }

int64_t FrameTimer::tickTime100ns() const {
    // Computed from the index (not accumulated) so rounding never drifts.
    return start100ns_ + static_cast<int64_t>(index_) * clock::kTicksPerSecond * fpsDen_ / fpsNum_;
}

bool FrameTimer::waitNext(Cancel cancel) {
    ++index_;
    const int64_t now = clock::now100ns();
    if (now - tickTime100ns() > interval100ns()) {
        // Fell behind (e.g. system stall): jump to the most recent tick instead of catching up.
        const auto behind = static_cast<uint64_t>((now - start100ns_) * fpsNum_ / (clock::kTicksPerSecond * fpsDen_));
        skipped_ += behind - index_ + 1;
        index_ = behind + 1;
    }
    const int64_t due = tickTime100ns();
    if (due <= now) {
        if (cancel < 0) return true;
        pollfd p{cancel, POLLIN, 0};
        return poll(&p, 1, 0) <= 0; // due already: only a pending cancel stops it
    }

    // Absolute deadline on CLOCK_MONOTONIC, the clock now100ns() reads: no drift, no rounding.
    itimerspec spec{};
    spec.it_value.tv_sec = due / clock::kTicksPerSecond;
    spec.it_value.tv_nsec = (due % clock::kTicksPerSecond) * 100;
    timerfd_settime(timer_, TFD_TIMER_ABSTIME, &spec, nullptr);
    pollfd fds[2] = {{timer_, POLLIN, 0}, {cancel, POLLIN, 0}};
    for (;;) {
        const int r = poll(fds, cancel >= 0 ? 2 : 1, -1);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return false;
        if (cancel >= 0 && (fds[1].revents & POLLIN)) return false;
        if (fds[0].revents & POLLIN) {
            uint64_t expirations = 0;
            [[maybe_unused]] auto n = read(timer_, &expirations, sizeof(expirations));
            return true;
        }
    }
}

} // namespace rec
