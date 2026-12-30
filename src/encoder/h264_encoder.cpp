#include "cliplite/encoder/h264_encoder.h"

#include <windows.h>

#include <codecapi.h>
#include <d3d11_1.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/implements.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

#include "cliplite/encoder/media_foundation.h"
#include "cliplite/log.h"
#include "cliplite/util/win_utf8.h"

namespace cliplite::encoder {

namespace {

using Microsoft::WRL::ComPtr;

// Pictures that may wait for the encoder. They exist only once needed, 3 MB of
// card memory each at 1080p; eight cover a card that is busy for 100 ms.
constexpr DWORD kFirstPictures = 4;
constexpr DWORD kMostPictures = 8;
// The first picture takes a while because the encoder is still setting itself up.
// Pictures that pile up behind it would enlarge the pool for good, so only a few
// are let in until it has come out (or, should an encoder want more, this long).
constexpr int64_t kWarmUpPictures = 2;
constexpr uint64_t kWarmUpMs = 500;
// Pictures go in but nothing comes out for this long: the encoder hangs.
constexpr uint64_t kHangMs = 5000;
// How long stop() lets the encoder finish what it has begun.
constexpr uint64_t kFinishMs = 1000;

std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buf);
}

void set_option(ICodecAPI* api, const GUID& option, ULONG value) {
    if (!api) return;
    VARIANT v{};
    v.vt = VT_UI4;
    v.ulVal = value;
    api->SetValue(&option, &v);  // encoders simply keep their default if they can't
}

void describe_picture(IMFMediaType* type, const H264Config& cfg) {
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(type, MF_MT_FRAME_SIZE, cfg.width, cfg.height);
    MFSetAttributeRatio(type, MF_MT_FRAME_RATE, cfg.fps, 1);
    MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
}

}  // namespace

struct H264Encoder::Impl {
    // --- shared between the capture thread, the encoder thread and Windows ---
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::deque<ComPtr<IMFSample>> queue;
    int wants_input = 0;   // the encoder asked for this many pictures
    int has_output = 0;    // this many packets can be fetched
    bool stopping = false;
    bool drained = false;  // the encoder has said that it is done
    H264Headers headers;

    std::atomic<bool> error{false};
    std::atomic<int64_t> in_flight{0};
    std::atomic<uint64_t> last_output_ms{0};
    std::atomic<bool> warm{false};  // the first picture has come out
    uint64_t first_picture_ms = 0;  // capture thread only

    // --- fixed after start() ---
    H264Config cfg;
    Sink sink;
    std::string name;
    ComPtr<IMFActivate> activate;
    ComPtr<IMFTransform> transform;
    ComPtr<ICodecAPI> api;
    ComPtr<IMFMediaEventGenerator> events;  // null for a synchronous encoder
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<IMFVideoSampleAllocatorEx> pictures;
    std::thread thread;
    bool mf_held = false;

    // --- encoder thread only ---
    std::vector<uint8_t> packet;
    ComPtr<IMFSample> own_output;

    void fail(const char* what, HRESULT hr) {
        if (!error.exchange(true)) {
            CL_ERROR("Encoder", std::string(what) + " failed (hr=" + hr_hex(hr) + ")");
        }
        wake.notify_all();
    }

    bool open(IMFActivate* candidate, ID3D11Device* device);
    bool make_pictures(IMFMediaType* input);
    void close();

    void run();
    void finish();
    void feed(IMFSample* picture);
    bool fetch();  // false when there is nothing to fetch
    void deliver(IMFSample* sample);
};

