#include "cliplite/ui/library_window.h"

#include <dwmapi.h>
#include <dxgi1_2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <wrl/event.h>

#include <algorithm>
#include <condition_variable>
#include <cwctype>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "WebView2.h"

#include "cliplite/audio/audio_input.h"
#include "cliplite/config.h"
#include "cliplite/detection/window_info.h"
#include "cliplite/hotkeys.h"
#include "cliplite/library/clip_library.h"
#include "cliplite/library/thumbnails.h"
#include "cliplite/log.h"
#include "cliplite/util/win_utf8.h"

namespace cliplite::ui {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using util::utf8_to_wide;
using util::wide_to_utf8;

const wchar_t* kWindowClass = L"ClipLiteLibraryWebWindow";
const COLORREF kBg = RGB(20, 21, 24);
const COLORREF kFrameBorder = RGB(70, 73, 81);
const COLORREF kText = RGB(243, 244, 246);
const wchar_t* kAppHost = L"app.cliplite.local";
const wchar_t* kMediaHost = L"media.cliplite.local";
const wchar_t* kThumbsHost = L"thumbs.cliplite.local";
constexpr int kPictureWidth = 480;

constexpr UINT WM_LIBRARY_NEWS = WM_APP + 20;     // the scanner has results
constexpr UINT WM_BROWSER_GONE = WM_APP + 21;     // a browser process died
constexpr UINT_PTR kLevelTimer = 2;
constexpr UINT_PTR kFileTimer = 3;
constexpr int kFileTries = 30;  // 100 ms apart: a player lets go of a file late

void style_window_frame(HWND hwnd) {
    const BOOL dark = TRUE;
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    // These attributes are optional; unsupported Windows versions keep system chrome.
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &kBg, sizeof(kBg));
    DwmSetWindowAttribute(hwnd, DWMWA_TEXT_COLOR, &kText, sizeof(kText));
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &kFrameBorder, sizeof(kFrameBorder));
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
}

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

std::wstring json_str(const std::wstring& s) {
    std::wstring o = L"\"";
    for (wchar_t c : s) {
        switch (c) {
            case L'"': o += L"\\\""; break;
            case L'\\': o += L"\\\\"; break;
            default:
                if (c < 0x20) o += L'?';
                else o += c;
        }
    }
    return o + L"\"";
}

bool extract_field(const std::wstring& json, const wchar_t* key, std::wstring& out) {
    const std::wstring needle = std::wstring(L"\"") + key + L"\":\"";
    const auto pos = json.find(needle);
    if (pos == std::wstring::npos) return false;
    size_t i = pos + needle.size();
    std::wstring val;
    auto hex4 = [&](size_t at, unsigned& v) {
        v = 0;
        if (at + 4 > json.size()) return false;
        for (size_t k = 0; k < 4; ++k) {
            const wchar_t c = json[at + k];
            v <<= 4;
            if (c >= L'0' && c <= L'9') v |= static_cast<unsigned>(c - L'0');
            else if (c >= L'a' && c <= L'f') v |= static_cast<unsigned>(c - L'a' + 10);
            else if (c >= L'A' && c <= L'F') v |= static_cast<unsigned>(c - L'A' + 10);
            else return false;
        }
        return true;
    };
    while (i < json.size() && json[i] != L'"') {
        if (json[i] == L'\\' && i + 1 < json.size()) {
            ++i;
            switch (json[i]) {
                case L'"': val += L'"'; break;
                case L'\\': val += L'\\'; break;
                case L'/': val += L'/'; break;
                case L'b': val += L'\b'; break;
                case L'f': val += L'\f'; break;
                case L'n': val += L'\n'; break;
                case L'r': val += L'\r'; break;
                case L't': val += L'\t'; break;
                case L'u': {
                    // Full JSON string escapes (needed for control chars the
                    // page sends, e.g. unit/record separators in text lists).
                    // BMP only; lone surrogates are dropped, not mis-decoded.
                    unsigned v = 0;
                    if (hex4(i + 1, v) && v != 0) {
                        if (v >= 0xD800 && v <= 0xDBFF) {
                            unsigned lo = 0;
                            if (i + 6 < json.size() && json[i + 1] == L'\\' &&
                                (json[i + 2] == L'u' || json[i + 2] == L'U') &&
                                hex4(i + 3, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                                // wchar_t is UTF-16: emit the pair.
                                const unsigned cp =
                                    ((v - 0xD800) << 10) + (lo - 0xDC00) + 0x10000;
                                val += static_cast<wchar_t>(0xD800 + (cp >> 10));
                                val += static_cast<wchar_t>(0xDC00 + (cp & 0x3FF));
                                i += 6;
                            }
                            // else: drop the lone high surrogate.
                        } else if (v >= 0xDC00 && v <= 0xDFFF) {
                            // Lone low surrogate: drop.
                        } else {
                            val += static_cast<wchar_t>(v);
                        }
                        i += 4;
                    }
                    // else: malformed escape, drop the 'u'.
                    break;
                }
                default: val += json[i];
            }
        } else {
            val += json[i];
        }
        ++i;
    }
    out = val;
    return true;
}

int extract_int(const std::wstring& json, const wchar_t* key, int fallback) {
    const std::wstring needle = std::wstring(L"\"") + key + L"\":";
    const auto pos = json.find(needle);
    if (pos == std::wstring::npos) return fallback;
    return static_cast<int>(wcstol(json.c_str() + pos + needle.size(), nullptr, 10));
}

// Returns `fallback` when the key is absent; otherwise the parsed boolean.
bool extract_bool(const std::wstring& json, const wchar_t* key, bool fallback) {
    const std::wstring needle = std::wstring(L"\"") + key + L"\":";
    const auto pos = json.find(needle);
    if (pos == std::wstring::npos) return fallback;
    const size_t v = pos + needle.size();
    if (json.compare(v, 4, L"true") == 0) return true;
    if (json.compare(v, 5, L"false") == 0) return false;
    return fallback;
}

std::wstring url_escape_segment(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t c : s) {
        switch (c) {
            case L'%': o += L"%25"; break;
            case L'#': o += L"%23"; break;
            case L'?': o += L"%3F"; break;
            case L' ': o += L"%20"; break;
            default: o += c;
        }
    }
    return o;
}

