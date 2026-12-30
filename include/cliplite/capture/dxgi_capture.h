#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>

namespace cliplite::capture {

struct CapturedFrame {
    const uint8_t* bgra = nullptr;  // valid until release_frame()
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;            // bytes per row
};

enum class Acquired {
    kPicture,  // the desktop changed
    kPointer,  // only the mouse pointer moved
    kNothing,  // the time ran out
    kLost,     // the duplication is gone: see lost()
};

// Captures an entire monitor via DXGI Desktop Duplication (the spec's
// whole-display capture path, alternative/fallback to Windows Graphics Capture).
// Pictures stay on the graphics card; acquire_frame() additionally copies them to
// a CPU-readable BGRA staging buffer.
class DxgiDesktopDuplication {
public:
    DxgiDesktopDuplication() = default;
    ~DxgiDesktopDuplication();
    DxgiDesktopDuplication(const DxgiDesktopDuplication&) = delete;
    DxgiDesktopDuplication& operator=(const DxgiDesktopDuplication&) = delete;

    // `output_index` counts the monitors of all graphics cards in DXGI order, the
    // same way the display picker does. A monitor that is gone falls back to the
    // first one.
    bool start(uint32_t output_index = 0);
    void stop();
    bool running() const { return dup_ != nullptr; }

    // Number of the monitor that shows most of `window`, or -1.
    static int output_at(HWND window);
    // Goes on with another monitor: ends the running duplication, so that lost()
    // turns true and reopen() picks the new one up.
    void switch_to(uint32_t output_index);

    // Starts duplicating again on the same device after lost(). Fails while
    // Windows shows a secure desktop (lock screen, admin prompt); just retry.
    bool reopen();

    // Waits for the next picture and returns it as a texture that stays valid
    // until the next acquire or release_frame().
    Acquired acquire_texture(ID3D11Texture2D** texture, uint32_t timeout_ms);

    // Acquires the next frame. Returns false on timeout or error. On success,
    // `out` points into an internal buffer valid until release_frame().
    bool acquire_frame(CapturedFrame* out, uint32_t timeout_ms = 1000);
    void release_frame();

    // True after desktop duplication became unusable (DXGI_ERROR_ACCESS_LOST,
    // DXGI_ERROR_INVALID_CALL, driver reset, ...). The caller should reopen().
    bool lost() const { return lost_; }
    // True once this device can never work again (driver reset, or the monitor
    // moved to another graphics card): stop() + start() is the only way on.
    bool device_lost() const;

    uint32_t width() const { return desc_.ModeDesc.Width; }
    uint32_t height() const { return desc_.ModeDesc.Height; }
    DXGI_MODE_ROTATION rotation() const { return desc_.Rotation; }
    // Where the monitor lies on the Windows desktop.
    const RECT& bounds() const { return output_desc_.DesktopCoordinates; }
    // GDI name of the captured monitor, e.g. "\\.\DISPLAY1".
    const wchar_t* device_name() const { return output_desc_.DeviceName; }

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }

private:
    bool duplicate(IDXGIOutput* output);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> dup_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> picture_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
    DXGI_OUTDUPL_DESC desc_{};
    DXGI_OUTPUT_DESC output_desc_{};
    LUID adapter_{};
    uint32_t output_index_ = 0;
    bool wrong_adapter_ = false;
    bool frame_acquired_ = false;
    bool mapped_ = false;
    bool lost_ = false;
};

}  // namespace cliplite::capture
