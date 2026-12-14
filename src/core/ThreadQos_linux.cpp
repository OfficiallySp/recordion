#include "core/ThreadQos.h"

#include "core/Utf.h"

#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace rec::qos {
namespace {

constexpr int kIoprioClassShift = 13;
constexpr int kIoprioClassBe = 2;
constexpr int kIoprioWhoProcess = 1; // a thread id counts as a "process" here

int getIoprio() { return static_cast<int>(syscall(SYS_ioprio_get, kIoprioWhoProcess, 0)); }
void setIoprio(int value) { syscall(SYS_ioprio_set, kIoprioWhoProcess, 0, value); }

} // namespace

void setThreadName(const wchar_t* name) {
    std::string n = narrow(name);
    if (n.size() > 15) n.resize(15); // the kernel's limit
    pthread_setname_np(pthread_self(), n.c_str());
}

// Linux schedules threads well without hints, and raising a thread's priority needs privileges.
void setEcoQos() {}
void setHighQos() {}

MmcssScope::MmcssScope(const wchar_t*) {}
MmcssScope::~MmcssScope() = default;

// Lower CPU and the lowest best-effort I/O priority (not "idle", which a game loading shaders could
// starve for a long time). Raised niceness can't be lowered again without privileges, so it stays;
// the threads that use this scope live for as long as it.
BackgroundModeScope::BackgroundModeScope() {
    const auto tid = static_cast<id_t>(gettid());
    oldNice_ = getpriority(PRIO_PROCESS, tid);
    oldIoprio_ = getIoprio();
    setpriority(PRIO_PROCESS, tid, 10);
    setIoprio((kIoprioClassBe << kIoprioClassShift) | 7);
    active_ = true;
}

BackgroundModeScope::~BackgroundModeScope() {
    if (!active_) return;
    if (oldIoprio_ >= 0) setIoprio(oldIoprio_);
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), oldNice_); // may fail; harmless
}

} // namespace rec::qos
