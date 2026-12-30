#pragma once

#include <windows.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace cliplite {
struct Settings;
}

namespace cliplite::ui {

// What the window says about the recorder.
struct StatusView {
    bool recording = false;
    bool problem = false;
    std::wstring text;            // "Recording the desktop", "Paused: ..."
    std::wstring hotkey;          // "" when there is none
    std::wstring hotkey_problem;  // why the hotkey does not work

    bool operator==(const StatusView&) const = default;
};

// The library and settings window, drawn with Direct2D. What it needs for drawing
// exists only while it is open: closing it hides it and gives all that memory
// back, while the recorder keeps running.
// Everything here belongs to the thread that created the window.
class LibraryWindow {
public:
    LibraryWindow();
    ~LibraryWindow();
    LibraryWindow(const LibraryWindow&) = delete;
    LibraryWindow& operator=(const LibraryWindow&) = delete;

    bool create(HINSTANCE instance, const std::wstring& clip_dir);
    void show();
    void open_settings_ui();

    // "Clip Now" was pressed.
    void set_clip_request(std::function<void()> fn);
    // The user closed the window and its memory has been given back.
    void set_closed(std::function<void()> fn);
    // `notify_msg` is posted when the user has changed something: wParam 0 = the
    // settings, 1 = a new hotkey is being typed (let go of the old one), 2 = done.
    void attach_settings(cliplite::Settings* settings, const std::string& path, HWND notify_hwnd,
                         UINT notify_msg);

    bool visible() const;

    void push_status(const StatusView& status);
    void clip_saved(const std::wstring& path);
    void toast(const std::wstring& text);
    // The game in front, so that the settings can offer it before its first clip.
    void notify_detected_game(const std::string& exe);

    // For the self-test: lists the clips without drawing.
    void scan_now();
    std::size_t clip_count() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace cliplite::ui
