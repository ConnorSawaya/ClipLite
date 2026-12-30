#pragma once

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace cliplite::audio {

struct MicDeviceInfo {
    std::wstring id;         // endpoint id string (stable across sessions)
    std::string name;        // friendly name, e.g. "Microphone (Yeti)"
    bool bluetooth = false;  // opening it switches a headset to phone quality
};

// Lists the microphones that are connected right now.
std::vector<MicDeviceInfo> enumerate_mics();

// Default microphone (empty when there is none).
std::wstring default_mic_id();

struct MicChoice {
    std::wstring id;       // empty: there is no microphone to use
    std::string name;
    bool replaced = false;  // the wanted one is not connected
};

// Finds the microphone to record from. When the wanted one is gone, another one
// stands in; never a Bluetooth headset, because opening its microphone would ruin
// the sound the user is listening to. An empty id means "the Windows default".
MicChoice choose_mic(const std::wstring& wanted_id);
// The rule behind it, on a given list.
MicChoice choose_mic_from(const std::vector<MicDeviceInfo>& mics, const std::wstring& default_id,
                          const std::wstring& wanted_id);

// Records one device as 48 kHz stereo float; Windows converts whatever format the
// device really has.
class AudioInput {
public:
    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint32_t kChannels = 2;
    static constexpr int64_t kNoTime = INT64_MIN;

    // `time` is when the first frame was captured, on the QueryPerformanceCounter
    // clock in 100 ns units, or kNoTime. `gap` says the device lost data before it.
    using Sink =
        std::function<void(const float* stereo, uint32_t frames, int64_t time, bool gap)>;

    AudioInput() = default;
    ~AudioInput();
    AudioInput(const AudioInput&) = delete;
    AudioInput& operator=(const AudioInput&) = delete;

    // Everything the PC plays on its default output device.
    bool open_desktop();
    bool open_mic(const std::wstring& device_id);
    void close();
    bool is_open() const { return capture_ != nullptr; }

    // Hands over everything recorded since the last call. Returns false, and
    // closes, when the device is gone (unplugged, disabled, format changed).
    bool read(const Sink& sink);

private:
    bool open(IMMDevice* device, bool desktop);

    Microsoft::WRL::ComPtr<IAudioClient> client_;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> capture_;
    std::vector<float> silence_;
};

// Notices when the default output changes or when devices come and go.
class AudioDeviceWatcher {
public:
    AudioDeviceWatcher();
    ~AudioDeviceWatcher();
    AudioDeviceWatcher(const AudioDeviceWatcher&) = delete;
    AudioDeviceWatcher& operator=(const AudioDeviceWatcher&) = delete;

    // Each returns true once after a change.
    bool output_changed();
    bool mics_changed();

private:
    struct Client;
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator_;
    Microsoft::WRL::ComPtr<Client> client_;
};

// Live levels for the microphone picker: opens the given devices and reports each
// one's peak (0..100) about eight times a second, on a thread of its own.
class MicPreview {
public:
    ~MicPreview();
    static std::unique_ptr<MicPreview> start(
        const std::vector<std::wstring>& device_ids,
        std::function<void(const std::wstring& /*id*/, int /*pct*/)> on_level);

private:
    MicPreview() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cliplite::audio
