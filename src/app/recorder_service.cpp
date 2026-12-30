#include "cliplite/app/recorder_service.h"

#include <malloc.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>

#include "cliplite/log.h"
#include "cliplite/replay/recovery.h"
#include "cliplite/util/win_utf8.h"

namespace cliplite::app {

namespace {

constexpr int64_t kMegabyte = 1024 * 1024;
constexpr int64_t kPauseBelow = 512 * kMegabyte;
constexpr int64_t kResumeAbove = 1024 * kMegabyte;
constexpr int kRetrySeconds[] = {1, 2, 5, 10, 30};
constexpr int kFailuresBeforeTelling = 3;
constexpr ULONGLONG kHealthyMs = 30'000;
constexpr ULONGLONG kSettleMs = 8'000;
// What recording touches all the time is about 12 MB.
constexpr SIZE_T kReservedMemory = 24 * 1024 * 1024;

int64_t free_space(const replay::RecorderConfig& cfg) {
    const int64_t buffer = replay::free_disk_bytes(cfg.buffer_dir);
    const int64_t clips = replay::free_disk_bytes(cfg.clip_dir);
    if (buffer < 0) return clips;
    if (clips < 0) return buffer;
    return std::min(buffer, clips);
}

// When a game fills the RAM, Windows moves the memory of quiet programs to the
// disk, and getting a page back can take seconds. This part of ours stays.
void reserve_memory(bool on) {
    SetProcessWorkingSetSizeEx(GetCurrentProcess(), on ? kReservedMemory : 1024 * 1024,
                               1024 * 1024 * 1024,
                               (on ? QUOTA_LIMITS_HARDWS_MIN_ENABLE : QUOTA_LIMITS_HARDWS_MIN_DISABLE) |
                                   QUOTA_LIMITS_HARDWS_MAX_DISABLE);
}

}  // namespace

bool recording_differs(const replay::RecorderConfig& a, const replay::RecorderConfig& b) {
    const bool window = a.source_mode == "window";
    return a.fps != b.fps || a.video_bitrate_bps != b.video_bitrate_bps ||
           a.max_height != b.max_height || a.replay_ms != b.replay_ms ||
           a.buffer_dir != b.buffer_dir || a.clip_dir != b.clip_dir ||
           a.source_mode != b.source_mode ||
           (window ? a.source_window_exe != b.source_window_exe ||
                         a.source_window_title != b.source_window_title
                   : a.display_index != b.display_index) ||
           a.desktop_audio != b.desktop_audio || a.mic_enabled != b.mic_enabled ||
           (a.mic_enabled && (a.mic_device != b.mic_device || a.mic_gain != b.mic_gain)) ||
           (a.desktop_audio && a.desktop_gain != b.desktop_gain);
}

void trim_memory() {
    _heapmin();
    reserve_memory(false);
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

void RecorderService::start(const replay::RecorderConfig& cfg) {
    if (active() && !recording_differs(cfg_, cfg)) return;
    stop();
    cfg_ = cfg;
    stopping_ = false;
    set_status(RecorderState::kStarting);
    thread_ = std::thread([this, cfg] { run(cfg); });
}

void RecorderService::stop() {
    if (!thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    thread_.join();
    set_status(RecorderState::kOff);
}

void RecorderService::save_clip() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recorder_) {
        events_.push_back({RecorderEvent::Kind::kClipFailed,
                           status_.state == RecorderState::kOff ? "ClipLite is not recording right now."
                           : status_.problem.empty() ? "Recording is just starting."
                                                     : status_.problem});
        PostMessageW(window_, message_, 0, 0);
        return;
    }
    recorder_->save_clip_async([this](const std::wstring& path) {
        if (path.empty()) {
            post(RecorderEvent::Kind::kClipFailed, "The clip could not be written.");
        } else {
            post(RecorderEvent::Kind::kClipSaved, util::wide_to_utf8(path));
        }
        std::lock_guard<std::mutex> done(mutex_);
        trim_at_ = GetTickCount64() + kSettleMs;
    });
}

void RecorderService::set_game_name(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (game_ == name) return;
    game_ = name;
    if (recorder_) recorder_->set_game_name(name);
}

void RecorderService::trim_soon() {
    if (!active()) return trim_memory();
    std::lock_guard<std::mutex> lock(mutex_);
    // Not later than already planned, or someone who is busy would never see it.
    const ULONGLONG at = GetTickCount64() + 2000;
    if (trim_at_ == 0 || at < trim_at_) trim_at_ = at;
}

RecorderStatus RecorderService::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

bool RecorderService::next_event(RecorderEvent* event) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.empty()) return false;
    *event = std::move(events_.front());
    events_.pop_front();
    return true;
}

