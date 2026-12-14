#include "core/Log.h"
#include "core/Paths.h"
#include "linux/LinuxBench.h"

#include <cstdio>
#include <print>
#include <string>
#include <vector>

namespace rec {
int runLinuxApp(const std::vector<std::string>& args);
}

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
#ifdef NDEBUG
    const auto logLevel = rec::log::Level::Info;
#else
    const auto logLevel = rec::log::Level::Debug;
#endif

    if (!args.empty() && args[0] == "--bench") {
        // Its own file: the tray app keeps recordion.log open while it runs.
        rec::log::init(rec::paths::logDir(), logLevel, L"recordion-bench");
        const int rc = rec::runLinuxBench(args);
        rec::log::shutdown();
        std::fflush(stdout);
        return rc;
    }

    return rec::runLinuxApp(args); // opens the log itself (commands to a running app don't)
}
