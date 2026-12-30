#pragma once

#include <cstdint>

namespace cliplite::replay {

// All media times in the recorder are 100 ns units.
inline constexpr int64_t kHnsPerSecond = 10'000'000;
inline constexpr int64_t kHnsPerMs = 10'000;

// Maps desktop updates, which arrive whenever a game presents, onto a constant
// frame rate timeline that starts at 0.
//
// A slot takes the desktop image that was presented within 3/4 of a slot of its
// nominal time, and repeats the previous image when there was none. Because the
// two edges are 1.5 slots apart, present jitter cannot flip neighbouring frames
// between "repeated" and "dropped"; a free-running timer that samples a 60 Hz
// display 60 times a second does exactly that whenever the two drift into phase.
class FramePacer {
public:
    explicit FramePacer(uint32_t fps) : fps_(fps == 0 ? 30 : fps) {}

    uint32_t fps() const { return fps_; }
    int64_t next_slot() const { return next_; }
    int64_t slot_time(int64_t slot) const { return slot * kHnsPerSecond / fps_; }
    int64_t slot_length() const { return kHnsPerSecond / fps_; }

    // Before this, an image could only be a second one for the previous slot.
    int64_t open_time() const { return slot_time(next_) - slot_length() * 3 / 4; }
    // Past this, the next slot has to repeat the previous image.
    int64_t close_time() const { return slot_time(next_) + slot_length() * 3 / 4; }

    // Claims the next slot and returns its time stamp.
    int64_t take() { return slot_time(next_++); }

    // Leaves out the slots a stall made pointless: the image before them simply
    // stays on screen longer. Returns how many were skipped.
    int64_t skip_until(int64_t time) {
        int64_t skipped = 0;
        const int64_t target = time * fps_ / kHnsPerSecond;
        if (target > next_) {
            skipped = target - next_;
            next_ = target;
        }
        return skipped;
    }

private:
    uint32_t fps_;
    int64_t next_ = 0;
};

}  // namespace cliplite::replay
