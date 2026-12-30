#include "test_main.h"

#include <cstdint>
#include <cstring>

#include "cliplite/replay/clip_layout.h"

using namespace cliplite::replay;

namespace {
constexpr uint32_t kFps = 60;
constexpr uint32_t kDelay = 1024;
using Chunk = std::vector<MediaPacket>;

MediaPacket packet(bool video, uint32_t index, bool key, uint32_t size) {
    MediaPacket p{};
    p.video = video ? 1 : 0;
    p.index = index;
    p.key = key ? 1 : 0;
    p.size = size;
    return p;
}

// `seconds` of recording: a key picture every second, a new chunk every two, the
// sound arriving 100 ms before the pictures it belongs to.
std::vector<Chunk> record(uint32_t seconds) {
    std::vector<Chunk> chunks(1);
    uint32_t sound = 0;
    for (uint32_t slot = 0; slot < seconds * kFps; ++slot) {
        if (slot > 0 && slot % (2 * kFps) == 0) chunks.emplace_back();
        chunks.back().push_back(packet(true, slot, slot % kFps == 0, 1000 + slot % 7));
        while (static_cast<uint64_t>(sound) * 1024 < (slot + 7ull) * 48000 / kFps)
            chunks.back().push_back(packet(false, sound++, false, 500));
    }
    return chunks;
}

std::vector<const Chunk*> refs(const std::vector<Chunk>& chunks) {
    std::vector<const Chunk*> out;
    for (const auto& c : chunks) out.push_back(&c);
    return out;
}

uint32_t be32(const std::vector<uint8_t>& v, size_t at) {
    return static_cast<uint32_t>(v[at]) << 24 | v[at + 1] << 16 | v[at + 2] << 8 | v[at + 3];
}

size_t find_box(const std::vector<uint8_t>& v, const char* type, size_t from = 0) {
    for (size_t i = from; i + 4 <= v.size(); ++i)
        if (std::memcmp(v.data() + i, type, 4) == 0) return i - 4;
    return std::string::npos;
}

ClipFormat format() {
    ClipFormat f;
    f.width = 1920;
    f.height = 1080;
    f.fps = kFps;
    f.sps = {0x67, 0x64, 0x00, 0x2A, 0x01};
    f.pps = {0x68, 0xEE};
    f.audio_config = {0x11, 0x90};
    return f;
}
}  // namespace

TEST(clip_starts_at_the_last_key_picture_before_the_window) {
    const auto chunks = record(10);
    const ClipLayout clip = plan_clip(refs(chunks), 250, 600, kFps, kDelay);
    CHECK_EQ(clip.first_slot, 240);
    CHECK_EQ(clip.end_slot, 600);
    int64_t pictures = 0;
    for (const auto& p : clip.packets) pictures += p.video;
    CHECK_EQ(pictures, 360);
}

TEST(clip_is_as_long_as_there_is_when_the_buffer_is_short) {
    const auto chunks = record(3);
    const ClipLayout clip = plan_clip(refs(chunks), -3400, 180, kFps, kDelay);
    CHECK_EQ(clip.first_slot, 0);
    CHECK_EQ(clip.end_slot, 180);
}

TEST(clip_sound_covers_the_whole_picture) {
    const auto chunks = record(10);
    const ClipLayout clip = plan_clip(refs(chunks), 240, 600, kFps, kDelay);
    int64_t first = -1;
    int64_t last = -1;
    for (const auto& p : clip.packets) {
        if (p.video) continue;
        if (first < 0) first = p.index;
        else CHECK_EQ(static_cast<int64_t>(p.index), last + 1);
        last = p.index;
    }
    const int64_t start = 240 * 48000 / kFps;
    CHECK(clip.audio_skip >= 0 && clip.audio_skip < 1024);
    CHECK_EQ(first * 1024 - kDelay + clip.audio_skip, start);
    CHECK((last + 1) * 1024 - kDelay >= 600 * 48000 / kFps);
}

TEST(clip_ranges_match_the_packets) {
    const auto chunks = record(9);
    const ClipLayout clip = plan_clip(refs(chunks), 300, 500, kFps, kDelay);
    uint64_t packets = 0;
    uint64_t ranges = 0;
    for (const auto& p : clip.packets) packets += p.size;
    for (const auto& r : clip.ranges) ranges += r.size;
    CHECK_EQ(packets, clip.media_bytes);
    CHECK_EQ(ranges, clip.media_bytes);
}

TEST(clip_without_a_key_picture_is_empty) {
    std::vector<Chunk> chunks(1);
    chunks[0].push_back(packet(true, 5, false, 10));
    CHECK(plan_clip(refs(chunks), 0, 10, kFps, kDelay).packets.empty());
    CHECK(plan_clip({}, 0, 10, kFps, kDelay).packets.empty());
}

TEST(clip_header_points_at_the_media) {
    const auto chunks = record(6);
    const ClipLayout clip = plan_clip(refs(chunks), 120, 360, kFps, kDelay);
    const auto header = build_mp4_header(clip, format());
    CHECK_EQ(find_box(header, "ftyp"), 0u);
    const size_t mdat = find_box(header, "mdat");
    CHECK_EQ(mdat + 8, header.size());
    CHECK_EQ(static_cast<uint64_t>(be32(header, mdat)), clip.media_bytes + 8);
    // The first picture is the first packet of this clip's first run.
    const size_t stco = find_box(header, "stco");
    CHECK(be32(header, stco + 16) >= header.size());
    CHECK(be32(header, stco + 16) < header.size() + 6000);  // after a little sound
    // moov ends exactly where mdat begins.
    const size_t moov = find_box(header, "moov");
    CHECK_EQ(moov + be32(header, moov), mdat);
}

TEST(clip_header_stores_a_still_picture_as_one_long_one) {
    std::vector<Chunk> chunks(1);
    chunks[0] = {packet(true, 0, true, 100), packet(true, 6, false, 10), packet(true, 12, false, 10)};
    const ClipLayout clip = plan_clip(refs(chunks), 0, 30, kFps, kDelay);
    const auto header = build_mp4_header(clip, format());
    const size_t stts = find_box(header, "stts");
    CHECK_EQ(be32(header, stts + 12), 2u);
    CHECK_EQ(be32(header, stts + 16), 2u);
    CHECK_EQ(be32(header, stts + 20), 6u * 256);
    CHECK_EQ(be32(header, stts + 28), 18u * 256);
}

TEST(clip_header_uses_wide_positions_for_huge_clips) {
    std::vector<Chunk> chunks(1);
    for (uint32_t i = 0; i < 5; ++i)
        chunks[0].push_back(packet(true, i, i == 0, 0x3FFFFFFF));
    const ClipLayout clip = plan_clip(refs(chunks), 0, 5, kFps, kDelay);
    const auto header = build_mp4_header(clip, format());
    CHECK(find_box(header, "co64") != std::string::npos);
    CHECK_EQ(find_box(header, "stco"), std::string::npos);
}