// Enumerate DXGI outputs for the source dropdown: "Display N · WxH".
std::vector<std::pair<int, std::string>> enumerate_displays() {
    std::vector<std::pair<int, std::string>> out;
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
                    char label[96];
                    snprintf(label, sizeof(label), "Display %d \xC2\xB7 %ldx%ld%s", idx + 1,
                             mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top,
                             (mi.dwFlags & MONITORINFOF_PRIMARY) ? " (primary)" : "");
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

struct WebClip {
    std::wstring id;  // file name
    std::wstring path;
    std::string game;
    std::string date;
    std::wstring dur;
    uint64_t size = 0;
    int64_t duration_ms = 0;
    int64_t time_ms = 0;  // when it was recorded, since 1970
    std::wstring thumb;  // picture file name, "" until it is made
};

std::wstring thumb_url(const std::wstring& file) {
    if (file.empty()) return {};
    return std::wstring(L"https://") + kThumbsHost + L"/" + file;
}

std::vector<WebClip> list_clips(const std::wstring& dir) {
    static std::mutex warned_mutex;
    static std::set<std::wstring> warned;
    library::ClipLibrary library;
    library.scan(dir);
    std::vector<WebClip> clips;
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
        WebClip c;
        c.id = entry.filename;
        c.path = entry.path;
        c.game = entry.game;
        c.date = entry.date_label;
        c.dur = format_duration(ms);
        c.duration_ms = ms;
        c.size = entry.file_size;
        c.time_ms = entry.sort_timestamp_ms;
        const std::wstring picture = library::cached_clip_picture(entry.path, kPictureWidth);
        c.thumb = std::filesystem::path(picture).filename().wstring();
        clips.push_back(std::move(c));
    }
    return clips;
}

// Reads the clip folder and makes the pictures on a thread of its own, so that
// the window never waits for a disk.
class Scanner {
public:
    struct News {
        std::optional<std::vector<WebClip>> clips;
        std::vector<std::pair<std::wstring, std::wstring>> thumbs;  // clip id, picture file
    };

    Scanner(HWND window, std::wstring dir) : window_(window), dir_(std::move(dir)) {
        thread_ = std::thread([this] { run(); });
    }
    ~Scanner() {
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

private:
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
            std::vector<WebClip> clips = list_clips(dir_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                news_ = {};
                news_.clips = clips;
            }
            PostMessageW(window_, WM_LIBRARY_NEWS, 0, 0);
            std::set<std::wstring> used;
            bool complete = true;
            for (const auto& clip : clips) {
                if (interrupted()) {
                    complete = false;
                    break;
                }
                std::wstring file = clip.thumb;
                if (file.empty()) {
                    file = std::filesystem::path(library::clip_picture(clip.path, kPictureWidth))
                               .filename()
                               .wstring();
                    if (file.empty()) {
                        CL_WARN("Library", "no picture for " + wide_to_utf8(clip.id));
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        news_.thumbs.emplace_back(clip.id, file);
                    }
                    PostMessageW(window_, WM_LIBRARY_NEWS, 0, 0);
                }
                used.insert(file);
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
    const std::wstring dir_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    bool wanted_ = false;
    News news_;
    std::thread thread_;
};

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

const wchar_t* json_bool(bool b) {
    return b ? L"true" : L"false";
}

}  // namespace

struct LibraryWindow::Impl : std::enable_shared_from_this<LibraryWindow::Impl> {
    HWND hwnd = nullptr;
    std::wstring clip_dir;
    std::wstring data_dir;
    std::function<void()> clip_request;
    std::function<void()> closed;
    Settings* settings = nullptr;
    std::string settings_path;
    HWND notify_hwnd = nullptr;
    UINT notify_msg = 0;
    std::string detected_exe;
    StatusView status;

    std::vector<WebClip> clips;
    std::unique_ptr<Scanner> scanner;

    // The browser. Creating it takes a while and is answered by callbacks, so
    // every attempt has a number: an answer to an older one is thrown away.
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> web;
    unsigned attempt = 0;
    bool starting = false;
    bool page_ready = false;
    bool asleep = false;
    bool settings_wanted = false;
    ULONGLONG last_crash = 0;

