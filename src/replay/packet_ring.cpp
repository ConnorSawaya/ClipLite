#include "cliplite/replay/packet_ring.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "cliplite/log.h"

namespace cliplite::replay {

namespace {

constexpr size_t kBlock = 128 * 1024;
constexpr size_t kSpareBlocks = 3;
constexpr DWORD kPage = 4096;  // reads and writes past the file cache need this

struct PageMemory {
    explicit PageMemory(size_t size)
        : data(static_cast<uint8_t*>(
              VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {}
    ~PageMemory() {
        if (data) VirtualFree(data, 0, MEM_RELEASE);
    }
    PageMemory(const PageMemory&) = delete;
    PageMemory& operator=(const PageMemory&) = delete;
    uint8_t* data;
};
using Block = std::unique_ptr<PageMemory>;

bool transfer_at(HANDLE file, uint64_t offset, void* data, DWORD size, bool write) {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD done = 0;
    const BOOL ok = write ? WriteFile(file, data, size, &done, &at)
                          : ReadFile(file, data, size, &done, &at);
    return ok && done == size;
}

}  // namespace

struct PacketRing::Chunk {
    HANDLE file = INVALID_HANDLE_VALUE;
    int64_t first_slot = 0;
    std::vector<MediaPacket> packets;
    uint64_t size = 0;     // bytes appended
    uint64_t written = 0;  // bytes on disk; always whole blocks
    std::deque<Block> blocks;  // everything from `written` on

    Chunk() = default;
    Chunk(const Chunk&) = delete;
    Chunk& operator=(const Chunk&) = delete;
    ~Chunk() {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);  // also deletes it
    }
};

struct PacketRing::Shared {
    mutable std::mutex mutex;
    std::condition_variable work;
    mutable std::condition_variable arrived;
    std::wstring directory;
    uint32_t fps = 60;
    int64_t replay_slots = 0;
    int64_t chunk_slots = 0;
    size_t most_blocks = 0;

    std::deque<std::shared_ptr<Chunk>> chunks;
    std::deque<std::shared_ptr<Chunk>> to_write;  // one entry per full block
    std::vector<Block> spare;
    size_t blocks_in_use = 0;
    int64_t newest_slot = -1;
    uint32_t next_sound = 0;
    uint32_t next_file = 0;
    bool stopping = false;
    bool failed = false;
    std::thread writer;

    void fail(const std::string& why) {
        if (!failed) CL_ERROR("Buffer", why);
        failed = true;
    }

    bool add_chunk(int64_t first_slot) {
        auto chunk = std::make_shared<Chunk>();
        chunk->first_slot = first_slot;
        const std::wstring path = directory + L"\\chunk_" + std::to_wstring(GetCurrentProcessId()) +
                                  L"_" + std::to_wstring(next_file++) + L".bin";
        constexpr DWORD kFlags = FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED |
                                 FILE_FLAG_DELETE_ON_CLOSE;
        // Past the file cache: a minute of video there would only push out memory
        // the game could use.
        chunk->file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_DELETE,
                                  nullptr, CREATE_ALWAYS, kFlags | FILE_FLAG_NO_BUFFERING, nullptr);
        if (chunk->file == INVALID_HANDLE_VALUE) {
            chunk->file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE,
                                      FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, kFlags, nullptr);
        }
        if (chunk->file == INVALID_HANDLE_VALUE) {
            fail("could not create a buffer file (error " + std::to_string(GetLastError()) + ")");
            return false;
        }
        chunks.push_back(std::move(chunk));
        return true;
    }

    Block get_block() {
        ++blocks_in_use;
        if (!spare.empty()) {
            Block b = std::move(spare.back());
            spare.pop_back();
            return b;
        }
        return std::make_unique<PageMemory>(kBlock);
    }

