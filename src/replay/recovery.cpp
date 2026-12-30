#include "cliplite/replay/recovery.h"

#include <windows.h>

#include <filesystem>

#include "cliplite/log.h"

namespace cliplite::replay {

void cleanup_buffer(const std::wstring& buffer_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(buffer_dir, ec)) return;
    int removed = 0;
    // Step by hand: the range-for form throws when a file vanishes meanwhile.
    std::filesystem::directory_iterator it(buffer_dir, ec);
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto& entry = *it;
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec)) continue;
        const std::wstring name = entry.path().filename().wstring();
        // Current buffer files: chunk_<pid>_<n>.bin. Older versions left
        // segment_<id>.tmp.mp4 and segment_<id>.app_<pid>.wav behind.
        const bool is_chunk = name.rfind(L"chunk_", 0) == 0 && name.size() >= 4 &&
                              name.compare(name.size() - 4, 4, L".bin") == 0;
        const bool is_segment = name.rfind(L"segment_", 0) == 0 && name.size() >= 12 &&
                                name.compare(name.size() - 8, 8, L".tmp.mp4") == 0;
        const bool is_stem = name.rfind(L"segment_", 0) == 0 &&
                             name.find(L".app_") != std::wstring::npos && name.size() >= 4 &&
                             name.compare(name.size() - 4, 4, L".wav") == 0;
        if (is_chunk || is_segment || is_stem) {
            if (std::filesystem::remove(entry.path(), file_ec)) ++removed;
        }
    }
    if (removed > 0) CL_INFO("Recovery", "removed " + std::to_string(removed) + " leftover buffer file(s)");
}

int64_t free_disk_bytes(const std::wstring& path) {
    ULARGE_INTEGER free_avail{};
    ULARGE_INTEGER total{};
    ULARGE_INTEGER total_free{};
    if (GetDiskFreeSpaceExW(path.c_str(), &free_avail, &total, &total_free)) {
        return static_cast<int64_t>(free_avail.QuadPart);
    }
    return -1;
}

}  // namespace cliplite::replay
