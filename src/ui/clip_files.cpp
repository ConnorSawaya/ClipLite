#include "clip_files.h"

#include <dxgi1_2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <condition_variable>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>

#include "cliplite/library/clip_library.h"
#include "cliplite/library/thumbnails.h"
#include "cliplite/log.h"
#include "cliplite/util/win_utf8.h"

namespace cliplite::ui {

using util::wide_to_utf8;

namespace {

constexpr int kPictureWidth = 480;

// Removes capture metadata, legacy edit projects, and audio stems beside a clip.
void delete_clip_sidecars(const std::wstring& clip_path) {
    std::error_code ec;
    std::filesystem::remove(clip_path + L".apps.json", ec);
    std::filesystem::remove(clip_path + L".edit.json", ec);
    if (clip_path.size() >= 4 &&
        clip_path.compare(clip_path.size() - 4, 4, L".mp4") == 0) {
        std::filesystem::remove_all(clip_path.substr(0, clip_path.size() - 4) + L".stems",
                                    ec);
    }
}

}  // namespace

std::wstring format_duration(int64_t ms) {
    if (ms < 0) ms = 0;
    const int64_t total_seconds = ms / 1000;
    wchar_t buf[32];
    if (total_seconds >= 3600) {
        swprintf_s(buf, L"%02lld:%02lld:%02lld",
                   static_cast<long long>(total_seconds / 3600),
                   static_cast<long long>((total_seconds / 60) % 60),
                   static_cast<long long>(total_seconds % 60));
    } else {
        swprintf_s(buf, L"%02lld:%02lld", static_cast<long long>(total_seconds / 60),
                   static_cast<long long>(total_seconds % 60));
    }
    return buf;
}

// Enumerate DXGI outputs for the source dropdown: "Display N · WxH".
std::vector<std::pair<int, std::wstring>> enumerate_displays() {
    std::vector<std::pair<int, std::wstring>> out;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(&factory))))
        return out;
    int idx = 0;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc))) {
                MONITORINFO mi{sizeof(mi)};
                if (GetMonitorInfoW(desc.Monitor, &mi)) {
                    wchar_t label[96];
                    swprintf_s(label, L"Display %d \u00B7 %ldx%ld%s", idx + 1,
                             mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top,
                             (mi.dwFlags & MONITORINFOF_PRIMARY) ? L" (primary)" : L"");
                    out.emplace_back(idx, label);
                }
                ++idx;
            }
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();
    return out;
}

std::vector<ClipFile> list_clips(const std::wstring& dir) {
    static std::mutex warned_mutex;
    static std::set<std::wstring> warned;
    library::ClipLibrary library;
    library.scan(dir);
    std::vector<ClipFile> clips;
    for (const auto& entry : library.clips()) {
        const int64_t ms =
            entry.file_size ? library::ClipLibrary::probe_duration_ms(entry.path) : 0;
        // Leftovers of failed recordings would be broken cards: only list what plays.
        if (ms <= 0) {
            std::lock_guard<std::mutex> lock(warned_mutex);
            if (warned.insert(entry.path).second)
                CL_WARN("Library", "skipping unplayable file: " + wide_to_utf8(entry.filename));
            continue;
        }
        ClipFile c;
        c.id = entry.filename;
        c.path = entry.path;
        c.game = entry.game;
        c.date = entry.date_label;
        c.dur = format_duration(ms);
        c.duration_ms = ms;
        c.size = entry.file_size;
        c.time_ms = entry.sort_timestamp_ms;
        const std::wstring picture = library::cached_clip_picture(entry.path, kPictureWidth);
        c.picture = picture;
        clips.push_back(std::move(c));
    }
    return clips;
}

