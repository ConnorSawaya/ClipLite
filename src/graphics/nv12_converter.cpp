#include "cliplite/graphics/nv12_converter.h"

#include <algorithm>
#include <cstdio>
#include <string>

#include "cliplite/log.h"

namespace cliplite::graphics {

namespace {
std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buf);
}
}  // namespace

bool Nv12Converter::start(ID3D11Device* device, uint32_t out_width, uint32_t out_height,
                          uint32_t fps) {
    stop();
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device_))) || FAILED(context.As(&context_))) {
        CL_WARN("Graphics", "this graphics device has no video processor");
        stop();
        return false;
    }
    out_width_ = out_width;
    out_height_ = out_height;
    fps_ = fps == 0 ? 30 : fps;
    return true;
}

void Nv12Converter::stop() {
    inputs_.clear();
    outputs_.clear();
    processor_.Reset();
    enumerator_.Reset();
    context_.Reset();
    device_.Reset();
}

bool Nv12Converter::set_input(uint32_t width, uint32_t height, DXGI_MODE_ROTATION rotation) {
    if (!device_ || width == 0 || height == 0) return false;
    inputs_.clear();
    outputs_.clear();
    processor_.Reset();
    enumerator_.Reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputFrameRate = {fps_, 1};
    content.InputWidth = width;
    content.InputHeight = height;
    content.OutputFrameRate = {fps_, 1};
    content.OutputWidth = out_width_;
    content.OutputHeight = out_height_;
    content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    HRESULT hr = device_->CreateVideoProcessorEnumerator(&content, &enumerator_);
    if (SUCCEEDED(hr)) hr = device_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_);
    if (FAILED(hr)) {
        CL_WARN("Graphics", "video processor failed (hr=" + hr_hex(hr) + ")");
        return false;
    }
    ID3D11VideoProcessor* vp = processor_.Get();

    // Drivers apply their "video enhancements" to the picture unless told not to.
    context_->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);
    context_->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

    // The desktop is full-range sRGB; video players expect limited-range BT.709.
    Microsoft::WRL::ComPtr<ID3D11VideoContext1> context1;
    if (SUCCEEDED(context_.As(&context1))) {
        context1->VideoProcessorSetStreamColorSpace1(vp, 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        context1->VideoProcessorSetOutputColorSpace1(vp,
                                                     DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};  // full-range RGB
        context_->VideoProcessorSetStreamColorSpace(vp, 0, &in);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
        out.YCbCr_Matrix = 1;  // BT.709
        out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        context_->VideoProcessorSetOutputColorSpace(vp, &out);
    }

    // A monitor standing on its side stores its picture unrotated.
    uint32_t shown_width = width;
    uint32_t shown_height = height;
    D3D11_VIDEO_PROCESSOR_ROTATION turn = D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
    if (rotation == DXGI_MODE_ROTATION_ROTATE90) turn = D3D11_VIDEO_PROCESSOR_ROTATION_90;
    if (rotation == DXGI_MODE_ROTATION_ROTATE180) turn = D3D11_VIDEO_PROCESSOR_ROTATION_180;
    if (rotation == DXGI_MODE_ROTATION_ROTATE270) turn = D3D11_VIDEO_PROCESSOR_ROTATION_270;
    if (turn != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY) {
        D3D11_VIDEO_PROCESSOR_CAPS caps{};
        enumerator_->GetVideoProcessorCaps(&caps);
        if (caps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_ROTATION) {
            context_->VideoProcessorSetStreamRotation(vp, 0, TRUE, turn);
            if (turn != D3D11_VIDEO_PROCESSOR_ROTATION_180) std::swap(shown_width, shown_height);
        } else {
            CL_WARN("Graphics", "this card cannot rotate the picture");
        }
    }

    in_width_ = width;
    in_height_ = height;
    turned_ = turn != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
    const RECT all{0, 0, static_cast<LONG>(out_width_), static_cast<LONG>(out_height_)};
    context_->VideoProcessorSetOutputTargetRect(vp, TRUE, &all);
    fit(shown_width, shown_height);
    D3D11_VIDEO_COLOR black{};
    black.RGBA.A = 1.0f;
    context_->VideoProcessorSetOutputBackgroundColor(vp, FALSE, &black);
    return true;
}

