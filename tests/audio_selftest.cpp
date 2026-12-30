// Sound input self-test: the rule that picks a microphone, and one second from the
// real devices. Plays nothing.

#include <windows.h>
#include <objbase.h>

#include <cmath>
#include <cstdio>
#include <string>

#include "cliplite/audio/audio_input.h"
#include "cliplite/log.h"

using namespace cliplite::audio;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf(ok ? "  ok: %s\n" : "  FAIL: %s\n", what.c_str());
    if (!ok) ++g_failures;
}

void test_choice() {
    std::printf("choosing a microphone\n");
    const std::vector<MicDeviceInfo> mics = {
        {L"headset", "Headset (Bluetooth)", true}, {L"desk", "Desk mic", false},
        {L"webcam", "Webcam", false}};
    auto c = choose_mic_from(mics, L"desk", L"webcam");
    check(c.id == L"webcam" && !c.replaced, "the chosen one when it is there");
    c = choose_mic_from(mics, L"headset", L"headset");
    check(c.id == L"headset" && !c.replaced, "also a headset, when it was chosen");
    c = choose_mic_from(mics, L"desk", L"gone");
    check(c.id == L"desk" && c.replaced, "the Windows default when it is gone");
    c = choose_mic_from(mics, L"headset", L"gone");
    check(!c.id.empty() && c.id != L"headset" && c.replaced, "never a headset as a stand-in");
    c = choose_mic_from({{L"headset", "Headset", true}}, L"headset", L"gone");
    check(c.id.empty(), "none when only a headset is left");
    c = choose_mic_from({}, L"", L"gone");
    check(c.id.empty(), "none when there is none");
}

void test_device(const char* what, AudioInput& input) {
    uint64_t frames = 0;
    bool sane = true;
    int64_t last = AudioInput::kNoTime;
    const ULONGLONG until = GetTickCount64() + 1000;
    while (GetTickCount64() < until) {
        const bool alive = input.read([&](const float* pcm, uint32_t n, int64_t time, bool) {
            frames += n;
            for (uint32_t i = 0; i < n * AudioInput::kChannels; ++i)
                sane = sane && std::isfinite(pcm[i]) && std::fabs(pcm[i]) < 16.0f;
            if (time != AudioInput::kNoTime) {
                sane = sane && (last == AudioInput::kNoTime || time > last);
                last = time;
            }
        });
        check(alive, std::string(what) + " stays open");
        if (!alive) return;
        Sleep(100);
    }
    // A silent PC sends nothing at all through loopback.
    std::printf("  %s: %llu frames\n", what, static_cast<unsigned long long>(frames));
    check(frames <= 52'000, std::string(what) + " is not faster than real time");
    check(sane, std::string(what) + " gives sane samples and times");
}

}  // namespace

int main() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    cliplite::log::init("cliplite_audio_test.log");
    test_choice();

    std::printf("real devices\n");
    AudioInput desktop;
    if (desktop.open_desktop()) test_device("desktop sound", desktop);
    else std::printf("  no output device, skipped\n");
    const auto mic = choose_mic(L"no such microphone");
    AudioInput input;
    if (!mic.id.empty()) {
        check(input.open_mic(mic.id), "microphone opens: " + mic.name);
        if (input.is_open()) test_device("microphone", input);
    } else {
        std::printf("  no microphone, skipped\n");
    }
    check(!AudioInput().open_mic(L"no such microphone"), "a missing device is refused");

    std::printf(g_failures == 0 ? "AUDIO SELFTEST PASS\n" : "AUDIO SELFTEST FAIL (%d failures)\n",
                g_failures);
    cliplite::log::shutdown();
    CoUninitialize();
    return g_failures == 0 ? 0 : 1;
}
