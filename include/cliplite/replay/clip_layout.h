#pragma once

#include <cstdint>
#include <vector>

namespace cliplite::replay {

inline constexpr uint32_t kAudioRate = 48000;
inline constexpr uint32_t kAudioPacketFrames = 1024;  // AAC

// One encoded picture or sound packet in the replay buffer. A 60 s replay holds
// about 6,500 of these, so they are kept small.
struct MediaPacket {
    uint32_t size : 30;  // bytes
    uint32_t video : 1;
    uint32_t key : 1;    // decodable without earlier pictures
    uint32_t index;      // picture: frame slot; sound: running packet number
};
static_assert(sizeof(MediaPacket) == 8);

// A stretch of bytes to copy from one buffer file.
struct CopyRange {
    uint32_t chunk;
    uint64_t offset;
    uint64_t size;
};

// Everything a clip consists of, in the order it is stored in the file.
struct ClipLayout {
    std::vector<MediaPacket> packets;
    std::vector<CopyRange> ranges;
    uint64_t media_bytes = 0;
    int64_t first_slot = 0;  // the key picture the clip starts with
    int64_t end_slot = 0;    // the last picture stays on screen until here
    // Sound frames before the first picture, which players skip. Negative when
    // the sound starts later than the picture.
    int64_t audio_skip = 0;
};

// Picks the packets that make up the frame slots [start_slot, end_slot). Playback
// can only begin at a key picture, so the clip starts at the last one that is not
// after start_slot. `chunks` are the buffer files from oldest to newest, each
// listing its packets in the order they are stored. `audio_delay` is the number of
// frames the sound decoder adds in front (AacEncoder::kDelay).
// The result has no packets when nothing playable is buffered.
ClipLayout plan_clip(const std::vector<const std::vector<MediaPacket>*>& chunks,
                     int64_t start_slot, int64_t end_slot, uint32_t fps, uint32_t audio_delay);

struct ClipFormat {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    std::vector<uint8_t> sps;           // H.264 parameter sets
    std::vector<uint8_t> pps;
    std::vector<uint8_t> audio_config;  // AudioSpecificConfig
    uint64_t created_unix = 0;          // seconds since 1970
};

// Builds the MP4 file up to its first media byte; the bytes of clip.ranges follow
// directly. With the index in front, the clip plays while it is still uploading.
std::vector<uint8_t> build_mp4_header(const ClipLayout& clip, const ClipFormat& format);

}  // namespace cliplite::replay
