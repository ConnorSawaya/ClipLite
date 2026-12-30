#include "cliplite/library/clip_library.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <limits>
#include <mutex>
#include <unordered_map>

#include "cliplite/util/win_utf8.h"

namespace cliplite::library {

namespace {

bool parse_digits(const std::wstring& value, size_t start, size_t count, int* out) {
    if (start > value.size() || count > value.size() - start) return false;
    int number = 0;
    for (size_t i = start; i < start + count; ++i) {
        if (value[i] < L'0' || value[i] > L'9') return false;
        number = number * 10 + static_cast<int>(value[i] - L'0');
    }
    *out = number;
    return true;
}

bool parse_stamp(const std::wstring& stem, size_t suffix_size,
                 ClipFilenameInfo* out) {
    if (stem.size() <= suffix_size) return false;
    const size_t stamp_at = stem.size() - suffix_size;
    const size_t game_end = stamp_at - 1;
    if (stem[game_end] != L'_' || game_end == 0) return false;
    const std::wstring stamp = stem.substr(stamp_at);

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    int millis = 0;
    if (!parse_digits(stamp, 0, 4, &year) || stamp[4] != L'-' ||
        !parse_digits(stamp, 5, 2, &month) || stamp[7] != L'-' ||
        !parse_digits(stamp, 8, 2, &day) || stamp[10] != L'_' ||
        !parse_digits(stamp, 11, 2, &hour) || stamp[13] != L'-' ||
        !parse_digits(stamp, 14, 2, &minute) || stamp[16] != L'-' ||
        !parse_digits(stamp, 17, 2, &second)) {
        return false;
    }
    if (suffix_size == 23) {
        if (stamp[19] != L'-' || !parse_digits(stamp, 20, 3, &millis)) return false;
    }
    if (year < 1601 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    const std::chrono::year_month_day calendar{
        std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)},
        std::chrono::day{static_cast<unsigned>(day)}};
    if (!calendar.ok()) return false;

    std::tm local{};
    local.tm_year = year - 1900;
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = second;
    local.tm_isdst = -1;
    const std::time_t epoch = std::mktime(&local);
    if (epoch == static_cast<std::time_t>(-1)) return false;
    std::tm round_trip{};
    if (localtime_s(&round_trip, &epoch) != 0 || round_trip.tm_year != year - 1900 ||
        round_trip.tm_mon != month - 1 || round_trip.tm_mday != day ||
        round_trip.tm_hour != hour || round_trip.tm_min != minute ||
        round_trip.tm_sec != second) {
        return false;
    }

    static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char date_label[32]{};
    std::snprintf(date_label, sizeof(date_label), "%s %d %02d:%02d", months[month - 1],
                  day, hour, minute);
    out->game = cliplite::util::wide_to_utf8(stem.substr(0, game_end));
    out->date_label = date_label;
    out->timestamp_ms = static_cast<int64_t>(epoch) * 1000 + millis;
    out->has_timestamp = true;
    return true;
}

int64_t file_modified_ms(const std::wstring& path) {
    std::error_code ec;
    const auto file_time = std::filesystem::last_write_time(path, ec);
    if (ec) return 0;
    const auto system_time = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        file_time - std::filesystem::file_time_type::clock::now() +
        std::chrono::system_clock::now());
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               system_time.time_since_epoch())
        .count();
}

// Memoized durations keyed by path + mtime so repeated library refreshes do
// not reopen every MP4. Mutex protects the shared cache across UI callers.
std::mutex g_duration_mu;
std::unordered_map<std::wstring, int64_t> g_duration_cache;

std::wstring duration_cache_key(const std::wstring& path, bool* ok = nullptr) {
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(path, ec);
    if (ec) {
        if (ok) *ok = false;
        return {};
    }
    if (ok) *ok = true;
    const auto key_stamp = static_cast<int64_t>(stamp.time_since_epoch().count());
    return path + L"|" + std::to_wstring(key_stamp);
}

