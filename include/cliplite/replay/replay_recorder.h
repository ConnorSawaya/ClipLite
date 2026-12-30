#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace cliplite::replay {

// Things that happen while recording that the user should hear about.
enum class RecorderNotice {
    kMicReplaced,  // the chosen microphone is gone, `detail` stands in for it
    kMicMissing,   // there is no microphone to record from
};

struct RecorderConfig {
    uint32_t fps = 60;
    uint32_t video_bitrate_bps = 15'000'000;
    uint32_t max_height = 0;      // larger pictures are scaled down; 0 = never
    uint32_t replay_ms = 60'000;  // how much a clip contains
    std::wstring buffer_dir;
    std::wstring clip_dir;
    uint32_t display_index = 0;           // which monitor to record
    std::string source_mode = "display";  // display | window
    std::string source_window_exe;        // window mode: the program's file name
    std::string source_window_title;      // tells apart two windows of one program
    bool desktop_audio = true;            // everything the PC plays
    bool mic_enabled = false;
    std::wstring mic_device;  // endpoint id; empty = Windows default
    float desktop_gain = 1.0f;
    float mic_gain = 1.0f;
    bool hardware_encoder = true;  // false only in tests
    // Called on the recorder's thread.
    std::function<void(RecorderNotice, const std::string& detail)> on_notice;
};

// Records the screen and the sound all the time, keeps the last replay_ms on disk
// and writes them to an MP4 file on demand.
//
// Pictures go from the desktop to the video encoder without leaving the graphics
// card. There is one endless encoded stream, so a clip is a plain copy of a part
// of it: saving takes no encoding, loses nothing at joins, and recording goes on
// meanwhile.
//
// start(), tick(), save_clip() and stop() belong to one thread, which must have
// COM initialized. save_clip_async(), buffered_ms() and set_game_name() may be
// called from any thread between start() and stop().
class ReplayRecorder {
public:
    using SaveDone = std::function<void(const std::wstring& path)>;

    ReplayRecorder();
    ~ReplayRecorder();
    ReplayRecorder(const ReplayRecorder&) = delete;
    ReplayRecorder& operator=(const ReplayRecorder&) = delete;

    bool start(const RecorderConfig& cfg);
    // Waits for clips that are being written.
    void stop();
    bool running() const { return running_; }

    // Records what is due next; waits up to about 25 ms for it. Returns false after
    // an error that needs stop() + start().
    bool tick();
    // Why start() or tick() returned false, in words for the user.
    const std::string& error() const { return error_; }

    // Writes the last replay_ms up to this moment to a new clip in the background.
    // `done` gets its path, or an empty one if that failed, on a thread of its own.
    void save_clip_async(SaveDone done);
    // The same, but keeps recording until the clip is finished.
    std::wstring save_clip();

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    int64_t buffered_ms() const;

    // Sets the name clips start with (e.g. "Minecraft"). Empty means "ClipLite".
    void set_game_name(const std::string& name);

private:
    struct Impl;
    bool fail(const std::string& why);

    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
    std::string error_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::mutex name_mutex_;
    std::string game_name_;
};

}  // namespace cliplite::replay
