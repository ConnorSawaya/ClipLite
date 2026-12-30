#include "cliplite/capture/dxgi_capture.h"

#include <cstdio>
#include <string>

#include "cliplite/log.h"

namespace cliplite::capture {

namespace {

using Microsoft::WRL::ComPtr;

std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buf);
}

// Finds monitor number `index` across all graphics cards, or the first monitor
// when there is no such number (any more).
bool find_output(uint32_t index, ComPtr<IDXGIAdapter1>* adapter, ComPtr<IDXGIOutput>* output) {
    // A new factory every time: an old one keeps showing the monitors that were
    // connected when it was made.
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    uint32_t seen = 0;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf())); ++i) {
        ComPtr<IDXGIOutput> o;
        for (UINT k = 0; SUCCEEDED(a->EnumOutputs(k, o.ReleaseAndGetAddressOf())); ++k) {
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(o->GetDesc(&desc))) continue;
            if (seen == 0 || seen == index) {
                *adapter = a;
                *output = o;
            }
            if (seen == index) return true;
            ++seen;
        }
    }
    if (seen == 0) return false;
    CL_WARN("Capture", "monitor " + std::to_string(index + 1) + " is not connected, using the first");
    return true;
}

}  // namespace

DxgiDesktopDuplication::~DxgiDesktopDuplication() {
    stop();
}

bool DxgiDesktopDuplication::start(uint32_t output_index) {
    stop();
    output_index_ = output_index;

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    if (!find_output(output_index, &adapter, &output)) {
        CL_ERROR("Capture", "no monitor found");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    adapter_ = ad.AdapterLuid;

    // Without the "optimization", the driver keeps no worker threads of its own.
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                 D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, nullptr,
                                   0, D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr)) {
        // No video engine (virtual machine, basic display driver).
        flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, nullptr, 0,
                               D3D11_SDK_VERSION, &device_, nullptr, &context_);
    }
    if (FAILED(hr)) {
        CL_ERROR("Capture", "D3D11 device failed (hr=" + hr_hex(hr) + ")");
        return false;
    }
    // The encoder uses this device from its own thread.
    ComPtr<ID3D10Multithread> threads;
    if (SUCCEEDED(device_.As(&threads))) threads->SetMultithreadProtected(TRUE);

    if (!duplicate(output.Get())) {
        stop();
        return false;
    }
    return true;
}

bool DxgiDesktopDuplication::duplicate(IDXGIOutput* output) {
    ComPtr<IDXGIOutput1> output1;
    HRESULT hr = output->QueryInterface(IID_PPV_ARGS(&output1));
    if (FAILED(hr)) return false;
    hr = output1->DuplicateOutput(device_.Get(), &dup_);
    if (FAILED(hr)) {
        // Expected while the screen is locked, so only the first one is news.
        if (!lost_) CL_ERROR("Capture", "DuplicateOutput failed (hr=" + hr_hex(hr) + ")");
        return false;
    }
    output->GetDesc(&output_desc_);
    dup_->GetDesc(&desc_);
    lost_ = false;
    staging_.Reset();
    CL_INFO("Capture", "desktop duplication started " + std::to_string(desc_.ModeDesc.Width) +
                           "x" + std::to_string(desc_.ModeDesc.Height));
    return true;
}

bool DxgiDesktopDuplication::reopen() {
    if (!device_) return false;
    release_frame();
    dup_.Reset();
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    if (!find_output(output_index_, &adapter, &output)) return false;
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    wrong_adapter_ = ad.AdapterLuid.LowPart != adapter_.LowPart ||
                     ad.AdapterLuid.HighPart != adapter_.HighPart;
    if (wrong_adapter_) return false;
    return duplicate(output.Get());
}

int DxgiDesktopDuplication::output_at(HWND window) {
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIFactory1> factory;
    if (!monitor || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return -1;
    int seen = 0;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf())); ++i) {
        ComPtr<IDXGIOutput> o;
        for (UINT k = 0; SUCCEEDED(a->EnumOutputs(k, o.ReleaseAndGetAddressOf())); ++k) {
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(o->GetDesc(&desc))) continue;
            if (desc.Monitor == monitor) return seen;
            ++seen;
        }
    }
    return -1;
}

void DxgiDesktopDuplication::switch_to(uint32_t output_index) {
    release_frame();
    dup_.Reset();
    output_index_ = output_index;
    lost_ = true;
}

bool DxgiDesktopDuplication::device_lost() const {
    return wrong_adapter_ || !device_ || device_->GetDeviceRemovedReason() != S_OK;
}

void DxgiDesktopDuplication::stop() {
    release_frame();
    dup_.Reset();
    staging_.Reset();
    context_.Reset();
    device_.Reset();
    lost_ = false;
    wrong_adapter_ = false;
}

Acquired DxgiDesktopDuplication::acquire_texture(ID3D11Texture2D** texture, uint32_t timeout_ms) {
    if (!dup_) return Acquired::kLost;
    // Holding the picture until now keeps Windows from copying every present in
    // between, which matters while a game runs far above the recorded frame rate.
    release_frame();

    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    HRESULT hr = dup_->AcquireNextFrame(timeout_ms, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return Acquired::kNothing;
    if (FAILED(hr)) {
        // Besides ACCESS_LOST this covers persistent errors such as INVALID_CALL
        // after a mode change; calling a dead duplication again only leaks.
        lost_ = true;
        CL_WARN("Capture", "desktop capture interrupted (hr=" + hr_hex(hr) + ")");
        dup_.Reset();
        return Acquired::kLost;
    }
    frame_acquired_ = true;
    if (info.LastPresentTime.QuadPart == 0) return Acquired::kPointer;
    if (FAILED(resource.As(&picture_))) return Acquired::kNothing;
    *texture = picture_.Get();
    return Acquired::kPicture;
}

bool DxgiDesktopDuplication::acquire_frame(CapturedFrame* out, uint32_t timeout_ms) {
    ID3D11Texture2D* tex = nullptr;
    // Mouse movements are reported as well; only a picture counts here.
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const uint32_t left = now < until ? static_cast<uint32_t>(until - now) : 0;
        const Acquired got = acquire_texture(&tex, left);
        if (got == Acquired::kPicture) break;
        if (got != Acquired::kPointer || left == 0) return false;
    }

    if (!staging_) {
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.BindFlags = 0;
        td.MiscFlags = 0;
        const HRESULT hr = device_->CreateTexture2D(&td, nullptr, &staging_);
        if (FAILED(hr)) {
            CL_ERROR("Capture", "staging texture failed (hr=" + hr_hex(hr) + ")");
            return false;
        }
    }
    context_->CopyResource(staging_.Get(), tex);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        release_frame();
        return false;
    }
    mapped_ = true;

    out->bgra = static_cast<const uint8_t*>(mapped.pData);
    out->stride = mapped.RowPitch;
    out->width = desc_.ModeDesc.Width;
    out->height = desc_.ModeDesc.Height;
    return true;
}

void DxgiDesktopDuplication::release_frame() {
    if (mapped_) {
        context_->Unmap(staging_.Get(), 0);
        mapped_ = false;
    }
    picture_.Reset();
    if (frame_acquired_) {
        if (dup_) dup_->ReleaseFrame();
        frame_acquired_ = false;
    }
}

}  // namespace cliplite::capture
