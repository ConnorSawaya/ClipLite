// Replay recorder end-to-end test: records the real desktop and sound for a few
// seconds, saves clips and checks the files. Changes nothing on the screen and
// makes no sound.
//
//   cliplite_replay_test                          the test
//   cliplite_replay_test --encoder-stops <n>      only stops the encoder n times
//   cliplite_replay_test --soak <s> <replay_s>    records for <s> seconds and prints
//                                                 what that costs; keeps one clip

#include <windows.h>
#include <objbase.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "cliplite/audio/pcm_decode.h"
#include "cliplite/capture/dxgi_capture.h"
#include "cliplite/encoder/aac_encoder.h"
#include "cliplite/encoder/h264_encoder.h"
#include "cliplite/library/clip_library.h"
#include "cliplite/library/thumbnails.h"
#include "cliplite/log.h"
#include "cliplite/replay/clip_layout.h"
#include "cliplite/replay/frame_pacer.h"
#include "cliplite/replay/packet_ring.h"
#include "cliplite/replay/replay_recorder.h"
#include "cliplite/util/win_utf8.h"

namespace {

using cliplite::replay::RecorderConfig;
using cliplite::replay::RecorderNotice;
using cliplite::replay::ReplayRecorder;
using cliplite::util::wide_to_utf8;

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  %s: %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

double cpu_seconds() {
    FILETIME a{}, b{}, kernel{}, user{};
    GetProcessTimes(GetCurrentProcess(), &a, &b, &kernel, &user);
    const auto value = [](const FILETIME& t) {
        return (static_cast<double>(t.dwHighDateTime) * 4294967296.0 + t.dwLowDateTime) / 1e7;
    };
    return value(kernel) + value(user);
}

DWORD handles() {
    DWORD n = 0;
    GetProcessHandleCount(GetCurrentProcess(), &n);
    return n;
}

int chunk_files(const std::wstring& dir) {
    int n = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        n += it->path().filename().wstring().rfind(L"chunk_", 0) == 0;
    return n;
}

void record(ReplayRecorder& rec, DWORD ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        if (!rec.tick()) {
            check(false, "tick: " + rec.error());
            return;
        }
    }
}

void check_clip(const std::wstring& clip, int64_t least_ms, int64_t most_ms) {
    check(!clip.empty(), "clip saved: " + wide_to_utf8(clip));
    if (clip.empty()) return;
    std::ifstream in(clip, std::ios::binary);
    char head[12] = {};
    in.read(head, sizeof(head));
    check(in.good() && std::memcmp(head + 4, "ftyp", 4) == 0, "starts like an MP4 file");
    in.close();
    const int64_t ms = cliplite::library::ClipLibrary::probe_duration_ms(clip);
    check(ms >= least_ms && ms <= most_ms, "lasts " + std::to_string(ms) + " ms (" +
                                               std::to_string(least_ms) + " to " +
                                               std::to_string(most_ms) + ")");
    const HBITMAP picture = cliplite::library::generate_thumbnail(clip, 320, 180);
    check(picture != nullptr, "its first picture decodes");
    if (picture) DeleteObject(picture);
}

int soak(const RecorderConfig& base, int seconds, int replay_s) {
    RecorderConfig cfg = base;
    cfg.replay_ms = static_cast<uint32_t>(replay_s) * 1000;
    ReplayRecorder rec;
    if (!rec.start(cfg)) {
        std::printf("start failed: %s\n", rec.error().c_str());
        return 1;
    }
    record(rec, 5000);
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    for (int done = 5; done < seconds;) {
        const int step = std::min(10, seconds - done);
        const double cpu = cpu_seconds();
        record(rec, static_cast<DWORD>(step) * 1000);
        done += step;
        PROCESS_MEMORY_COUNTERS_EX m{};
        m.cb = sizeof(m);
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m),
                             sizeof(m));
        std::printf("%4d s  buffered %5.1f s  cpu %5.2f%% of a core  WS %5.1f MB  commit %6.1f MB  "
                    "handles %lu\n",
                    done, rec.buffered_ms() / 1000.0, (cpu_seconds() - cpu) * 100 / step,
                    m.WorkingSetSize / 1048576.0, m.PrivateUsage / 1048576.0, handles());
        std::fflush(stdout);
    }
    const std::wstring clip = rec.save_clip();
    std::printf("clip %s\n", wide_to_utf8(clip).c_str());
    return clip.empty() ? 1 : 0;
}

