#include "cliplite/replay/replay_recorder.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <thread>

#include "cliplite/audio/audio_input.h"
#include "cliplite/audio/mix_limiter.h"
#include "cliplite/audio/timeline_mixer.h"
#include "cliplite/capture/dxgi_capture.h"
#include "cliplite/detection/window_info.h"
#include "cliplite/encoder/aac_encoder.h"
#include "cliplite/encoder/h264_encoder.h"
#include "cliplite/graphics/nv12_converter.h"
#include "cliplite/log.h"
#include "cliplite/replay/clip_layout.h"
#include "cliplite/replay/frame_pacer.h"
#include "cliplite/replay/packet_ring.h"
#include "cliplite/replay/recovery.h"
#include "cliplite/util/string.h"
#include "cliplite/util/win_utf8.h"

namespace cliplite::replay {

namespace {

using Microsoft::WRL::ComPtr;
using util::utf8_to_wide;
using util::wide_to_utf8;

// A screen that does not change is stored ten times a second instead of at the
// full frame rate; the picture just stays up longer.
constexpr int64_t kStillInterval = 100 * kHnsPerMs;
// The sound is fetched in portions of about this length, not with every picture.
// It is also the longest wait for a picture.
constexpr int64_t kSoundInterval = 50 * kHnsPerMs;
// Time without a desktop picture (lock screen, admin prompt, display change) or
// without running at all (sleep) is cut out once it gets longer than this.
constexpr int64_t kLongestOutage = 1 * kHnsPerSecond;
constexpr int64_t kLongestStall = 2 * kHnsPerSecond;
// How long a save waits for the encoder to finish the newest pictures.
constexpr uint32_t kSaveWaitMs = 600;

enum Source : size_t { kDesktop = 0, kMic = 1 };

// The clock WASAPI stamps its packets with, in 100 ns units.
int64_t clock_hns() {
    static const int64_t frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart / frequency * kHnsPerSecond +
           t.QuadPart % frequency * kHnsPerSecond / frequency;
}

int64_t to_frames(int64_t hns) {
    return hns / kHnsPerSecond * kAudioRate + hns % kHnsPerSecond * kAudioRate / kHnsPerSecond;
}

uint32_t even(uint32_t v) {
    return std::max<uint32_t>(2, v & ~1u);
}

// The size of the desktop itself, even while a game has switched the mode.
bool desktop_size(const wchar_t* monitor, uint32_t* width, uint32_t* height) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(monitor, ENUM_REGISTRY_SETTINGS, &mode) || mode.dmPelsWidth == 0 ||
        mode.dmPelsHeight == 0) {
        return false;
    }
    *width = mode.dmPelsWidth;
    *height = mode.dmPelsHeight;
    return true;
}

std::wstring make_clip_path(const std::wstring& dir, const std::string& game) {
    const std::string base = game.empty() ? "ClipLite" : util::sanitize_filename(game);
    const auto now = std::chrono::system_clock::now();
    const auto since_epoch =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    wchar_t stamp[64]{};
    swprintf_s(stamp, L"%04d-%02d-%02d_%02d-%02d-%02d-%03d", tm.tm_year + 1900, tm.tm_mon + 1,
               tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
               static_cast<int>(since_epoch.count() % 1000));
    const std::wstring stem = dir + L"\\" + utf8_to_wide(base) + L"_" + stamp;
    std::wstring path = stem + L".mp4";
    std::error_code ec;
    for (int n = 1; std::filesystem::exists(path, ec); ++n)
        path = stem + L" (" + std::to_wstring(n) + L").mp4";
    return path;
}

// What a save needs. Shared, so that a recorder that stops or restarts does not
// pull the rug out from under a clip that is still being written.
struct Buffer {
    PacketRing ring;
    std::mutex mutex;
    ClipFormat format;
};

struct SaveJob {
    std::shared_ptr<Buffer> buffer;
    std::wstring clip_dir;
    std::string game;
    int64_t start_slot = 0;
    int64_t end_slot = 0;
    int64_t last_picture = 0;  // newest picture handed to the encoder
    uint32_t sound_packets = 0;
};