    std::unique_ptr<audio::MicPreview> mic_preview;
    std::mutex level_mutex;
    std::map<std::wstring, int> levels;

    // A rename or delete that waits for the player to let go of the file.
    struct FileJob {
        std::wstring path;
        std::wstring new_path;  // empty: delete
        int tries = 0;
    };
    std::vector<FileJob> jobs;

    bool start_browser();
    void browser_failed(HRESULT hr);
    void on_controller(ICoreWebView2Controller* created);
    void stop_browser();
    void sleep_browser(bool sleep);

    void send(const std::wstring& json) {
        if (web && page_ready && !asleep) web->PostWebMessageAsJson(json.c_str());
    }
    void send_toast(const std::wstring& text) {
        send(L"{\"type\":\"toast\",\"text\":" + json_str(text) + L"}");
    }
    void send_clips();
    void send_status();
    void send_sources();
    void send_settings();
    void send_mics();
    void send_levels();
    void on_news();
    void on_message(const std::wstring& json);
    void save_settings(const std::wstring& json);
    void changed(WPARAM what = 0) const {
        if (notify_hwnd) PostMessageW(notify_hwnd, notify_msg, what, 0);
    }
    void store_settings();
    void run_jobs();
    void copy_to_clipboard(const WebClip& clip);
    const WebClip* find(const std::wstring& id) const {
        for (const auto& c : clips)
            if (c.id == id) return &c;
        return nullptr;
    }
    LRESULT on_window_message(UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
};

// ---------------------------------------------------------------------------
// The browser's life
// ---------------------------------------------------------------------------

bool LibraryWindow::Impl::start_browser() {
    if (web || starting) return true;
    starting = true;
    const unsigned mine = ++attempt;
    std::weak_ptr<Impl> weak = weak_from_this();
    auto with_controller = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [weak, mine](HRESULT hr, ICoreWebView2Controller* created) -> HRESULT {
            const auto self = weak.lock();
            if (!self || self->attempt != mine) {
                if (created) created->Close();  // the window was closed meanwhile
                return S_OK;
            }
            if (FAILED(hr) || !created) self->browser_failed(hr);
            else self->on_controller(created);
            return S_OK;
        });
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, (data_dir + L"\\WebView2").c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [weak, mine, with_controller](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                const auto self = weak.lock();
                if (!self || self->attempt != mine) return S_OK;
                if (FAILED(result) || !env) self->browser_failed(result);
                else env->CreateCoreWebView2Controller(self->hwnd, with_controller.Get());
                return S_OK;
            })
            .Get());
    if (FAILED(hr)) browser_failed(hr);
    return SUCCEEDED(hr);
}

void LibraryWindow::Impl::browser_failed(HRESULT hr) {
    char code[16];
    snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(hr));
    CL_ERROR("Library", std::string("WebView2 did not start: ") + code);
    stop_browser();
    ShowWindow(hwnd, SW_HIDE);
    MessageBoxW(nullptr,
                L"The library window needs the Microsoft Edge WebView2 Runtime, and it did not "
                L"start.\n\nRecording and the clip hotkey keep working. Your clips are in the "
                L"Videos\\ClipLite folder.",
                L"ClipLite", MB_OK | MB_ICONWARNING);
}

