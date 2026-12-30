// The library window: its life, its messages and when it draws.

#include <windows.h>

#include <dwmapi.h>
#include <imm.h>
#include <uiautomation.h>
#include <windowsx.h>

#include <algorithm>
#include <filesystem>

#include "cliplite/log.h"
#include "cliplite/util/win_utf8.h"
#include "window_impl.h"

namespace cliplite::ui {

namespace {

const wchar_t* kWindowClass = L"ClipLiteLibraryWindow";
constexpr COLORREF kBg = RGB(20, 21, 24);
constexpr COLORREF kFrameBorder = RGB(70, 73, 81);
constexpr COLORREF kText = RGB(243, 244, 246);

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

Color system_color(int index) {
    const COLORREF v = GetSysColor(index);
    return D2D1::ColorF(GetRValue(v) / 255.f, GetGValue(v) / 255.f, GetBValue(v) / 255.f);
}

}  // namespace

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

FrameClock::FrameClock(HWND window, UINT message) {
    thread_ = std::thread([this, window, message] {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return on_ || stop_; });
                if (stop_) return;
            }
            const ULONGLONG before = GetTickCount64();
            // Returns with the next refresh, or at once when nothing is shown.
            if (FAILED(DwmFlush()) || GetTickCount64() - before < 2) Sleep(4);
            if (!pending_.exchange(true)) PostMessageW(window, message, 0, 0);
        }
    });
}

FrameClock::~FrameClock() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

void FrameClock::run(bool on) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (on_ == on) return;
        on_ = on;
    }
    wake_.notify_all();
}

void LibraryWindow::Impl::touch() {
    dirty = true;
    if (open && !drawing) InvalidateRect(hwnd, nullptr, FALSE);
}

void LibraryWindow::Impl::draw_all() {
    items.clear();
    clip_now = {0, 0, canvas.width(), canvas.height()};
    if (settings_open) {
        draw_settings();
    } else {
        const bool covered = !playing_id.empty() || !rename_id.empty();
        if (!covered) backdrop.Reset();
        if (!covered || !backdrop) draw_library();
        if (covered) {
            if (!backdrop) backdrop = canvas.backdrop();
            canvas.image(backdrop.Get(), clip_now, 0);
            canvas.fill(clip_now, 0, rgb(0x08090B, .62f));
            items.clear();  // what lies beneath can't be used
        }
        if (!playing_id.empty()) draw_player();
        if (!rename_id.empty()) {
            if (!playing_id.empty()) {
                canvas.fill(clip_now, 0, rgb(0x08090B, .6f));
                items.clear();
            }
            draw_rename();
        }
    }
    draw_menu();
    draw_toast();
}

void LibraryWindow::Impl::frame() {
    if (!open || drawing || IsIconic(hwnd)) return;
    if (!canvas.ready() && !canvas.create(hwnd)) return;
    drawing = true;
    dirty = false;
    animating = false;
    ++frame_number;
    new_pictures = 0;
    const ULONGLONG now = GetTickCount64();
    dt = std::clamp(static_cast<float>(now - last_frame) / 1000.f, .004f, .033f);
    last_frame = now;

    if (!canvas.begin(c.bg)) {
        canvas.destroy();
    } else {
        draw_all();
        if (!canvas.end()) {
            CL_WARN("Library", "the graphics card was reset; drawing anew");
            const bool was_playing = !playing_id.empty();
            pictures.clear();
            backdrop.Reset();
            video.Reset();
            if (was_playing) close_player();
            canvas.destroy();
            dirty = true;
        }
    }
    // Pictures that have been out of sight for a while.
    for (auto it = pictures.begin(); it != pictures.end();)
        it = pictures.size() > 24 && frame_number - it->second.second > 30 ? pictures.erase(it)
                                                                           : std::next(it);
    drawing = false;
    if (dirty) animating = true;
    if (clock) clock->run(animating || player.playing() ||
                          player.state() == ClipPlayer::State::kLoading);
}

void LibraryWindow::Impl::read_look() {
    BOOL moving = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &moving, 0);
    motion = moving != FALSE;
    DWORD value = 1, size = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER,
                 L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &value, &size);
    transparency = value != 0;
    c = Palette{};
    HIGHCONTRASTW contrast{sizeof(contrast)};
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        // Lines, focus and text at full strength; the window stays dark.
        c.bg = c.panel = rgb(0);
        c.text = c.muted = rgb(0xFFFFFF);
        c.line = c.line_strong = rgb(0xFFFFFF);
        c.accent = system_color(COLOR_HIGHLIGHT);
        transparency = false;
    }
}