bool write_clip(const SaveJob& job, const std::wstring& path) {
    const PacketRing::Snapshot snapshot = job.buffer->ring.snapshot();
    ClipFormat format;
    {
        std::lock_guard<std::mutex> lock(job.buffer->mutex);
        format = job.buffer->format;
    }
    const ClipLayout clip = plan_clip(snapshot.packets(), job.start_slot, job.end_slot,
                                      format.fps, encoder::AacEncoder::kDelay);
    if (clip.packets.empty() || format.sps.size() < 4) {
        CL_WARN("Recorder", "nothing recorded yet, no clip to save");
        return false;
    }
    format.created_unix = static_cast<uint64_t>(std::time(nullptr));
    const std::vector<uint8_t> header = build_mp4_header(clip, format);

    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        CL_ERROR("Recorder", "could not create the clip (error " + std::to_string(GetLastError()) + ")");
        return false;
    }
    DWORD done = 0;
    bool ok = WriteFile(file, header.data(), static_cast<DWORD>(header.size()), &done, nullptr) &&
              done == header.size();
    for (size_t i = 0; ok && i < clip.ranges.size(); ++i)
        ok = snapshot.copy_to(file, clip.ranges[i]);
    const DWORD error = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!ok) CL_ERROR("Recorder", "writing the clip failed (error " + std::to_string(error) + ")");
    return ok;
}

std::wstring save(const SaveJob& job) {
    const ULONGLONG began = GetTickCount64();
    job.buffer->ring.wait_for(job.last_picture, job.sound_packets, kSaveWaitMs);
    std::error_code ec;
    std::filesystem::create_directories(job.clip_dir, ec);
    const std::wstring path = make_clip_path(job.clip_dir, job.game);
    // Under another name until it is complete: nobody sees half a clip.
    const std::wstring part = path + L".part";
    if (!write_clip(job, part) || !MoveFileExW(part.c_str(), path.c_str(), 0)) {
        DeleteFileW(part.c_str());
        return {};
    }
    CL_INFO("Recorder", "clip saved in " + std::to_string(GetTickCount64() - began) + " ms: " +
                            wide_to_utf8(path));
    return path;
}

}  // namespace

struct ReplayRecorder::Impl {
    RecorderConfig cfg;
    capture::DxgiDesktopDuplication capture;
    graphics::Nv12Converter converter;
    encoder::H264Encoder encoder;
    std::shared_ptr<Buffer> buffer;
    FramePacer pacer{60};
    HANDLE timer = nullptr;

    // --- time -------------------------------------------------------------
    // Media time 0 on the clock; moves forward when an outage is cut out.
    std::atomic<int64_t> origin{0};
    std::atomic<int64_t> paused_at{-1};  // media time, or -1 while recording
    int64_t last_tick = 0;

    int64_t now() const {
        const int64_t paused = paused_at;
        return paused >= 0 ? paused : clock_hns() - origin;
    }
    void pause(int64_t at) {
        if (paused_at >= 0) return;
        paused_at = at;
        CL_INFO("Recorder", "paused");
    }
    void resume() {
        if (paused_at < 0) return;
        origin = clock_hns() - paused_at;
        paused_at = -1;
        last_tick = now();
        CL_INFO("Recorder", "resumed");
    }

    // Which step of the loop took longest since the last look, for the log.
    const char* step = "other work";
    int64_t step_began = 0;
    const char* slowest = "";
    int64_t slowest_time = 0;
    void enter(const char* next) {
        const int64_t t = clock_hns();
        if (t - step_began > slowest_time) {
            slowest_time = t - step_began;
            slowest = step;
        }
        step = next;
        step_began = t;
    }

    // The PC slept, or something froze us. Nothing was recorded, so that time must
    // not become a long still picture in the clip.
    void cut_out_stall() {
        if (paused_at >= 0) return;
        const int64_t stall = now() - last_tick;
        if (stall > kLongestStall) {
            CL_WARN("Recorder", "held up for " + std::to_string(stall / kHnsPerMs) +
                                    " ms, most of it in: " + slowest);
            pause(last_tick);
            resume();
        }
        slowest_time = 0;
        last_tick = now();
    }

