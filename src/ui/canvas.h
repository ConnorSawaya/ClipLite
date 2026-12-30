#pragma once

#include <windows.h>

#include <d2d1_3.h>
#include <d3d11.h>
#include <dwrite_3.h>
#include <dxgi1_3.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <map>
#include <string>
#include <utility>

namespace cliplite::ui {

// All sizes are in device independent pixels (1/96 inch).
struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    bool contains(float px, float py) const {
        return px >= x && px < right() && py >= y && py < bottom();
    }
    bool overlaps(const Rect& o) const {
        return x < o.right() && o.x < right() && y < o.bottom() && o.y < bottom();
    }
    Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
};

using Color = D2D1_COLOR_F;
inline Color rgb(uint32_t value, float alpha = 1.0f) { return D2D1::ColorF(value, alpha); }
Color mix(const Color& a, const Color& b, float t);

enum class Align { kLeft, kCenter, kRight };

struct TextStyle {
    float size = 14;
    int weight = 400;
    Color color = rgb(0xF3F4F6);
    Align align = Align::kLeft;
    bool wrap = false;  // else one line, cut off with an ellipsis, centred vertically
};

// Draws into a window through Direct2D. Everything it holds is given back by
// destroy(), so that a closed window costs nothing.
class Canvas {
public:
    using Bitmap = Microsoft::WRL::ComPtr<ID2D1Bitmap1>;

    bool create(HWND window);
    void destroy();
    // Hands back card memory that was only needed for a moment.
    void trim();
    bool ready() const { return context_ != nullptr; }
    ID3D11Device* device() const { return d3d_.Get(); }
    float scale() const { return scale_; }
    float width() const { return width_ / scale_; }
    float height() const { return height_ / scale_; }

    // False when the graphics card went away; destroy() and create() again.
    bool begin(const Color& background);
    bool end();

    void fill(const Rect& r, float radius, const Color& color);
    void fill_down(const Rect& r, float radius, const Color& top, const Color& bottom);
    void stroke(const Rect& r, float radius, const Color& color, float width = 1);
    // A hairline that catches light at two corners, like the edge of glass.
    void rim(const Rect& r, float radius, float strength);
    void shadow(const Rect& r, float radius, float size, float alpha);
    void circle(float cx, float cy, float radius, const Color& color);
    void line(float x1, float y1, float x2, float y2, const Color& color, float width = 1);
    // Icon made of SVG path commands (M L H V Z) in a 24 x 24 box; `shape` must be
    // a string literal.
    void icon(const char* shape, const Rect& r, const Color& color, float width = 1.6f,
              bool filled = false);
    void ring(const Rect& r, const Color& color, float width);

    void text(const std::wstring& s, const Rect& r, const TextStyle& style);
    D2D1_SIZE_F measure(const std::wstring& s, const TextStyle& style, float max_width = 10000);
    float caret_x(const std::wstring& s, const TextStyle& style, size_t index);
    size_t index_at(const std::wstring& s, const TextStyle& style, float x);

    void clip(const Rect& r);
    void unclip();

    Bitmap load(const std::wstring& image_file);
    Bitmap wrap(ID3D11Texture2D* texture);
    // Fills `r`, cutting off what does not fit; `zoom` enlarges around the centre.
    void image(ID2D1Bitmap1* bitmap, const Rect& r, float radius, float zoom = 1);

    // Blurs what has been drawn under `r` so far and lays `tint` over it.
    void glass(const Rect& r, float radius, const Color& top, const Color& bottom, bool blur);
    // A small blurred copy of the whole picture so far.
    Bitmap backdrop();

private:
    ID2D1SolidColorBrush* brush(const Color& color);
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout(const std::wstring& s, const TextStyle& style,
                                                     float w, float h);
    bool make_target();
    D2D1_RECT_F snap(const Rect& r) const;

    HWND window_ = nullptr;
    float scale_ = 1;
    float width_ = 0;  // in real pixels
    float height_ = 0;
    std::wstring font_;
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_;
    Microsoft::WRL::ComPtr<ID2D1Factory1> d2d_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target_;
    Microsoft::WRL::ComPtr<ID2D1Effect> blur_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> behind_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> round_;
    Microsoft::WRL::ComPtr<IDWriteFactory> write_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> images_;
    std::map<std::pair<int, int>, Microsoft::WRL::ComPtr<IDWriteTextFormat>> formats_;
    std::map<const char*, Microsoft::WRL::ComPtr<ID2D1PathGeometry>> shapes_;
};

}  // namespace cliplite::ui
