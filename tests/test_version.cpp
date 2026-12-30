#include "test_main.h"

#include "cliplite/util/version.h"

using cliplite::util::parse_version;
using cliplite::util::Version;

TEST(version_reads_release_tags) {
    CHECK(parse_version("v0.2.0") == Version({0, 2, 0}));
    CHECK(parse_version("1.10") == Version({1, 10, 0}));
    CHECK(*parse_version("v0.10.0") > *parse_version("v0.9.9"));
    CHECK(*parse_version("v1.0.0") > *parse_version("v0.99.99"));
}

TEST(version_rejects_everything_else) {
    for (const char* text : {"", "v", "latest", "2", "v1.", "v1..2", "v1.2.3.4", "v2.0-beta",
                             "v1.2.3/../x", "v1.2.3 ", "1234567.0"})
        CHECK(!parse_version(text));
}