    // --- pictures ---------------------------------------------------------
    uint32_t in_width = 0;
    uint32_t in_height = 0;
    DXGI_MODE_ROTATION in_rotation = DXGI_MODE_ROTATION_UNSPECIFIED;
    ComPtr<IMFSample> last;  // the newest picture, for repeating it
    ID3D11Texture2D* last_texture = nullptr;
    uint32_t last_slice = 0;
    int64_t last_time = 0;  // when it was handed over
    int64_t last_key = INT64_MIN / 2;
    std::atomic<int64_t> last_slot{-1};
    int64_t lost_at = -1;
    ULONGLONG next_reopen = 0;

    void submit(ComPtr<IMFSample> picture, ID3D11Texture2D* texture, uint32_t slice);
    bool new_picture(ID3D11Texture2D* desktop);
    void repeat_picture();
    void sleep(int64_t hns);

    // --- window source ----------------------------------------------------
    bool window_mode = false;
    HWND window = nullptr;
    RECT crop{};
    ULONGLONG next_window_check = 0;
    bool find_window();
    bool window_area(RECT* area) const;
    bool crop_to_window();

    // --- sound ------------------------------------------------------------
    struct Input {
        audio::AudioInput device;
        std::wstring id;
        ULONGLONG retry_at = 0;
    };
    Input inputs[2];
    float gains[2] = {1.0f, 1.0f};
    std::unique_ptr<audio::TimelineMixer> mixer;
    std::unique_ptr<audio::AudioDeviceWatcher> watcher;
    encoder::AacEncoder aac;
    audio::MixLimiter limiter;
    std::vector<float> mixed;
    std::vector<float> scaled;
    std::string mic_notice;
    int64_t sound_at = 0;  // when it was last fetched

    void check_devices();
    void open_mic();
    void open_desktop();
    bool pump_sound();

    // --- saving -----------------------------------------------------------
    std::mutex save_mutex;
    std::vector<std::thread> saves;
};

// ---------------------------------------------------------------------------
// Pictures
// ---------------------------------------------------------------------------

void ReplayRecorder::Impl::sleep(int64_t hns) {
    if (hns <= 0) return;
    LARGE_INTEGER due;
    due.QuadPart = -hns;
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, 1000);
    } else {
        Sleep(static_cast<DWORD>((hns + kHnsPerMs - 1) / kHnsPerMs));
    }
}

void ReplayRecorder::Impl::submit(ComPtr<IMFSample> picture, ID3D11Texture2D* texture,
                                  uint32_t slice) {
    const int64_t at = now();
    // The slot whose window (3/4 of a slot to either side) `at` lies in.
    pacer.skip_until(at + pacer.slot_length() / 4);
    const int64_t slot = pacer.next_slot();
    const int64_t time = pacer.take();
    const bool key = slot - last_key >= pacer.fps();
    if (key) last_key = slot;
    encoder.submit(picture.Get(), time, key);
    last_slot = slot;
    last_time = at;
    last = std::move(picture);
    last_texture = texture;
    last_slice = slice;
}

bool ReplayRecorder::Impl::new_picture(ID3D11Texture2D* desktop) {
    D3D11_TEXTURE2D_DESC desc{};
    desktop->GetDesc(&desc);
    if (desc.Width != in_width || desc.Height != in_height || capture.rotation() != in_rotation) {
        if (!converter.set_input(desc.Width, desc.Height, capture.rotation())) return false;
        in_width = desc.Width;
        in_height = desc.Height;
        in_rotation = capture.rotation();
        crop = RECT{};
    }
    // Only the chosen window may end up in the clip: without it, nothing does.
    if (window_mode && !crop_to_window()) return true;

    ID3D11Texture2D* texture = nullptr;
    uint32_t slice = 0;
    enter("getting an encoder surface");
    ComPtr<IMFSample> picture = encoder.new_picture(&texture, &slice);
    if (!picture) return true;  // the encoder is behind; leave this one out
    enter("converting a picture");
    if (!converter.convert(desktop, texture, slice)) return false;
    submit(std::move(picture), texture, slice);
    return true;
}

