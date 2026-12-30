#pragma once

#include <windows.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "cliplite/replay/replay_recorder.h"

namespace cliplite::app {

enum class RecorderState {
    kOff,        // told not to record
    kStarting,
    kRecording,
    kRetrying,   // something is in the way; tries again by itself
    kDiskFull,   // goes on by itself once there is room
};

struct RecorderStatus {
    RecorderState state = RecorderState::kOff;
    std::string problem;  // for kRetrying: what is wrong, in words for the user
};

struct RecorderEvent {
    enum class Kind {
        kStatus,      // status() changed
        kClipSaved,   // text: path (UTF-8)
        kClipFailed,  // text: why
        kMicReplaced, // text: the microphone used instead
        kMicMissing,
        kProblem,     // recording has failed for a while; text: why
        kDiskFull,
    };
    Kind kind = Kind::kStatus;
    std::string text;
};

// True when switching from `a` to `b` needs a new recording.
bool recording_differs(const replay::RecorderConfig& a, const replay::RecorderConfig& b);

// Gives memory that was only needed once (driver and codec start-up) back to
// Windows. The process keeps what it goes on using.
void trim_memory();

// Keeps a ReplayRecorder running on a thread of its own, whatever happens: it
// starts over after errors, waits while the disk is full, and always knows the
// true state. All functions are for the UI thread and return at once, except that
// stop() waits for a clip that is being written.
class RecorderService {
public:
    // `message` is posted to `window` whenever next_event() has something new.
    RecorderService(HWND window, UINT message) : window_(window), message_(message) {}
    ~RecorderService() { stop(); }
    RecorderService(const RecorderService&) = delete;
    RecorderService& operator=(const RecorderService&) = delete;

    // Starts recording, or changes to `cfg`. Keeps the replay buffer when nothing
    // that matters for it has changed.
    void start(const replay::RecorderConfig& cfg);
    void stop();
    bool active() const { return thread_.joinable(); }

    void save_clip();
    void set_game_name(const std::string& name);
    // Gives back memory that is not needed any more, after things have settled.
    void trim_soon();

    RecorderStatus status() const;
    bool next_event(RecorderEvent* event);

private:
    void run(replay::RecorderConfig cfg);
    // One recording, from start to error. Returns true if it got going.
    bool record(const replay::RecorderConfig& cfg, std::string* problem);
    bool wait(int milliseconds);  // false when stopping
    bool stopping() const;
    void set_status(RecorderState state, const std::string& problem = {});
    void post(RecorderEvent::Kind kind, const std::string& text = {});

    const HWND window_;
    const UINT message_;
    replay::RecorderConfig cfg_;
    std::thread thread_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    RecorderStatus status_;
    std::deque<RecorderEvent> events_;
    replay::ReplayRecorder* recorder_ = nullptr;  // while it records
    std::string game_;
    ULONGLONG trim_at_ = 0;
};

}  // namespace cliplite::app
