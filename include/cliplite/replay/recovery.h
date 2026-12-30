#pragma once

#include <cstdint>
#include <string>

namespace cliplite::replay {

// Deletes buffer files a previous run left behind (chunk_*.bin, and the segment_*
// files of older versions). Call at startup.
void cleanup_buffer(const std::wstring& buffer_dir);

// Free space (bytes) on the volume containing `path`, or -1 on failure.
int64_t free_disk_bytes(const std::wstring& path);

}  // namespace cliplite::replay