// Builds a clip with a click at exactly 1 s and 2 s and looks where it ends up.
void check_sound_position(const std::wstring& dir) {
    using namespace cliplite;
    using namespace cliplite::replay;
    capture::DxgiDesktopDuplication screen;
    encoder::H264Encoder video;
    encoder::AacEncoder sound;
    PacketRing ring;
    encoder::H264Config cfg;
    cfg.width = 640;
    cfg.height = 360;
    constexpr int64_t kSlots = 300;
    const bool ready =
        screen.start(0) && ring.start(dir, 10000, cfg.fps, cfg.bitrate_bps) &&
        video.start(screen.device(), cfg,
                    [&](const std::vector<uint8_t>& data, int64_t time, bool key) {
                        ring.append_picture(data.data(), static_cast<uint32_t>(data.size()),
                                            (time * 60 + kHnsPerSecond / 2) / kHnsPerSecond, key);
                    }) &&
        sound.start([&](const uint8_t* data, uint32_t size) { ring.append_sound(data, size); });
    check(ready, "encoders start");
    if (!ready) return;

    for (int64_t slot = 0; slot < kSlots; ++slot) {
        std::vector<float> pcm(1600, 0.0f);
        // Clip time 0 will be slot 120, so clicks go to 3 s and 4 s.
        if (slot == 180 || slot == 240) pcm[0] = pcm[1] = 0.9f;
        sound.encode(pcm.data(), 800);
        ID3D11Texture2D* texture = nullptr;
        uint32_t slice = 0;
        Microsoft::WRL::ComPtr<IMFSample> picture;
        for (int i = 0; i < 200 && !picture; ++i) {
            picture = video.new_picture(&texture, &slice);
            if (!picture) Sleep(5);
        }
        if (picture) video.submit(picture.Get(), slot * kHnsPerSecond / 60, slot % 60 == 0);
    }
    check(ring.wait_for(kSlots - 1, 230, 3000), "everything is encoded");
    ClipFormat format;
    format.width = cfg.width;
    format.height = cfg.height;
    format.sps = video.headers().sps;
    format.pps = video.headers().pps;
    format.audio_config = sound.config();
    const auto snapshot = ring.snapshot();
    const ClipLayout clip =
        plan_clip(snapshot.packets(), 130, kSlots, 60, encoder::AacEncoder::kDelay);
    check(clip.first_slot == 120, "starts at a key picture that was asked for");
    const auto header = build_mp4_header(clip, format);
    const std::wstring path = dir + L"\\click.mp4";
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD done = 0;
    WriteFile(file, header.data(), static_cast<DWORD>(header.size()), &done, nullptr);
    for (const auto& range : clip.ranges) snapshot.copy_to(file, range);
    CloseHandle(file);

    const std::vector<float> pcm = audio::decode_audio_range(path, 0, 3000);
    for (const int64_t want : {48000, 96000}) {
        int64_t loudest = 0;
        for (int64_t i = want - 12000; i < want + 12000; ++i) {
            if (static_cast<size_t>(i) * 2 >= pcm.size()) break;
            if (std::fabs(pcm[i * 2]) > std::fabs(pcm[loudest * 2])) loudest = i;
        }
        std::printf("  click wanted at frame %lld, found at %lld\n", static_cast<long long>(want),
                    static_cast<long long>(loudest));
        // Windows' decoder plays the part of the first packet that belongs before
        // the clip; browsers and ffmpeg skip it as the file says.
        const int64_t off = loudest - want;
        check(std::llabs(off) <= 48 || std::llabs(off - clip.audio_skip) <= 48,
              "sound is in place (skip " + std::to_string(clip.audio_skip) + " frames)");
    }
    if (!GetEnvironmentVariableW(L"CLIPLITE_KEEP_REPLAY_TEST", nullptr, 0)) DeleteFileW(path.c_str());
}

// Stops the encoder again and again while pictures are still inside it. Nvidia's
// encoder crashed the program now and then when it was not allowed to finish.
void check_encoder_stops(int times) {
    using namespace cliplite;
    capture::DxgiDesktopDuplication screen;
    if (!screen.start(0)) return check(false, "screen for the encoder");
    int started = 0;
    for (int i = 0; i < times; ++i) {
        encoder::H264Encoder video;
        encoder::H264Config cfg;
        cfg.width = 1920;
        cfg.height = 1080;
        started += video.start(screen.device(), cfg, [](const std::vector<uint8_t>&, int64_t, bool) {});
        for (int64_t slot = 0; slot < 6 + i % 5; ++slot) {
            ID3D11Texture2D* texture = nullptr;
            uint32_t slice = 0;
            Microsoft::WRL::ComPtr<IMFSample> picture;
            for (int k = 0; k < 300 && !picture; ++k) {
                picture = video.new_picture(&texture, &slice);
                if (!picture) Sleep(1);
            }
            if (picture) video.submit(picture.Get(), slot * 166667, slot == 0);
        }
        video.stop();
    }
    check(started == times, "the encoder stops cleanly in the middle of its work, " +
                                std::to_string(times) + " times");
}

}  // namespace

