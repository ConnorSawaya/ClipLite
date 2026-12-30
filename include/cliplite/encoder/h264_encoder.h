#pragma once

#include <d3d11.h>
#include <mfobjects.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "cliplite/encoder/h264_bitstream.h"

namespace cliplite::encoder {

struct H264Config {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_bps = 15'000'000;
    bool hardware = true;  // false: Microsoft's software encoder
};

// Encodes one endless H.264 stream from NV12 pictures on the graphics card. The card's encoder reads the pictures directly, so no
// picture ever passes through main memory.
//
// The encoder runs on a thread of its own: it takes its time while a game keeps
// the card busy, and that must not delay capturing the next picture.
class H264Encoder {
public:
    // Receives every encoded picture, in decoding order, on the encoder's thread.
    // `data` is in the form MP4 stores (see annexb_to_mp4).
    using Sink = std::function<void(const std::vector<uint8_t>& data, int64_t time_hns, bool key)>;

    H264Encoder();
    ~H264Encoder();
    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    bool start(ID3D11Device* device, const H264Config& cfg, Sink sink);
    // Drops pictures that are still being encoded.
    void stop();

    // An NV12 picture to draw into, or null while the encoder is too far behind.
    Microsoft::WRL::ComPtr<IMFSample> new_picture(ID3D11Texture2D** texture, uint32_t* slice);
    // `key` asks for a picture that is decodable on its own. The encoder adds some by
    // itself, but it counts pictures, and a still screen delivers only a few a second.
    void submit(IMFSample* picture, int64_t time_hns, bool key);

    // True after an error, or when pictures go in but nothing comes out any more.
    bool failed() const;
    // Known once the first picture has been encoded.
    H264Headers headers() const;
    // Friendly name of the encoder in use, e.g. "NVIDIA H.264 Encoder MFT".
    const std::string& name() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace cliplite::encoder