    void put(const uint8_t* data, size_t size) {
        const std::shared_ptr<Chunk>& chunk = chunks.back();
        while (size > 0) {
            const size_t used = static_cast<size_t>(chunk->size % kBlock);
            if (used == 0) {
                if (blocks_in_use >= most_blocks) {
                    fail("the disk is too slow for the replay buffer");
                    return;
                }
                chunk->blocks.push_back(get_block());
                if (!chunk->blocks.back()->data) {
                    fail("out of memory");
                    return;
                }
            }
            const size_t part = std::min(size, kBlock - used);
            std::memcpy(chunk->blocks.back()->data + used, data, part);
            chunk->size += part;
            data += part;
            size -= part;
            if (used + part == kBlock) queue_last_block(chunk);
        }
    }

    void queue_last_block(const std::shared_ptr<Chunk>& chunk) {
        to_write.push_back(chunk);
        work.notify_one();
    }

    // Drops chunks that lie before the replay window. The sound that belongs to a
    // chunk's first picture arrives earlier than the picture does, in the chunk
    // before, so one more is kept.
    void drop_old() {
        const int64_t start = newest_slot - replay_slots;
        while (chunks.size() >= 3 && chunks[2]->first_slot <= start) chunks.pop_front();
    }

    void write_loop() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            work.wait(lock, [&] { return stopping || !to_write.empty(); });
            if (stopping) return;
            const std::shared_ptr<Chunk> chunk = std::move(to_write.front());
            to_write.pop_front();
            uint8_t* const data = chunk->blocks.front()->data;
            const uint64_t offset = chunk->written;
            lock.unlock();
            const bool ok = transfer_at(chunk->file, offset, data, kBlock, true);
            const DWORD error = ok ? 0 : GetLastError();
            lock.lock();
            if (!ok) {
                fail("writing the replay buffer failed (error " + std::to_string(error) + ")");
                return;
            }
            chunk->written += kBlock;
            Block done = std::move(chunk->blocks.front());
            chunk->blocks.pop_front();
            --blocks_in_use;
            if (spare.size() < kSpareBlocks) spare.push_back(std::move(done));
        }
    }
};

PacketRing::PacketRing() = default;

PacketRing::~PacketRing() {
    stop();
}

bool PacketRing::start(const std::wstring& directory, uint32_t replay_ms, uint32_t fps,
                       uint32_t bitrate_bps) {
    stop();
    auto s = std::make_shared<Shared>();
    s->directory = directory;
    s->fps = fps == 0 ? 30 : fps;
    s->replay_slots = static_cast<int64_t>(replay_ms) * s->fps / 1000;
    const int64_t chunk_ms = std::clamp<int64_t>(replay_ms / 16, 2000, 30000);
    s->chunk_slots = chunk_ms * s->fps / 1000;
    // Eight seconds of video: enough for a disk that is busy loading a level.
    s->most_blocks =
        std::max<size_t>(64, static_cast<size_t>(bitrate_bps) / 8 * 8 / kBlock);
    if (!s->add_chunk(0)) return false;
    Shared* const raw = s.get();
    s->writer = std::thread([raw] { raw->write_loop(); });
    shared_ = std::move(s);
    return true;
}

void PacketRing::stop() {
    if (!shared_) return;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->stopping = true;
    }
    shared_->work.notify_all();
    if (shared_->writer.joinable()) shared_->writer.join();
    {
        // Snapshots keep the chunks they need, including blocks not on disk yet.
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->to_write.clear();
        shared_->chunks.clear();
        shared_->spare.clear();
    }
    shared_->arrived.notify_all();
    shared_.reset();
}

void PacketRing::append_picture(const uint8_t* data, uint32_t size, int64_t slot, bool key) {
    if (!shared_) return;
    MediaPacket p{};
    p.size = size & 0x3FFFFFFF;
    p.video = 1;
    p.key = key ? 1 : 0;
    p.index = static_cast<uint32_t>(slot);
    append(data, p);
}

void PacketRing::append_sound(const uint8_t* data, uint32_t size) {
    if (!shared_) return;
    MediaPacket p{};
    p.size = size & 0x3FFFFFFF;
    append(data, p);
}