int main(int argc, char** argv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    cliplite::log::init("cliplite_replay_test.log");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    const std::wstring dir = std::filesystem::current_path().wstring() + L"\\replay_test";
    std::filesystem::create_directories(dir);
    RecorderConfig cfg;
    cfg.buffer_dir = dir;
    cfg.clip_dir = dir;
    cfg.replay_ms = 2000;
    cfg.mic_enabled = true;

    if (argc >= 4 && std::strcmp(argv[1], "--soak") == 0)
        return soak(cfg, std::atoi(argv[2]), std::atoi(argv[3]));

    if (argc >= 3 && std::strcmp(argv[1], "--encoder-stops") == 0) {
        check_encoder_stops(std::atoi(argv[2]));
        return g_failures;
    }

    std::printf("graphics card encoder, desktop sound and a microphone that is gone\n");
    {
        std::atomic<int> notices{0};
        cfg.mic_device = L"{0.0.1.00000000}.{00000000-0000-0000-0000-000000000000}";
        cfg.on_notice = [&](RecorderNotice, const std::string& name) {
            std::printf("  notice: using \"%s\"\n", name.c_str());
            ++notices;
        };
        ReplayRecorder rec;
        const bool started = rec.start(cfg);
        check(started, "starts " + rec.error());
        check(notices == 1, "says once that the microphone was replaced");
        rec.set_game_name("Test: Game");
        record(rec, 4500);
        const std::wstring clip = rec.save_clip();
        check(clip.find(L"Test_ Game_") != std::wstring::npos, "is named after the game");
        check_clip(clip, 2000, 3200);
        // Straight on: recording was never interrupted, so this one is full too.
        const std::wstring second = rec.save_clip();
        check_clip(second, 2000, 3200);
        record(rec, 3000);
        check(chunk_files(dir) <= 4, "old buffer files are gone (" +
                                         std::to_string(chunk_files(dir)) + " left)");
        rec.stop();
        check(chunk_files(dir) == 0, "stopping removes the buffer");

        check(rec.start(cfg), "starts again");
        record(rec, 1500);
        std::wstring last;
        rec.save_clip_async([&](const std::wstring& path) { last = path; });
        rec.stop();  // right away: the clip must still be written
        check_clip(last, 1000, 2500);
        DeleteFileW(clip.c_str());
        DeleteFileW(second.c_str());
        DeleteFileW(last.c_str());
    }

    std::printf("software encoder, half size, no sound\n");
    {
        RecorderConfig soft = cfg;
        soft.hardware_encoder = false;
        soft.max_height = 540;
        soft.fps = 30;
        soft.desktop_audio = false;
        soft.mic_enabled = false;
        ReplayRecorder rec;
        const bool started = rec.start(soft);
        check(started, "starts " + rec.error());
        check(rec.height() == 540, "is scaled to 540 lines");
        record(rec, 4000);
        const std::wstring clip = rec.save_clip();
        check_clip(clip, 2000, 3500);
        DeleteFileW(clip.c_str());
    }

    std::printf("sound and picture belong together\n");
    check_sound_position(dir);

    check_encoder_stops(20);

    std::printf("things that cannot work\n");
    {
        ReplayRecorder rec;
        check(rec.save_clip().empty(), "no clip without a recording");
        RecorderConfig bad = cfg;
        bad.source_mode = "window";
        bad.source_window_exe = "no-such-program.exe";
        bool refused = !rec.start(bad);
        check(refused && !rec.error().empty(), "a closed window is reported: " + rec.error());
        bad = cfg;
        bad.buffer_dir = L"Z:\\no\\such\\folder";
        refused = !rec.start(bad);
        check(refused && !rec.error().empty(), "a missing folder is reported: " + rec.error());
    }

    std::printf(g_failures == 0 ? "REPLAY SELFTEST PASS\n" : "REPLAY SELFTEST FAIL (%d failures)\n",
                g_failures);
    cliplite::log::shutdown();
    CoUninitialize();
    return g_failures == 0 ? 0 : 1;
}
