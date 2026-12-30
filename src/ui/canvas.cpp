#include "canvas.h"

#include <d2d1effects.h>
#include <d3d10.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include "cliplite/log.h"

namespace cliplite::ui {

using Microsoft::WRL::ComPtr;

namespace {
constexpr float kBlur = 14;
constexpr float kBackdropScale = 0.25f;

D2D1_RECT_F rect_of(const Rect& r) { return D2D1::RectF(r.x, r.y, r.right(), r.bottom()); }
}  // namespace

Color mix(const Color& a, const Color& b, float t) {
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t,
                        a.a + (b.a - a.a) * t);
}

bool Canvas::create(HWND window) {
    destroy();
    window_ = window;
    // The player decodes on this device as well, from its own threads.
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                       D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = E_FAIL;
    const struct { D3D_DRIVER_TYPE type; UINT flags; } tries[] = {
        {D3D_DRIVER_TYPE_HARDWARE, flags | D3D11_CREATE_DEVICE_VIDEO_SUPPORT},
        {D3D_DRIVER_TYPE_HARDWARE, flags},
        {D3D_DRIVER_TYPE_WARP, flags}};
    for (const auto& t : tries) {
        hr = D3D11CreateDevice(nullptr, t.type, nullptr, t.flags, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, &d3d_, nullptr, &d3d_context_);
        if (SUCCEEDED(hr)) break;
    }
    ComPtr<ID3D10Multithread> threads;
    if (SUCCEEDED(hr) && SUCCEEDED(d3d_.As(&threads))) threads->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice1> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (SUCCEEDED(hr)) hr = d3d_.As(&dxgi);
    if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        dxgi->SetMaximumFrameLatency(1);
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.Scaling = DXGI_SCALING_NONE;
        hr = factory->CreateSwapChainForHwnd(d3d_.Get(), window, &desc, nullptr, nullptr, &swap_);
        factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
    }
    ComPtr<ID2D1Device> device;
    if (SUCCEEDED(hr)) {
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d_));
    }
    if (SUCCEEDED(hr)) hr = d2d_->CreateDevice(dxgi.Get(), &device);
    if (SUCCEEDED(hr)) hr = device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context_);
    if (SUCCEEDED(hr)) {
        device->SetMaximumTextureMemory(8 * 1024 * 1024);
        hr = context_->CreateSolidColorBrush(rgb(0), &brush_);
    }
    if (SUCCEEDED(hr)) {
        const auto style = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        hr = d2d_->CreateStrokeStyle(style, nullptr, 0, &round_);
    }
    if (SUCCEEDED(hr)) {
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(write_.GetAddressOf()));
    }
    if (FAILED(hr)) {
        CL_ERROR("Library", "drawing could not start (hr=" + std::to_string(hr) + ")");
        destroy();
        return false;
    }
    font_ = L"Segoe UI";
    ComPtr<IDWriteFontCollection> fonts;
    if (SUCCEEDED(write_->GetSystemFontCollection(&fonts))) {
        for (const wchar_t* name : {L"Segoe UI Variable Text", L"Segoe UI Variable"}) {
            UINT32 index = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists) {
                font_ = name;
                break;
            }
        }
    }
    context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return make_target();
}

void Canvas::destroy() {
    if (context_) context_->SetTarget(nullptr);
    formats_.clear();
    shapes_.clear();
    behind_.Reset();
    blur_.Reset();
    target_.Reset();
    brush_.Reset();
    round_.Reset();
    context_.Reset();
    d2d_.Reset();
    write_.Reset();
    images_.Reset();
    swap_.Reset();
    if (d3d_context_) {
        d3d_context_->ClearState();
        d3d_context_->Flush();
    }
    d3d_context_.Reset();
    d3d_.Reset();
}

void Canvas::trim() {
    ComPtr<IDXGIDevice3> dxgi;
    if (d3d_ && SUCCEEDED(d3d_.As(&dxgi))) dxgi->Trim();
}

