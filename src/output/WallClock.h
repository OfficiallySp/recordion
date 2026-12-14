#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#include <cstdint>

namespace rec {

// A calendar time, for file names.
struct LocalTime {
    int year = 0;
    int month = 0; // 1-12
    int day = 0;   // 1-31
    int hour = 0;
    int minute = 0;
    int second = 0;
};

#ifdef _WIN32
using WallTime = FILETIME; // UTC
#else
struct WallTime {
    int64_t unix100ns = 0; // UTC, since 1970
};
#endif

namespace wallclock {

#ifdef _WIN32
inline WallTime now() {
    FILETIME t;
    GetSystemTimePreciseAsFileTime(&t);
    return t;
}

// Converts a QPC-timeline time to wall-clock time, given one instant known on both clocks.
inline FILETIME fromQpc(int64_t time100ns, int64_t anchorQpc100ns, FILETIME anchorWall) {
    ULARGE_INTEGER u{.LowPart = anchorWall.dwLowDateTime, .HighPart = anchorWall.dwHighDateTime};
    u.QuadPart += time100ns - anchorQpc100ns;
    return {u.LowPart, u.HighPart};
}

inline LocalTime toLocal(FILETIME utc) {
    SYSTEMTIME st{}, local{};
    FileTimeToSystemTime(&utc, &st);
    SystemTimeToTzSpecificLocalTime(nullptr, &st, &local);
    return {local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond};
}

inline int64_t toUnixSeconds(FILETIME t) {
    const ULARGE_INTEGER u{.LowPart = t.dwLowDateTime, .HighPart = t.dwHighDateTime};
    return static_cast<int64_t>(u.QuadPart / 10'000'000) - 11'644'473'600LL;
}
#else
inline WallTime now() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return {static_cast<int64_t>(ts.tv_sec) * 10'000'000 + ts.tv_nsec / 100};
}

// Converts a monotonic-timeline time to wall-clock time, given one instant known on both clocks.
inline WallTime fromQpc(int64_t time100ns, int64_t anchorQpc100ns, WallTime anchorWall) {
    return {anchorWall.unix100ns + (time100ns - anchorQpc100ns)};
}

inline int64_t toUnixSeconds(WallTime t) {
    return t.unix100ns >= 0 ? t.unix100ns / 10'000'000 : -((-t.unix100ns + 9'999'999) / 10'000'000);
}

inline LocalTime toLocal(WallTime utc) {
    const time_t seconds = static_cast<time_t>(toUnixSeconds(utc));
    tm t{};
    localtime_r(&seconds, &t);
    return {t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec};
}
#endif

} // namespace wallclock
} // namespace rec