void LibraryWindow::Impl::on_controller(ICoreWebView2Controller* created) {
    starting = false;
    controller = created;
    controller->get_CoreWebView2(&web);

    ComPtr<ICoreWebView2Controller2> controller2;
    if (SUCCEEDED(controller.As(&controller2))) {
        controller2->put_DefaultBackgroundColor(
            {255, 20, 21, 24});
    }
    RECT rc{};
    GetClientRect(hwnd, &rc);
    controller->put_Bounds(rc);

    ComPtr<ICoreWebView2Settings> options;
    if (SUCCEEDED(web->get_Settings(&options))) {
        options->put_AreDefaultContextMenusEnabled(FALSE);
        options->put_IsZoomControlEnabled(FALSE);
        // The test copy is driven through them.
        options->put_AreDevToolsEnabled(wcsstr(GetCommandLineW(), L"--test-instance") != nullptr);
        options->put_IsStatusBarEnabled(FALSE);
        options->put_AreHostObjectsAllowed(FALSE);
        ComPtr<ICoreWebView2Settings3> options3;
        if (SUCCEEDED(options.As(&options3))) options3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
        ComPtr<ICoreWebView2Settings4> options4;
        if (SUCCEEDED(options.As(&options4))) {
            options4->put_IsGeneralAutofillEnabled(FALSE);
            options4->put_IsPasswordAutosaveEnabled(FALSE);
        }
        // Only our own files are ever shown: no lookups at Microsoft.
        ComPtr<ICoreWebView2Settings8> options8;
        if (SUCCEEDED(options.As(&options8))) options8->put_IsReputationCheckingRequired(FALSE);
    }

    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::wstring page_dir = (std::filesystem::path(exe).parent_path() / L"web").wstring();
    ComPtr<ICoreWebView2_3> web3;
    if (FAILED(web.As(&web3))) return browser_failed(E_NOINTERFACE);
    std::error_code ec;
    std::filesystem::create_directories(clip_dir, ec);
    const auto allow = COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW;
    web3->SetVirtualHostNameToFolderMapping(kAppHost, page_dir.c_str(), allow);
    web3->SetVirtualHostNameToFolderMapping(kMediaHost, clip_dir.c_str(), allow);
    web3->SetVirtualHostNameToFolderMapping(kThumbsHost, library::thumbnail_cache_dir().c_str(),
                                            allow);

    std::weak_ptr<Impl> weak = weak_from_this();
    EventRegistrationToken token{};
    web->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [weak](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR raw = nullptr;
                if (FAILED(args->TryGetWebMessageAsString(&raw)) || !raw) return S_OK;
                const std::wstring json(raw);
                CoTaskMemFree(raw);
                if (const auto self = weak.lock()) self->on_message(json);
                return S_OK;
            })
            .Get(),
        &token);
    web->add_ProcessFailed(
        Callback<ICoreWebView2ProcessFailedEventHandler>(
            [weak](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                args->get_ProcessFailedKind(&kind);
                const auto self = weak.lock();
                // Helper processes (graphics, audio) are restarted by the browser.
                if (self && (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED ||
                             kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED)) {
                    PostMessageW(self->hwnd, WM_BROWSER_GONE, 0, 0);
                }
                return S_OK;
            })
            .Get(),
        &token);
    // Page errors belong in the log, not in the void.
    web->AddScriptToExecuteOnDocumentCreated(
        L"window.addEventListener('error',function(e){try{window.chrome.webview.postMessage("
        L"JSON.stringify({cmd:'jserror',msg:String(e.message)+' @'+String(e.filename)+':'+"
        L"e.lineno}))}catch(_){}});",
        nullptr);
    web->Navigate((std::wstring(L"https://") + kAppHost + L"/index.html").c_str());
    if (IsIconic(hwnd)) sleep_browser(true);
}

// Ends all browser processes, so that a closed window costs nothing.
void LibraryWindow::Impl::stop_browser() {
    ++attempt;
    starting = page_ready = asleep = false;
    KillTimer(hwnd, kLevelTimer);
    mic_preview.reset();
    changed(2);
    scanner.reset();
    web.Reset();
    if (controller) controller->Close();
    controller.Reset();
}

// A minimized window needs no pictures, no scripts and little memory.
void LibraryWindow::Impl::sleep_browser(bool sleep) {
    if (!controller || asleep == sleep) return;
    ComPtr<ICoreWebView2_3> web3;
    ComPtr<ICoreWebView2_19> web19;
    web.As(&web3);
    web.As(&web19);
    if (sleep) {
        send(L"{\"type\":\"close_player\"}");
        asleep = true;
        controller->put_IsVisible(FALSE);
        if (web19)
            web19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
        if (web3) {
            web3->TrySuspend(Callback<ICoreWebView2TrySuspendCompletedHandler>(
                                 [](HRESULT, BOOL) -> HRESULT { return S_OK; })
                                 .Get());
        }
        return;
    }
    asleep = false;
    if (web3) web3->Resume();
    if (web19) web19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
    controller->put_IsVisible(TRUE);
    send_status();
    if (scanner) scanner->scan();
}

// ---------------------------------------------------------------------------
// To the page
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::send_clips() {
    std::wstring js = L"{\"type\":\"clips\",\"clips\":[";
    for (size_t i = 0; i < clips.size(); ++i) {
        const WebClip& c = clips[i];
        if (i) js += L",";
        js += L"{\"id\":" + json_str(c.id);
        js += L",\"game\":" + json_str(utf8_to_wide(c.game));
        js += L",\"date\":" + json_str(utf8_to_wide(c.date));
        js += L",\"dur\":" + json_str(c.dur);
        js += L",\"size\":" + std::to_wstring(c.size);
        js += L",\"ts\":" + std::to_wstring(c.time_ms);
        js += L",\"dur_ms\":" + std::to_wstring(c.duration_ms);
        js += L",\"thumb\":" + json_str(thumb_url(c.thumb)) + L"}";
    }
    send(js + L"]}");
}

void LibraryWindow::Impl::on_news() {
    if (!scanner) return;
    Scanner::News news = scanner->take();
    if (news.clips) {
        clips = std::move(*news.clips);
        send_clips();
    }
    for (const auto& [id, file] : news.thumbs) {
        for (auto& c : clips)
            if (c.id == id) c.thumb = file;
        send(L"{\"type\":\"thumb\",\"id\":" + json_str(id) + L",\"thumb\":" +
             json_str(thumb_url(file)) + L"}");
    }
}

void LibraryWindow::Impl::send_status() {
    std::wstring js = L"{\"type\":\"status\",\"recording\":";
    js += json_bool(status.recording);
    js += std::wstring(L",\"problem\":") + json_bool(status.problem);
    js += L",\"text\":" + json_str(status.text);
    js += L",\"hotkey\":" + json_str(status.hotkey);
    js += L",\"hotkey_problem\":" + json_str(status.hotkey_problem);
    if (settings) js += L",\"replay\":" + std::to_wstring(settings->recording.replay_duration_sec);
    send(js + L"}");
}