void ReplayRecorder::Impl::repeat_picture() {
    if (!last || now() - last_time < kStillInterval) return;
    ID3D11Texture2D* texture = nullptr;
    uint32_t slice = 0;
    ComPtr<IMFSample> picture = encoder.new_picture(&texture, &slice);
    if (!picture) return;
    capture.context()->CopySubresourceRegion(texture, slice, 0, 0, 0, last_texture, last_slice,
                                             nullptr);
    submit(std::move(picture), texture, slice);
}

// ---------------------------------------------------------------------------
// Window source
// ---------------------------------------------------------------------------

bool ReplayRecorder::Impl::find_window() {
    if (window && IsWindow(window)) return true;
    window = nullptr;
    HWND same_program = nullptr;
    for (const auto& w : detection::enum_visible_windows()) {
        if (w.exe_name != cfg.source_window_exe) continue;
        if (!same_program) same_program = w.hwnd;
        if (wide_to_utf8(w.title) == cfg.source_window_title) {
            window = w.hwnd;
            break;
        }
    }
    if (!window) window = same_program;  // titles change with the open document
    return window != nullptr;
}

// The window's contents, without title bar and borders, in screen coordinates.
bool ReplayRecorder::Impl::window_area(RECT* area) const {
    if (!window || !IsWindowVisible(window) || IsIconic(window)) return false;
    RECT r{};
    POINT corner{};
    if (!GetClientRect(window, &r) || !ClientToScreen(window, &corner)) return false;
    OffsetRect(&r, corner.x, corner.y);
    *area = r;
    return !IsRectEmpty(&r);
}