bool Canvas::make_target() {
    RECT rc{};
    GetClientRect(window_, &rc);
    const UINT w = std::max<LONG>(rc.right, 1);
    const UINT h = std::max<LONG>(rc.bottom, 1);
    const float scale = static_cast<float>(GetDpiForWindow(window_)) / 96.0f;
    if (target_ && w == static_cast<UINT>(width_) && h == static_cast<UINT>(height_) &&
        scale == scale_)
        return true;
    context_->SetTarget(nullptr);
    target_.Reset();
    behind_.Reset();
    scale_ = scale > 0 ? scale : 1;
    width_ = static_cast<float>(w);
    height_ = static_cast<float>(h);
    HRESULT hr = swap_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
    ComPtr<IDXGISurface> surface;
    if (SUCCEEDED(hr)) hr = swap_->GetBuffer(0, IID_PPV_ARGS(&surface));
    if (SUCCEEDED(hr)) {
        const auto properties = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96 * scale_,
            96 * scale_);
        hr = context_->CreateBitmapFromDxgiSurface(surface.Get(), &properties, &target_);
    }
    if (FAILED(hr)) return false;
    context_->SetTarget(target_.Get());
    context_->SetDpi(96 * scale_, 96 * scale_);
    return true;
}

bool Canvas::begin(const Color& background) {
    if (!context_ || !make_target()) return false;
    context_->BeginDraw();
    context_->SetTransform(D2D1::Matrix3x2F::Identity());
    context_->Clear(background);
    return true;
}

bool Canvas::end() {
    if (FAILED(context_->EndDraw())) return false;
    const HRESULT hr = swap_->Present(0, 0);
    return hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET;
}

ID2D1SolidColorBrush* Canvas::brush(const Color& color) {
    brush_->SetColor(color);
    return brush_.Get();
}

D2D1_RECT_F Canvas::snap(const Rect& r) const {
    const auto s = [this](float v) { return std::round(v * scale_) / scale_; };
    return D2D1::RectF(s(r.x), s(r.y), s(r.right()), s(r.bottom()));
}

void Canvas::fill(const Rect& r, float radius, const Color& color) {
    if (radius <= 0) context_->FillRectangle(snap(r), brush(color));
    else context_->FillRoundedRectangle(D2D1::RoundedRect(snap(r), radius, radius), brush(color));
}

void Canvas::fill_down(const Rect& r, float radius, const Color& top, const Color& bottom) {
    const D2D1_GRADIENT_STOP stops[] = {{0, top}, {1, bottom}};
    ComPtr<ID2D1GradientStopCollection> list;
    ComPtr<ID2D1LinearGradientBrush> gradient;
    if (FAILED(context_->CreateGradientStopCollection(stops, 2, &list)) ||
        FAILED(context_->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({r.x, r.y}, {r.x, r.bottom()}), list.Get(),
            &gradient)))
        return;
    context_->FillRoundedRectangle(D2D1::RoundedRect(snap(r), radius, radius), gradient.Get());
}

void Canvas::stroke(const Rect& r, float radius, const Color& color, float width) {
    D2D1_RECT_F s = snap(r);
    const float half = width / 2;
    s = D2D1::RectF(s.left + half, s.top + half, s.right - half, s.bottom - half);
    context_->DrawRoundedRectangle(
        D2D1::RoundedRect(s, std::max(radius - half, 0.0f), std::max(radius - half, 0.0f)),
        brush(color), width);
}

void Canvas::rim(const Rect& r, float radius, float strength) {
    const D2D1_GRADIENT_STOP stops[] = {{0, rgb(0xFFFFFF, strength)},
                                        {0.4f, rgb(0xFFFFFF, strength * 0.12f)},
                                        {0.75f, rgb(0xFFFFFF, strength * 0.24f)},
                                        {1, rgb(0xFFFFFF, strength * 0.6f)}};
    ComPtr<ID2D1GradientStopCollection> list;
    ComPtr<ID2D1LinearGradientBrush> gradient;
    if (FAILED(context_->CreateGradientStopCollection(stops, 4, &list)) ||
        FAILED(context_->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({r.x, r.y}, {r.right(), r.bottom()}), list.Get(),
            &gradient)))
        return;
    D2D1_RECT_F s = snap(r);
    s = D2D1::RectF(s.left + .5f, s.top + .5f, s.right - .5f, s.bottom - .5f);
    context_->DrawRoundedRectangle(D2D1::RoundedRect(s, radius - .5f, radius - .5f),
                                   gradient.Get(), 1);
}

