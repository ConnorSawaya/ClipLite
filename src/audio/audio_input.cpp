#include "cliplite/audio/audio_input.h"

#include <windows.h>

#include <functiondiscoverykeys_devpkey.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

#include "cliplite/log.h"
#include "cliplite/util/win_utf8.h"

namespace cliplite::audio {

namespace {

using Microsoft::WRL::ComPtr;

std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buf);
}

ComPtr<IMMDeviceEnumerator> make_enumerator() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    const HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) CL_ERROR("Audio", "device list failed (hr=" + hr_hex(hr) + ")");
    return enumerator;
}

std::wstring device_id(IMMDevice* device) {
    LPWSTR id = nullptr;
    if (FAILED(device->GetId(&id))) return {};
    std::wstring out(id);
    CoTaskMemFree(id);
    return out;
}

std::wstring text_property(IPropertyStore* props, const PROPERTYKEY& key) {
    PROPVARIANT var;
    PropVariantInit(&var);
    std::wstring out;
    if (SUCCEEDED(props->GetValue(key, &var)) && var.vt == VT_LPWSTR && var.pwszVal)
        out = var.pwszVal;
    PropVariantClear(&var);
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// Choosing a microphone
// ---------------------------------------------------------------------------

std::vector<MicDeviceInfo> enumerate_mics() {
    std::vector<MicDeviceInfo> out;
    const auto enumerator = make_enumerator();
    ComPtr<IMMDeviceCollection> collection;
    if (!enumerator ||
        FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection))) {
        return out;
    }
    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        if (FAILED(collection->Item(i, &device))) continue;
        MicDeviceInfo info;
        info.id = device_id(device.Get());
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props))) {
            info.name = util::wide_to_utf8(text_property(props.Get(), PKEY_Device_FriendlyName));
            // "BTHENUM" or "BTHHFENUM" (hands-free)
            info.bluetooth =
                text_property(props.Get(), PKEY_Device_EnumeratorName).rfind(L"BTH", 0) == 0;
        }
        if (!info.id.empty()) out.push_back(std::move(info));
    }
    return out;
}

std::wstring default_mic_id() {
    const auto enumerator = make_enumerator();
    ComPtr<IMMDevice> device;
    if (!enumerator || FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device)))
        return {};
    return device_id(device.Get());
}

MicChoice choose_mic_from(const std::vector<MicDeviceInfo>& mics, const std::wstring& default_id,
                          const std::wstring& wanted_id) {
    const auto find = [&](const std::wstring& id) {
        return std::find_if(mics.begin(), mics.end(),
                            [&](const MicDeviceInfo& m) { return m.id == id; });
    };
    const std::wstring& asked = wanted_id.empty() ? default_id : wanted_id;
    if (const auto it = find(asked); it != mics.end()) return {it->id, it->name, false};

    auto it = find(default_id);
    if (it == mics.end() || it->bluetooth) {
        it = std::find_if(mics.begin(), mics.end(),
                          [](const MicDeviceInfo& m) { return !m.bluetooth; });
    }
    if (it == mics.end()) return {{}, {}, true};
    return {it->id, it->name, !wanted_id.empty()};
}

MicChoice choose_mic(const std::wstring& wanted_id) {
    return choose_mic_from(enumerate_mics(), default_mic_id(), wanted_id);
}

// ---------------------------------------------------------------------------
// AudioInput
// ---------------------------------------------------------------------------

AudioInput::~AudioInput() {
    close();
}

bool AudioInput::open_desktop() {
    close();
    const auto enumerator = make_enumerator();
    ComPtr<IMMDevice> device;
    if (!enumerator || FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)))
        return false;
    return open(device.Get(), true);
}

bool AudioInput::open_mic(const std::wstring& id) {
    close();
    const auto enumerator = make_enumerator();
    ComPtr<IMMDevice> device;
    if (!enumerator || id.empty() || FAILED(enumerator->GetDevice(id.c_str(), &device)))
        return false;
    return open(device.Get(), false);
}

bool AudioInput::open(IMMDevice* device, bool desktop) {
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = kChannels;
    format.nSamplesPerSec = kSampleRate;
    format.wBitsPerSample = 32;
    format.nBlockAlign = kChannels * 4;
    format.nAvgBytesPerSec = kSampleRate * format.nBlockAlign;
    const DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY |
                        (desktop ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0);
    constexpr REFERENCE_TIME kBuffer = 5'000'000;  // rides out a 500 ms stall

    HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(client_.ReleaseAndGetAddressOf()));
    if (SUCCEEDED(hr))
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kBuffer, 0, &format, nullptr);
    if (SUCCEEDED(hr)) hr = client_->GetService(IID_PPV_ARGS(&capture_));
    if (SUCCEEDED(hr)) hr = client_->Start();
    if (FAILED(hr)) {
        CL_WARN("Audio", std::string(desktop ? "desktop sound" : "microphone") +
                             " could not be opened (hr=" + hr_hex(hr) + ")");
        close();
        return false;
    }
    return true;
}