bool ReplayRecorder::Impl::crop_to_window() {
    const ULONGLONG ticks = GetTickCount64();
    if (!IsWindow(window) && ticks >= next_window_check) {
        next_window_check = ticks + 1000;
        find_window();
    }
    RECT area{};
    if (!window_area(&area)) return false;
    const RECT& screen = capture.bounds();
    RECT visible{};
    if (!IntersectRect(&visible, &area, &screen)) {
        // It moved to another monitor: follow it.
        const int index = capture::DxgiDesktopDuplication::output_at(window);
        if (index >= 0 && ticks >= next_window_check) {
            next_window_check = ticks + 1000;
            capture.switch_to(static_cast<uint32_t>(index));
        }
        return false;
    }
    OffsetRect(&visible, -screen.left, -screen.top);
    visible.left = std::clamp<LONG>(visible.left, 0, static_cast<LONG>(in_width));
    visible.right = std::clamp<LONG>(visible.right, 0, static_cast<LONG>(in_width));
    visible.top = std::clamp<LONG>(visible.top, 0, static_cast<LONG>(in_height));
    visible.bottom = std::clamp<LONG>(visible.bottom, 0, static_cast<LONG>(in_height));
    if (visible.right - visible.left < 16 || visible.bottom - visible.top < 16) return false;
    if (!EqualRect(&visible, &crop)) {
        crop = visible;
        converter.set_crop(&crop);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Sound
// ---------------------------------------------------------------------------

void ReplayRecorder::Impl::open_desktop() {
    Input& in = inputs[kDesktop];
    const bool ok = in.device.open_desktop();
    mixer->set_live(kDesktop, ok);
    in.retry_at = ok ? 0 : GetTickCount64() + 2000;
    if (ok) CL_INFO("Recorder", "recording the desktop sound");
}

void ReplayRecorder::Impl::open_mic() {
    Input& in = inputs[kMic];
    const audio::MicChoice mic = audio::choose_mic(cfg.mic_device);
    if (in.device.is_open() && in.id == mic.id) {
        in.retry_at = 0;
        return;
    }
    const bool ok = !mic.id.empty() && in.device.open_mic(mic.id);
    if (!ok) in.device.close();
    in.id = ok ? mic.id : std::wstring();
    mixer->set_live(kMic, false);  // a new device starts with a new clock
    mixer->set_live(kMic, ok);
    // Without any microphone there is nothing to retry until one is plugged in.
    in.retry_at = ok || mic.id.empty() ? 0 : GetTickCount64() + 2000;
    if (ok) CL_INFO("Recorder", "recording the microphone \"" + mic.name + "\"");

    // Say it once, not again on every hiccup.
    const std::string notice = !ok ? "missing" : mic.replaced ? mic.name : "";
    if (notice != mic_notice && !notice.empty() && cfg.on_notice) {
        cfg.on_notice(ok ? RecorderNotice::kMicReplaced : RecorderNotice::kMicMissing, mic.name);
    }
    mic_notice = notice;
}

void ReplayRecorder::Impl::check_devices() {
    const ULONGLONG ticks = GetTickCount64();
    if (cfg.desktop_audio) {
        // Windows announces a new default while it is still settling in.
        if (watcher->output_changed()) inputs[kDesktop].retry_at = ticks + 300;
        if (inputs[kDesktop].retry_at != 0 && ticks >= inputs[kDesktop].retry_at) open_desktop();
    }
    if (cfg.mic_enabled) {
        if (watcher->mics_changed()) inputs[kMic].retry_at = ticks + 700;
        if (inputs[kMic].retry_at != 0 && ticks >= inputs[kMic].retry_at) open_mic();
    }
}

bool ReplayRecorder::Impl::pump_sound() {
    if (!mixer) return true;
    const int64_t clock = clock_hns();
    if (clock - sound_at < kSoundInterval * 4 / 5) return true;
    sound_at = clock;
    check_devices();
    const bool paused = paused_at >= 0;
    const int64_t zero = origin;
    for (size_t i = 0; i < 2; ++i) {
        Input& in = inputs[i];
        if (!in.device.is_open()) continue;
        const float gain = gains[i];
        const bool alive = in.device.read([&](const float* pcm, uint32_t frames, int64_t time,
                                              bool gap) {
            if (paused) return;
            if (gain != 1.0f) {
                scaled.assign(pcm, pcm + static_cast<size_t>(frames) * 2);
                for (float& v : scaled) v *= gain;
                pcm = scaled.data();
            }
            const int64_t at = time == audio::AudioInput::kNoTime
                                   ? audio::TimelineMixer::kContinue
                                   : to_frames(time - zero);
            mixer->write(i, at, pcm, frames, gap);
        });
        if (!alive) {
            mixer->set_live(i, false);
            in.retry_at = GetTickCount64() + 300;
        }
    }
    if (paused) return true;
    mixed.clear();
    const uint32_t frames = mixer->read(to_frames(now()), &mixed);
    if (frames == 0) return true;
    audio::limit_mix_block(mixed.data(), frames, 2, limiter);
    return aac.encode(mixed.data(), frames);
}

// ---------------------------------------------------------------------------
// ReplayRecorder
// ---------------------------------------------------------------------------

ReplayRecorder::ReplayRecorder() = default;

ReplayRecorder::~ReplayRecorder() {
    stop();
}

bool ReplayRecorder::fail(const std::string& why) {
    error_ = why;
    CL_ERROR("Recorder", why);
    return false;
}

bool ReplayRecorder::start(const RecorderConfig& cfg) {
    if (running_) return false;
    error_.clear();
    impl_ = std::make_unique<Impl>();
    Impl& r = *impl_;
    r.cfg = cfg;
    if (r.cfg.fps == 0) r.cfg.fps = 60;
    r.pacer = FramePacer(r.cfg.fps);
    const auto give_up = [&](const std::string& why) {
        impl_.reset();
        return fail(why);
    };

    cleanup_buffer(cfg.buffer_dir);

    uint32_t display = cfg.display_index;
    r.window_mode = cfg.source_mode == "window" && !cfg.source_window_exe.empty();
    RECT area{};
    if (r.window_mode) {
        if (!r.find_window() || !r.window_area(&area))
            return give_up("The chosen window is not open.");
        const int index = capture::DxgiDesktopDuplication::output_at(r.window);
        if (index >= 0) display = static_cast<uint32_t>(index);
    }
    if (!r.capture.start(display)) return give_up("The screen can't be recorded right now.");

    uint32_t shown_width = r.capture.width();
    uint32_t shown_height = r.capture.height();
    if (r.window_mode) {
        shown_width = static_cast<uint32_t>(area.right - area.left);
        shown_height = static_cast<uint32_t>(area.bottom - area.top);
    } else {
        desktop_size(r.capture.device_name(), &shown_width, &shown_height);
    }
    if (cfg.max_height > 0 && shown_height > cfg.max_height) {
        shown_width = static_cast<uint32_t>(static_cast<uint64_t>(shown_width) * cfg.max_height /
                                            shown_height);
        shown_height = cfg.max_height;
    }
    width_ = even(std::max<uint32_t>(shown_width, 160));
    height_ = even(std::max<uint32_t>(shown_height, 90));

    if (!r.converter.start(r.capture.device(), width_, height_, r.cfg.fps))
        return give_up("This graphics card can't convert video.");

    r.buffer = std::make_shared<Buffer>();
    if (!r.buffer->ring.start(cfg.buffer_dir, cfg.replay_ms, r.cfg.fps, cfg.video_bitrate_bps))
        return give_up("The replay buffer folder can't be written to.");
    r.buffer->format.width = width_;
    r.buffer->format.height = height_;
    r.buffer->format.fps = r.cfg.fps;

    encoder::H264Config video;
    video.width = width_;
    video.height = height_;
    video.fps = r.cfg.fps;
    video.bitrate_bps = cfg.video_bitrate_bps;
    const auto on_picture = [buffer = r.buffer, encoder = &r.encoder, fps = r.cfg.fps,
                             first = true](const std::vector<uint8_t>& data, int64_t time,
                                           bool key) mutable {
        if (first && key) {
            const encoder::H264Headers headers = encoder->headers();
            std::lock_guard<std::mutex> lock(buffer->mutex);
            buffer->format.sps = headers.sps;
            buffer->format.pps = headers.pps;
            first = false;
        }
        const int64_t slot = (time * fps + kHnsPerSecond / 2) / kHnsPerSecond;
        buffer->ring.append_picture(data.data(), static_cast<uint32_t>(data.size()), slot, key);
    };
    bool encoding = false;
    if (cfg.hardware_encoder) encoding = r.encoder.start(r.capture.device(), video, on_picture);
    if (!encoding) {
        video.hardware = false;
        encoding = r.encoder.start(r.capture.device(), video, on_picture);
    }
    if (!encoding) return give_up("No H.264 video encoder works on this PC.");

    r.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    r.origin = clock_hns();
    if (cfg.desktop_audio || cfg.mic_enabled) {
        r.gains[kDesktop] = cfg.desktop_gain;
        r.gains[kMic] = cfg.mic_gain;
        r.mixer = std::make_unique<audio::TimelineMixer>(2);
        r.watcher = std::make_unique<audio::AudioDeviceWatcher>();
        const bool ok = r.aac.start([buffer = r.buffer](const uint8_t* data, uint32_t size) {
            buffer->ring.append_sound(data, size);
        });
        if (!ok) return give_up("The sound encoder of Windows does not work.");
        r.buffer->format.audio_config = r.aac.config();
        if (cfg.desktop_audio) r.open_desktop();
        if (cfg.mic_enabled) r.open_mic();
    }
    r.last_tick = r.now();
    r.step_began = clock_hns();
    running_ = true;
    CL_INFO("Recorder", "recording started (" + std::to_string(width_) + "x" +
                            std::to_string(height_) + ", " + std::to_string(r.cfg.fps) + " fps)");
    return true;
}

void ReplayRecorder::stop() {
    if (!impl_) return;
    running_ = false;
    std::vector<std::thread> saves;
    {
        std::lock_guard<std::mutex> lock(impl_->save_mutex);
        saves.swap(impl_->saves);
    }
    for (auto& t : saves) t.join();
    impl_->last.Reset();
    impl_->encoder.stop();
    impl_->converter.stop();
    impl_->capture.stop();
    if (impl_->timer) CloseHandle(impl_->timer);
    impl_.reset();
}

bool ReplayRecorder::tick() {
    if (!running_) return false;
    Impl& r = *impl_;
    r.enter("checks");
    if (r.encoder.failed()) return fail("The video encoder stopped working.");
    if (r.buffer->ring.failed()) return fail("The replay buffer can't be written to disk.");

    r.cut_out_stall();

    if (r.capture.lost()) {
        r.enter("reopening the capture");
        const ULONGLONG ticks = GetTickCount64();
        if (r.lost_at < 0) r.lost_at = r.now();
        if (ticks >= r.next_reopen) {
            r.next_reopen = ticks + 250;
            r.converter.forget_inputs();
            if (r.capture.reopen()) {
                r.lost_at = -1;
                r.next_reopen = 0;
                r.resume();
            } else if (r.capture.device_lost()) {
                return fail("The graphics card was reset.");
            }
        }
        if (r.capture.lost()) {
            if (r.paused_at < 0 && r.now() - r.lost_at > kLongestOutage) r.pause(r.now());
            if (!r.pump_sound()) return fail("The sound encoder stopped working.");
            if (r.paused_at < 0) r.repeat_picture();
            Sleep(20);
            return true;
        }
    }

    r.enter("sound");
    if (!r.pump_sound()) return fail("The sound encoder stopped working.");
    r.enter("waiting");
    r.sleep(r.pacer.open_time() - r.now());

    // Wait for the next picture, but come back for the sound and for a still screen.
    int64_t until = r.now() + kSoundInterval;
    if (r.last) until = std::min(until, r.last_time + kStillInterval);
    for (;;) {
        const int64_t left = until - r.now();
        ID3D11Texture2D* desktop = nullptr;
        const uint32_t wait_ms =
            left > 0 ? static_cast<uint32_t>((left + kHnsPerMs - 1) / kHnsPerMs) : 0;
        const capture::Acquired got = r.capture.acquire_texture(&desktop, wait_ms);
        if (got == capture::Acquired::kPicture) {
            r.enter("converting a picture");
            if (!r.new_picture(desktop)) return fail("Converting the picture failed.");
            break;
        }
        if (got == capture::Acquired::kLost) return true;  // handled by the next tick
        if (r.now() >= until) break;
        // A gaming mouse reports 1,000 moves a second; no need to wake for each.
        if (got == capture::Acquired::kPointer) r.sleep(4 * kHnsPerMs);
    }
    r.enter("repeating a picture");
    r.repeat_picture();
    r.enter("other work");
    return true;
}

void ReplayRecorder::save_clip_async(SaveDone done) {
    if (!running_) {
        if (done) done({});
        return;
    }
    Impl& r = *impl_;
    r.cut_out_stall();  // the key may have been pressed during one
    SaveJob job;
    job.buffer = r.buffer;
    job.clip_dir = r.cfg.clip_dir;
    {
        std::lock_guard<std::mutex> lock(name_mutex_);
        job.game = game_name_;
    }
    const int64_t now = r.now();
    const int64_t fps = r.cfg.fps;
    job.last_picture = r.last_slot;
    job.end_slot = std::max(now * fps / kHnsPerSecond, job.last_picture + 1);
    job.start_slot = job.end_slot - static_cast<int64_t>(r.cfg.replay_ms) * fps / 1000;
    if (r.mixer) {
        job.sound_packets = static_cast<uint32_t>(
            (to_frames(now) + encoder::AacEncoder::kDelay) / kAudioPacketFrames);
    }
    std::lock_guard<std::mutex> lock(r.save_mutex);
    r.saves.emplace_back([job = std::move(job), done = std::move(done)] {
        const std::wstring path = save(job);
        if (done) done(path);
    });
}

std::wstring ReplayRecorder::save_clip() {
    std::atomic<bool> finished{false};
    std::wstring result;
    save_clip_async([&](const std::wstring& path) {
        result = path;
        finished = true;
    });
    while (!finished) {
        if (!running_ || !tick()) Sleep(5);
    }
    return result;
}

int64_t ReplayRecorder::buffered_ms() const {
    return running_ ? impl_->buffer->ring.buffered_ms() : 0;
}

void ReplayRecorder::set_game_name(const std::string& name) {
    std::lock_guard<std::mutex> lock(name_mutex_);
    game_name_ = name;
}

}  // namespace cliplite::replay