namespace {

// Windows announces "wants a picture" and "has a packet" through this callback.
class EncoderEvents
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFAsyncCallback> {
public:
    using Handler = std::function<bool(MediaEventType)>;
    EncoderEvents(ComPtr<IMFMediaEventGenerator> source, Handler handler)
        : source_(std::move(source)), handler_(std::move(handler)) {}

    HRESULT listen() { return source_->BeginGetEvent(this, nullptr); }

    IFACEMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    IFACEMETHODIMP Invoke(IMFAsyncResult* result) override {
        ComPtr<IMFMediaEvent> event;
        if (FAILED(source_->EndGetEvent(result, &event))) return S_OK;  // shut down
        MediaEventType type = MEUnknown;
        event->GetType(&type);
        if (handler_(type)) listen();
        return S_OK;
    }

private:
    ComPtr<IMFMediaEventGenerator> source_;
    Handler handler_;
};

}  // namespace

bool H264Encoder::Impl::open(IMFActivate* candidate, ID3D11Device* device) {
    WCHAR* friendly = nullptr;
    UINT32 length = 0;
    if (SUCCEEDED(candidate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &length))) {
        name = util::wide_to_utf8(friendly);
        CoTaskMemFree(friendly);
    }
    activate = candidate;
    const auto give_up = [&](const char* what, HRESULT hr) {
        CL_WARN("Encoder", name + ": " + what + " failed (hr=" + hr_hex(hr) + ")");
        close();
        return false;
    };

    HRESULT hr = candidate->ActivateObject(IID_PPV_ARGS(&transform));
    if (FAILED(hr)) return give_up("activation", hr);

    ComPtr<IMFAttributes> attributes;
    UINT32 is_async = FALSE;
    if (SUCCEEDED(transform->GetAttributes(&attributes))) {
        attributes->GetUINT32(MF_TRANSFORM_ASYNC, &is_async);
        if (is_async) attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    }

    UINT token = 0;
    hr = MFCreateDXGIDeviceManager(&token, &manager);
    if (SUCCEEDED(hr)) hr = manager->ResetDevice(device, token);
    if (FAILED(hr)) return give_up("device manager", hr);
    if (cfg.hardware) {
        hr = transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                       reinterpret_cast<ULONG_PTR>(manager.Get()));
        if (FAILED(hr)) return give_up("using the graphics card", hr);
    }

    transform.As(&api);
    set_option(api.Get(), CODECAPI_AVEncCommonRateControlMode,
               eAVEncCommonRateControlMode_PeakConstrainedVBR);
    set_option(api.Get(), CODECAPI_AVEncCommonMeanBitRate, cfg.bitrate_bps);
    set_option(api.Get(), CODECAPI_AVEncCommonMaxBitRate, cfg.bitrate_bps / 2 * 3);
    set_option(api.Get(), CODECAPI_AVEncMPVGOPSize, cfg.fps * 2);
    set_option(api.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    // Nvidia's encoder needs about 28% less time per picture this way, and the
    // picture looks the same (VMAF 96.5 with and without at 15 Mbit/s).
    set_option(api.Get(), CODECAPI_AVScenarioInfo, eAVScenarioInfo_LiveStreaming);

    ComPtr<IMFMediaType> output;
    hr = MFCreateMediaType(&output);
    if (FAILED(hr)) return give_up("media type", hr);
    describe_picture(output.Get(), cfg);
    output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    output->SetUINT32(MF_MT_AVG_BITRATE, cfg.bitrate_bps);
    output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    hr = transform->SetOutputType(0, output.Get(), 0);
    if (FAILED(hr)) return give_up("H.264 output", hr);

    ComPtr<IMFMediaType> input;
    hr = MFCreateMediaType(&input);
    if (FAILED(hr)) return give_up("media type", hr);
    describe_picture(input.Get(), cfg);
    input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = transform->SetInputType(0, input.Get(), 0);
    if (FAILED(hr)) return give_up("NV12 input", hr);

    if (!make_pictures(input.Get())) {
        close();
        return false;
    }

    if (is_async) {
        hr = transform.As(&events);
        if (FAILED(hr)) return give_up("event source", hr);
    }
    hr = transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (SUCCEEDED(hr)) hr = transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) return give_up("starting", hr);
    return true;
}

