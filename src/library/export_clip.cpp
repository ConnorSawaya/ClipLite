#include "cliplite/library/export_clip.h"

#include "cliplite/library/video_edit.h"

namespace cliplite::library {

bool export_trimmed(const std::wstring& input, const std::wstring& output, int64_t start_ms,
                    int64_t end_ms) {
    if (input.empty() || output.empty() || start_ms < 0 || end_ms <= start_ms) return false;

    EditOptions options;
    options.start_ms = start_ms;
    options.end_ms = end_ms;
    return edit_video(input, output, options, {});
}

}  // namespace cliplite::library
