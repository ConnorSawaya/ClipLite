#include "test_main.h"

#include "cliplite/app/updater.h"

using cliplite::app::quiet_moment;

TEST(update_never_interrupts_a_game) {
    CHECK(!quiet_moment(true, false, MAXULONGLONG));
    CHECK(!quiet_moment(true, true, MAXULONGLONG));
}

TEST(update_waits_for_a_short_pause) {
    CHECK(!quiet_moment(false, false, 14'999));
    CHECK(quiet_moment(false, false, 15'000));
}

TEST(update_waits_longer_while_the_library_is_open) {
    CHECK(!quiet_moment(false, true, 299'999));
    CHECK(quiet_moment(false, true, 300'000));
}
