#include "test_main.h"

#include <cmath>
#include <cstdint>

#include "cliplite/audio/timeline_mixer.h"

using cliplite::audio::TimelineMixer;

namespace {
std::vector<float> block(uint32_t frames, float value) {
    return std::vector<float>(static_cast<size_t>(frames) * 2, value);
}
}  // namespace

TEST(mixer_puts_packets_where_they_were_captured) {
    TimelineMixer m(2);
    m.set_live(0, true);
    m.set_live(1, true);
    m.write(0, 0, block(480, 0.25f).data(), 480);
    m.write(1, 240, block(480, 0.5f).data(), 480);
    std::vector<float> out;
    CHECK_EQ(m.read(480, &out), 480u);
    CHECK_EQ(out[0], 0.25f);
    CHECK_EQ(out[2 * 239], 0.25f);
    CHECK_EQ(out[2 * 240], 0.75f);
}

TEST(mixer_fills_the_time_of_a_silent_desktop) {
    TimelineMixer m(1);
    m.set_live(0, true);
    std::vector<float> out;
    // Nothing arrives, yet after the maximum latency time goes on.
    CHECK_EQ(m.read(48000, &out), static_cast<uint32_t>(48000 - TimelineMixer::kMaxLatency));
    for (const float v : out) CHECK_EQ(v, 0.0f);
    // Sound that starts now lands at its own time.
    m.write(0, 48000, block(480, 1.0f).data(), 480);
    out.clear();
    m.read(48480, &out);
    CHECK_EQ(static_cast<int64_t>(out.size() / 2), TimelineMixer::kMaxLatency + 480);
    CHECK_EQ(out[2 * (TimelineMixer::kMaxLatency - 1)], 0.0f);
    CHECK_EQ(out[2 * TimelineMixer::kMaxLatency], 1.0f);
}

TEST(mixer_missing_device_does_not_hold_back_the_other) {
    TimelineMixer m(2);
    m.set_live(0, true);
    m.write(0, 0, block(960, 0.5f).data(), 960);
    std::vector<float> out;
    CHECK_EQ(m.read(960, &out), 960u);
}

TEST(mixer_follows_a_drifting_microphone_clock) {
    // The microphone delivers 47,990 frames per second instead of 48,000.
    TimelineMixer m(1);
    m.set_live(0, true);
    std::vector<float> out;
    int64_t sent = 0;
    int64_t worst = 0;
    for (int i = 0; i < 100 * 600; ++i) {  // ten minutes
        const int64_t at = static_cast<int64_t>(static_cast<double>(sent) * 48000.0 / 47990.0);
        m.write(0, at, block(480, 0.1f).data(), 480);
        sent += 480;
        out.clear();
        m.read(at + 480, &out);
        worst = std::max(worst, at + 480 - m.position());
    }
    CHECK(worst < 1500);  // stays within 30 ms instead of drifting 125 ms
}

TEST(mixer_ignores_sound_from_before_a_cut) {
    TimelineMixer m(1);
    m.set_live(0, true);
    m.write(0, 0, block(4800, 0.5f).data(), 4800);
    std::vector<float> out;
    m.read(4800, &out);
    m.write(0, 960, block(480, 0.9f).data(), 480);  // stamped before the resume point
    m.write(0, 4800, block(480, 0.25f).data(), 480);
    out.clear();
    CHECK_EQ(m.read(5280, &out), 480u);
    CHECK_EQ(out[0], 0.25f);
}