void LibraryWindow::Impl::send_sources() {
    if (!settings) return;
    const auto& r = settings->recording;
    std::wstring js = L"{\"type\":\"sources\",\"mode\":" + json_str(utf8_to_wide(r.source_mode));
    js += L",\"window_exe\":" + json_str(utf8_to_wide(r.source_window_exe));
    js += L",\"window_title\":" + json_str(utf8_to_wide(r.source_window_title));
    js += L",\"display\":" + std::to_wstring(r.display_index);
    js += L",\"displays\":[";
    bool first = true;
    for (const auto& [i, label] : enumerate_displays()) {
        if (!first) js += L",";
        first = false;
        js += L"{\"i\":" + std::to_wstring(i) + L",\"label\":" + json_str(utf8_to_wide(label)) +
              L"}";
    }
    js += L"],\"windows\":[";
    first = true;
    for (const auto& w : detection::enum_visible_windows()) {
        if (!first) js += L",";
        first = false;
        js += L"{\"exe\":" + json_str(utf8_to_wide(w.exe_name)) + L",\"title\":" +
              json_str(w.title) + L"}";
    }
    send(js + L"]}");
}

void LibraryWindow::Impl::send_settings() {
    if (!settings) return;
    const Settings& s = *settings;
    std::wstring js = L"{\"type\":\"settings\"";
    const auto number = [&js](const wchar_t* key, int value) {
        js += std::wstring(L",\"") + key + L"\":" + std::to_wstring(value);
    };
    const auto flag = [&js](const wchar_t* key, bool value) {
        js += std::wstring(L",\"") + key + L"\":" + json_bool(value);
    };
    number(L"replay", s.recording.replay_duration_sec);
    number(L"fps", s.recording.fps);
    number(L"bitrate", s.recording.bitrate_mbps);
    number(L"resolution", s.recording.resolution);
    number(L"desktop_volume", s.audio.desktop_volume);
    number(L"mic_volume", s.audio.mic_volume);
    flag(L"desktop", s.audio.desktop_enabled);
    flag(L"mic", s.audio.mic_enabled);
    flag(L"startup", s.general.start_with_windows);
    flag(L"notifications", s.general.notifications);
    flag(L"idlecap", s.general.capture_desktop_idle);
    flag(L"gamesmaster", s.general.auto_capture);
    js += L",\"quality\":" + json_str(utf8_to_wide(s.general.quality_preset));
    js += L",\"hotkey\":" + json_str(utf8_to_wide(s.hotkeys.save_clip));
    js += L",\"folder\":" + json_str(clip_dir);
    js += L",\"games\":[";
    bool first = true;
    const auto game = [&](const std::string& exe, bool capture) {
        if (!first) js += L",";
        first = false;
        js += L"{\"n\":" + json_str(utf8_to_wide(exe)) + L",\"c\":" + json_bool(capture) + L"}";
    };
    for (const auto& [exe, gs] : s.games) game(exe, gs.auto_capture);
    if (!detected_exe.empty() && !s.games.count(detected_exe)) game(detected_exe, true);
    send(js + L"]}");
}

void LibraryWindow::Impl::send_mics() {
    if (!settings) return;
    // Show the one that is really in use, also while the chosen one is unplugged.
    const auto choice = audio::choose_mic(utf8_to_wide(settings->audio.mic_device));
    std::wstring js = L"{\"type\":\"mics\",\"active\":" + json_str(choice.id);
    js += std::wstring(L",\"replaced\":") + json_bool(choice.replaced) + L",\"list\":[";
    bool first = true;
    for (const auto& d : audio::enumerate_mics()) {
        if (!first) js += L",";
        first = false;
        js += L"{\"id\":" + json_str(d.id) + L",\"name\":" + json_str(utf8_to_wide(d.name)) + L"}";
    }
    send(js + L"]}");
}

void LibraryWindow::Impl::send_levels() {
    std::map<std::wstring, int> now;
    {
        std::lock_guard<std::mutex> lock(level_mutex);
        now.swap(levels);
    }
    if (now.empty()) return;
    std::wstring js = L"{\"type\":\"miclevels\",\"levels\":[";
    bool first = true;
    for (const auto& [id, pct] : now) {
        if (!first) js += L",";
        first = false;
        js += L"{\"i\":" + json_str(id) + L",\"p\":" + std::to_wstring(pct) + L"}";
    }
    send(js + L"]}");
}

// ---------------------------------------------------------------------------
// From the page
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::store_settings() {
    if (!settings->save(settings_path)) {
        CL_ERROR("Settings", "could not write " + settings_path);
        send_toast(L"The settings could not be written to the disk.");
    }
    changed();
}

