#include "cliplite/replay/clip_layout.h"

#include <algorithm>
#include <cstring>

namespace cliplite::replay {

namespace {

// Seconds between 1904 (MP4's epoch) and 1970.
constexpr uint64_t kEpochOffset = 2'082'844'800;
constexpr uint32_t kTicksPerSlot = 256;

// Writes MP4 boxes: big-endian numbers inside nested, length-prefixed blocks.
class BoxWriter {
public:
    void u8(uint32_t v) { out_.push_back(static_cast<uint8_t>(v)); }
    void u16(uint32_t v) {
        u8(v >> 8);
        u8(v);
    }
    void u32(uint64_t v) {
        u16(static_cast<uint32_t>(v >> 16) & 0xFFFF);
        u16(static_cast<uint32_t>(v) & 0xFFFF);
    }
    void u64(uint64_t v) {
        u32(v >> 32);
        u32(v & 0xFFFFFFFF);
    }
    void zeros(size_t n) { out_.insert(out_.end(), n, 0); }
    void bytes(const std::vector<uint8_t>& v) { out_.insert(out_.end(), v.begin(), v.end()); }
    void tag(const char* four) { out_.insert(out_.end(), four, four + 4); }

    size_t open(const char* type) {
        const size_t at = out_.size();
        u32(0);
        tag(type);
        return at;
    }
    size_t open_full(const char* type, uint32_t version, uint32_t flags) {
        const size_t at = open(type);
        u32(static_cast<uint64_t>(version) << 24 | flags);
        return at;
    }
    void close(size_t at) { patch32(at, out_.size() - at); }
    void patch32(size_t at, uint64_t v) {
        for (int i = 0; i < 4; ++i) out_[at + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
    }

    size_t size() const { return out_.size(); }
    std::vector<uint8_t> take() { return std::move(out_); }

private:
    std::vector<uint8_t> out_;
};

struct Track {
    bool video = false;
    std::vector<uint32_t> sizes;
    std::vector<uint32_t> durations;
    std::vector<uint32_t> keys;  // 1-based sample numbers
    // Runs of samples that lie next to each other in the file.
    struct Run {
        uint64_t offset;  // from the first media byte
        uint32_t samples;
    };
    std::vector<Run> runs;
};

void write_matrix(BoxWriter& w) {
    static constexpr uint32_t kIdentity[9] = {0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};
    for (const uint32_t v : kIdentity) w.u32(v);
}

void write_descriptor(BoxWriter& w, uint32_t tag, size_t size) {
    w.u8(tag);
    // The four-byte length form is what every player has seen before.
    w.u8(0x80 | (size >> 21 & 0x7F));
    w.u8(0x80 | (size >> 14 & 0x7F));
    w.u8(0x80 | (size >> 7 & 0x7F));
    w.u8(size & 0x7F);
}

void write_video_entry(BoxWriter& w, const ClipFormat& f) {
    const size_t avc1 = w.open("avc1");
    w.zeros(6);
    w.u16(1);  // data reference
    w.zeros(16);
    w.u16(f.width);
    w.u16(f.height);
    w.u32(0x00480000);  // 72 dpi
    w.u32(0x00480000);
    w.u32(0);
    w.u16(1);  // one picture per sample
    w.zeros(32);
    w.u16(0x18);
    w.u16(0xFFFF);

    const size_t avcc = w.open("avcC");
    const uint8_t profile = f.sps.size() > 1 ? f.sps[1] : 100;
    w.u8(1);
    w.u8(profile);
    w.u8(f.sps.size() > 2 ? f.sps[2] : 0);
    w.u8(f.sps.size() > 3 ? f.sps[3] : 42);
    w.u8(0xFF);  // 4-byte unit lengths
    w.u8(0xE1);  // one SPS
    w.u16(static_cast<uint32_t>(f.sps.size()));
    w.bytes(f.sps);
    w.u8(1);  // one PPS
    w.u16(static_cast<uint32_t>(f.pps.size()));
    w.bytes(f.pps);
    if (profile == 100 || profile == 110 || profile == 122 || profile == 144) {
        w.u8(0xFD);  // 4:2:0
        w.u8(0xF8);  // 8-bit luma
        w.u8(0xF8);  // 8-bit chroma
        w.u8(0);
    }
    w.close(avcc);

    const size_t colr = w.open("colr");
    w.tag("nclx");
    w.u16(1);  // BT.709 primaries, transfer and matrix
    w.u16(1);
    w.u16(1);
    w.u8(0);  // limited range
    w.close(colr);

    const size_t pasp = w.open("pasp");
    w.u32(1);
    w.u32(1);
    w.close(pasp);
    w.close(avc1);
}

void write_audio_entry(BoxWriter& w, const ClipFormat& f, uint32_t largest, uint32_t bitrate) {
    const size_t mp4a = w.open("mp4a");
    w.zeros(6);
    w.u16(1);
    w.zeros(8);
    w.u16(2);   // stereo
    w.u16(16);  // bits
    w.u32(0);
    w.u32(static_cast<uint64_t>(kAudioRate) << 16);

    const size_t esds = w.open_full("esds", 0, 0);
    const size_t specific = f.audio_config.size();
    const size_t decoder = 13 + 5 + specific;
    write_descriptor(w, 3, 3 + 5 + decoder + 5 + 1);
    w.u16(2);  // stream id
    w.u8(0);
    write_descriptor(w, 4, decoder);
    w.u8(0x40);  // AAC
    w.u8(0x15);  // audio stream
    w.u8(largest >> 16);
    w.u16(largest & 0xFFFF);
    w.u32(bitrate);
    w.u32(bitrate);
    write_descriptor(w, 5, specific);
    w.bytes(f.audio_config);
    write_descriptor(w, 6, 1);
    w.u8(2);
    w.close(esds);
    w.close(mp4a);
}

// Sample durations and run lengths are stored as (count, value) pairs.
void write_stts(BoxWriter& w, const std::vector<uint32_t>& durations) {
    const size_t box = w.open_full("stts", 0, 0);
    const size_t count_at = w.size();
    w.u32(0);
    uint32_t entries = 0;
    for (size_t i = 0; i < durations.size();) {
        size_t end = i + 1;
        while (end < durations.size() && durations[end] == durations[i]) ++end;
        w.u32(end - i);
        w.u32(durations[i]);
        ++entries;
        i = end;
    }
    w.patch32(count_at, entries);
    w.close(box);
}

void write_stsc(BoxWriter& w, const std::vector<Track::Run>& runs) {
    const size_t box = w.open_full("stsc", 0, 0);
    const size_t count_at = w.size();
    w.u32(0);
    uint32_t entries = 0;
    for (size_t i = 0; i < runs.size(); ++i) {
        if (i > 0 && runs[i].samples == runs[i - 1].samples) continue;
        w.u32(i + 1);
        w.u32(runs[i].samples);
        w.u32(1);
        ++entries;
    }
    w.patch32(count_at, entries);
    w.close(box);
}

void write_track(BoxWriter& w, const Track& t, uint32_t id, const ClipLayout& clip,
                 const ClipFormat& f, uint64_t movie_duration, uint64_t media_start, bool wide) {
    const uint64_t created = f.created_unix + kEpochOffset;
    const uint32_t timescale = t.video ? f.fps * kTicksPerSlot : kAudioRate;
    uint64_t media_duration = 0;
    for (const uint32_t d : t.durations) media_duration += d;

    const size_t trak = w.open("trak");
    const size_t tkhd = w.open_full("tkhd", 0, 3);
    w.u32(created);
    w.u32(created);
    w.u32(id);
    w.u32(0);
    w.u32(movie_duration);
    w.zeros(8);
    w.u16(0);
    w.u16(t.video ? 0 : 1);  // alternate group
    w.u16(t.video ? 0 : 0x0100);
    w.u16(0);
    write_matrix(w);
    w.u32(t.video ? static_cast<uint64_t>(f.width) << 16 : 0);
    w.u32(t.video ? static_cast<uint64_t>(f.height) << 16 : 0);
    w.close(tkhd);

    if (!t.video && clip.audio_skip != 0) {
        const size_t edts = w.open("edts");
        const size_t elst = w.open_full("elst", 0, 0);
        // The movie counts in sound frames too, so no conversion is needed.
        const uint64_t late = clip.audio_skip < 0 ? static_cast<uint64_t>(-clip.audio_skip) : 0;
        w.u32(late > 0 ? 2 : 1);
        if (late > 0) {
            w.u32(late);
            w.u32(0xFFFFFFFF);  // nothing
            w.u32(0x00010000);
        }
        w.u32(movie_duration > late ? movie_duration - late : 0);
        w.u32(late > 0 ? 0 : static_cast<uint64_t>(clip.audio_skip));
        w.u32(0x00010000);
        w.close(elst);
        w.close(edts);
    }

    const size_t mdia = w.open("mdia");
    const size_t mdhd = w.open_full("mdhd", 0, 0);
    w.u32(created);
    w.u32(created);
    w.u32(timescale);
    w.u32(media_duration);
    w.u16(0x55C4);  // language: undetermined
    w.u16(0);
    w.close(mdhd);

    const size_t hdlr = w.open_full("hdlr", 0, 0);
    w.u32(0);
    w.tag(t.video ? "vide" : "soun");
    w.zeros(12);
    w.tag("Clip");
    w.tag("Lite");
    w.u8(0);
    w.close(hdlr);

    const size_t minf = w.open("minf");
    if (t.video) {
        const size_t vmhd = w.open_full("vmhd", 0, 1);
        w.zeros(8);
        w.close(vmhd);
    } else {
        const size_t smhd = w.open_full("smhd", 0, 0);
        w.zeros(4);
        w.close(smhd);
    }
    const size_t dinf = w.open("dinf");
    const size_t dref = w.open_full("dref", 0, 0);
    w.u32(1);
    const size_t url = w.open_full("url ", 0, 1);  // the media is in this file
    w.close(url);
    w.close(dref);
    w.close(dinf);

    const size_t stbl = w.open("stbl");
    const size_t stsd = w.open_full("stsd", 0, 0);
    w.u32(1);
    if (t.video) {
        write_video_entry(w, f);
    } else {
        uint64_t total = 0;
        uint32_t largest = 0;
        for (const uint32_t s : t.sizes) {
            total += s;
            largest = std::max(largest, s);
        }
        const uint64_t bitrate =
            media_duration > 0 ? total * 8 * kAudioRate / media_duration : 0;
        write_audio_entry(w, f, largest, static_cast<uint32_t>(bitrate));
    }
    w.close(stsd);

    write_stts(w, t.durations);
    if (t.video) {
        const size_t stss = w.open_full("stss", 0, 0);
        w.u32(t.keys.size());
        for (const uint32_t k : t.keys) w.u32(k);
        w.close(stss);
    }
    write_stsc(w, t.runs);

    const size_t stsz = w.open_full("stsz", 0, 0);
    w.u32(0);
    w.u32(t.sizes.size());
    for (const uint32_t s : t.sizes) w.u32(s);
    w.close(stsz);

    const size_t stco = w.open_full(wide ? "co64" : "stco", 0, 0);
    w.u32(t.runs.size());
    for (const auto& run : t.runs) {
        if (wide) w.u64(media_start + run.offset);
        else w.u32(media_start + run.offset);
    }
    w.close(stco);
    w.close(stbl);
    w.close(minf);
    w.close(mdia);
    w.close(trak);
}

std::vector<uint8_t> write_header(const std::vector<Track>& tracks, const ClipLayout& clip,
                                  const ClipFormat& f, uint64_t media_start, bool wide) {
    const uint64_t duration =
        static_cast<uint64_t>(clip.end_slot - clip.first_slot) * kAudioRate / f.fps;
    BoxWriter w;
    const size_t ftyp = w.open("ftyp");
    w.tag("mp42");
    w.u32(0);
    w.tag("mp42");
    w.tag("isom");
    w.tag("avc1");
    w.close(ftyp);

    const size_t moov = w.open("moov");
    const size_t mvhd = w.open_full("mvhd", 0, 0);
    w.u32(f.created_unix + kEpochOffset);
    w.u32(f.created_unix + kEpochOffset);
    w.u32(kAudioRate);
    w.u32(duration);
    w.u32(0x00010000);
    w.u16(0x0100);
    w.zeros(10);
    write_matrix(w);
    w.zeros(24);
    w.u32(tracks.size() + 1);
    w.close(mvhd);
    uint32_t id = 1;
    for (const auto& t : tracks) write_track(w, t, id++, clip, f, duration, media_start, wide);
    w.close(moov);

    if (wide) {
        w.u32(1);
        w.tag("mdat");
        w.u64(clip.media_bytes + 16);
    } else {
        w.u32(clip.media_bytes + 8);
        w.tag("mdat");
    }
    return w.take();
}

}  // namespace

ClipLayout plan_clip(const std::vector<const std::vector<MediaPacket>*>& chunks,
                     int64_t start_slot, int64_t end_slot, uint32_t fps, uint32_t audio_delay) {
    ClipLayout clip;
    if (fps == 0) return clip;

    // Keys arrive in rising order: take the last early enough, else the first.
    bool found = false;
    for (const auto* chunk : chunks) {
        for (const MediaPacket& p : *chunk) {
            if (!p.video || !p.key || p.index >= end_slot) continue;
            if (!found || p.index <= start_slot) clip.first_slot = p.index;
            found = true;
        }
    }
    if (!found) return clip;

    const int64_t sound_start = clip.first_slot * kAudioRate / fps;
    const int64_t sound_end = end_slot * kAudioRate / fps;
    bool has_sound = false;
    int64_t last_slot = clip.first_slot;
    uint32_t chunk_no = 0;
    for (const auto* chunk : chunks) {
        uint64_t offset = 0;
        for (const MediaPacket& p : *chunk) {
            const uint64_t at = offset;
            offset += p.size;
            if (p.video) {
                if (p.index < clip.first_slot || p.index >= end_slot) continue;
                last_slot = p.index;
            } else {
                const int64_t begins =
                    static_cast<int64_t>(p.index) * kAudioPacketFrames - audio_delay;
                // Windows' own players ignore the edit list that hides audio_skip,
                // so keep it below one packet (21 ms) and nobody hears it.
                if (begins + static_cast<int64_t>(kAudioPacketFrames) <= sound_start ||
                    begins >= sound_end) {
                    continue;
                }
                if (!has_sound) clip.audio_skip = sound_start - begins;
                has_sound = true;
            }
            clip.packets.push_back(p);
            clip.media_bytes += p.size;
            if (!clip.ranges.empty() && clip.ranges.back().chunk == chunk_no &&
                clip.ranges.back().offset + clip.ranges.back().size == at) {
                clip.ranges.back().size += p.size;
            } else {
                clip.ranges.push_back({chunk_no, at, p.size});
            }
        }
        ++chunk_no;
    }
    clip.end_slot = std::max(end_slot, last_slot + 1);
    return clip;
}

std::vector<uint8_t> build_mp4_header(const ClipLayout& clip, const ClipFormat& format) {
    Track video;
    video.video = true;
    Track audio;
    uint64_t offset = 0;
    int64_t previous_slot = -1;
    const Track* previous = nullptr;
    for (const MediaPacket& p : clip.packets) {
        Track& t = p.video ? video : audio;
        if (previous != &t) t.runs.push_back({offset, 0});
        previous = &t;
        ++t.runs.back().samples;
        t.sizes.push_back(p.size);
        offset += p.size;
        if (p.video) {
            if (previous_slot >= 0)
                t.durations.push_back(static_cast<uint32_t>(p.index - previous_slot) *
                                      kTicksPerSlot);
            previous_slot = p.index;
            if (p.key) t.keys.push_back(static_cast<uint32_t>(t.sizes.size()));
        } else {
            t.durations.push_back(kAudioPacketFrames);
        }
    }
    if (previous_slot >= 0)
        video.durations.push_back(static_cast<uint32_t>(clip.end_slot - previous_slot) *
                                  kTicksPerSlot);

    std::vector<Track> tracks;
    tracks.push_back(std::move(video));
    if (!audio.sizes.empty() && !format.audio_config.empty()) tracks.push_back(std::move(audio));

    // The index holds file positions that depend on its own size, so build it once
    // to measure it. Positions past 4 GB need the wide form.
    const bool wide = clip.media_bytes > 0xF0000000ull;
    const size_t size = write_header(tracks, clip, format, 0, wide).size();
    return write_header(tracks, clip, format, size, wide);
}

}  // namespace cliplite::replay