struct ClipScanner::Impl {
    Impl(HWND window, UINT message, std::wstring dir)
        : window_(window), message_(message), dir_(std::move(dir)) {
        thread_ = std::thread([this] { run(); });
    }
    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    void scan() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            wanted_ = true;
        }
        wake_.notify_all();
    }
    News take() {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(news_, {});
    }

    bool interrupted() {
        std::lock_guard<std::mutex> lock(mutex_);
        return stop_ || wanted_;
    }
    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stop_ || wanted_; });
                if (stop_) break;
                wanted_ = false;
            }
            std::vector<ClipFile> clips = list_clips(dir_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                news_ = {};
                news_.clips = clips;
            }
            PostMessageW(window_, message_, 0, 0);
            std::set<std::wstring> used;
            bool complete = true;
            for (const auto& clip : clips) {
                if (interrupted()) {
                    complete = false;
                    break;
                }
                std::wstring file = clip.picture;
                if (file.empty()) {
                    file = library::clip_picture(clip.path, kPictureWidth);
                    if (file.empty()) {
                        CL_WARN("Library", "no picture for " + wide_to_utf8(clip.id));
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        news_.pictures.emplace_back(clip.id, file);
                    }
                    PostMessageW(window_, message_, 0, 0);
                }
                used.insert(std::filesystem::path(file).filename().wstring());
            }
            if (complete && !clips.empty()) tidy(used);
        }
        CoUninitialize();
    }
    // Throws away the pictures of clips that are gone.
    static void tidy(const std::set<std::wstring>& used) {
        std::error_code ec;
        std::filesystem::directory_iterator it(library::thumbnail_cache_dir(), ec);
        std::vector<std::filesystem::path> old;
        for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            const std::wstring ext = it->path().extension().wstring();
            if ((ext == L".jpg" || ext == L".bmp") && !used.count(it->path().filename().wstring()))
                old.push_back(it->path());
        }
        for (const auto& file : old) std::filesystem::remove(file, ec);
    }

    const HWND window_;
    const UINT message_;
    const std::wstring dir_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    bool wanted_ = false;
    News news_;
    std::thread thread_;
};

ClipScanner::ClipScanner(HWND window, UINT message, std::wstring dir)
    : impl_(std::make_unique<Impl>(window, message, std::move(dir))) {}
ClipScanner::~ClipScanner() = default;
void ClipScanner::scan() { impl_->scan(); }
ClipScanner::News ClipScanner::take() { return impl_->take(); }

// What stops `name` from being a file name; empty when it is fine.
std::wstring name_problem(const std::wstring& name) {
    if (name.empty()) return L"Type a name first.";
    if (name.size() > 150) return L"That name is too long.";
    if (name.find_first_of(L"<>:\"/\\|?*") != std::wstring::npos)
        return L"A name can't contain < > : \" / \\ | ? *";
    static const std::set<std::wstring> reserved = {
        L"CON",  L"PRN",  L"AUX",  L"NUL",  L"COM1", L"COM2", L"COM3", L"COM4",
        L"COM5", L"COM6", L"COM7", L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3",
        L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"};
    std::wstring base = name.substr(0, name.find(L'.'));
    for (auto& c : base) c = static_cast<wchar_t>(towupper(c));
    if (reserved.count(base)) return L"Windows keeps that name for itself.";
    return {};
}

std::wstring trimmed(std::wstring s) {
    while (!s.empty() && (iswspace(s.back()) || s.back() == L'.')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && iswspace(s[i])) ++i;
    return s.substr(i);
}

FileResult delete_clip(HWND owner, const std::wstring& path) {
    // Try the file first: the shell takes seconds to give up on one in use.
    const HANDLE file = CreateFileW(path.c_str(), DELETE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    bool ok = false;
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
        std::wstring from = path;
        from.append(2, L'\0');
        SHFILEOPSTRUCTW op{};
        op.hwnd = owner;
        op.wFunc = FO_DELETE;
        op.pFrom = from.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI;
        ok = SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
    } else {
        ok = GetLastError() == ERROR_FILE_NOT_FOUND;
    }
    if (!ok) return {false, false, L"The clip could not be deleted. Is another program using it?"};
    delete_clip_sidecars(path);
    return {true, true, L"Moved to the Recycle Bin"};
}

FileResult rename_clip(const std::wstring& path, const std::wstring& new_path) {
    if (!MoveFileW(path.c_str(), new_path.c_str())) {
        const DWORD error = GetLastError();
        if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
            return {false, true, L"There already is a clip with that name."};
        return {false, false, L"The clip could not be renamed. Is another program using it?"};
    }
    std::error_code ec;
    for (const wchar_t* extra : {L".apps.json", L".edit.json"})
        std::filesystem::rename(path + extra, new_path + extra, ec);
    std::filesystem::rename(path.substr(0, path.size() - 4) + L".stems",
                            new_path.substr(0, new_path.size() - 4) + L".stems", ec);
    return {true, true, L"Clip renamed"};
}

bool copy_clip(HWND owner, const std::wstring& path) {
    if (!OpenClipboard(owner)) return false;
    bool copied = false;
    EmptyClipboard();
    const size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    if (HGLOBAL memory = GlobalAlloc(GHND, bytes)) {
        auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
        files->pFiles = sizeof(DROPFILES);
        files->fWide = TRUE;
        std::copy(path.begin(), path.end(), reinterpret_cast<wchar_t*>(files + 1));
        GlobalUnlock(memory);
        copied = SetClipboardData(CF_HDROP, memory) != nullptr;
        if (!copied) GlobalFree(memory);
    }
    CloseClipboard();
    return copied;
}

}  // namespace cliplite::ui