void Canvas::shadow(const Rect& r, float radius, float size, float alpha) {
    // Stacked shapes add up to a soft edge, without another surface to blur in.
    constexpr int kSteps = 10;
    for (int i = kSteps; i > 0; --i) {
        const float grow = size * static_cast<float>(i) / kSteps;
        const Rect s{r.x - grow, r.y - grow + size * .35f, r.w + 2 * grow, r.h + 2 * grow};
        context_->FillRoundedRectangle(
            D2D1::RoundedRect(rect_of(s), radius + grow, radius + grow),
            brush(rgb(0, alpha / kSteps)));
    }
}

void Canvas::circle(float cx, float cy, float radius, const Color& color) {
    context_->FillEllipse(D2D1::Ellipse({cx, cy}, radius, radius), brush(color));
}

void Canvas::line(float x1, float y1, float x2, float y2, const Color& color, float width) {
    context_->DrawLine({x1, y1}, {x2, y2}, brush(color), width);
}

void Canvas::ring(const Rect& r, const Color& color, float width) {
    context_->DrawEllipse(
        D2D1::Ellipse({r.x + r.w / 2, r.y + r.h / 2}, r.w / 2, r.h / 2), brush(color), width);
}

void Canvas::icon(const char* shape, const Rect& r, const Color& color, float width, bool filled) {
    ComPtr<ID2D1PathGeometry>& path = shapes_[shape];
    if (!path) {
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(d2d_->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
        float x = 0, y = 0, x0 = 0, y0 = 0;
        char command = 'M';
        bool open = false;
        const char* p = shape;
        const auto number = [&p] {
            while (*p == ' ' || *p == ',') ++p;
            char* next = nullptr;
            const float v = std::strtof(p, &next);
            p = next == p ? p + 1 : next;
            return v;
        };
        while (*p) {
            if (*p == ' ') { ++p; continue; }
            if (std::isalpha(static_cast<unsigned char>(*p))) command = *p++;
            const char kind = static_cast<char>(std::toupper(command));
            const bool relative = command != kind;
            if (kind == 'Z') {
                if (open) sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                open = false;
                x = x0;
                y = y0;
                continue;
            }
            const float bx = relative ? x : 0, by = relative ? y : 0;
            if (kind == 'H') x = bx + number();
            else if (kind == 'V') y = by + number();
            else { x = bx + number(); y = by + number(); }
            if (kind == 'M') {
                if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->BeginFigure({x, y}, D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                x0 = x;
                y0 = y;
                command = relative ? 'l' : 'L';  // further pairs are lines
            } else {
                if (!open) sink->BeginFigure({x0, y0}, D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                sink->AddLine({x, y});
            }
        }
        if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
    }
    D2D1_MATRIX_3X2_F old;
    context_->GetTransform(&old);
    context_->SetTransform(D2D1::Matrix3x2F::Scale(r.w / 24, r.h / 24) *
                           D2D1::Matrix3x2F::Translation(r.x, r.y) *
                           *D2D1::Matrix3x2F::ReinterpretBaseType(&old));
    if (filled) context_->FillGeometry(path.Get(), brush(color));
    if (width > 0) context_->DrawGeometry(path.Get(), brush(color), width, round_.Get());
    context_->SetTransform(old);
}

ComPtr<IDWriteTextLayout> Canvas::layout(const std::wstring& s, const TextStyle& style, float w,
                                         float h) {
    ComPtr<IDWriteTextFormat>& format =
        formats_[{static_cast<int>(style.size * 10), style.weight}];
    if (!format &&
        FAILED(write_->CreateTextFormat(font_.c_str(), nullptr,
                                        static_cast<DWRITE_FONT_WEIGHT>(style.weight),
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        style.size, L"", &format)))
        return nullptr;
    ComPtr<IDWriteTextLayout> out;
    if (FAILED(write_->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), format.Get(),
                                        std::max(w, 0.0f), std::max(h, 0.0f), &out)))
        return nullptr;
    out->SetTextAlignment(style.align == Align::kLeft     ? DWRITE_TEXT_ALIGNMENT_LEADING
                          : style.align == Align::kCenter ? DWRITE_TEXT_ALIGNMENT_CENTER
                                                          : DWRITE_TEXT_ALIGNMENT_TRAILING);
    out->SetWordWrapping(style.wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    return out;
}

void Canvas::text(const std::wstring& s, const Rect& r, const TextStyle& style) {
    if (s.empty() || r.w <= 0) return;
    const auto shown = layout(s, style, r.w, r.h);
    if (!shown) return;
    if (!style.wrap) {
        shown->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ComPtr<IDWriteInlineObject> dots;
        write_->CreateEllipsisTrimmingSign(shown.Get(), &dots);
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        shown->SetTrimming(&trimming, dots.Get());
    }
    context_->DrawTextLayout({r.x, r.y}, shown.Get(), brush(style.color),
                             D2D1_DRAW_TEXT_OPTIONS_CLIP |
                                 D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

D2D1_SIZE_F Canvas::measure(const std::wstring& s, const TextStyle& style, float max_width) {
    TextStyle left = style;
    left.align = Align::kLeft;
    const auto shown = layout(s, left, max_width, 10000);
    DWRITE_TEXT_METRICS m{};
    if (!shown || FAILED(shown->GetMetrics(&m))) return {0, 0};
    return {std::ceil(m.widthIncludingTrailingWhitespace) + 1, m.height};
}

float Canvas::caret_x(const std::wstring& s, const TextStyle& style, size_t index) {
    const auto shown = layout(s, style, 100000, 100);
    float x = 0, y = 0;
    DWRITE_HIT_TEST_METRICS m{};
    if (shown) shown->HitTestTextPosition(static_cast<UINT32>(index), FALSE, &x, &y, &m);
    return x;
}

size_t Canvas::index_at(const std::wstring& s, const TextStyle& style, float x) {
    const auto shown = layout(s, style, 100000, 100);
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    if (!shown || FAILED(shown->HitTestPoint(x, 1, &trailing, &inside, &m))) return 0;
    return std::min<size_t>(m.textPosition + (trailing ? m.length : 0), s.size());
}

void Canvas::clip(const Rect& r) {
    context_->PushAxisAlignedClip(snap(r), D2D1_ANTIALIAS_MODE_ALIASED);
}
void Canvas::unclip() { context_->PopAxisAlignedClip(); }

Canvas::Bitmap Canvas::load(const std::wstring& image_file) {
    if (!images_ && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_PPV_ARGS(&images_))))
        return nullptr;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    Bitmap bitmap;
    if (FAILED(images_->CreateDecoderFromFilename(image_file.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(images_->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom)) ||
        FAILED(context_->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap)))
        return nullptr;
    return bitmap;
}

Canvas::Bitmap Canvas::wrap(ID3D11Texture2D* texture) {
    ComPtr<IDXGISurface> surface;
    Bitmap bitmap;
    const auto properties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (!texture || FAILED(texture->QueryInterface(IID_PPV_ARGS(&surface))) ||
        FAILED(context_->CreateBitmapFromDxgiSurface(surface.Get(), &properties, &bitmap)))
        return nullptr;
    return bitmap;
}

void Canvas::image(ID2D1Bitmap1* bitmap, const Rect& r, float radius, float zoom) {
    if (!bitmap) return;
    ComPtr<ID2D1BitmapBrush1> picture;
    const D2D1_SIZE_F size = bitmap->GetSize();
    const float s = std::max(r.w / size.width, r.h / size.height) * zoom;
    const auto place = D2D1::Matrix3x2F::Scale(s, s) *
                       D2D1::Matrix3x2F::Translation(r.x + (r.w - size.width * s) / 2,
                                                     r.y + (r.h - size.height * s) / 2);
    if (FAILED(context_->CreateBitmapBrush(
            bitmap,
            D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                         D2D1_INTERPOLATION_MODE_LINEAR),
            D2D1::BrushProperties(1, place), &picture)))
        return;
    if (radius <= 0) context_->FillRectangle(snap(r), picture.Get());
    else
        context_->FillRoundedRectangle(D2D1::RoundedRect(snap(r), radius, radius), picture.Get());
}

void Canvas::glass(const Rect& r, float radius, const Color& top, const Color& bottom, bool blur) {
    const D2D1_RECT_F s = snap(r);
    const D2D1_RECT_U pixels = {static_cast<UINT32>(std::max(s.left * scale_, 0.0f)),
                                static_cast<UINT32>(std::max(s.top * scale_, 0.0f)),
                                static_cast<UINT32>(std::min(s.right * scale_, width_)),
                                static_cast<UINT32>(std::min(s.bottom * scale_, height_))};
    if (blur && pixels.right > pixels.left && pixels.bottom > pixels.top) {
        const D2D1_SIZE_U size{pixels.right - pixels.left, pixels.bottom - pixels.top};
        if (!behind_ || behind_->GetPixelSize().width != size.width ||
            behind_->GetPixelSize().height != size.height) {
            behind_.Reset();
            context_->CreateBitmap(
                size, nullptr, 0,
                D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                    96 * scale_, 96 * scale_),
                &behind_);
        }
        if (!blur_) context_->CreateEffect(CLSID_D2D1GaussianBlur, &blur_);
        const D2D1_POINT_2U origin{0, 0};
        if (behind_ && blur_ && SUCCEEDED(context_->Flush()) &&
            SUCCEEDED(behind_->CopyFromRenderTarget(&origin, context_.Get(), &pixels))) {
            blur_->SetInput(0, behind_.Get());
            blur_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, kBlur);
            blur_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
            ComPtr<ID2D1RoundedRectangleGeometry> shape;
            d2d_->CreateRoundedRectangleGeometry(D2D1::RoundedRect(s, radius, radius), &shape);
            context_->PushLayer(
                D2D1::LayerParameters1(s, shape.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                nullptr);
            context_->DrawImage(blur_.Get(), D2D1::Point2F(s.left, s.top));
            context_->PopLayer();
            blur_->SetInput(0, nullptr);
        }
    }
    fill_down(r, radius, top, bottom);
}

