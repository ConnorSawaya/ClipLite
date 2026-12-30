#include "cliplite/encoder/h264_bitstream.h"

#include <cstring>

namespace cliplite::encoder {

namespace {

// Offset of the next 00 00 01 at or after `from`, or `size` when there is none.
size_t find_start_code(const uint8_t* d, size_t size, size_t from) {
    size_t i = from;
    while (i + 3 <= size) {
        // Compressed data is rarely zero, so look for the third byte first.
        const void* hit = std::memchr(d + i + 2, 1, size - i - 2);
        if (!hit) return size;
        const size_t one = static_cast<size_t>(static_cast<const uint8_t*>(hit) - d);
        if (d[one - 1] == 0 && d[one - 2] == 0) return one - 2;
        i = one - 1;
    }
    return size;
}

}  // namespace

bool annexb_to_mp4(const uint8_t* data, size_t size, std::vector<uint8_t>* out,
                   H264Headers* headers) {
    out->clear();
    if (!data || size < 4) return false;
    out->reserve(size + 16);

    bool picture = false;
    size_t code = find_start_code(data, size, 0);
    while (code < size) {
        const size_t begin = code + 3;
        const size_t next = find_start_code(data, size, begin);
        size_t end = next;
        while (end > begin && data[end - 1] == 0) --end;  // trailing / 4-byte start code zeros
        code = next;
        if (end <= begin) continue;

        const uint8_t type = data[begin] & 0x1f;
        if (type == 7) {
            headers->sps.assign(data + begin, data + end);
            continue;
        }
        if (type == 8) {
            headers->pps.assign(data + begin, data + end);
            continue;
        }
        if (type == 9 || type == 12) continue;  // access unit delimiter, filler
        if (type >= 1 && type <= 5) picture = true;

        const uint32_t length = static_cast<uint32_t>(end - begin);
        const uint8_t prefix[4] = {
            static_cast<uint8_t>(length >> 24), static_cast<uint8_t>(length >> 16),
            static_cast<uint8_t>(length >> 8), static_cast<uint8_t>(length)};
        out->insert(out->end(), prefix, prefix + 4);
        out->insert(out->end(), data + begin, data + end);
    }
    return picture;
}

}  // namespace cliplite::encoder
