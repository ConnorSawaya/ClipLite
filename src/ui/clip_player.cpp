#include "clip_player.h"

#include <mfapi.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cmath>

#include "cliplite/log.h"

namespace cliplite::ui {

using Microsoft::WRL::ComPtr;

namespace {

class Notify : public Microsoft::WRL::RuntimeClass<
                   Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                   IMFMediaEngineNotify> {
public:
    Notify(HWND window, UINT message, LPARAM serial)
        : window_(window), message_(message), serial_(serial) {}
    STDMETHODIMP EventNotify(DWORD event, DWORD_PTR param, DWORD) override {
        if (event == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE) {
            SetEvent(reinterpret_cast<HANDLE>(param));
        } else if (event != MF_MEDIA_ENGINE_EVENT_TIMEUPDATE) {
            PostMessageW(window_, message_, event, serial_);
        }
        return S_OK;
    }

private:
    HWND window_;
    UINT message_;
    LPARAM serial_;
};

}  // namespace

bool ClipPlayer::open(ID3D11Device* device, const std::wstring& path, HWND window, UINT message) {
    close();
    state_ = State::kFailed;
    device_ = device;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
    started_ = true;
    ++serial_;

    UINT token = 0;
    ComPtr<IMFAttributes> attributes;
    ComPtr<IMFMediaEngineClassFactory> factory;
    HRESULT hr = MFCreateDXGIDeviceManager(&token, &manager_);
    if (SUCCEEDED(hr)) hr = manager_->ResetDevice(device, token);
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attributes, 3);
    if (SUCCEEDED(hr)) {
        const auto notify = Microsoft::WRL::Make<Notify>(window, message, serial_);
        attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
        attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, manager_.Get());
        attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
        hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&factory));
    }
    if (SUCCEEDED(hr)) hr = factory->CreateInstance(0, attributes.Get(), &engine_);
    if (SUCCEEDED(hr)) {
        engine_->SetAutoPlay(TRUE);
        BSTR url = SysAllocString(path.c_str());
        hr = engine_->SetSource(url);
        SysFreeString(url);
    }
    if (FAILED(hr)) {
        CL_ERROR("Player", "playback could not start (hr=" + std::to_string(hr) + ")");
        return false;
    }
    state_ = State::kLoading;
    return true;
}

void ClipPlayer::close() {
    if (engine_) engine_->Shutdown();  // lets go of the file
    engine_.Reset();
    manager_.Reset();
    texture_.Reset();
    device_.Reset();
    if (started_) MFShutdown();
    started_ = false;
    state_ = State::kClosed;
}

void ClipPlayer::on_event(WPARAM event, LPARAM serial) {
    if (serial != serial_ || !engine_) return;
    if (event == MF_MEDIA_ENGINE_EVENT_CANPLAY || event == MF_MEDIA_ENGINE_EVENT_PLAYING) {
        state_ = State::kReady;
    } else if (event == MF_MEDIA_ENGINE_EVENT_ERROR) {
        ComPtr<IMFMediaError> error;
        engine_->GetError(&error);
        CL_WARN("Player", "clip can't be played (error " +
                              std::to_string(error ? error->GetErrorCode() : 0) + ")");
        state_ = State::kFailed;
    }
}

bool ClipPlayer::playing() const {
    return engine_ && state_ == State::kReady && !engine_->IsPaused() && !engine_->IsEnded();
}

void ClipPlayer::toggle() {
    if (!engine_) return;
    if (playing()) {
        engine_->Pause();
    } else {
        if (engine_->IsEnded()) engine_->SetCurrentTime(0);
        engine_->Play();
    }
}

void ClipPlayer::seek(double seconds) {
    if (engine_) engine_->SetCurrentTime(std::clamp(seconds, 0.0, std::max(duration(), 0.0)));
}

double ClipPlayer::position() const { return engine_ ? engine_->GetCurrentTime() : 0; }

double ClipPlayer::duration() const {
    const double d = engine_ ? engine_->GetDuration() : 0;
    return std::isfinite(d) ? d : 0;
}

void ClipPlayer::set_volume(double volume, bool muted) {
    if (!engine_) return;
    engine_->SetVolume(volume);
    engine_->SetMuted(muted);
}

float ClipPlayer::aspect() const {
    DWORD w = 0, h = 0;
    if (!engine_ || FAILED(engine_->GetVideoAspectRatio(&w, &h)) || !w || !h) return 16.0f / 9;
    return static_cast<float>(w) / static_cast<float>(h);
}

bool ClipPlayer::new_picture() {
    LONGLONG time = 0;
    if (engine_ && engine_->OnVideoStreamTick(&time) == S_OK) fresh_ = true;
    return fresh_;
}

bool ClipPlayer::update(UINT width, UINT height) {
    if (!engine_ || state_ != State::kReady || !width || !height || !engine_->HasVideo())
        return false;
    bool resized = false;
    D3D11_TEXTURE2D_DESC desc{};
    if (texture_) texture_->GetDesc(&desc);
    if (desc.Width != width || desc.Height != height) {
        desc = CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_B8G8R8A8_UNORM, width, height, 1, 1,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        texture_.Reset();
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &texture_))) return false;
        resized = true;
    }
    if (!new_picture() && !resized) return false;
    fresh_ = false;
    const RECT whole{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    const MFARGB black{0, 0, 0, 255};
    return SUCCEEDED(engine_->TransferVideoFrame(texture_.Get(), nullptr, &whole, &black));
}

}  // namespace cliplite::ui