void PacketRing::append(const uint8_t* data, MediaPacket packet) {
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.failed || s.stopping || s.chunks.empty()) return;
    if (packet.video) {
        const int64_t slot = packet.index;
        // Pictures before the very first key cannot be decoded.
        if (s.newest_slot < 0 && !packet.key) return;
        if (packet.key && slot - s.chunks.back()->first_slot >= s.chunk_slots) {
            const std::shared_ptr<Chunk> full = s.chunks.back();
            // The rest of its last block goes to disk as it is.
            if (full->size % kBlock != 0) s.queue_last_block(full);
            full->packets.shrink_to_fit();
            if (!s.add_chunk(slot)) return;
        }
        s.newest_slot = slot;
        s.drop_old();
    } else {
        packet.index = s.next_sound++;
    }
    s.put(data, packet.size);
    if (s.failed) return;
    s.chunks.back()->packets.push_back(packet);
    s.arrived.notify_all();
}

bool PacketRing::wait_for(int64_t slot, uint32_t sound_packets, uint32_t timeout_ms) const {
    const std::shared_ptr<Shared> s = shared_;
    if (!s) return false;
    std::unique_lock<std::mutex> lock(s->mutex);
    const auto complete = [&] { return s->newest_slot >= slot && s->next_sound >= sound_packets; };
    s->arrived.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&] { return complete() || s->stopping || s->failed; });
    return complete();
}

PacketRing::Snapshot PacketRing::snapshot() const {
    Snapshot snap;
    if (!shared_) return snap;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    snap.shared_ = shared_;
    snap.chunks_.assign(shared_->chunks.begin(), shared_->chunks.end());
    snap.packets_.reserve(snap.chunks_.size());
    for (const auto& c : snap.chunks_) snap.packets_.push_back(c->packets);
    return snap;
}

bool PacketRing::failed() const {
    if (!shared_) return true;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    return shared_->failed;
}

int64_t PacketRing::buffered_ms() const {
    if (!shared_) return 0;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (shared_->newest_slot < 0 || shared_->chunks.empty()) return 0;
    const int64_t slots = shared_->newest_slot + 1 - shared_->chunks.front()->first_slot;
    return std::min(slots, shared_->replay_slots) * 1000 / shared_->fps;
}

size_t PacketRing::memory_bytes() const {
    if (!shared_) return 0;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    return (shared_->blocks_in_use + shared_->spare.size()) * kBlock;
}

std::vector<const std::vector<MediaPacket>*> PacketRing::Snapshot::packets() const {
    std::vector<const std::vector<MediaPacket>*> out;
    for (const auto& p : packets_) out.push_back(&p);
    return out;
}

bool PacketRing::Snapshot::copy_to(void* file, const CopyRange& range) const {
    if (range.chunk >= chunks_.size()) return false;
    const std::shared_ptr<Chunk>& chunk = chunks_[range.chunk];
    PageMemory buffer(4 * kBlock);
    if (!buffer.data) return false;
    uint64_t at = range.offset;
    uint64_t left = range.size;
    while (left > 0) {
        const uint8_t* from = nullptr;
        DWORD part = 0;
        uint64_t written = 0;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            written = chunk->written;
            if (at >= written) {  // still in memory
                const uint64_t ahead = at - written;
                const size_t block = static_cast<size_t>(ahead / kBlock);
                const size_t inside = static_cast<size_t>(ahead % kBlock);
                if (block >= chunk->blocks.size()) return false;
                part = static_cast<DWORD>(std::min<uint64_t>(left, kBlock - inside));
                std::memcpy(buffer.data, chunk->blocks[block]->data + inside, part);
                from = buffer.data;
            }
        }
        if (!from) {
            const uint64_t first = at / kPage * kPage;
            const DWORD skip = static_cast<DWORD>(at - first);
            const DWORD size = static_cast<DWORD>(std::min<uint64_t>(
                std::min<uint64_t>(4 * kBlock, written - first),
                (skip + left + kPage - 1) / kPage * kPage));
            if (!transfer_at(chunk->file, first, buffer.data, size, false)) return false;
            part = static_cast<DWORD>(std::min<uint64_t>(size - skip, left));
            from = buffer.data + skip;
        }
        DWORD done = 0;
        if (!WriteFile(static_cast<HANDLE>(file), from, part, &done, nullptr) || done != part) {
            return false;
        }
        at += part;
        left -= part;
    }
    return true;
}

}  // namespace cliplite::replay