void AudioInput::close() {
    if (client_) client_->Stop();
    capture_.Reset();
    client_.Reset();
}

bool AudioInput::read(const Sink& sink) {
    if (!capture_) return false;
    for (;;) {
        UINT32 waiting = 0;
        HRESULT hr = capture_->GetNextPacketSize(&waiting);
        if (SUCCEEDED(hr) && waiting == 0) return true;
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 time = 0;
        if (SUCCEEDED(hr)) hr = capture_->GetBuffer(&data, &frames, &flags, nullptr, &time);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) return true;
        if (FAILED(hr)) {
            CL_WARN("Audio", "device lost (hr=" + hr_hex(hr) + ")");
            close();
            return false;
        }
        const float* pcm = reinterpret_cast<const float*>(data);
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
            // Silence still takes up time; its buffer contents are undefined.
            if (silence_.size() < static_cast<size_t>(frames) * kChannels)
                silence_.resize(static_cast<size_t>(frames) * kChannels, 0.0f);
            pcm = silence_.data();
        }
        const bool timed = !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && time != 0;
        if (frames > 0) {
            sink(pcm, frames, timed ? static_cast<int64_t>(time) : kNoTime,
                 (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0);
        }
        capture_->ReleaseBuffer(frames);
    }
}

// ---------------------------------------------------------------------------
// AudioDeviceWatcher
// ---------------------------------------------------------------------------

struct AudioDeviceWatcher::Client
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMMNotificationClient> {
    std::atomic<bool> output{false};
    std::atomic<bool> mics{false};

    IFACEMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (role == eConsole) (flow == eRender ? output : mics) = true;
        return S_OK;
    }
    IFACEMETHODIMP OnDeviceAdded(LPCWSTR) override { return changed(); }
    IFACEMETHODIMP OnDeviceRemoved(LPCWSTR) override { return changed(); }
    IFACEMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return changed(); }
    IFACEMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    HRESULT changed() {
        mics = true;
        return S_OK;
    }
};

AudioDeviceWatcher::AudioDeviceWatcher() {
    enumerator_ = make_enumerator();
    client_ = Microsoft::WRL::Make<Client>();
    if (enumerator_ && client_) enumerator_->RegisterEndpointNotificationCallback(client_.Get());
}

AudioDeviceWatcher::~AudioDeviceWatcher() {
    if (enumerator_ && client_) enumerator_->UnregisterEndpointNotificationCallback(client_.Get());
}

bool AudioDeviceWatcher::output_changed() {
    return client_ && client_->output.exchange(false);
}

bool AudioDeviceWatcher::mics_changed() {
    return client_ && client_->mics.exchange(false);
}

// ---------------------------------------------------------------------------
// MicPreview
// ---------------------------------------------------------------------------

struct MicPreview::Impl {
    std::vector<std::wstring> ids;
    std::function<void(const std::wstring&, int)> on_level;
    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    std::thread thread;

    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            std::vector<std::unique_ptr<AudioInput>> inputs;
            for (const auto& id : ids) {
                inputs.push_back(std::make_unique<AudioInput>());
                inputs.back()->open_mic(id);
            }
            std::unique_lock<std::mutex> lock(mutex);
            while (!wake.wait_for(lock, std::chrono::milliseconds(120),
                                  [&] { return stopping; })) {
                lock.unlock();
                for (size_t i = 0; i < inputs.size(); ++i) {
                    float peak = 0.0f;
                    inputs[i]->read([&](const float* pcm, uint32_t frames, int64_t, bool) {
                        for (uint32_t k = 0; k < frames * AudioInput::kChannels; ++k)
                            peak = std::max(peak, std::fabs(pcm[k]));
                    });
                    // Speech peaks well below full scale; decibels show it honestly.
                    const float db = peak > 0.001f ? 20.0f * std::log10(peak) : -60.0f;
                    on_level(ids[i], std::clamp(static_cast<int>((db + 60.0f) / 0.6f), 0, 100));
                }
                lock.lock();
            }
        }
        CoUninitialize();
    }
};

MicPreview::~MicPreview() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->wake.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

std::unique_ptr<MicPreview> MicPreview::start(
    const std::vector<std::wstring>& device_ids,
    std::function<void(const std::wstring&, int)> on_level) {
    auto m = std::unique_ptr<MicPreview>(new MicPreview());
    m->impl_ = std::make_unique<Impl>();
    m->impl_->ids = device_ids;
    m->impl_->on_level = std::move(on_level);
    m->impl_->thread = std::thread([p = m->impl_.get()] { p->run(); });
    return m;
}

}  // namespace cliplite::audio
