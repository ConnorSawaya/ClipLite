#pragma once

#include <windows.h>

#include <d3d11.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <string>

namespace cliplite::ui {

// Plays one clip, decoded by the graphics card, into a texture the window draws.
class ClipPlayer {
public:
    enum class State { kClosed, kLoading, kReady, kFailed };

    ClipPlayer() = default;
    ~ClipPlayer() { close(); }
    ClipPlayer(const ClipPlayer&) = delete;
    ClipPlayer& operator=(const ClipPlayer&) = delete;

    // `message` is posted to `window` on every change of state (wParam: the
    // MF_MEDIA_ENGINE_EVENT, lParam: serial()). Starts playing by itself.
    bool open(ID3D11Device* device, const std::wstring& path, HWND window, UINT message);
    void close();
    void on_event(WPARAM event, LPARAM serial);

    State state() const { return state_; }
    bool playing() const;
    void toggle();
    void seek(double seconds);
    double position() const;
    double duration() const;
    void set_volume(double volume, bool muted);
    // Width / height of the picture.
    float aspect() const;

    // Whether the clip has moved on to another picture since the last update().
    bool new_picture();
    // Makes texture() hold the newest picture at this size (in pixels). True when it
    // has changed.
    bool update(UINT width, UINT height);
    ID3D11Texture2D* texture() const { return texture_.Get(); }

private:
    Microsoft::WRL::ComPtr<IMFMediaEngine> engine_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> manager_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;
    State state_ = State::kClosed;
    LPARAM serial_ = 0;
    bool started_ = false;
    bool fresh_ = false;
};

}  // namespace cliplite::ui
