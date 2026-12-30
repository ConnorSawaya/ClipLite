#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "canvas.h"
#include "clip_files.h"
#include "clip_player.h"
#include "cliplite/audio/audio_input.h"
#include "cliplite/config.h"
#include "cliplite/detection/window_info.h"
#include "cliplite/ui/library_window.h"
#include "items.h"

namespace cliplite::ui {

constexpr UINT WM_WINDOW_NEWS = WM_APP + 20;    // the scanner has results
constexpr UINT WM_WINDOW_FRAME = WM_APP + 21;   // time for the next picture
constexpr UINT WM_WINDOW_PLAYER = WM_APP + 22;  // the player changed
constexpr UINT WM_WINDOW_LATER = WM_APP + 23;   // see Impl::later
constexpr UINT_PTR kLevelTimer = 2;
constexpr UINT_PTR kFileTimer = 3;
constexpr UINT_PTR kSlowTimer = 4;  // caret, toast, player controls
constexpr UINT_PTR kSettledTimer = 5;  // the window has just been opened

// The colours, from DESIGN.md.
struct Palette {
    Color bg = rgb(0x141518);
    Color panel = rgb(0x1E2025);
    Color text = rgb(0xF3F4F6);
    Color muted = rgb(0xB8BCC5);
    Color line = rgb(0xE6E9F0, .12f);
    Color line_strong = rgb(0xEBEEF4, .3f);
    Color accent = rgb(0xC4DFF7);
    Color ink = rgb(0x141518);
    Color danger = rgb(0xFFA1A7);
    Color ok = rgb(0xA7DFBD);
    Color warn = rgb(0xF3CF8E);
};

// Posts one message per refresh of the screen while something moves.
class FrameClock {
public:
    FrameClock(HWND window, UINT message);
    ~FrameClock();
    void run(bool on);
    void handled() { pending_ = false; }

private:
    std::atomic<bool> pending_{false};
    std::mutex mutex_;
    std::condition_variable wake_;
    bool on_ = false;
    bool stop_ = false;
    std::thread thread_;
};

struct EditField {
    std::wstring text;
    size_t caret = 0;
    size_t anchor = 0;  // the other end of the selection
    float scroll = 0;
    bool digits = false;
    size_t most = 200;
    std::function<void()> changed;

    void set(const std::wstring& s) {
        text = s;
        caret = anchor = s.size();
        scroll = 0;
    }
};

struct MenuEntry {
    std::wstring id;  // empty: a heading
    std::wstring label;
    std::wstring sub;
    bool checked = false;
    bool danger = false;
    bool keeps_open = false;
    std::wstring meter;  // microphone whose level is shown
    std::function<void()> act;
};

struct LibraryWindow::Impl : AccessHost {
    // --- set by the app ---
    HWND hwnd = nullptr;
    std::wstring clip_dir;
    std::function<void()> clip_request;
    std::function<void()> closed;
    Settings* settings = nullptr;
    std::string settings_path;
    HWND notify_hwnd = nullptr;
    UINT notify_msg = 0;
    std::string detected_exe;
    StatusView status;

    // --- only while the window is open ---
    Canvas canvas;
    std::unique_ptr<FrameClock> clock;
    std::unique_ptr<ClipScanner> scanner;
    std::unique_ptr<Accessibility> access;
    std::unique_ptr<audio::MicPreview> mic_preview;
    std::map<std::wstring, std::pair<Canvas::Bitmap, unsigned>> pictures;  // file: bitmap, frame
    Canvas::Bitmap backdrop;
    bool open = false;

    // --- what is drawn ---
    std::vector<Item> items;
    Rect clip_now{};  // the visible part of what is being drawn
    unsigned frame_number = 0;
    int new_pictures = 0;  // loaded for this frame
    ULONGLONG last_frame = 0;
    float dt = 0;
    bool dirty = true;
    bool drawing = false;
    bool animating = false;
    bool motion = true;  // Windows' setting for animations
    bool transparency = true;
    Palette c;
    std::map<std::wstring, float> anims;