bool H264Encoder::Impl::make_pictures(IMFMediaType* input) {
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = MFCreateVideoSampleAllocatorEx(IID_PPV_ARGS(&pictures));
    if (SUCCEEDED(hr)) hr = pictures->SetDirectXManager(manager.Get());
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attributes, 2);
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_SA_D3D11_BINDFLAGS, D3D11_BIND_RENDER_TARGET);
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_SA_D3D11_USAGE, D3D11_USAGE_DEFAULT);
    if (SUCCEEDED(hr))
        hr = pictures->InitializeSampleAllocatorEx(kFirstPictures, kMostPictures, attributes.Get(),
                                                   input);
    if (FAILED(hr)) {
        CL_WARN("Encoder", "picture pool failed (hr=" + hr_hex(hr) + ")");
        return false;
    }
    return true;
}

void H264Encoder::Impl::close() {
    queue.clear();
    own_output.Reset();
    if (transform) {
        transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        ComPtr<IMFShutdown> shutdown;
        if (SUCCEEDED(transform.As(&shutdown))) shutdown->Shutdown();
    }
    events.Reset();
    api.Reset();
    transform.Reset();
    if (activate) activate->ShutdownObject();
    activate.Reset();
    if (pictures) pictures->UninitializeSampleAllocator();
    pictures.Reset();
    manager.Reset();
}

void H264Encoder::Impl::run() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        ComPtr<IMFSample> picture;
        {
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait(lock, [&] {
                const bool can_feed = !queue.empty() && (!events || wants_input > 0);
                return stopping || error || can_feed || has_output > 0;
            });
            if (stopping || error) break;
            if (!queue.empty() && (!events || wants_input > 0)) {
                picture = std::move(queue.front());
                queue.pop_front();
                if (events) --wants_input;
            } else {
                --has_output;
            }
        }
        if (!picture) {
            fetch();
            continue;
        }
        feed(picture.Get());
        picture.Reset();
        if (!events) {
            while (!error && fetch()) {
            }
        }
    }
    finish();
    CoUninitialize();
}

// Nvidia's encoder works on threads of Windows' and crashes the program when it is
// taken apart while one of them is busy. So it is told that nothing more will come,
// and its last packets are fetched, until it says that it is done.
void H264Encoder::Impl::finish() {
    if (!events || error) return;
    if (FAILED(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0)) ||
        FAILED(transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0))) {
        return;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFinishMs);
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!wake.wait_until(lock, until,
                                 [&] { return error || drained || has_output > 0; })) {
                CL_WARN("Encoder", "the encoder did not finish in time");
                return;
            }
            if (error || has_output == 0) return;
            --has_output;
        }
        fetch();
    }
}

void H264Encoder::Impl::feed(IMFSample* picture) {
    UINT32 key = FALSE;
    picture->GetUINT32(MFSampleExtension_CleanPoint, &key);
    if (key) set_option(api.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
    HRESULT hr = transform->ProcessInput(0, picture, 0);
    if (hr == MF_E_NOTACCEPTING && !events) {
        while (!error && fetch()) {
        }
        hr = transform->ProcessInput(0, picture, 0);
    }
    if (FAILED(hr)) fail("encoding", hr);
}

bool H264Encoder::Impl::fetch() {
    MFT_OUTPUT_STREAM_INFO info{};
    transform->GetOutputStreamInfo(0, &info);
    MFT_OUTPUT_DATA_BUFFER out{};
    if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                          MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        if (!own_output) {
            ComPtr<IMFMediaBuffer> buffer;
            const DWORD size = info.cbSize ? info.cbSize : cfg.width * cfg.height;
            HRESULT hr = MFCreateMemoryBuffer(size, &buffer);
            if (SUCCEEDED(hr)) hr = MFCreateSample(&own_output);
            if (SUCCEEDED(hr)) hr = own_output->AddBuffer(buffer.Get());
            if (FAILED(hr)) {
                fail("output buffer", hr);
                return false;
            }
        }
        out.pSample = own_output.Get();
    }

    DWORD status = 0;
    const HRESULT hr = transform->ProcessOutput(0, 1, &out, &status);
    if (out.pEvents) out.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return false;
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        // The encoder settled on its final format; confirm it and go on.
        ComPtr<IMFMediaType> type;
        HRESULT set = transform->GetOutputAvailableType(0, 0, &type);
        if (SUCCEEDED(set)) set = transform->SetOutputType(0, type.Get(), 0);
        if (FAILED(set)) fail("format change", set);
        own_output.Reset();
        return !error;
    }
    if (FAILED(hr)) {
        fail("fetching a packet", hr);
        return false;
    }
    if (out.pSample) {
        deliver(out.pSample);
        if (out.pSample != own_output.Get()) out.pSample->Release();
    }
    return true;
}