void LibraryWindow::Impl::save_settings(const std::wstring& json) {
    Settings& s = *settings;
    auto& r = s.recording;
    r.replay_duration_sec = std::clamp(extract_int(json, L"replay", r.replay_duration_sec), 5, 7200);
    r.fps = std::clamp(extract_int(json, L"fps", r.fps), 1, 240);
    r.bitrate_mbps = std::clamp(extract_int(json, L"bitrate", r.bitrate_mbps), 1, 200);
    r.resolution = std::clamp(extract_int(json, L"resolution", r.resolution), 0, 4320);
    s.audio.desktop_volume =
        std::clamp(extract_int(json, L"desktop_volume", s.audio.desktop_volume), 0, 200);
    s.audio.mic_volume = std::clamp(extract_int(json, L"mic_volume", s.audio.mic_volume), 0, 200);
    s.audio.desktop_enabled = extract_bool(json, L"desktop", s.audio.desktop_enabled);
    s.audio.mic_enabled = extract_bool(json, L"mic", s.audio.mic_enabled);
    s.general.start_with_windows = extract_bool(json, L"startup", s.general.start_with_windows);
    s.general.notifications = extract_bool(json, L"notifications", s.general.notifications);
    s.general.capture_desktop_idle = extract_bool(json, L"idlecap", s.general.capture_desktop_idle);
    s.general.auto_capture = extract_bool(json, L"gamesmaster", s.general.auto_capture);

    std::wstring text;
    if (extract_field(json, L"quality", text) &&
        (text == L"low" || text == L"balanced" || text == L"high" || text == L"custom")) {
        s.general.quality_preset = wide_to_utf8(text);
    }
    // Empty means no hotkey; anything else must be a key we can register.
    if (extract_field(json, L"hotkey", text) &&
        (text.empty() || parse_hotkey(wide_to_utf8(text)))) {
        s.hotkeys.save_clip = wide_to_utf8(text);
    }

    // The games: "exe=1,exe2=0". Their other settings stay as they are.
    if (extract_field(json, L"games", text)) {
        size_t from = 0;
        while (from < text.size()) {
            const size_t comma = std::min(text.find(L',', from), text.size());
            const std::wstring one = text.substr(from, comma - from);
            from = comma + 1;
            const size_t eq = one.rfind(L'=');
            if (eq == std::wstring::npos || eq == 0) continue;
            s.games[wide_to_utf8(one.substr(0, eq))].auto_capture = one.substr(eq + 1) == L"1";
        }
    }
    store_settings();
}

