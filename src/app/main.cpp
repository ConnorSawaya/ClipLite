#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <utility>

#include "cliplite/app/recorder_service.h"
#include "cliplite/app/startup.h"
#include "cliplite/app/tray.h"
#include "cliplite/app/updater.h"
#include "cliplite/config.h"
#include "cliplite/detection/capture_selector.h"
#include "cliplite/detection/game_detector.h"
#include "cliplite/hotkeys.h"
#include "cliplite/log.h"
#include "cliplite/ui/library_window.h"
#include "cliplite/util/version.h"
#include "cliplite/util/win_utf8.h"
#include "version.h"

namespace {

using cliplite::app::RecorderEvent;
using cliplite::app::RecorderState;
using cliplite::util::utf8_to_wide;
using cliplite::util::wide_to_utf8;

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_RECORDER = WM_APP + 2;
constexpr UINT WM_APP_COMMAND = WM_APP + 3;  // from a second ClipLite.exe
constexpr UINT WM_APP_SETTINGS_CHANGED = WM_APP + 4;
constexpr UINT WM_APP_WINDOW_CLOSED = WM_APP + 5;
constexpr UINT HOTKEY_SAVE_CLIP = 1;
constexpr UINT kTimer = 1;

constexpr WPARAM kCommandOpen = 1;
constexpr WPARAM kCommandClip = 2;
constexpr WPARAM kCommandExit = 3;

constexpr UINT ID_TRAY_EXIT = 1002;
constexpr UINT ID_TRAY_SAVE_CLIP = 1001;
constexpr UINT ID_TRAY_OPEN_LIBRARY = 1003;
constexpr UINT ID_TRAY_SETTINGS = 1004;
constexpr UINT ID_TRAY_UPDATE = 1005;

HINSTANCE g_hInst = nullptr;
HWND g_hwnd = nullptr;
cliplite::app::TrayIcon g_tray;
UINT g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
// Set by --test-instance: runs beside the user's own ClipLite without touching
// their autostart entry. (Its folders come from LOCALAPPDATA and USERPROFILE.)
std::wstring g_instance;

std::unique_ptr<cliplite::app::RecorderService> g_recorder;
cliplite::detection::GameDetector g_detector;
cliplite::detection::CaptureSelector g_selector;
std::string g_current_game;
std::string g_current_exe;
std::unique_ptr<cliplite::ui::LibraryWindow> g_library;
cliplite::Settings g_settings;
std::string g_hotkey_problem;
cliplite::app::Updater g_updater;
bool g_update_asked = false;  // from the tray menu, so the answer is awaited

void console_write(const wchar_t* s) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteConsoleW(out, s, static_cast<DWORD>(wcslen(s)), &written, nullptr);
}

