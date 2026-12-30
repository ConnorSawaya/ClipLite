#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace cliplite::graphics {

// Turns desktop pictures (BGRA) into the NV12 pictures a video encoder reads,
// entirely on the graphics card. The output keeps one size for the whole
// recording: pictures of another size (a game that switches the display mode) are
// scaled to fit, with black bars if the shape differs.
class Nv12Converter {
public:
    // Fails when the device has no video processor; use bgra_to_nv12() then.
    bool start(ID3D11Device* device, uint32_t out_width, uint32_t out_height, uint32_t fps);
    void stop();

    // Describes the pictures that follow. `rotation` is how far Windows turns the
    // stored picture before showing it.
    bool set_input(uint32_t width, uint32_t height, DXGI_MODE_ROTATION rotation);
    // Shows only this part of the picture (null: all of it). Not on rotated monitors.
    void set_crop(const RECT* area);
    // Lets go of the desktop textures seen so far (the desktop capture was lost).
    void forget_inputs() { inputs_.clear(); }

    // Queues the conversion on the card; nothing waits for it to finish.
    bool convert(ID3D11Texture2D* bgra, ID3D11Texture2D* nv12, uint32_t nv12_slice);

private:
    // Places a picture of this shape in the middle of the output.
    void fit(uint32_t shown_width, uint32_t shown_height);
    ID3D11VideoProcessorInputView* input_view(ID3D11Texture2D* texture);
    ID3D11VideoProcessorOutputView* output_view(ID3D11Texture2D* texture, uint32_t slice);

    struct OutputView {
        ID3D11Texture2D* texture;
        uint32_t slice;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> view;
    };

    Microsoft::WRL::ComPtr<ID3D11VideoDevice> device_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> context_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
    std::vector<std::pair<ID3D11Texture2D*, Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView>>>
        inputs_;
    std::vector<OutputView> outputs_;
    uint32_t out_width_ = 0;
    uint32_t out_height_ = 0;
    uint32_t fps_ = 60;
    uint32_t in_width_ = 0;
    uint32_t in_height_ = 0;
    bool turned_ = false;
};

}  // namespace cliplite::graphics