    // --- mouse and keyboard ---
    std::wstring hover, pressed, focus;
    bool focus_ring = false;
    float mouse_x = -1, mouse_y = -1;
    bool tracking = false;
    bool caret_on = true;
    float grab = 0;  // where the scroll bar was taken
    std::map<std::wstring, EditField> edits;

    // --- library ---
    std::vector<ClipFile> clips;
    std::vector<const ClipFile*> visible;
    bool clips_loaded = false;
    bool list_view = false;
    int sort = 0;
    float grid_scroll = 0, grid_target = 0, grid_most = 0;
    Rect grid_area{};
    int columns = 1;
    std::wstring reveal;  // scroll this card into view

    // --- menu ---
    struct Menu {
        std::wstring owner;  // empty: closed
        std::wstring kind;
        Rect anchor;
        bool at_point = false;
        float min_width = 180;
        float scroll = 0, most = 0;
        std::vector<MenuEntry> entries;
        Rect rect;
    } menu;

    // --- player ---
    ClipPlayer player;
    std::wstring playing_id;
    Canvas::Bitmap video;
    double volume = 1;
    bool muted = false;
    bool full_screen = false;
    WINDOWPLACEMENT before_full{sizeof(WINDOWPLACEMENT)};
    ULONGLONG controls_until = 0;

    // --- settings page ---
    bool settings_open = false;
    int page = 0;
    float page_scroll = 0, page_target = 0, page_most = 0;
    Rect page_area{};
    std::map<std::wstring, float> box_heights;
    struct Draft {
        int quality = 1;
        int resolution = 1080;
        bool desktop = true, mic = false, startup = false, notify = true, update = true, idle = false,
             games_on = true;
        int desktop_volume = 100, mic_volume = 80;
        std::wstring hotkey;
        std::vector<std::pair<std::string, bool>> games;
    } draft;
    bool listening = false;
    std::wstring hotkey_note;
    std::vector<std::pair<int, std::wstring>> displays;
    std::vector<detection::WindowInfo> windows;
    std::vector<audio::MicDeviceInfo> mics;
    std::wstring active_mic;
    bool mic_replaced = false;
    std::mutex level_mutex;
    std::map<std::wstring, int> levels;
    std::map<std::wstring, float> shown_levels;

    // --- rename dialog, toast, files ---
    std::wstring rename_id;  // empty: closed
    std::wstring rename_error;
    std::wstring toast_text;
    ULONGLONG toast_until = 0;
    struct FileJob {
        std::wstring path;
        std::wstring new_path;  // empty: delete
        int tries = 0;
    };
    std::vector<FileJob> jobs;
    std::vector<std::function<void()>> later;  // done from the message loop

    // window (window.cpp)
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT on_message(UINT msg, WPARAM wp, LPARAM lp);
    void start();
    void stop();
    void touch();
    void frame();
    void draw_all();
    void on_news();
    void read_look();
    void changed(WPARAM what = 0) const {
        if (notify_hwnd) PostMessageW(notify_hwnd, notify_msg, what, 0);
    }
    const ClipFile* find(const std::wstring& id) const;

    // input (window_input.cpp)
    const Item* item(const std::wstring& id) const;
    const Item* hit(float x, float y) const;
    void set_focus(const std::wstring& id, bool ring);
    void mouse_move(float x, float y);
    void mouse_down(float x, float y, bool twice);
    void mouse_up(float x, float y);
    void right_click(float x, float y);
    void wheel(float x, float y, float notches);
    bool key_down(WPARAM vk);
    bool hotkey_key(WPARAM vk);
    void typed(wchar_t ch);
    bool edit_key(EditField& e, WPARAM vk, bool ctrl, bool shift);
    void replace_selection(EditField& e, const std::wstring& with);
    void move_focus(int step);
    void click(const Item& i);
    void drag_slider(const Item& i, float x);
    float field_x(const Item& i, float x) const;
    void escape();
    void stop_listening();