void H264Encoder::Impl::deliver(IMFSample* sample) {
    in_flight.fetch_sub(1);
    warm = true;
    last_output_ms = GetTickCount64();

    ComPtr<IMFMediaBuffer> buffer;
    BYTE* data = nullptr;
    DWORD size = 0;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) ||
        FAILED(buffer->Lock(&data, nullptr, &size))) {
        return;
    }
    H264Headers seen;
    const bool picture = annexb_to_mp4(data, size, &packet, &seen);
    buffer->Unlock();

    UINT32 key = FALSE;
    sample->GetUINT32(MFSampleExtension_CleanPoint, &key);
    LONGLONG time = 0;
    sample->GetSampleTime(&time);

    if (key) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!headers.complete() && !seen.complete()) {
            // Some encoders announce the headers only in the format description.
            ComPtr<IMFMediaType> type;
            UINT8* blob = nullptr;
            UINT32 blob_size = 0;
            if (SUCCEEDED(transform->GetOutputCurrentType(0, &type)) &&
                SUCCEEDED(type->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &blob, &blob_size))) {
                std::vector<uint8_t> unused;
                annexb_to_mp4(blob, blob_size, &unused, &seen);
                CoTaskMemFree(blob);
            }
        }
        if (seen.complete()) {
            if (!headers.complete()) {
                headers = std::move(seen);
            } else if (seen.sps != headers.sps || seen.pps != headers.pps) {
                // Pictures from before and after could not share one clip.
                error = true;
                CL_ERROR("Encoder", "the encoder changed its stream headers");
                return;
            }
        }
    }
    if (picture) sink(packet, time, key != FALSE);
}

H264Encoder::H264Encoder() = default;

H264Encoder::~H264Encoder() {
    stop();
}

bool H264Encoder::start(ID3D11Device* device, const H264Config& cfg, Sink sink) {
    stop();
    auto impl = std::make_shared<Impl>();
    impl->cfg = cfg;
    impl->sink = std::move(sink);
    impl->last_output_ms = GetTickCount64();
    if (!mf_hold_reference()) return false;
    impl->mf_held = true;
    impl_ = impl;

    MFT_REGISTER_TYPE_INFO h264{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** found = nullptr;
    UINT32 count = 0;
    if (cfg.hardware) {
        // Only the card that owns the monitor can read its pictures.
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        ComPtr<IMFAttributes> on_this_card;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
            SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)) &&
            SUCCEEDED(MFCreateAttributes(&on_this_card, 1)) &&
            SUCCEEDED(on_this_card->SetBlob(MFT_ENUM_ADAPTER_LUID,
                                            reinterpret_cast<const UINT8*>(&desc.AdapterLuid),
                                            sizeof(LUID)))) {
            MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,
                     MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &h264,
                     on_this_card.Get(), &found, &count);
        }
        if (count == 0) {
            MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                      MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &h264, &found,
                      &count);
        }
    } else {
        MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                  nullptr, &h264, &found, &count);
    }
    bool opened = false;
    for (UINT32 i = 0; i < count; ++i) {
        if (!opened) opened = impl->open(found[i], device);
        found[i]->Release();
    }
    CoTaskMemFree(found);
    if (!opened) {
        CL_WARN("Encoder", cfg.hardware ? "no hardware H.264 encoder available"
                                        : "no software H.264 encoder available");
        stop();
        return false;
    }

    if (impl->events) {
        // The callback may outlive stop() by a moment, so it shares ownership.
        std::weak_ptr<Impl> weak = impl;
        auto listener = Microsoft::WRL::Make<EncoderEvents>(
            impl->events, [weak](MediaEventType type) {
                const auto self = weak.lock();
                if (!self) return false;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    if (type == METransformNeedInput) ++self->wants_input;
                    if (type == METransformHaveOutput) ++self->has_output;
                    if (type == METransformDrainComplete) self->drained = true;
                }
                if (type == MEError) self->fail("the encoder", E_FAIL);
                self->wake.notify_all();
                return true;
            });
        const HRESULT hr = listener ? listener->listen() : E_OUTOFMEMORY;
        if (FAILED(hr)) {
            CL_WARN("Encoder", "encoder events failed (hr=" + hr_hex(hr) + ")");
            stop();
            return false;
        }
    }
    impl->thread = std::thread([impl = impl.get()] { impl->run(); });
    CL_INFO("Encoder", "using " + impl->name + " (" + std::to_string(cfg.width) + "x" +
                           std::to_string(cfg.height) + " at " + std::to_string(cfg.fps) + " fps, " +
                           std::to_string(cfg.bitrate_bps / 1'000'000) + " Mbps)");
    return true;
}