// ---------------------------------------------------------------------------
// Life
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::start() {
    if (open) return;
    open = true;
    read_look();
    load_draft();
    clock = std::make_unique<FrameClock>(hwnd, WM_WINDOW_FRAME);
    access = std::make_unique<Accessibility>(this);
    scanner = std::make_unique<ClipScanner>(hwnd, WM_WINDOW_NEWS, clip_dir);
    scanner->scan();
    EditField& search = edits[L"search"];
    search.changed = [this] {
        grid_scroll = grid_target = 0;
        sort_clips();
    };
    SetTimer(hwnd, kSlowTimer, 500, nullptr);
    SetTimer(hwnd, kSettledTimer, 2500, nullptr);
    touch();
}

// Gives everything back, so that a closed window costs nothing.
void LibraryWindow::Impl::stop() {
    if (!open) return;
    if (full_screen) set_full_screen(false);
    menu = {};
    mic_preview.reset();
    KillTimer(hwnd, kLevelTimer);
    KillTimer(hwnd, kSlowTimer);
    KillTimer(hwnd, kSettledTimer);
    listening = false;
    changed(2);
    player.close();
    playing_id.clear();
    rename_id.clear();
    toast_text.clear();
    settings_open = false;
    scanner.reset();
    clock.reset();
    access.reset();
    video.Reset();
    backdrop.Reset();
    pictures = {};
    canvas.destroy();
    items = {};
    visible = {};
    clips = {};
    later.clear();
    clips_loaded = false;
    edits.clear();
    anims.clear();
    focus.clear();
    hover.clear();
    pressed.clear();
    grid_scroll = grid_target = page_scroll = page_target = 0;
    open = false;
}

void LibraryWindow::Impl::on_news() {
    if (!scanner) return;
    ClipScanner::News news = scanner->take();
    if (news.clips) {
        clips = std::move(*news.clips);
        clips_loaded = true;
        sort_clips();
    }
    for (const auto& [id, file] : news.pictures)
        for (auto& clip : clips)
            if (clip.id == id) clip.picture = file;
    touch();
}

const ClipFile* LibraryWindow::Impl::find(const std::wstring& id) const {
    for (const auto& clip : clips)
        if (clip.id == id) return &clip;
    return nullptr;
}

