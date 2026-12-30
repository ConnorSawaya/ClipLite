#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cliplite/replay/clip_layout.h"

namespace cliplite::replay {

// The replay buffer: the encoded packets of the last minutes, kept on disk in a
// row of files ("chunks") that vanish by themselves when ClipLite ends, however
// that happens. Main memory holds only the newest 128 KB blocks and an 8-byte
// index entry per packet, whatever the replay length is.
//
// Packets come from two threads (pictures and sound); a third one does the disk
// work, so a slow disk never delays the capture.
class PacketRing {
    struct Shared;
    struct Chunk;

public:
    // What the buffer held at one moment. Its files stay until it is destroyed,
    // even when the recorder goes on or stops.
    class Snapshot {
    public:
        std::vector<const std::vector<MediaPacket>*> packets() const;
        // Copies `size` bytes of chunk number `chunk` to `file` (a HANDLE).
        bool copy_to(void* file, const CopyRange& range) const;

    private:
        friend class PacketRing;
        std::shared_ptr<Shared> shared_;
        std::vector<std::shared_ptr<Chunk>> chunks_;
        std::vector<std::vector<MediaPacket>> packets_;
    };

    PacketRing();
    ~PacketRing();
    PacketRing(const PacketRing&) = delete;
    PacketRing& operator=(const PacketRing&) = delete;

    bool start(const std::wstring& directory, uint32_t replay_ms, uint32_t fps,
               uint32_t bitrate_bps);
    void stop();

    void append_picture(const uint8_t* data, uint32_t size, int64_t slot, bool key);
    void append_sound(const uint8_t* data, uint32_t size);

    // Waits until the picture of `slot` and this many sound packets have arrived.
    // False when that takes too long.
    bool wait_for(int64_t slot, uint32_t sound_packets, uint32_t timeout_ms) const;
    Snapshot snapshot() const;

    // True after a disk error, or when the disk is hopelessly behind.
    bool failed() const;
    int64_t buffered_ms() const;
    // Bytes of main memory in use for blocks (for tests).
    size_t memory_bytes() const;

private:
    void append(const uint8_t* data, MediaPacket packet);

    std::shared_ptr<Shared> shared_;
};

}  // namespace cliplite::replay
