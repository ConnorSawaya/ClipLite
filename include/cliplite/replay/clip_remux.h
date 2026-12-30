#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cliplite::replay {

struct RemuxInput {
    std::wstring path;
    int64_t trim_start_ms = 0;
    int64_t duration_ms = 0;
};

// Remuxes already-encoded segments into one clip without re-encoding. Each
// segment contributes its selected source window, and offsets advance by the
// requested durations so sample padding cannot accumulate across segments.
// A nonzero trim_start_ms must land on a clean H.264 point; callers must
// re-encode a mid-GOP head window before passing it here.
bool remux_mp4s(const std::vector<RemuxInput>& inputs, const std::wstring& output);

}  // namespace cliplite::replay
