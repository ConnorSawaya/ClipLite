#pragma once

#include <array>
#include <optional>
#include <string>

namespace cliplite::util {

using Version = std::array<int, 3>;

// "v1.2.3", "1.2.3", "1.2" -> {1, 2, 3 or 0}. Anything else, such as "v2.0-beta",
// is not a version that people should be updated to.
inline std::optional<Version> parse_version(const std::string& text) {
    Version v{};
    size_t at = !text.empty() && (text[0] == 'v' || text[0] == 'V') ? 1 : 0;
    for (size_t part = 0; part < v.size(); ++part) {
        const size_t begin = at;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9' && at - begin < 6)
            v[part] = v[part] * 10 + (text[at++] - '0');
        if (at == begin) return std::nullopt;
        if (at == text.size()) return part == 0 ? std::nullopt : std::optional<Version>(v);
        if (text[at++] != '.') return std::nullopt;
    }
    return std::nullopt;
}

}  // namespace cliplite::util
