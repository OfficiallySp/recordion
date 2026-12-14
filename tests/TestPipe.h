#pragma once

#include <cstdio>
#include <string>

// The tests write command lines for cmd.exe: ""C:\...\ffprobe.exe" args "file"", which cmd strips
// of its first quote and its last one. POSIX shells take the line as is, so strip them the same way.
inline FILE* openPipe(std::string cmd, const char* mode) {
#ifdef _WIN32
    return _popen(cmd.c_str(), mode);
#else
    if (!cmd.empty() && cmd.front() == '"') {
        cmd.erase(0, 1);
        if (const size_t last = cmd.rfind('"'); last != std::string::npos) cmd.erase(last, 1);
    }
    return popen(cmd.c_str(), mode[0] == 'w' ? "w" : "r"); // glibc rejects "rb"; pipes are binary
#endif
}

inline int closePipe(FILE* f) {
#ifdef _WIN32
    return _pclose(f);
#else
    return pclose(f);
#endif
}