Canvas::Bitmap Canvas::backdrop() {
    const D2D1_SIZE_U size{std::max(1u, static_cast<UINT32>(width_ * kBackdropScale)),
                           std::max(1u, static_cast<UINT32>(height_ * kBackdropScale))};
    const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
    Bitmap whole, fine;
    if (FAILED(context_->Flush()) ||
        FAILED(context_->CreateBitmap({static_cast<UINT32>(width_), static_cast<UINT32>(height_)},
                                      nullptr, 0,
                                      D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, format),
                                      &whole)) ||
        FAILED(whole->CopyFromRenderTarget(nullptr, context_.Get(), nullptr)) ||
        FAILED(context_->CreateBitmap(
            size, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, format), &fine)))
        return nullptr;
    ComPtr<ID2D1Effect> blur;
    if (FAILED(context_->CreateEffect(CLSID_D2D1GaussianBlur, &blur))) return nullptr;
    blur->SetInput(0, whole.Get());
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 16.0f * scale_);
    blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
    context_->SetTarget(fine.Get());
    context_->SetDpi(96, 96);
    context_->SetTransform(D2D1::Matrix3x2F::Scale(kBackdropScale, kBackdropScale));
    context_->DrawImage(blur.Get());
    context_->SetTransform(D2D1::Matrix3x2F::Identity());
    context_->SetTarget(target_.Get());
    context_->SetDpi(96 * scale_, 96 * scale_);
    return fine;
}

}  // namespace cliplite::ui
