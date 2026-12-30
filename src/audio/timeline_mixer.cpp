#include "cliplite/audio/timeline_mixer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace cliplite::audio {

namespace {
constexpr double kDriftSmoothing = 0.02;   // per packet, so ~0.5 s at 10 ms packets
constexpr double kDriftStart = 480.0;      // start correcting at 10 ms
constexpr double kDriftStop = 24.0;        // stop within 0.5 ms
constexpr int64_t kJump = 2400;            // 50 ms: lost audio, not drift
constexpr int64_t kReportedGapJump = 240;  // 5 ms when the device says it lost data
}  // namespace

TimelineMixer::TimelineMixer(size_t sources)
    : ring_(static_cast<size_t>(kCapacity) * kChannels, 0.0f), sources_(sources) {}

void TimelineMixer::restart(int64_t position) {
    std::fill(ring_.begin(), ring_.end(), 0.0f);
    base_ = position;
    for (auto& s : sources_) {
        const bool live = s.live;
        s = Source{};
        s.live = live;
    }
}

void TimelineMixer::set_live(size_t source, bool live) {
    if (source >= sources_.size() || sources_[source].live == live) return;
    sources_[source] = Source{};
    sources_[source].live = live;
}

void TimelineMixer::mix_at(int64_t position, const float* stereo, uint32_t frames) {
    if (position < base_) {  // too late: that part has been handed out already
        const int64_t late = base_ - position;
        if (late >= frames) return;
        stereo += late * kChannels;
        frames -= static_cast<uint32_t>(late);
        position = base_;
    }
    const int64_t room = base_ + kCapacity - position;
    if (room <= 0) return;
    frames = static_cast<uint32_t>(std::min<int64_t>(frames, room));
    for (uint32_t i = 0; i < frames; ++i) {
        const size_t slot = static_cast<size_t>((position + i) & (kCapacity - 1)) * kChannels;
        ring_[slot] += stereo[i * kChannels];
        ring_[slot + 1] += stereo[i * kChannels + 1];
    }
}

void TimelineMixer::write(size_t source, int64_t at, const float* stereo, uint32_t frames,
                          bool discontinuity) {
    if (source >= sources_.size() || !stereo || frames == 0) return;
    Source& s = sources_[source];
    if (!s.live) return;

    if (at == kContinue) at = s.placed ? s.next : base_;
    if (!s.placed) {
        s.placed = true;
        s.next = at;
        s.drift = 0.0;
        s.stretching = false;
    }

    const int64_t error = at - s.next;
    const int64_t jump = discontinuity ? kReportedGapJump : kJump;
    if (error > jump) {
        s.next = at;  // samples are missing: leave silence where they belong
        s.drift = 0.0;
        s.stretching = false;
    } else if (error < -jump) {
        // Overlaps what this source already wrote; keep the first version.
        const int64_t repeat = -error;
        if (repeat >= frames) return;
        stereo += repeat * kChannels;
        frames -= static_cast<uint32_t>(repeat);
        s.drift = 0.0;
        s.stretching = false;
    } else {
        s.drift += (static_cast<double>(error) - s.drift) * kDriftSmoothing;
        if (!s.stretching && std::fabs(s.drift) > kDriftStart) s.stretching = true;
        else if (s.stretching && std::fabs(s.drift) < kDriftStop) s.stretching = false;
    }

    const float tail[kChannels] = {stereo[(frames - 1) * kChannels],
                                   stereo[(frames - 1) * kChannels + 1]};
    if (s.stretching && frames >= 100) {
        // Resample this packet to 0.5% more or fewer frames. Output i sits at
        // input position (i + 1) * frames / count - 1, so the packet starts right
        // after the previous one's last frame and ends exactly on its own.
        const uint32_t delta = std::max<uint32_t>(1, frames / 200);
        const uint32_t count = s.drift > 0 ? frames + delta : frames - delta;
        stretched_.resize(static_cast<size_t>(count) * kChannels);
        const double step = static_cast<double>(frames) / count;
        for (uint32_t i = 0; i < count; ++i) {
            const double x = (i + 1) * step - 1.0;
            const int64_t left = static_cast<int64_t>(std::floor(x));
            const float f = static_cast<float>(x - static_cast<double>(left));
            const int64_t right = std::min<int64_t>(left + 1, frames - 1);
            for (uint32_t c = 0; c < kChannels; ++c) {
                const float a = left < 0 ? s.last[c] : stereo[left * kChannels + c];
                const float b = stereo[right * kChannels + c];
                stretched_[static_cast<size_t>(i) * kChannels + c] = a + (b - a) * f;
            }
        }
        mix_at(s.next, stretched_.data(), count);
        s.next += count;
        s.drift -= static_cast<double>(count) - static_cast<double>(frames);
    } else {
        mix_at(s.next, stereo, frames);
        s.next += frames;
    }
    s.last[0] = tail[0];
    s.last[1] = tail[1];
}

uint32_t TimelineMixer::read(int64_t now, std::vector<float>* out) {
    // Wait for the slowest live source, but never longer than kMaxLatency.
    int64_t ready = now;
    for (const auto& s : sources_) {
        if (s.live) ready = std::min(ready, s.placed ? s.next : base_);
    }
    const int64_t end = std::max(ready, now - kMaxLatency);
    if (end <= base_) return 0;

    const uint32_t frames = static_cast<uint32_t>(std::min<int64_t>(end - base_, INT32_MAX));
    const size_t first = out->size();
    out->resize(first + static_cast<size_t>(frames) * kChannels, 0.0f);
    float* dst = out->data() + first;
    const uint32_t buffered = std::min<uint32_t>(frames, kCapacity);
    for (uint32_t i = 0; i < buffered; ++i) {
        const size_t slot = static_cast<size_t>((base_ + i) & (kCapacity - 1)) * kChannels;
        dst[i * kChannels] = ring_[slot];
        dst[i * kChannels + 1] = ring_[slot + 1];
        ring_[slot] = 0.0f;
        ring_[slot + 1] = 0.0f;
    }
    base_ += frames;  // beyond the ring there was nothing: resize() left silence
    return frames;
}

}  // namespace cliplite::audio