void Nv12Converter::fit(uint32_t shown_width, uint32_t shown_height) {
    // Largest centred rectangle of the picture's shape; chroma needs even edges.
    const uint64_t fit_width =
        static_cast<uint64_t>(out_height_) * shown_width / shown_height;
    uint32_t w = static_cast<uint32_t>(std::min<uint64_t>(out_width_, fit_width));
    uint32_t h = static_cast<uint32_t>(
        std::min<uint64_t>(out_height_, static_cast<uint64_t>(w) * shown_height / shown_width));
    // Close enough to the full size only means the size was rounded to even.
    if (out_width_ - w <= 2) w = out_width_;
    if (out_height_ - h <= 2) h = out_height_;
    const LONG left = static_cast<LONG>((out_width_ - w) / 2 & ~1u);
    const LONG top = static_cast<LONG>((out_height_ - h) / 2 & ~1u);
    const RECT target{left, top, left + static_cast<LONG>(w & ~1u), top + static_cast<LONG>(h & ~1u)};
    context_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &target);
}

void Nv12Converter::set_crop(const RECT* area) {
    if (!processor_ || turned_) return;
    if (!area) {
        context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, FALSE, nullptr);
        fit(in_width_, in_height_);
        return;
    }
    context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, area);
    fit(static_cast<uint32_t>(area->right - area->left),
        static_cast<uint32_t>(area->bottom - area->top));
}

ID3D11VideoProcessorInputView* Nv12Converter::input_view(ID3D11Texture2D* texture) {
    for (const auto& [known, view] : inputs_) {
        if (known == texture) return view.Get();
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
    desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> view;
    const HRESULT hr =
        device_->CreateVideoProcessorInputView(texture, enumerator_.Get(), &desc, &view);
    if (FAILED(hr)) {
        CL_ERROR("Graphics", "video processor input failed (hr=" + hr_hex(hr) + ")");
        return nullptr;
    }
    // Windows hands out one or two desktop textures in turn.
    if (inputs_.size() >= 4) inputs_.erase(inputs_.begin());
    inputs_.emplace_back(texture, std::move(view));
    return inputs_.back().second.Get();
}

ID3D11VideoProcessorOutputView* Nv12Converter::output_view(ID3D11Texture2D* texture,
                                                           uint32_t slice) {
    for (const auto& o : outputs_) {
        if (o.texture == texture && o.slice == slice) return o.view.Get();
    }
    D3D11_TEXTURE2D_DESC td{};
    texture->GetDesc(&td);
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc{};
    if (td.ArraySize > 1) {
        desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray.FirstArraySlice = slice;
        desc.Texture2DArray.ArraySize = 1;
    } else {
        desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    }
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> view;
    const HRESULT hr =
        device_->CreateVideoProcessorOutputView(texture, enumerator_.Get(), &desc, &view);
    if (FAILED(hr)) {
        CL_ERROR("Graphics", "video processor output failed (hr=" + hr_hex(hr) + ")");
        return nullptr;
    }
    if (outputs_.size() >= 32) outputs_.erase(outputs_.begin());
    outputs_.push_back({texture, slice, std::move(view)});
    return outputs_.back().view.Get();
}

bool Nv12Converter::convert(ID3D11Texture2D* bgra, ID3D11Texture2D* nv12, uint32_t nv12_slice) {
    if (!processor_) return false;
    ID3D11VideoProcessorInputView* in = input_view(bgra);
    ID3D11VideoProcessorOutputView* out = output_view(nv12, nv12_slice);
    if (!in || !out) return false;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = in;
    const HRESULT hr = context_->VideoProcessorBlt(processor_.Get(), out, 0, 1, &stream);
    if (FAILED(hr)) {
        CL_ERROR("Graphics", "picture conversion failed (hr=" + hr_hex(hr) + ")");
        return false;
    }
    return true;
}

}  // namespace cliplite::graphics
