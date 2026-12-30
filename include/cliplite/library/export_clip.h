#pragma once

#include <cstdint>
#include <string>

namespace cliplite::library {

// Exports [start_ms, end_ms) of `input` into a new MP4 at `output`. The video is
// decoded and re-encoded so the export starts on the requested frame instead of
// retaining keyframe pre-roll. Final duration is bounded by video-frame and
// AAC-packet granularity.
bool export_trimmed(const std::wstring& input, const std::wstring& output, int64_t start_ms,
                    int64_t end_ms);

}  // namespace cliplite::library
