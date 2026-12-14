#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

namespace rec::qos {

void setThreadName(const wchar_t* name);

// Lets the OS run this thread on efficiency cores / at low clocks. For UI and detection threads.
void setEcoQos();
// Opts this thread out of power throttling. For capture, encode and audio threads.
void setHighQos();

// Registers the calling thread with MMCSS for its lifetime ("Capture", "Pro Audio", ...).
// Linux has no equivalent (PipeWire's own threads already run realtime); there it does nothing.
class MmcssScope {
public:
    explicit MmcssScope(const wchar_t* task);
    ~MmcssScope();
    MmcssScope(const MmcssScope&) = delete;
    MmcssScope& operator=(const MmcssScope&) = delete;

private:
#ifdef _WIN32
    HANDLE handle_ = nullptr;
#endif
};

// Background I/O + memory priority for the calling thread for its lifetime (file writing).
class BackgroundModeScope {
public:
    BackgroundModeScope();
    ~BackgroundModeScope();
    BackgroundModeScope(const BackgroundModeScope&) = delete;
    BackgroundModeScope& operator=(const BackgroundModeScope&) = delete;

private:
    bool active_ = false;
#ifndef _WIN32
    int oldNice_ = 0;
    int oldIoprio_ = -1;
#endif
};

} // namespace rec::qos
