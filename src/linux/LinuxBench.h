#pragma once

#include <string>
#include <vector>

namespace rec {

// Headless pipeline benchmark and check: `recordion --bench --session [options]`. Runs the real
// session (capture or synthetic frames -> VA-API -> replay buffer -> MP4) and prints stats.
int runLinuxBench(const std::vector<std::string>& args);

} // namespace rec