std::wstring env_or(const wchar_t* var, const wchar_t* fallback) {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(var, buf, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? std::wstring(buf) : std::wstring(fallback);
}

std::wstring data_dir() {
    return env_or(L"LOCALAPPDATA", L"C:\\Temp") + L"\\ClipLite";
}

std::wstring clip_dir() {
    if (!g_settings.storage.clip_folder.empty())
        return utf8_to_wide(g_settings.storage.clip_folder);
    return env_or(L"USERPROFILE", L"C:\\") + L"\\Videos\\ClipLite";
}

std::string settings_path() {
    return wide_to_utf8(data_dir() + L"\\settings.ini");
}

std::wstring window_class_name() {
    return L"ClipLiteHiddenWindow" + g_instance;
}

cliplite::replay::RecorderConfig recorder_config() {
    const auto& r = g_settings.recording;
    cliplite::replay::RecorderConfig cfg;
    cfg.fps = static_cast<uint32_t>(r.fps);
    cfg.video_bitrate_bps = static_cast<uint32_t>(r.bitrate_mbps) * 1'000'000;
    cfg.max_height = static_cast<uint32_t>(r.resolution);
    cfg.replay_ms = static_cast<uint32_t>(r.replay_duration_sec) * 1000;
    cfg.display_index = static_cast<uint32_t>(r.display_index);
    cfg.source_mode = r.source_mode;
    cfg.source_window_exe = r.source_window_exe;
    cfg.source_window_title = r.source_window_title;
    cfg.desktop_audio = g_settings.audio.desktop_enabled;
    cfg.mic_enabled = g_settings.audio.mic_enabled;
    cfg.mic_device = utf8_to_wide(g_settings.audio.mic_device);
    cfg.desktop_gain = static_cast<float>(g_settings.audio.desktop_volume) / 100.0f;
    cfg.mic_gain = static_cast<float>(g_settings.audio.mic_volume) / 100.0f;
    cfg.buffer_dir = g_settings.storage.buffer_folder.empty()
                         ? data_dir() + L"\\Buffer"
                         : utf8_to_wide(g_settings.storage.buffer_folder);
    cfg.clip_dir = clip_dir();
    return cfg;
}

// All user-facing balloons go through here so that Settings > Notifications
// silences them.
void notify_user(const std::wstring& title, const std::wstring& body) {
    if (g_settings.general.notifications) g_tray.notify(title, body);
}

std::wstring replay_length_text() {
    const int s = g_settings.recording.replay_duration_sec;
    if (s >= 120 && s % 60 == 0) return std::to_wstring(s / 60) + L" minutes";
    return std::to_wstring(s) + L" seconds";
}

std::wstring state_text() {
    const auto status = g_recorder->status();
    switch (status.state) {
        case RecorderState::kOff:
            return g_settings.general.auto_capture ? L"Waiting for a game" : L"Not recording";
        case RecorderState::kStarting:
            return L"Starting";
        case RecorderState::kRecording:
            if (g_settings.recording.source_mode == "window")
                return L"Recording " + utf8_to_wide(g_settings.recording.source_window_exe);
            return L"Recording " +
                   (g_current_game.empty() ? L"the desktop" : utf8_to_wide(g_current_game));
        case RecorderState::kRetrying:
            return L"Not recording: " + utf8_to_wide(status.problem);
        case RecorderState::kDiskFull:
            return L"Paused: the disk is almost full";
    }
    return {};
}

// Shows the state wherever it is on display; each place ignores repeats.
void show_state() {
    const std::wstring text = state_text();
    g_tray.set_tip(L"ClipLite \u2014 " + text);
    if (!g_library) return;
    cliplite::ui::StatusView view;
    view.recording = g_recorder->status().state == RecorderState::kRecording;
    view.problem = g_recorder->status().state == RecorderState::kRetrying ||
                   g_recorder->status().state == RecorderState::kDiskFull;
    view.text = text;
    view.hotkey = utf8_to_wide(g_settings.hotkeys.save_clip);
    view.hotkey_problem = utf8_to_wide(g_hotkey_problem);
    g_library->push_status(view);
}

void save_clip() {
    g_recorder->save_clip();
}

// Registers the hotkey from the settings. Another program may own it.
void apply_hotkey() {
    UnregisterHotKey(g_hwnd, HOTKEY_SAVE_CLIP);
    const std::string known_problem = std::exchange(g_hotkey_problem, {});
    const std::string& text = g_settings.hotkeys.save_clip;
    if (text.empty()) return;
    const auto hk = cliplite::parse_hotkey(text);
    if (!hk) {
        g_hotkey_problem = "\"" + text + "\" is not a key ClipLite knows.";
    } else if (!RegisterHotKey(g_hwnd, HOTKEY_SAVE_CLIP, hk->modifiers | MOD_NOREPEAT, hk->vk)) {
        g_hotkey_problem = text + " is already used by another program.";
    }
    if (g_hotkey_problem.empty() || g_hotkey_problem == known_problem) return;
    CL_WARN("App", "hotkey: " + g_hotkey_problem);
    notify_user(L"The clip hotkey does not work",
                utf8_to_wide(g_hotkey_problem) + L" Choose another one in Settings.");
}

void apply_autostart() {
    if (!g_instance.empty()) return;
    const bool wanted = g_settings.general.start_with_windows;
    // When it is on, write it again: ClipLite may have been moved.
    if (wanted || cliplite::app::startup_enabled()) cliplite::app::set_startup_enabled(wanted);
}

bool ensure_library() {
    if (g_library) return true;
    auto library = std::make_unique<cliplite::ui::LibraryWindow>();
    library->set_clip_request([] { save_clip(); });
    library->set_closed([] { PostMessageW(g_hwnd, WM_APP_WINDOW_CLOSED, 0, 0); });
    library->attach_settings(&g_settings, settings_path(), g_hwnd, WM_APP_SETTINGS_CHANGED);
    if (!library->create(g_hInst, clip_dir())) {
        CL_ERROR("App", "library window creation failed");
        return false;
    }
    g_library = std::move(library);
    g_library->notify_detected_game(g_current_exe);
    show_state();
    return true;
}

void open_library() {
    if (ensure_library()) g_library->show();
}

void open_settings() {
    if (ensure_library()) g_library->open_settings_ui();
}

void on_recorder_event(const RecorderEvent& event) {
    const std::wstring text = utf8_to_wide(event.text);
    switch (event.kind) {
        case RecorderEvent::Kind::kStatus:
            show_state();
            break;
        case RecorderEvent::Kind::kClipSaved: {
            notify_user(L"Clip saved", std::filesystem::path(text).filename().wstring());
            if (g_library) g_library->clip_saved(text);
            break;
        }
        case RecorderEvent::Kind::kClipFailed:
            CL_WARN("App", "clip not saved: " + event.text);
            notify_user(L"Clip not saved", text);
            if (g_library) g_library->toast(L"Clip not saved. " + text);
            break;
        case RecorderEvent::Kind::kMicReplaced:
            notify_user(L"Your microphone is not connected",
                        L"Recording with " + text + L" until it is back.");
            break;
        case RecorderEvent::Kind::kMicMissing:
            notify_user(L"No microphone found",
                        L"Clips have no voice until you connect one or switch the microphone "
                        L"off in Settings.");
            break;
        case RecorderEvent::Kind::kProblem:
            notify_user(L"ClipLite can't record", text + L" It keeps trying.");
            break;
        case RecorderEvent::Kind::kDiskFull:
            notify_user(L"Recording is paused",
                        L"The disk is almost full. ClipLite goes on when 1 GB is free.");
            break;
    }
}

void apply_settings() {
    apply_hotkey();
    apply_autostart();
    g_selector.set_focus_timeout(g_settings.general.game_focus_timeout_sec * 1000);
    if (g_recorder->active()) g_recorder->start(recorder_config());
    show_state();
}

// Once a second: which game is in front, and should it be recorded?
void watch_games() {
    const ULONGLONG now = GetTickCount64();
    const auto sel = g_selector.update(g_detector.detect_foreground(), now);
    const std::string game = sel.active ? sel.game_name : std::string();
    const std::string exe = sel.active ? sel.exe_name : std::string();
    if (game != g_current_game) {
        CL_INFO("App", game.empty() ? "no game in foreground" : "detected game: " + game);
        g_current_game = game;
        g_recorder->set_game_name(game);
        show_state();
    }
    if (exe != g_current_exe) {
        g_current_exe = exe;
        if (g_library && !exe.empty()) g_library->notify_detected_game(exe);
    }

    const auto known = g_settings.games.find(exe);
    const bool allowed = !exe.empty() && g_settings.general.auto_capture &&
                         (known == g_settings.games.end() || known->second.auto_capture);
    const bool wanted = allowed || g_settings.general.capture_desktop_idle;
    static bool last_wanted = !wanted;
    static ULONGLONG since = now;
    if (wanted != last_wanted) {
        last_wanted = wanted;
        since = now;
    }
    // Not on the first sign: windows flash by while a game starts and ends.
    if (wanted && !g_recorder->active() && now - since >= 2000) {
        g_recorder->start(recorder_config());
    } else if (!wanted && g_recorder->active() && now - since >= 5000) {
        CL_INFO("App", "nothing to record, recorder stopped");
        g_recorder->stop();
        cliplite::app::trim_memory();
    }

    // One hint per new game and session on how this works.
    static std::set<std::string> announced;
    if (allowed && known == g_settings.games.end() && announced.insert(exe).second &&
        !g_settings.hotkeys.save_clip.empty() && g_hotkey_problem.empty()) {
        notify_user(L"Recording " + utf8_to_wide(game),
                    L"Press " + utf8_to_wide(g_settings.hotkeys.save_clip) + L" to save the last " +
                        replay_length_text() + L".");
    }
}

// Once a second. An update restarts ClipLite and so empties the replay buffer; it
// waits until no game runs, the window is closed and the user is away.
void watch_updates() {
    using News = cliplite::app::Updater::News;
    if (g_settings.general.auto_update && g_updater.due()) g_updater.check();
    const News news = g_updater.poll();
    const bool playing = !g_current_game.empty();
    if (g_update_asked && news != News::kNone) {
        if (news == News::kUpToDate)
            g_tray.notify(L"ClipLite is up to date", L"You have version " CLIPLITE_VERSION L".");
        else if (news == News::kFailed)
            g_tray.notify(L"Could not look for updates", L"Check your internet connection.");
        else if (playing)
            g_tray.notify(L"An update is ready", L"It is installed when you have finished playing.");
        if (news != News::kReady) g_update_asked = false;
    }
    if (!g_updater.ready() || playing) return;
    const bool library_open = g_library && g_library->visible();
    // Tests don't wait for the user to pause.
    const ULONGLONG idle = g_instance.empty() ? cliplite::app::idle_ms() : MAXULONGLONG;
    const bool quiet = g_settings.general.auto_update &&
                       cliplite::app::quiet_moment(playing, library_open, idle);
    if (!quiet && !g_update_asked) return;
    g_update_asked = false;
    if (g_updater.install(library_open)) DestroyWindow(g_hwnd);
}

void show_tray_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, state_text().c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    std::wstring save = L"Save clip";
    if (g_hotkey_problem.empty() && !g_settings.hotkeys.save_clip.empty())
        save += L"\t" + utf8_to_wide(g_settings.hotkeys.save_clip);
    const bool recording = g_recorder->status().state == RecorderState::kRecording;
    AppendMenuW(menu, MF_STRING | (recording ? 0 : MF_GRAYED), ID_TRAY_SAVE_CLIP, save.c_str());
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN_LIBRARY, L"Open library");
    AppendMenuW(menu, MF_STRING, ID_TRAY_SETTINGS, L"Settings");
    AppendMenuW(menu, MF_STRING, ID_TRAY_UPDATE, L"Check for updates");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit");
    SetMenuDefaultItem(menu, ID_TRAY_OPEN_LIBRARY, FALSE);

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0,
                   hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_APP_TRAY: {
            const UINT event = LOWORD(lp);
            if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU) {
                show_tray_menu(hwnd);
            } else if (event == WM_LBUTTONDBLCLK || event == NIN_BALLOONUSERCLICK) {
                open_library();
            }
            return 0;
        }
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_TRAY_SAVE_CLIP:
                    save_clip();
                    break;
                case ID_TRAY_OPEN_LIBRARY:
                    open_library();
                    break;
                case ID_TRAY_SETTINGS:
                    open_settings();
                    break;
                case ID_TRAY_UPDATE:
                    g_update_asked = true;
                    if (!g_updater.ready()) g_updater.check();
                    break;
                case ID_TRAY_EXIT:
                    DestroyWindow(hwnd);
                    break;
                default:
                    break;
            }
            return 0;
        case WM_HOTKEY:
            if (wp == HOTKEY_SAVE_CLIP) save_clip();
            return 0;
        case WM_APP_RECORDER: {
            RecorderEvent event;
            while (g_recorder && g_recorder->next_event(&event)) on_recorder_event(event);
            return 0;
        }
        case WM_APP_COMMAND:
            if (wp == kCommandOpen) open_library();
            if (wp == kCommandClip) save_clip();
            if (wp == kCommandExit) DestroyWindow(hwnd);
            return 0;
        case WM_APP_SETTINGS_CHANGED:
            // While a new hotkey is typed, the old one must not catch the key.
            if (wp == 1) UnregisterHotKey(hwnd, HOTKEY_SAVE_CLIP);
            else if (wp == 2) apply_hotkey(), show_state();
            // A clip starts or ends: much was needed for that moment only.
            else if (wp == 3) g_recorder->trim_soon();
            else apply_settings();
            return 0;
        case WM_APP_WINDOW_CLOSED:
            // So can be everything that was needed for it.
            if (!g_settings.general.close_to_tray) DestroyWindow(hwnd);
            else g_recorder->trim_soon();
            return 0;
        case WM_TIMER:
            if (wp == kTimer) {
                watch_games();
                watch_updates();  // may end the program
            }
            return 0;
        case WM_ENDSESSION:
            // Windows ends the process right after this; finish a clip in progress.
            if (wp) DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimer);
            UnregisterHotKey(hwnd, HOTKEY_SAVE_CLIP);
            g_library.reset();
            if (g_recorder) g_recorder->stop();
            g_tray.remove();
            PostQuitMessage(0);
            return 0;
        default:
            if (msg == g_wmTaskbarCreated && g_recorder) {
                // Explorer restarted, or it came up after us: (re)create the icon.
                g_tray.add(hwnd, WM_APP_TRAY, L"ClipLite \u2014 " + state_text());
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool create_hidden_window() {
    const std::wstring name = window_class_name();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = name.c_str();
    if (!RegisterClassExW(&wc)) return false;
    g_hwnd = CreateWindowExW(0, name.c_str(), L"ClipLite", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0,
                             nullptr, nullptr, g_hInst, nullptr);
    return g_hwnd != nullptr;
}

// Runs full init (COM, hidden window, hotkey, tray), reports each step to the
// log, then tears down. Returns 0 when every step succeeds. Used for CI/smoke
// verification without leaving a stray tray icon behind.
int run_selftest() {
    cliplite::log::init("cliplite_selftest.log");
    g_instance = L"Selftest";
    bool ok = true;
    const auto step = [&](bool good, const char* what) {
        if (good) CL_INFO("Selftest", std::string(what) + " ok");
        else CL_ERROR("Selftest", std::string(what) + " failed");
        ok = ok && good;
    };

    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    step(SUCCEEDED(hr), "COM init");
    step(create_hidden_window(), "hidden window");
    // F8 may belong to the ClipLite that is already running; that is fine.
    const bool hotkey = g_hwnd && RegisterHotKey(g_hwnd, HOTKEY_SAVE_CLIP, MOD_NOREPEAT, VK_F8);
    step(hotkey || GetLastError() == ERROR_HOTKEY_ALREADY_REGISTERED, "global hotkey");
    step(g_hwnd && g_tray.add(g_hwnd, WM_APP_TRAY, L"ClipLite"), "tray icon");
    step(g_tray.set_tip(L"ClipLite \u2014 selftest"), "tray text");
    if (g_hwnd) DestroyWindow(g_hwnd);
    if (SUCCEEDED(hr)) CoUninitialize();

    CL_INFO("Selftest", ok ? "PASS" : "FAIL");
    cliplite::log::shutdown();
    return ok ? 0 : 1;
}

// Creates the library window, lists the real clip folder, reports the count, and
// tears down. Verifies the UI construction path.
int run_library_selftest() {
    cliplite::log::init("cliplite_library_selftest.log");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    auto lib = std::make_unique<cliplite::ui::LibraryWindow>();
    const bool ok = lib->create(g_hInst, clip_dir());
    if (ok) {
        lib->scan_now();
        CL_INFO("Selftest", "library window created, clips=" + std::to_string(lib->clip_count()));
    } else {
        CL_ERROR("Selftest", "library window creation failed");
    }
    lib.reset();
    CoUninitialize();
    cliplite::log::shutdown();
    return ok ? 0 : 1;
}

int run_normal(WPARAM command, DWORD updated_from) {
    if (updated_from != 0) {
        // The version before this one is still writing its last clip.
        if (const HANDLE before = OpenProcess(SYNCHRONIZE, FALSE, updated_from)) {
            WaitForSingleObject(before, 30'000);
            CloseHandle(before);
        }
    }
    // One ClipLite at a time: a second start hands its wish to the first.
    const HANDLE single_instance = CreateMutexW(
        nullptr, TRUE, (L"Local\\ClipLiteSingleInstance" + g_instance).c_str());
    if (!single_instance || GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = nullptr;
        for (int i = 0; i < 50 && !other; ++i) {  // it may just be starting
            other = FindWindowW(window_class_name().c_str(), nullptr);
            if (!other) Sleep(100);
        }
        if (other) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_APP_COMMAND, command ? command : kCommandOpen, 0);
        }
        if (single_instance) CloseHandle(single_instance);
        return other ? 0 : 1;
    }
    if (command == kCommandExit || command == kCommandClip) return 1;  // nobody to tell

    cliplite::log::init(wide_to_utf8(data_dir() + L"\\logs\\cliplite.log"));
    g_settings = cliplite::Settings::defaults();
    if (g_settings.load(settings_path())) CL_INFO("App", "settings loaded");
    CL_INFO("App", "version " CLIPLITE_VERSION);
    g_updater.start(g_instance.empty() ? L"" : L" --test-instance");
    // Nothing is being recorded yet: the best moment for one that was left over.
    if (g_updater.ready() && g_settings.general.auto_update && g_updater.install(command == kCommandOpen))
        return 0;

    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hr) || !create_hidden_window()) {
        CL_ERROR("App", "startup failed");
        MessageBoxW(nullptr, L"ClipLite could not start.", L"ClipLite", MB_OK | MB_ICONERROR);
        return 1;
    }
    g_recorder = std::make_unique<cliplite::app::RecorderService>(g_hwnd, WM_APP_RECORDER);
    g_selector.set_focus_timeout(g_settings.general.game_focus_timeout_sec * 1000);
    g_tray.add(g_hwnd, WM_APP_TRAY, L"ClipLite");
    apply_hotkey();
    apply_autostart();
    if (g_settings.general.capture_desktop_idle) g_recorder->start(recorder_config());
    SetTimer(g_hwnd, kTimer, 1000, nullptr);
    show_state();
    if (command == kCommandOpen) open_library();
    if (updated_from != 0) notify_user(L"ClipLite was updated", L"This is version " CLIPLITE_VERSION L".");
    CL_INFO("App", "ClipLite running in tray");

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_recorder.reset();
    CoUninitialize();
    CL_INFO("App", "ClipLite exiting");
    cliplite::log::shutdown();
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    g_hInst = hInstance;
    WPARAM command = 0;
    DWORD updated_from = 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    enum class Mode { kNormal, kSelftest, kLibrarySelftest, kVersion, kFetchUpdate } mode = Mode::kNormal;
    for (int i = 1; argv && i < argc; ++i) {
        const auto is = [&](const wchar_t* name) { return _wcsicmp(argv[i], name) == 0; };
        if (is(L"--selftest")) mode = Mode::kSelftest;
        else if (is(L"--library-selftest")) mode = Mode::kLibrarySelftest;
        else if (is(L"--version") || is(L"-v")) mode = Mode::kVersion;
        else if (is(L"--open") || is(L"--library")) command = kCommandOpen;
        else if (is(L"--clip")) command = kCommandClip;
        else if (is(L"--exit")) command = kCommandExit;
        else if (is(L"--test-instance")) g_instance = L"Test";
        else if (is(L"--fetch-update")) mode = Mode::kFetchUpdate;
        else if (is(L"--after-update") && i + 1 < argc) updated_from = wcstoul(argv[++i], nullptr, 10);
        else if (is(L"--newer-than") && i + 1 < argc) {
            // Asked by an older version before it lets this one take its place.
            const auto other = cliplite::util::parse_version(wide_to_utf8(argv[i + 1]));
            return other && *cliplite::util::parse_version(CLIPLITE_VERSION) > *other ? 0 : 1;
        }
    }
    if (argv) LocalFree(argv);

    switch (mode) {
        case Mode::kSelftest:
            return run_selftest();
        case Mode::kLibrarySelftest:
            return run_library_selftest();
        case Mode::kVersion:
            AttachConsole(ATTACH_PARENT_PROCESS);
            console_write(L"ClipLite " CLIPLITE_VERSION L"\n");
            return 0;
        case Mode::kFetchUpdate:
            cliplite::log::init(wide_to_utf8(data_dir() + L"\\logs\\update.log"));
            return cliplite::app::fetch_update(!g_instance.empty());
        case Mode::kNormal:
            break;
    }
    return run_normal(command, updated_from);
}
