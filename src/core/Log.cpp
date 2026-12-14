#include "core/Log.h"

#include "core/Utf.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/file.h>
#include <sys/time.h>
#include <unistd.h>

#include <ctime>
#endif

#include <cstdio>
#include <mutex>

namespace rec::log {
namespace {

constexpr uintmax_t kMaxLogBytes = 4 * 1024 * 1024;

std::mutex g_mutex;
FILE* g_file = nullptr;
Level g_minLevel = Level::Info;

const char* levelName(Level l) {
    switch (l) {
    case Level::Debug: return "DBG";
    case Level::Info: return "INF";
    case Level::Warn: return "WRN";
    case Level::Error: return "ERR";
    }
    return "???";
}

} // namespace

void init(const std::filesystem::path& dir, Level minLevel, const std::wstring& name) {
    std::scoped_lock lock(g_mutex);
    g_minLevel = minLevel;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto path = dir / (name + L".log");
    if (std::filesystem::file_size(path, ec) > kMaxLogBytes && !ec)
        std::filesystem::rename(path, dir / (name + L".old.log"), ec);
#ifdef _WIN32
    g_file = _wfsopen(path.c_str(), L"ab", _SH_DENYWR);
#else
    g_file = std::fopen(path.c_str(), "ab");
    // Like _SH_DENYWR: a second instance (or the bench) must not interleave lines into this file.
    if (g_file && flock(fileno(g_file), LOCK_EX | LOCK_NB) != 0) {
        std::fclose(g_file);
        g_file = nullptr;
    }
#endif
}

void shutdown() {
    std::scoped_lock lock(g_mutex);
    if (g_file) {
        fclose(g_file);
        g_file = nullptr;
    }
}

void write(Level level, std::string_view message) {
    if (level < g_minLevel) return;
#ifdef _WIN32
    SYSTEMTIME t;
    GetLocalTime(&t);
    const std::string line = std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} [{}] {:5} {}\n", t.wYear, t.wMonth,
                                         t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, levelName(level),
                                         GetCurrentThreadId(), message);
#ifndef NDEBUG
    OutputDebugStringW(widen(line).c_str());
#endif
#else
    timeval tv{};
    gettimeofday(&tv, nullptr);
    tm t{};
    localtime_r(&tv.tv_sec, &t);
    const std::string line = std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} [{}] {:5} {}\n", t.tm_year + 1900,
                                         t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, tv.tv_usec / 1000,
                                         levelName(level), gettid(), message);
#ifndef NDEBUG
    std::fputs(line.c_str(), stderr); // the debugger's output window, on Linux: the terminal
#endif
#endif
    std::scoped_lock lock(g_mutex);
    if (g_file) {
        // Logging is rare (a few lines a minute), so flush every line: a crash must not lose the
        // messages that explain it.
        fwrite(line.data(), 1, line.size(), g_file);
        fflush(g_file);
    }
}

} // namespace rec::log