void RecorderService::post(RecorderEvent::Kind kind, const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back({kind, text});
    }
    PostMessageW(window_, message_, 0, 0);
}

void RecorderService::set_status(RecorderState state, const std::string& problem) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == state && status_.problem == problem) return;
        status_ = {state, problem};
    }
    post(RecorderEvent::Kind::kStatus);
}

bool RecorderService::stopping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopping_;
}

bool RecorderService::wait(int milliseconds) {
    std::unique_lock<std::mutex> lock(mutex_);
    return !wake_.wait_for(lock, std::chrono::milliseconds(milliseconds),
                           [this] { return stopping_; });
}

void RecorderService::run(replay::RecorderConfig cfg) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // It needs little time, but it needs it at once, also while a game uses every core.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    cfg.on_notice = [this](replay::RecorderNotice notice, const std::string& detail) {
        post(notice == replay::RecorderNotice::kMicReplaced ? RecorderEvent::Kind::kMicReplaced
                                                            : RecorderEvent::Kind::kMicMissing,
             detail);
    };
    std::error_code ec;
    std::filesystem::create_directories(cfg.buffer_dir, ec);
    std::filesystem::create_directories(cfg.clip_dir, ec);

    int failures = 0;
    bool told = false;
    while (!stopping()) {
        const int64_t room = free_space(cfg);
        if (room >= 0 && room < kPauseBelow) {
            CL_WARN("App", "disk almost full, recording is paused");
            set_status(RecorderState::kDiskFull);
            post(RecorderEvent::Kind::kDiskFull);
            while (free_space(cfg) < kResumeAbove) {
                if (!wait(5000)) break;
            }
            continue;
        }

        const ULONGLONG began = GetTickCount64();
        std::string problem;
        const bool worked = record(cfg, &problem);
        if (stopping()) break;
        if (problem.empty()) continue;  // the disk filled up
        if (worked && GetTickCount64() - began > kHealthyMs) {
            failures = 0;
            told = false;
        }
        const int step = std::min<int>(failures++, static_cast<int>(std::size(kRetrySeconds)) - 1);
        CL_WARN("App", "recording stopped: " + problem + " Trying again in " +
                           std::to_string(kRetrySeconds[step]) + " s");
        set_status(RecorderState::kRetrying, problem);
        if (failures >= kFailuresBeforeTelling && !told) {
            told = true;
            post(RecorderEvent::Kind::kProblem, problem);
        }
        // A window that opens or a screen that is unlocked should not wait long.
        wait(std::min(kRetrySeconds[step], cfg.source_mode == "window" ? 2 : 30) * 1000);
    }
    CoUninitialize();
}

bool RecorderService::record(const replay::RecorderConfig& cfg, std::string* problem) {
    replay::ReplayRecorder recorder;
    if (!recorder.start(cfg)) {
        *problem = recorder.error();
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        recorder.set_game_name(game_);
        recorder_ = &recorder;
        trim_at_ = GetTickCount64() + kSettleMs;
    }
    set_status(RecorderState::kRecording);

    ULONGLONG next_check = GetTickCount64() + 2000;
    ULONGLONG reserve_at = 0;
    while (!stopping()) {
        if (!recorder.tick()) {
            *problem = recorder.error();
            break;
        }
        const ULONGLONG now = GetTickCount64();
        if (now < next_check) continue;
        next_check = now + 2000;
        if (reserve_at != 0 && now >= reserve_at) {
            reserve_at = 0;
            reserve_memory(true);
        }
        bool trim = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            trim = trim_at_ != 0 && now >= trim_at_;
            if (trim) trim_at_ = 0;
        }
        if (trim) {
            trim_memory();
            reserve_at = now + 3000;  // once the pages in use are back
        }
        const int64_t room = free_space(cfg);
        if (room >= 0 && room < kPauseBelow) break;
    }
    {
        // Saves started before this line finish inside stop(); none start after it.
        std::lock_guard<std::mutex> lock(mutex_);
        recorder_ = nullptr;
    }
    recorder.stop();
    return true;
}

}  // namespace cliplite::app
