#include "core/Clock.h"

#include <time.h>

namespace rec::clock {

// On Linux the shared timeline is CLOCK_MONOTONIC, the clock PipeWire stamps video and audio with.
int64_t qpcFrequency() { return 1'000'000'000; }

int64_t qpcRaw() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

int64_t now100ns() { return qpcRaw() / 100; }

} // namespace rec::clock
