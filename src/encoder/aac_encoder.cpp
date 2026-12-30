#include "cliplite/encoder/aac_encoder.h"

#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cstdio>
#include <string>

#include "cliplite/encoder/media_foundation.h"
#include "cliplite/log.h"

namespace cliplite::encoder {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kBytesPerSecond = 192'000 / 8;

std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buf);
}

int16_t to_pcm16(float v) {
    const float scaled = v * 32767.0f;
    return static_cast<int16_t>(std::clamp(scaled + (scaled < 0 ? -0.5f : 0.5f), -32768.0f, 32767.0f));
}

}  // namespace

AacEncoder::~AacEncoder() {
    stop();
}

bool AacEncoder::start(Sink sink) {
    stop();
    if (!mf_hold_reference()) return false;
    mf_held_ = true;
    sink_ = std::move(sink);

    ComPtr<IMFMediaType> in;
    ComPtr<IMFMediaType> out;
    HRESULT hr = CoCreateInstance(__uuidof(AACMFTEncoder), nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&transform_));
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&in);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&out);
    if (SUCCEEDED(hr)) {
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate);
        in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kSampleRate * 4);
        hr = transform_->SetInputType(0, in.Get(), 0);
    }
    if (SUCCEEDED(hr)) {
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate);
        out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kBytesPerSecond);
        out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);  // bare packets, no ADTS headers
        hr = transform_->SetOutputType(0, out.Get(), 0);
    }

    // The codec's own description starts after the 12 fixed bytes of HEAACWAVEINFO.
    ComPtr<IMFMediaType> current;
    UINT8* blob = nullptr;
    UINT32 size = 0;
    if (SUCCEEDED(hr)) hr = transform_->GetOutputCurrentType(0, &current);
    if (SUCCEEDED(hr)) hr = current->GetAllocatedBlob(MF_MT_USER_DATA, &blob, &size);
    if (SUCCEEDED(hr) && size > 12) config_.assign(blob + 12, blob + size);
    CoTaskMemFree(blob);

    MFT_OUTPUT_STREAM_INFO info{};
    ComPtr<IMFMediaBuffer> buffer;
    if (SUCCEEDED(hr)) hr = transform_->GetOutputStreamInfo(0, &info);
    if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 8192), &buffer);
    if (SUCCEEDED(hr)) hr = MFCreateSample(&output_);
    if (SUCCEEDED(hr)) hr = output_->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (SUCCEEDED(hr)) hr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr) || config_.empty()) {
        CL_ERROR("Encoder", "AAC encoder failed (hr=" + hr_hex(hr) + ")");
        stop();
        return false;
    }
    return true;
}

void AacEncoder::stop() {
    if (transform_) transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    transform_.Reset();
    output_.Reset();
    config_.clear();
    frames_in_ = 0;
    failed_ = false;
    if (mf_held_) mf_drop_reference();
    mf_held_ = false;
}

bool AacEncoder::encode(const float* stereo, uint32_t frames) {
    if (!transform_ || failed_) return false;
    if (frames == 0) return true;

    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFSample> sample;
    BYTE* data = nullptr;
    const DWORD bytes = frames * 4;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buffer);
    if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        auto* pcm = reinterpret_cast<int16_t*>(data);
        for (uint32_t i = 0; i < frames * 2; ++i) pcm[i] = to_pcm16(stereo[i]);
        buffer->Unlock();
        buffer->SetCurrentLength(bytes);
        hr = MFCreateSample(&sample);
    }
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) {
        sample->SetSampleTime(frames_in_ * 10'000'000 / kSampleRate);
        sample->SetSampleDuration(static_cast<LONGLONG>(frames) * 10'000'000 / kSampleRate);
        frames_in_ += frames;
        hr = transform_->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            while (fetch()) {
            }
            hr = transform_->ProcessInput(0, sample.Get(), 0);
        }
    }
    if (FAILED(hr)) {
        CL_ERROR("Encoder", "AAC encoding failed (hr=" + hr_hex(hr) + ")");
        failed_ = true;
        return false;
    }
    while (fetch()) {
    }
    return !failed_;
}

bool AacEncoder::fetch() {
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(output_->GetBufferByIndex(0, &buffer))) return false;
    buffer->SetCurrentLength(0);
    MFT_OUTPUT_DATA_BUFFER out{};
    out.pSample = output_.Get();
    DWORD status = 0;
    const HRESULT hr = transform_->ProcessOutput(0, 1, &out, &status);
    if (out.pEvents) out.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return false;
    if (FAILED(hr)) {
        CL_ERROR("Encoder", "fetching an AAC packet failed (hr=" + hr_hex(hr) + ")");
        failed_ = true;
        return false;
    }
    BYTE* data = nullptr;
    DWORD size = 0;
    if (SUCCEEDED(buffer->Lock(&data, nullptr, &size))) {
        if (size > 0) sink_(data, size);
        buffer->Unlock();
    }
    return true;
}

}  // namespace cliplite::encoder