    // parts everything is built from (window_parts.cpp)
    float anim(const std::wstring& id, float target, float speed = 14);
    bool hovered(const std::wstring& id) const { return hover == id; }
    void add(Item i);
    void ring(const std::wstring& id, const Rect& r, float radius);
    void label(const std::wstring& id, const std::wstring& s, const Rect& r, const TextStyle& st);
    enum class Look { kPrimary, kSecondary, kGhost };
    void button(const std::wstring& id, const std::wstring& text, const Rect& r, Look look,
                std::function<void()> act, bool enabled = true);
    void icon_button(const std::wstring& id, const std::wstring& name, const char* shape,
                     const Rect& r, std::function<void()> act, bool on = false,
                     Role role = Role::kButton);
    void toggle(const std::wstring& id, const std::wstring& name, const Rect& r, bool* value,
                std::function<void()> then = {});
    void slider(const std::wstring& id, const std::wstring& name, const Rect& r, double value,
                double low, double high, double step, std::function<void(double)> set,
                bool enabled = true, bool thumb = true);
    void field(const std::wstring& id, const std::wstring& name, const Rect& r,
               const std::wstring& hint, bool framed, Align align = Align::kLeft);
    void combo(const std::wstring& id, const std::wstring& name, const Rect& r,
               std::vector<std::wstring> options, int current, std::function<void(int)> pick,
               bool framed = true);
    void picker(const std::wstring& id, const std::wstring& name, const std::wstring& value,
                const Rect& r, std::function<void()> act, bool enabled = true);
    void scroll_bar(const std::wstring& id, const Rect& area, float scroll, float most);
    void blocker(const Rect& r);
    void draw_menu();
    void draw_toast();
    void open_menu(const std::wstring& owner, const std::wstring& kind, const Rect& anchor,
                   std::vector<MenuEntry> entries, float min_width = 180, bool at_point = false);
    void close_menu();
    void toast(const std::wstring& text);

    // library (window_library.cpp)
    void draw_library();
    void draw_bar();
    void draw_card(const ClipFile& clip, const Rect& r);
    void draw_empty(const Rect& area);
    void sort_clips();
    void card_menu(const std::wstring& id, const Rect& at, bool point);
    std::vector<MenuEntry> clip_actions(const std::wstring& id, bool play);
    void clip_action(const std::wstring& what, const std::wstring& id);
    void run_jobs();
    void open_rename(const std::wstring& id);
    void close_rename();
    void submit_rename();
    void draw_rename();
    void play(const std::wstring& id);
    void close_player();
    void draw_player();
    void draw_controls(const Rect& picture);
    void set_full_screen(bool on);
    void show_controls();

    // settings (window_settings.cpp)
    void open_settings();
    void close_settings();
    void save_settings();
    void store_settings();
    void load_draft();
    void select_page(int index);
    void list_sources();
    void list_mics();
    void source_menu();
    void mic_menu();
    std::vector<MenuEntry> source_entries();
    std::vector<MenuEntry> mic_entries();
    void listen_to_mics(bool on);
    void draw_settings();
    int number(const std::wstring& id, int fallback) const;
    void match_preset();

    // AccessHost
    HWND window() const override { return hwnd; }
    const std::vector<Item>& current_items() override;
    float dpi_scale() const override { return canvas.scale(); }
    std::wstring focused_id() const override { return focus; }
    void focus_item(const std::wstring& id) override;
    void press_item(const std::wstring& id) override;
    void set_item(const std::wstring& id, const std::wstring& text) override;
    void set_item(const std::wstring& id, double number) override;
};

std::wstring clip_title(const ClipFile& clip);
std::wstring clip_date(const ClipFile& clip);
std::wstring clip_size(uint64_t bytes);

}  // namespace cliplite::ui