LRESULT CALLBACK LibraryWindow::Impl::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* impl = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        impl->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl));
    }
    auto* impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return impl ? impl->on_message(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT LibraryWindow::Impl::on_message(UINT msg, WPARAM wp, LPARAM lp) {
    const float s = canvas.ready() ? canvas.scale() : 1;
    const float x = static_cast<float>(GET_X_LPARAM(lp)) / s;
    const float y = static_cast<float>(GET_Y_LPARAM(lp)) / s;
    switch (msg) {
        case WM_GETOBJECT:
            if (access && static_cast<long>(lp) == static_cast<long>(UiaRootObjectId))
                return access->get_object(wp, lp);
            break;
        case WM_PAINT:
            ValidateRect(hwnd, nullptr);
            frame();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_WINDOW_FRAME: {
            if (!clock) return 0;
            clock->handled();
            // A playing clip alone needs a new picture only when it has one.
            if (!animating && !dirty && player.playing() && !player.new_picture()) return 0;
            frame();
            return 0;
        }
        case WM_WINDOW_NEWS:
            on_news();
            return 0;
        case WM_WINDOW_PLAYER: {
            const bool loading = player.state() == ClipPlayer::State::kLoading;
            player.on_event(wp, lp);
            if (loading && player.state() == ClipPlayer::State::kReady) changed(3);
            touch();
            return 0;
        }
        case WM_WINDOW_LATER:
            for (const auto& act : std::exchange(later, {}))
                if (open) act();
            return 0;
        case WM_MOUSEMOVE:
            if (open) mouse_move(x, y);
            return 0;
        case WM_MOUSELEAVE:
            tracking = false;
            hover.clear();
            mouse_x = mouse_y = -1;
            touch();
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            if (open) mouse_down(x, y, msg == WM_LBUTTONDBLCLK);
            return 0;
        case WM_LBUTTONUP:
            if (open) mouse_up(x, y);
            return 0;
        case WM_RBUTTONUP:
            if (open) right_click(x, y);
            return 0;
        case WM_CAPTURECHANGED:
            pressed.clear();
            touch();
            return 0;
        case WM_MOUSEWHEEL: {
            POINT at{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &at);
            if (open)
                wheel(static_cast<float>(at.x) / s, static_cast<float>(at.y) / s,
                      static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA);
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                const Item* i = item(hover);
                if (full_screen && player.playing() && GetTickCount64() > controls_until) {
                    SetCursor(nullptr);
                    return TRUE;
                }
                const bool text = i && i->role == Role::kEdit;
                const bool hand = i && i->enabled && i->role != Role::kNone && i->id != L"video";
                SetCursor(LoadCursorW(nullptr, text ? IDC_IBEAM : hand ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_KEYDOWN:
            if (open && key_down(wp)) return 0;
            break;
        case WM_SYSKEYDOWN:
            if (open && listening && hotkey_key(wp)) return 0;
            if (open && wp == VK_F10 && key_down(wp)) return 0;
            break;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            // Windows reports Print Screen only when it is released.
            if (open && wp == VK_SNAPSHOT && hotkey_key(wp)) return 0;
            break;
        case WM_CHAR:
            if (open) typed(static_cast<wchar_t>(wp));
            return 0;
        case WM_IME_STARTCOMPOSITION:
            // The input window for Chinese, Japanese ... opens at the caret.
            if (const Item* i = item(focus); i && i->role == Role::kEdit) {
                if (const HIMC ime = ImmGetContext(hwnd)) {
                    COMPOSITIONFORM form{};
                    form.dwStyle = CFS_POINT;
                    form.ptCurrentPos = {static_cast<LONG>((i->rect.x + 10) * s),
                                         static_cast<LONG>((i->rect.y + 6) * s)};
                    ImmSetCompositionWindow(ime, &form);
                    ImmReleaseContext(hwnd, ime);
                }
            }
            break;
        case WM_KILLFOCUS:
            if (listening) set_focus(L"", false);
            caret_on = false;
            touch();
            return 0;
        case WM_SETFOCUS:
            caret_on = true;
            touch();
            return 0;
        case WM_GETMINMAXINFO: {
            if (full_screen) break;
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
            if (!open) return 0;
            if (wp == SIZE_MINIMIZED) {
                // Nobody sees it: no sound, no pictures.
                close_menu();
                close_player();
                clock->run(false);
                pictures.clear();
                backdrop.Reset();
                canvas.destroy();
            } else {
                backdrop.Reset();
                close_menu();
                if (scanner && !canvas.ready()) scanner->scan();
                dirty = true;
                frame();
            }
            return 0;
        case WM_DPICHANGED: {
            const RECT* rc = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left,
                         rc->bottom - rc->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_SETTINGCHANGE:
        case WM_SYSCOLORCHANGE:
            read_look();
            touch();
            return 0;
        case WM_TIMER:
            if (wp == kFileTimer) run_jobs();
            if (wp == kSettledTimer) {
                // Starting up took much more than showing the window does.
                KillTimer(hwnd, kSettledTimer);
                canvas.trim();
                changed(3);
            }
            if (wp == kLevelTimer) {
                {
                    std::lock_guard<std::mutex> lock(level_mutex);
                    for (const auto& [id, level] : levels)
                        shown_levels[id] = static_cast<float>(level);
                    levels.clear();
                }
                touch();
            }
            if (wp == kSlowTimer) {
                const Item* i = item(focus);
                if (i && i->role == Role::kEdit && GetFocus() == hwnd) {
                    caret_on = !caret_on;
                    touch();
                }
                if (!toast_text.empty() && GetTickCount64() >= toast_until) touch();
                if (player.playing() && GetTickCount64() >= controls_until) touch();
            }
            return 0;
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            stop();
            if (closed) closed();
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// LibraryWindow
// ---------------------------------------------------------------------------

LibraryWindow::LibraryWindow() : impl_(std::make_shared<Impl>()) {}

LibraryWindow::~LibraryWindow() {
    if (!impl_->hwnd) return;
    impl_->stop();
    SetWindowLongPtrW(impl_->hwnd, GWLP_USERDATA, 0);
    DestroyWindow(impl_->hwnd);
}

bool LibraryWindow::create(HINSTANCE instance, const std::wstring& clip_dir) {
    impl_->clip_dir = clip_dir;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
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
    impl_->start();
    ShowWindow(impl_->hwnd, IsIconic(impl_->hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(impl_->hwnd);
}

void LibraryWindow::open_settings_ui() {
    show();
    impl_->close_player();
    impl_->open_settings();
}

bool LibraryWindow::visible() const { return impl_->open; }

void LibraryWindow::set_clip_request(std::function<void()> fn) {
    impl_->clip_request = std::move(fn);
}

void LibraryWindow::set_closed(std::function<void()> fn) { impl_->closed = std::move(fn); }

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
    impl_->touch();
}

void LibraryWindow::clip_saved(const std::wstring& path) {
    impl_->toast(L"Clip saved \u00B7 " + std::filesystem::path(path).stem().wstring());
    if (impl_->scanner) impl_->scanner->scan();
}

void LibraryWindow::toast(const std::wstring& text) { impl_->toast(text); }

void LibraryWindow::notify_detected_game(const std::string& exe) { impl_->detected_exe = exe; }

void LibraryWindow::scan_now() { impl_->clips = list_clips(impl_->clip_dir); }

std::size_t LibraryWindow::clip_count() const { return impl_->clips.size(); }

}  // namespace cliplite::ui
