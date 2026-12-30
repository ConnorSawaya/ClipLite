#include "test_main.h"

#include "cliplite/replay/frame_pacer.h"

using namespace cliplite::replay;

TEST(frame_pacer_slots_are_exact_over_hours) {
    FramePacer p(60);
    CHECK_EQ(p.slot_time(60 * 3600 * 10), 36000 * kHnsPerSecond);
}

TEST(frame_pacer_skips_to_the_slot_a_late_picture_belongs_to) {
    FramePacer p(60);
    p.take();
    // 100 ms later: slots 1..5 are over, slot 6 is due exactly now.
    const int64_t now = 100 * kHnsPerMs;
    CHECK_EQ(p.skip_until(now + p.slot_length() / 4), 5);
    CHECK_EQ(p.next_slot(), 6);
    CHECK(now >= p.open_time());
    CHECK(now <= p.close_time());
}

TEST(frame_pacer_never_goes_back) {
    FramePacer p(30);
    for (int i = 0; i < 10; ++i) p.take();
    CHECK_EQ(p.skip_until(0), 0);
    CHECK_EQ(p.next_slot(), 10);
}

TEST(frame_pacer_keeps_every_picture_of_a_jittery_60hz_screen) {
    FramePacer p(60);
    int64_t taken = 0;
    int64_t skipped = 0;
    for (int i = 0; i < 600; ++i) {
        // Pictures arrive up to 6 ms early or late, at the worst phase.
        const int64_t jitter = ((i * 7919) % 13 - 6) * kHnsPerMs;
        const int64_t at = i * kHnsPerSecond / 60 + p.slot_length() / 4 + jitter;
        if (at < p.open_time()) continue;
        skipped += p.skip_until(at + p.slot_length() / 4);
        p.take();
        ++taken;
    }
    CHECK(taken >= 595);
    CHECK(skipped <= 5);
}
