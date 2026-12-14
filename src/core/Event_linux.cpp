#include "core/Event.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>

namespace rec {

Event::Event() : fd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

Event::~Event() {
    if (fd_ >= 0) close(fd_);
}

// The counter is never read down by waiters, so once set it stays readable (manual reset).
void Event::set() {
    const uint64_t one = 1;
    [[maybe_unused]] auto n = write(fd_, &one, sizeof(one));
}

void Event::reset() {
    uint64_t value = 0;
    [[maybe_unused]] auto n = read(fd_, &value, sizeof(value));
}

bool Event::isSet() const { return wait(0); }

bool Event::wait(int timeoutMs) const {
    pollfd p{fd_, POLLIN, 0};
    for (;;) {
        const int r = poll(&p, 1, timeoutMs);
        if (r > 0) return true;
        if (r == 0) return false;
        if (errno != EINTR) return false;
    }
}

} // namespace rec
