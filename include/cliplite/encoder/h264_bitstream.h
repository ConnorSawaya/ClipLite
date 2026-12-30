#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace cliplite::encoder {

// The two parameter sets a decoder needs before the first picture.
struct H264Headers {
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    bool complete() const { return sps.size() >= 4 && !pps.empty(); }
};

// Converts one encoder output packet (Annex B: units separated by 00 00 01) to
// the form MP4 stores (each unit prefixed with its 4-byte big-endian length) and
// replaces `out` with it. Parameter sets are moved to `headers`; access unit
// delimiters and filler are dropped. Returns true if the packet holds a picture.
bool annexb_to_mp4(const uint8_t* data, size_t size, std::vector<uint8_t>* out,
                   H264Headers* headers);

}  // namespace cliplite::encoder
