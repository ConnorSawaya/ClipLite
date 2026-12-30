#pragma once

#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace cliplite::encoder {

// Encodes one endless AAC stream (48 kHz stereo, 192 kbps) from float samples.
class AacEncoder {
public:
    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint32_t kPacketFrames = 1024;
    // How many frames of start-up silence a decoder plays before the first real
    // one, so packet n carries the sound from frame n * 1024 - kDelay on. Microsoft's
    // encoder keeps its start-up packet to itself (replay_selftest checks this).
    static constexpr uint32_t kDelay = 0;

    // Receives the packets in order, during encode().
    using Sink = std::function<void(const uint8_t* data, uint32_t size)>;

    AacEncoder() = default;
    ~AacEncoder();
    AacEncoder(const AacEncoder&) = delete;
    AacEncoder& operator=(const AacEncoder&) = delete;

    bool start(Sink sink);
    void stop();
    bool encode(const float* stereo, uint32_t frames);

    // AudioSpecificConfig: what a decoder needs to know up front.
    const std::vector<uint8_t>& config() const { return config_; }

private:
    bool fetch();

    Microsoft::WRL::ComPtr<IMFTransform> transform_;
    Microsoft::WRL::ComPtr<IMFSample> output_;
    Sink sink_;
    std::vector<uint8_t> config_;
    int64_t frames_in_ = 0;
    bool mf_held_ = false;
    bool failed_ = false;
};

}  // namespace cliplite::encoder