void H264Encoder::stop() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->wake.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
    impl_->close();
    if (impl_->mf_held) mf_drop_reference();
    impl_.reset();
}

ComPtr<IMFSample> H264Encoder::new_picture(ID3D11Texture2D** texture, uint32_t* slice) {
    if (!impl_ || !impl_->pictures) return nullptr;
    if (!impl_->warm && impl_->in_flight >= kWarmUpPictures &&
        GetTickCount64() - impl_->first_picture_ms < kWarmUpMs) {
        return nullptr;
    }
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFDXGIBuffer> surface;
    if (FAILED(impl_->pictures->AllocateSample(&sample)) ||
        FAILED(sample->GetBufferByIndex(0, &buffer)) || FAILED(buffer.As(&surface))) {
        return nullptr;
    }
    ComPtr<ID3D11Texture2D> tex;
    UINT index = 0;
    if (FAILED(surface->GetResource(IID_PPV_ARGS(&tex))) ||
        FAILED(surface->GetSubresourceIndex(&index))) {
        return nullptr;
    }
    ComPtr<IMF2DBuffer> flat;
    DWORD length = 0;
    if (SUCCEEDED(buffer.As(&flat)) && SUCCEEDED(flat->GetContiguousLength(&length))) {
        buffer->SetCurrentLength(length);
    }
    *texture = tex.Get();  // the sample keeps it alive
    *slice = index;
    return sample;
}

void H264Encoder::submit(IMFSample* picture, int64_t time_hns, bool key) {
    if (!impl_) return;
    if (impl_->first_picture_ms == 0) impl_->first_picture_ms = GetTickCount64();
    picture->SetUINT32(MFSampleExtension_CleanPoint, key ? TRUE : FALSE);
    picture->SetSampleTime(time_hns);
    picture->SetSampleDuration(10'000'000 / impl_->cfg.fps);
    if (impl_->in_flight.fetch_add(1) == 0) impl_->last_output_ms = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->queue.emplace_back(picture);
    }
    impl_->wake.notify_all();
}

bool H264Encoder::failed() const {
    if (!impl_) return true;
    if (impl_->error) return true;
    if (impl_->in_flight > 0 && GetTickCount64() - impl_->last_output_ms > kHangMs) {
        impl_->fail("waiting for the encoder", HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        return true;
    }
    return false;
}

H264Headers H264Encoder::headers() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->headers;
}

const std::string& H264Encoder::name() const {
    static const std::string none;
    return impl_ ? impl_->name : none;
}

}  // namespace cliplite::encoder
