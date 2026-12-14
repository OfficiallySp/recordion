#pragma once

#include <map>
#include <string>
#include <string_view>

namespace rec {

// Key/value pairs of a Valve KeyValues (.vdf/.acf) text file, flattened: nested keys are joined
// with '/', e.g. "AppState/name", "libraryfolders/1/path". Keys are lower-cased.
std::multimap<std::string, std::string> parseVdf(std::string_view text);

} // namespace rec
