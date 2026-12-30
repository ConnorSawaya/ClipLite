#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace cliplite::audio {

// Mixes several 48 kHz stereo float sources onto one timeline, placing every
// packet by the time it was captured instead of by the order it arrived.
//
// That is what keeps a long recording in sync: desktop loopback delivers
// nothing at all while the PC is silent, a microphone runs on its own clock,
// and either device can vanish and come back. Gaps become silence, and a source
// whose clock slowly drifts is stretched by half a percent (inaudible) until it
// lines up again.
//
// Positions are timeline frame numbers (48,000 per second).
class TimelineMixer {
public:
    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint32_t kChannels = 2;
    // Longest time a quiet source may hold back the mix (120 ms).
    static constexpr int64_t kMaxLatency = kSampleRate * 120 / 1000;
    // Pass as `at` when the device gave no usable time stamp.
    static constexpr int64_t kContinue = INT64_MIN;

    explicit TimelineMixer(size_t sources);

    // Forgets everything and continues at `position`.
    void restart(int64_t position);

    // A source that is not live (device missing) never holds back the mix.
    void set_live(size_t source, bool live);

    // Adds `frames` stereo frames captured at timeline position `at`.
    // `discontinuity` says the device reported lost samples before this packet.
    void write(size_t source, int64_t at, const float* stereo, uint32_t frames,
               bool discontinuity = false);

    // Appends every frame that is final when the clock shows `now` to `out` and
    // returns how many. The result always continues where the last call ended.
    uint32_t read(int64_t now, std::vector<float>* out);

    int64_t position() const { return base_; }

private:
    struct Source {
        bool live = false;
        bool placed = false;      // has written since restart()/set_live()
        bool stretching = false;  // correcting clock drift
        int64_t next = 0;         // timeline position after its last frame
        double drift = 0.0;       // smoothed (wanted - actual) position
        float last[kChannels] = {};
    };

    void mix_at(int64_t position, const float* stereo, uint32_t frames);

    static constexpr uint32_t kCapacity = 16384;  // frames; a power of two (341 ms)

    std::vector<float> ring_;
    std::vector<float> stretched_;
    std::vector<Source> sources_;
    int64_t base_ = 0;  // first position not handed out yet
};

}  // namespace cliplite::audio