void LibraryWindow::Impl::on_message(const std::wstring& json) {
    std::wstring cmd, id;
    if (!extract_field(json, L"cmd", cmd)) return;
    extract_field(json, L"id", id);

    if (cmd == L"jserror") {
        std::wstring text;
        extract_field(json, L"msg", text);
        CL_ERROR("Library", "UI JS error: " + wide_to_utf8(text));
    } else if (cmd == L"ready") {
        page_ready = true;
        send_status();
        send_settings();
        send_sources();
        if (!scanner) scanner = std::make_unique<Scanner>(hwnd, clip_dir);
        scanner->scan();
        if (std::exchange(settings_wanted, false)) send(L"{\"type\":\"open_settings\"}");
    } else if (cmd == L"refresh") {
        if (scanner) scanner->scan();
    } else if (cmd == L"clip_now") {
        if (clip_request) clip_request();
    } else if (cmd == L"open_folder") {
        std::error_code ec;
        std::filesystem::create_directories(clip_dir, ec);
        ShellExecuteW(hwnd, L"open", clip_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == L"get_settings") {
        send_settings();
    } else if (cmd == L"list_sources") {
        send_sources();
    } else if (cmd == L"list_mics") {
        send_mics();
    } else if (cmd == L"hotkey_listen") {
        changed(extract_bool(json, L"on", false) ? 1 : 2);
    } else if (cmd == L"mic_preview_off") {
        KillTimer(hwnd, kLevelTimer);
        mic_preview.reset();
    } else if (cmd == L"mic_preview_on") {
        std::vector<std::wstring> ids;
        // Listening to a Bluetooth headset would ruin its sound just to draw a bar.
        for (const auto& d : audio::enumerate_mics())
            if (!d.bluetooth) ids.push_back(d.id);
        mic_preview = audio::MicPreview::start(ids, [this](const std::wstring& mic, int pct) {
            std::lock_guard<std::mutex> lock(level_mutex);
            levels[mic] = pct;
        });
        SetTimer(hwnd, kLevelTimer, 100, nullptr);
    } else if (!settings) {
        return;
    } else if (cmd == L"save_settings") {
        save_settings(json);
        send_settings();
        send_status();
    } else if (cmd == L"set_mic") {
        settings->audio.mic_device = wide_to_utf8(id);
        store_settings();
        send_mics();
    } else if (cmd == L"set_source") {
        auto& r = settings->recording;
        std::wstring mode, exe, title;
        extract_field(json, L"mode", mode);
        if (mode == L"window") {
            extract_field(json, L"exe", exe);
            extract_field(json, L"title", title);
            r.source_mode = "window";
            r.source_window_exe = wide_to_utf8(exe);
            r.source_window_title = wide_to_utf8(title);
        } else {
            r.source_mode = "display";
            r.display_index = std::max(0, extract_int(json, L"display", r.display_index));
        }
        store_settings();
        send_sources();
    } else if (const WebClip* clip = find(id)) {
        if (cmd == L"play") {
            send(L"{\"type\":\"play_url\",\"id\":" + json_str(id) + L",\"url\":" +
                 json_str(std::wstring(L"https://") + kMediaHost + L"/" + url_escape_segment(id)) +
                 L"}");
        } else if (cmd == L"open") {
            const std::wstring args = L"/select,\"" + clip->path + L"\"";
            ShellExecuteW(hwnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        } else if (cmd == L"copy") {
            copy_to_clipboard(*clip);
        } else if (cmd == L"delete") {
            jobs.push_back({clip->path, {}, 0});
            run_jobs();
        } else if (cmd == L"rename") {
            std::wstring name;
            extract_field(json, L"name", name);
            name = trimmed(name);
            const std::filesystem::path from(clip->path);
            if (name == from.stem().wstring()) return;
            if (const std::wstring problem = name_problem(name); !problem.empty()) {
                send_toast(problem);
                return;
            }
            jobs.push_back({clip->path, (from.parent_path() / (name + L".mp4")).wstring(), 0});
            run_jobs();
        }
    }
}

void LibraryWindow::Impl::copy_to_clipboard(const WebClip& clip) {
    bool copied = false;
    if (OpenClipboard(hwnd)) {
        EmptyClipboard();
        const size_t bytes = sizeof(DROPFILES) + (clip.path.size() + 2) * sizeof(wchar_t);
        if (HGLOBAL memory = GlobalAlloc(GHND, bytes)) {
            auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
            files->pFiles = sizeof(DROPFILES);
            files->fWide = TRUE;
            std::copy(clip.path.begin(), clip.path.end(), reinterpret_cast<wchar_t*>(files + 1));
            GlobalUnlock(memory);
            copied = SetClipboardData(CF_HDROP, memory) != nullptr;
            if (!copied) GlobalFree(memory);
        }
        CloseClipboard();
    }
    send_toast(copied ? L"Clip copied. Paste it into a chat or a folder."
                      : L"The clipboard is in use by another program. Try again.");
}

// Renames and deletes. While a player still holds the file, tries again shortly.
void LibraryWindow::Impl::run_jobs() {
    std::vector<FileJob> waiting;
    bool done = false;
    for (FileJob& job : std::exchange(jobs, {})) {
        std::wstring problem;
        bool ok = false;
        if (job.new_path.empty()) {
            std::wstring from = job.path;
            from.append(2, L'\0');
            SHFILEOPSTRUCTW op{};
            op.hwnd = hwnd;
            op.wFunc = FO_DELETE;
            op.pFrom = from.c_str();
            op.fFlags = FOF_ALLOWUNDO | FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI;
            // Try the file first: the shell takes seconds to give up on one in use.
            HANDLE file = CreateFileW(job.path.c_str(), DELETE, 0, nullptr, OPEN_EXISTING, 0,
                                      nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                CloseHandle(file);
                ok = SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
            } else {
                ok = GetLastError() == ERROR_FILE_NOT_FOUND;
            }
            problem = L"The clip could not be deleted. Is another program using it?";
            if (ok) {
                delete_clip_sidecars(job.path);
                send_toast(L"Moved to the Recycle Bin");
            }
        } else {
            ok = MoveFileW(job.path.c_str(), job.new_path.c_str()) != 0;
            const DWORD error = ok ? 0 : GetLastError();
            problem = L"The clip could not be renamed. Is another program using it?";
            if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) {
                problem = L"There already is a clip with that name.";
                job.tries = kFileTries;
            }
            if (ok) {
                std::error_code ec;
                for (const wchar_t* extra : {L".apps.json", L".edit.json"})
                    std::filesystem::rename(job.path + extra, job.new_path + extra, ec);
                std::filesystem::rename(job.path.substr(0, job.path.size() - 4) + L".stems",
                                        job.new_path.substr(0, job.new_path.size() - 4) + L".stems",
                                        ec);
                send_toast(L"Clip renamed");
            }
        }
        if (ok) {
            done = true;
        } else if (++job.tries < kFileTries) {
            waiting.push_back(job);
        } else {
            send_toast(problem);
        }
    }
    jobs = std::move(waiting);
    if (jobs.empty()) KillTimer(hwnd, kFileTimer);
    else SetTimer(hwnd, kFileTimer, 100, nullptr);
    if (done && scanner) scanner->scan();
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

LRESULT CALLBACK LibraryWindow::Impl::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* impl = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        impl->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl));
    }
    auto* impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return impl ? impl->on_window_message(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT LibraryWindow::Impl::on_window_message(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* bounds = reinterpret_cast<MINMAXINFO*>(lp);
            const UINT dpi = GetDpiForWindow(hwnd);
            const int scale = static_cast<int>(dpi ? dpi : USER_DEFAULT_SCREEN_DPI);
            bounds->ptMinTrackSize.x = MulDiv(600, scale, USER_DEFAULT_SCREEN_DPI);
            bounds->ptMinTrackSize.y = MulDiv(520, scale, USER_DEFAULT_SCREEN_DPI);
            MONITORINFO monitor{sizeof(monitor)};
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
                bounds->ptMinTrackSize.x = std::min(
                    bounds->ptMinTrackSize.x, monitor.rcWork.right - monitor.rcWork.left);
                bounds->ptMinTrackSize.y = std::min(
                    bounds->ptMinTrackSize.y, monitor.rcWork.bottom - monitor.rcWork.top);
            }
            return 0;
        }
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) {
                sleep_browser(true);
            } else if (controller) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                controller->put_Bounds(rc);
                sleep_browser(false);
            }
            return 0;
        case WM_MOVE:
            if (controller) controller->NotifyParentWindowPositionChanged();
            return 0;
        case WM_DPICHANGED: {
            const RECT* rc = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left,
                         rc->bottom - rc->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_SETFOCUS:
            if (controller) controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            return 0;
        case WM_TIMER:
            if (wp == kLevelTimer) send_levels();
            if (wp == kFileTimer) run_jobs();
            return 0;
        case WM_LIBRARY_NEWS:
            on_news();
            return 0;
        case WM_BROWSER_GONE: {
            const ULONGLONG now = GetTickCount64();
            const bool again = last_crash != 0 && now - last_crash < 10'000;
            last_crash = now;
            CL_ERROR("Library", "the browser process ended unexpectedly");
            stop_browser();
            if (!IsWindowVisible(hwnd)) return 0;
            if (again) ShowWindow(hwnd, SW_HIDE);
            else start_browser();
            return 0;
        }
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            stop_browser();
            if (closed) closed();
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

LibraryWindow::LibraryWindow() : impl_(std::make_shared<Impl>()) {}

LibraryWindow::~LibraryWindow() {
    if (!impl_->hwnd) return;
    impl_->stop_browser();
    SetWindowLongPtrW(impl_->hwnd, GWLP_USERDATA, 0);
    DestroyWindow(impl_->hwnd);
}

bool LibraryWindow::create(HINSTANCE instance, const std::wstring& clip_dir,
                           const std::wstring& data_dir) {
    impl_->clip_dir = clip_dir;
    impl_->data_dir = data_dir;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = Impl::WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kWindowClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(kBg);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    const HWND hwnd = CreateWindowExW(0, kWindowClass, L"ClipLite", WS_OVERLAPPEDWINDOW,
                                      CW_USEDEFAULT, CW_USEDEFAULT, 1440, 900, nullptr, nullptr,
                                      instance, impl_.get());
    if (!hwnd) return false;
    MONITORINFO monitor{sizeof(monitor)};
    if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
        const UINT dpi = GetDpiForWindow(hwnd);
        const int scale = static_cast<int>(dpi ? dpi : USER_DEFAULT_SCREEN_DPI);
        const int work_w = static_cast<int>(monitor.rcWork.right - monitor.rcWork.left);
        const int work_h = static_cast<int>(monitor.rcWork.bottom - monitor.rcWork.top);
        const int w = std::min(MulDiv(1280, scale, USER_DEFAULT_SCREEN_DPI), work_w);
        const int h = std::min(MulDiv(820, scale, USER_DEFAULT_SCREEN_DPI), work_h);
        SetWindowPos(hwnd, nullptr, monitor.rcWork.left + (work_w - w) / 2,
                     monitor.rcWork.top + (work_h - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    style_window_frame(hwnd);
    return true;
}

void LibraryWindow::show() {
    if (!impl_->hwnd) return;
    ShowWindow(impl_->hwnd, IsIconic(impl_->hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(impl_->hwnd);
    impl_->start_browser();
}

void LibraryWindow::open_settings_ui() {
    if (impl_->page_ready && !impl_->asleep) {
        impl_->send(L"{\"type\":\"open_settings\"}");
    } else {
        impl_->settings_wanted = true;  // as soon as the page is there
    }
    show();
    if (impl_->page_ready && std::exchange(impl_->settings_wanted, false))
        impl_->send(L"{\"type\":\"open_settings\"}");
}

void LibraryWindow::set_clip_request(std::function<void()> fn) {
    impl_->clip_request = std::move(fn);
}

void LibraryWindow::set_closed(std::function<void()> fn) {
    impl_->closed = std::move(fn);
}

void LibraryWindow::attach_settings(cliplite::Settings* settings, const std::string& path,
                                    HWND notify_hwnd, UINT notify_msg) {
    impl_->settings = settings;
    impl_->settings_path = path;
    impl_->notify_hwnd = notify_hwnd;
    impl_->notify_msg = notify_msg;
}

void LibraryWindow::push_status(const StatusView& status) {
    if (impl_->status == status) return;
    impl_->status = status;
    impl_->send_status();
}

void LibraryWindow::clip_saved(const std::wstring& path) {
    impl_->send_toast(L"Clip saved \u00B7 " + std::filesystem::path(path).stem().wstring());
    if (impl_->scanner) impl_->scanner->scan();
}

void LibraryWindow::toast(const std::wstring& text) {
    impl_->send_toast(text);
}

void LibraryWindow::notify_detected_game(const std::string& exe) {
    impl_->detected_exe = exe;
}

void LibraryWindow::scan_now() {
    impl_->clips = list_clips(impl_->clip_dir);
}

std::size_t LibraryWindow::clip_count() const {
    return impl_->clips.size();
}

}  // namespace cliplite::ui
