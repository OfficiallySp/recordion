#include "detect/Vdf.h"

#include <cctype>
#include <vector>

namespace rec {

std::multimap<std::string, std::string> parseVdf(std::string_view text) {
    std::multimap<std::string, std::string> out;
    std::vector<std::string> path;
    size_t i = 0;
    auto lower = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    std::string pendingKey;
    bool haveKey = false;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '"') {
            std::string token;
            for (++i; i < text.size() && text[i] != '"'; ++i) {
                if (text[i] == '\\' && i + 1 < text.size()) {
                    ++i;
                    token += text[i] == 'n' ? '\n' : text[i] == 't' ? '\t' : text[i];
                } else {
                    token += text[i];
                }
            }
            ++i;
            if (!haveKey) {
                pendingKey = lower(token);
                haveKey = true;
            } else {
                std::string full;
                for (const auto& p : path) full += p + "/";
                out.emplace(full + pendingKey, token);
                haveKey = false;
            }
        } else if (c == '{') {
            if (haveKey) path.push_back(pendingKey);
            haveKey = false;
            ++i;
        } else if (c == '}') {
            if (!path.empty()) path.pop_back();
            haveKey = false;
            ++i;
        } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n') ++i;
        } else {
            ++i;
        }
    }
    return out;
}

} // namespace rec