int64_t cached_duration_ms(const std::wstring& path) {
    bool ok = false;
    const std::wstring key = duration_cache_key(path, &ok);
    if (!ok) return 0;
    std::lock_guard<std::mutex> lock(g_duration_mu);
    const auto it = g_duration_cache.find(key);
    return it == g_duration_cache.end() ? 0 : it->second;
}

void store_duration_ms(const std::wstring& path, int64_t ms) {
    bool ok = false;
    const std::wstring key = duration_cache_key(path, &ok);
    if (!ok) return;
    std::lock_guard<std::mutex> lock(g_duration_mu);
    g_duration_cache[key] = ms;
    if (g_duration_cache.size() > 512) g_duration_cache.clear();
}

}  // namespace

ClipFilenameInfo parse_clip_filename(const std::wstring& filename) {
    const std::wstring original_stem = std::filesystem::path(filename).stem().wstring();
    ClipFilenameInfo fallback;
    fallback.game = cliplite::util::wide_to_utf8(original_stem);
    fallback.date_label = fallback.game;

    std::wstring stem = original_stem;
    const size_t marker = stem.rfind(L" (");
    if (marker != std::wstring::npos && !stem.empty() && stem.back() == L')') {
        bool numeric = marker + 2 < stem.size() - 1;
        for (size_t i = marker + 2; numeric && i + 1 < stem.size(); ++i)
            numeric = stem[i] >= L'0' && stem[i] <= L'9';
        if (numeric) stem.resize(marker);
    }

    ClipFilenameInfo parsed;
    if (parse_stamp(stem, 23, &parsed) || parse_stamp(stem, 19, &parsed)) return parsed;
    return fallback;
}

void ClipLibrary::scan(const std::wstring& directory) {
    clips_.clear();
    std::error_code ec;
    // Step by hand: the range-for form throws when a folder vanishes meanwhile.
    std::filesystem::directory_iterator it(directory, ec);
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto& entry = *it;
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec)) continue;
        const auto& path = entry.path();
        if (_wcsicmp(path.extension().c_str(), L".mp4") != 0) continue;

        ClipEntry clip;
        clip.path = path.wstring();
        clip.filename = path.filename().wstring();
        const ClipFilenameInfo name = parse_clip_filename(clip.filename);
        clip.game = name.game;
        clip.date_label = name.date_label;
        clip.sort_timestamp_ms = name.has_timestamp ? name.timestamp_ms
                                                   : file_modified_ms(clip.path);
        std::error_code size_ec;
        clip.file_size = entry.file_size(size_ec);
        clips_.push_back(std::move(clip));
    }
    std::sort(clips_.begin(), clips_.end(), [](const ClipEntry& a, const ClipEntry& b) {
        if (a.sort_timestamp_ms != b.sort_timestamp_ms)
            return a.sort_timestamp_ms > b.sort_timestamp_ms;
        return a.filename > b.filename;
    });
}

int64_t ClipLibrary::probe_duration_ms(const std::wstring& path) {
    if (const int64_t hit = cached_duration_ms(path); hit > 0) return hit;

    if (FAILED(MFStartup(MF_VERSION))) return 0;
    int64_t ms = 0;
    Microsoft::WRL::ComPtr<IMFSourceReader> reader;
    const HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader);
    if (SUCCEEDED(hr)) {
        PROPVARIANT var;
        PropVariantInit(&var);
        const HRESULT duration_hr = reader->GetPresentationAttribute(
            static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &var);
        if (SUCCEEDED(duration_hr) && var.vt == VT_UI8) {
            const ULONGLONG duration_ms = var.uhVal.QuadPart / 10000;
            if (duration_ms <= static_cast<ULONGLONG>(
                                   std::numeric_limits<int64_t>::max())) {
                ms = static_cast<int64_t>(duration_ms);
            }
        }
        PropVariantClear(&var);
    }
    reader.Reset();
    MFShutdown();

    if (ms > 0) store_duration_ms(path, ms);
    return ms;
}

}  // namespace cliplite::library
