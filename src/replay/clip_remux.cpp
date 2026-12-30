#include "cliplite/replay/clip_remux.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <limits>

#include "cliplite/log.h"

namespace cliplite::replay {

namespace {
std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buf);
}

bool media_type_matches(IMFMediaType* first, IMFMediaType* next, const GUID& major) {
    if (!first || !next) return false;
    GUID first_major{}, next_major{}, first_subtype{}, next_subtype{};
    if (FAILED(first->GetGUID(MF_MT_MAJOR_TYPE, &first_major)) ||
        FAILED(next->GetGUID(MF_MT_MAJOR_TYPE, &next_major)) ||
        FAILED(first->GetGUID(MF_MT_SUBTYPE, &first_subtype)) ||
        FAILED(next->GetGUID(MF_MT_SUBTYPE, &next_subtype)) ||
        first_major != major || next_major != major || first_subtype != next_subtype) {
        return false;
    }
    if (major == MFMediaType_Video) {
        UINT32 fw = 0, fh = 0, nw = 0, nh = 0;
        if (FAILED(MFGetAttributeSize(first, MF_MT_FRAME_SIZE, &fw, &fh)) ||
            FAILED(MFGetAttributeSize(next, MF_MT_FRAME_SIZE, &nw, &nh)) ||
            fw != nw || fh != nh) {
            return false;
        }
    } else if (major == MFMediaType_Audio) {
        UINT32 first_rate = 0, next_rate = 0, first_channels = 0, next_channels = 0;
        if (FAILED(first->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &first_rate)) ||
            FAILED(next->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &next_rate)) ||
            FAILED(first->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &first_channels)) ||
            FAILED(next->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &next_channels)) ||
            first_rate != next_rate || first_channels != next_channels) {
            return false;
        }
    }
    return true;
}
}  // namespace

