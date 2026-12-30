#include "test_main.h"

#include "cliplite/encoder/h264_bitstream.h"

using cliplite::encoder::annexb_to_mp4;
using cliplite::encoder::H264Headers;
using Bytes = std::vector<uint8_t>;

TEST(h264_converts_units_and_takes_out_the_headers) {
    const Bytes in = {0, 0, 0, 1, 0x09, 0x10,                    // delimiter
                      0, 0, 0, 1, 0x67, 0x64, 0x00, 0x2A, 0x11,  // SPS
                      0, 0, 1,    0x68, 0xEE,                    // PPS
                      0, 0, 0, 1, 0x65, 0xAA, 0xBB, 0xCC};       // key picture
    Bytes out;
    H264Headers h;
    CHECK(annexb_to_mp4(in.data(), in.size(), &out, &h));
    CHECK(h.complete());
    CHECK(h.sps == Bytes({0x67, 0x64, 0x00, 0x2A, 0x11}));
    CHECK(h.pps == Bytes({0x68, 0xEE}));
    CHECK(out == Bytes({0, 0, 0, 4, 0x65, 0xAA, 0xBB, 0xCC}));
}

TEST(h264_keeps_several_slices_of_one_picture) {
    const Bytes in = {0, 0, 1, 0x41, 1, 2, 0, 0, 0, 1, 0x41, 3};
    Bytes out;
    H264Headers h;
    CHECK(annexb_to_mp4(in.data(), in.size(), &out, &h));
    CHECK(out == Bytes({0, 0, 0, 3, 0x41, 1, 2, 0, 0, 0, 2, 0x41, 3}));
}

TEST(h264_packet_without_a_picture_is_reported) {
    const Bytes in = {0, 0, 1, 0x67, 1, 2, 3, 0, 0, 1, 0x68, 4};
    Bytes out;
    H264Headers h;
    CHECK(!annexb_to_mp4(in.data(), in.size(), &out, &h));
    CHECK(out.empty());
    CHECK(!annexb_to_mp4(nullptr, 0, &out, &h));
}