bool remux_mp4s(const std::vector<RemuxInput>& inputs, const std::wstring& output) {
    if (inputs.empty()) return false;

    const HRESULT startup = MFStartup(MF_VERSION);
    if (FAILED(startup)) {
        CL_ERROR("Remux", "MFStartup failed (hr=" + hr_hex(startup) + ")");
        return false;
    }

    Microsoft::WRL::ComPtr<IMFSinkWriter> writer;
    HRESULT hr = MFCreateSinkWriterFromURL(output.c_str(), nullptr, nullptr, &writer);
    if (FAILED(hr)) {
        CL_ERROR("Remux", "MFCreateSinkWriterFromURL failed (hr=" + hr_hex(hr) + ")");
        MFShutdown();
        return false;
    }

    bool added_video = false;
    bool added_audio = false;
    bool wrote_video = false;
    bool began_writing = false;
    bool failed = false;
    DWORD vstream = 0;
    DWORD astream = 0;
    LONGLONG time_offset = 0;
    Microsoft::WRL::ComPtr<IMFMediaType> video_type;
    Microsoft::WRL::ComPtr<IMFMediaType> audio_type;

    for (const auto& input : inputs) {
        constexpr int64_t kHnsPerMs = 10'000;
        if (input.path.empty() || input.trim_start_ms < 0 || input.duration_ms <= 0 ||
            input.trim_start_ms > std::numeric_limits<int64_t>::max() / kHnsPerMs ||
            input.duration_ms > std::numeric_limits<int64_t>::max() / kHnsPerMs ||
            input.trim_start_ms > std::numeric_limits<int64_t>::max() / kHnsPerMs -
                                      input.duration_ms) {
            CL_ERROR("Remux", "invalid input clip window");
            failed = true;
            break;
        }
        const LONGLONG trim_start_hns = input.trim_start_ms * kHnsPerMs;
        const LONGLONG window_end_hns =
            trim_start_hns + input.duration_ms * kHnsPerMs;

        Microsoft::WRL::ComPtr<IMFSourceReader> reader;
        hr = MFCreateSourceReaderFromURL(input.path.c_str(), nullptr, &reader);
        if (FAILED(hr)) {
            CL_ERROR("Remux", "open failed for segment (hr=" + hr_hex(hr) + ")");
            failed = true;
            break;
        }

        int src_video = -1;
        int src_audio = -1;
        for (DWORD i = 0; i < 4; ++i) {
            Microsoft::WRL::ComPtr<IMFMediaType> native;
            hr = reader->GetNativeMediaType(i, 0, &native);
            if (FAILED(hr)) {
                // SourceReader returns an error when the index passes the last
                // media stream. The video stream at index 0 is mandatory.
                if (i == 0) {
                    CL_ERROR("Remux", "segment has no readable media stream (hr=" +
                                          hr_hex(hr) + ")");
                    failed = true;
                }
                break;
            }

            GUID major{};
            hr = native->GetGUID(MF_MT_MAJOR_TYPE, &major);
            if (FAILED(hr)) {
                failed = true;
                break;
            }

            if (major == MFMediaType_Video && src_video < 0) {
                src_video = static_cast<int>(i);
                if (!added_video) {
                    hr = writer->AddStream(native.Get(), &vstream);
                    if (SUCCEEDED(hr))
                        hr = writer->SetInputMediaType(vstream, native.Get(), nullptr);
                    if (FAILED(hr)) {
                        CL_ERROR("Remux", "video stream setup failed (hr=" + hr_hex(hr) + ")");
                        failed = true;
                        break;
                    }
                    video_type = native;
                    added_video = true;
                } else if (!media_type_matches(video_type.Get(), native.Get(), MFMediaType_Video)) {
                    CL_ERROR("Remux", "video format changed between segments");
                    failed = true;
                    break;
                }
                hr = reader->SetCurrentMediaType(i, nullptr, native.Get());
                if (FAILED(hr)) {
                    CL_ERROR("Remux", "video source format setup failed (hr=" + hr_hex(hr) + ")");
                    failed = true;
                    break;
                }
            } else if (major == MFMediaType_Audio && src_audio < 0) {
                src_audio = static_cast<int>(i);
                if (!added_audio) {
                    hr = writer->AddStream(native.Get(), &astream);
                    if (SUCCEEDED(hr))
                        hr = writer->SetInputMediaType(astream, native.Get(), nullptr);
                    if (FAILED(hr)) {
                        CL_ERROR("Remux", "audio stream setup failed (hr=" + hr_hex(hr) + ")");
                        failed = true;
                        break;
                    }
                    audio_type = native;
                    added_audio = true;
                } else if (!media_type_matches(audio_type.Get(), native.Get(), MFMediaType_Audio)) {
                    CL_ERROR("Remux", "audio format changed between segments");
                    failed = true;
                    break;
                }
                hr = reader->SetCurrentMediaType(i, nullptr, native.Get());
                if (FAILED(hr)) {
                    CL_ERROR("Remux", "audio source format setup failed (hr=" + hr_hex(hr) + ")");
                    failed = true;
                    break;
                }
            }
        }
        if (failed) break;
        if (src_video < 0 || !added_video) {
            CL_ERROR("Remux", "segment has no video stream");
            failed = true;
            break;
        }

        if (!began_writing) {
            hr = writer->BeginWriting();
            if (FAILED(hr)) {
                CL_ERROR("Remux", "BeginWriting failed (hr=" + hr_hex(hr) + ")");
                failed = true;
                break;
            }
            began_writing = true;
        }

        bool wrote_video_for_input = false;
        while (true) {
            DWORD stream_index = 0;
            DWORD flags = 0;
            LONGLONG timestamp = 0;
            Microsoft::WRL::ComPtr<IMFSample> sample;
            hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_ANY_STREAM), 0,
                                    &stream_index, &flags, &timestamp, &sample);
            if (FAILED(hr)) {
                CL_ERROR("Remux", "ReadSample failed (hr=" + hr_hex(hr) + ")");
                failed = true;
                break;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample || (flags & MF_SOURCE_READERF_STREAMTICK)) continue;

            DWORD sink = 0;
            const bool is_video = static_cast<int>(stream_index) == src_video;
            if (is_video) {
                sink = vstream;
            } else if (static_cast<int>(stream_index) == src_audio && added_audio) {
                sink = astream;
            } else {
                continue;
            }

            if (timestamp < trim_start_hns || timestamp >= window_end_hns) continue;

            if (is_video && !wrote_video_for_input && input.trim_start_ms > 0) {
                UINT32 clean_point = FALSE;
                if (FAILED(sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_point)) ||
                    !clean_point) {
                    CL_ERROR("Remux", "trimmed video does not start at a clean keyframe");
                    failed = true;
                    break;
                }
            }

            LONGLONG duration = 0;
            sample->GetSampleDuration(&duration);
            // Keep video presentation inside the selected interval. Compressed
            // AAC packet durations are retained because packets decode in
            // fixed blocks; their possible tail padding is bounded to one packet.
            if (is_video && duration > 0 && duration > window_end_hns - timestamp) {
                hr = sample->SetSampleDuration(window_end_hns - timestamp);
                if (FAILED(hr)) {
                    CL_ERROR("Remux", "SetSampleDuration failed (hr=" + hr_hex(hr) + ")");
                    failed = true;
                    break;
                }
            }

            const LONGLONG output_time = timestamp - trim_start_hns + time_offset;
            hr = sample->SetSampleTime(output_time);
            if (SUCCEEDED(hr)) hr = writer->WriteSample(sink, sample.Get());
            if (FAILED(hr)) {
                CL_ERROR("Remux", "WriteSample failed (hr=" + hr_hex(hr) + ")");
                failed = true;
                break;
            }
            if (is_video) {
                wrote_video = true;
                wrote_video_for_input = true;
            }
        }
        if (failed) break;

        // The next segment begins after the requested clip window, independent
        // of rounded encoder timestamps and AAC packet durations.
        time_offset += input.duration_ms * 10'000LL;
    }

    hr = began_writing ? writer->Finalize() : E_FAIL;
    writer.Reset();
    MFShutdown();

    if (FAILED(hr)) {
        CL_ERROR("Remux", "Finalize failed (hr=" + hr_hex(hr) + ")");
        return false;
    }
    return !failed && wrote_video;
}

}  // namespace cliplite::replay
