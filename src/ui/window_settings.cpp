// The settings page.

#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <filesystem>

#include "cliplite/hotkeys.h"
#include "cliplite/log.h"
#include "cliplite/util/win_utf8.h"
#include "window_impl.h"

namespace cliplite::ui {

using util::utf8_to_wide;
using util::wide_to_utf8;

namespace {

struct Preset {
    const char* name;
    int resolution, fps, bitrate;
};
constexpr Preset kPresets[] = {
    {"low", 720, 30, 6}, {"balanced", 1080, 60, 15}, {"high", 0, 60, 30}};
constexpr int kCustom = 3;
constexpr int kResolutions[] = {720, 1080, 1440, 2160, 0};
constexpr const wchar_t* kTabs[][2] = {{L"set-nav-recording", L"Recording"},
                                       {L"set-nav-audio", L"Audio"},
                                       {L"set-nav-capture", L"Capture"},
                                       {L"set-nav-general", L"General"}};

std::wstring shortened(const std::wstring& s) {
    return s.size() > 26 ? s.substr(0, 25) + L"\u2026" : s;
}

}  // namespace

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

int LibraryWindow::Impl::number(const std::wstring& id, int fallback) const {
    const auto e = edits.find(id);
    const int value = e == edits.end() ? 0 : _wtoi(e->second.text.c_str());
    return value ? value : fallback;
}

void LibraryWindow::Impl::load_draft() {
    if (!settings) return;
    const Settings& s = *settings;
    draft = {};
    draft.quality = kCustom;
    for (int i = 0; i < kCustom; ++i)
        if (s.general.quality_preset == kPresets[i].name) draft.quality = i;
    draft.resolution = s.recording.resolution;
    if (std::find(std::begin(kResolutions), std::end(kResolutions), draft.resolution) ==
        std::end(kResolutions))
        draft.resolution = 0;
    draft.desktop = s.audio.desktop_enabled;
    draft.mic = s.audio.mic_enabled;
    draft.desktop_volume = s.audio.desktop_volume;
    draft.mic_volume = s.audio.mic_volume;
    draft.startup = s.general.start_with_windows;
    draft.notify = s.general.notifications;
    draft.update = s.general.auto_update;
    draft.idle = s.general.capture_desktop_idle;
    draft.games_on = s.general.auto_capture;
    draft.hotkey = utf8_to_wide(s.hotkeys.save_clip);
    for (const auto& [exe, game] : s.games)
        if (!exe.empty()) draft.games.emplace_back(exe, game.auto_capture);
    if (!detected_exe.empty() && !s.games.count(detected_exe))
        draft.games.emplace_back(detected_exe, true);

    const auto set = [this](const wchar_t* id, int value, size_t most, bool preset) {
        EditField& e = edits[id];
        e.digits = true;
        e.most = most;
        e.set(std::to_wstring(value));
        e.changed = nullptr;
        if (preset) e.changed = [this] { match_preset(); };
    };
    set(L"s-replay", s.recording.replay_duration_sec, 4, false);
    set(L"s-fps", s.recording.fps, 3, true);
    set(L"s-bitrate", s.recording.bitrate_mbps, 3, true);
}

void LibraryWindow::Impl::match_preset() {
    draft.quality = kCustom;
    for (int i = 0; i < kCustom; ++i)
        if (draft.resolution == kPresets[i].resolution && number(L"s-fps", 0) == kPresets[i].fps &&
            number(L"s-bitrate", 0) == kPresets[i].bitrate)
            draft.quality = i;
}

void LibraryWindow::Impl::store_settings() {
    if (!settings->save(settings_path)) {
        CL_ERROR("Settings", "could not write " + settings_path);
        toast(L"The settings could not be written to the disk.");
    }
    changed();
}

void LibraryWindow::Impl::save_settings() {
    if (!settings) return close_settings();
    Settings& s = *settings;
    s.recording.replay_duration_sec = std::clamp(number(L"s-replay", 60), 5, 7200);
    s.recording.fps = std::clamp(number(L"s-fps", 60), 1, 240);
    s.recording.bitrate_mbps = std::clamp(number(L"s-bitrate", 15), 1, 200);
    s.recording.resolution = draft.resolution;
    s.audio.desktop_volume = draft.desktop_volume;
    s.audio.mic_volume = draft.mic_volume;
    s.audio.desktop_enabled = draft.desktop;
    s.audio.mic_enabled = draft.mic;
    s.general.start_with_windows = draft.startup;
    s.general.notifications = draft.notify;
    s.general.auto_update = draft.update;
    s.general.capture_desktop_idle = draft.idle;
    s.general.auto_capture = draft.games_on;
    s.general.quality_preset = draft.quality == kCustom ? "custom" : kPresets[draft.quality].name;
    // Empty means no hotkey; anything else must be a key we can register.
    const std::string key = wide_to_utf8(draft.hotkey);
    if (key.empty() || parse_hotkey(key)) s.hotkeys.save_clip = key;
    for (const auto& [exe, on] : draft.games) s.games[exe].auto_capture = on;
    close_settings();
    toast(L"Settings saved");  // a failure replaces it
    store_settings();
}

void LibraryWindow::Impl::open_settings() {
    if (!settings) return;
    close_menu();
    if (!rename_id.empty()) close_rename();
    load_draft();
    hotkey_note.clear();
    settings_open = true;
    select_page(0);
    set_focus(L"s-replay", false);
}

void LibraryWindow::Impl::close_settings() {
    close_menu();
    settings_open = false;
    set_focus(L"btn-settings", focus_ring);
}

void LibraryWindow::Impl::select_page(int index) {
    page = index;
    page_scroll = page_target = 0;
    if (page == 1) list_mics();
    if (page == 2) list_sources();
    touch();
}

// ---------------------------------------------------------------------------
// Sources and microphones; choosing one takes effect at once
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::list_sources() {
    displays = enumerate_displays();
    windows = detection::enum_visible_windows();
}

std::vector<MenuEntry> LibraryWindow::Impl::source_entries() {
    std::vector<MenuEntry> list;
    const auto& r = settings->recording;
    const bool window_mode = r.source_mode == "window";
    const auto head = [&list](const wchar_t* text) {
        MenuEntry e;
        e.label = text;
        list.push_back(std::move(e));
    };
    head(L"Whole display");
    for (const auto& [index, name] : displays) {
        MenuEntry e;
        e.id = L"src-display:" + std::to_wstring(index);
        e.label = name;
        e.checked = !window_mode && index == r.display_index;
        e.act = [this, at = index] {
            settings->recording.source_mode = "display";
            settings->recording.display_index = at;
            store_settings();
        };
        list.push_back(std::move(e));
    }
    head(L"One window");
    if (windows.empty()) head(L"No windows available.");
    for (size_t i = 0; i < windows.size(); ++i) {
        const auto& w = windows[i];
        const std::string title = wide_to_utf8(w.title);
        MenuEntry e;
        e.id = L"src-window:" + std::to_wstring(i);
        e.label = shortened(w.title);
        e.sub = utf8_to_wide(w.exe_name);
        e.checked = window_mode && w.exe_name == r.source_window_exe &&
                    (r.source_window_title.empty() || title == r.source_window_title);
        e.act = [this, exe = w.exe_name, title] {
            settings->recording.source_mode = "window";
            settings->recording.source_window_exe = exe;
            settings->recording.source_window_title = title;
            store_settings();
        };
        list.push_back(std::move(e));
    }
    return list;
}

void LibraryWindow::Impl::source_menu() {
    if (menu.owner == L"src-btn") return close_menu();
    list_sources();
    if (const Item* i = item(L"src-btn"))
        open_menu(L"src-btn", L"sources", i->rect, source_entries(), 250);
}

void LibraryWindow::Impl::list_mics() {
    mics = audio::enumerate_mics();
    // The one that is really in use, also while the chosen one is unplugged.
    const auto choice = audio::choose_mic(utf8_to_wide(settings->audio.mic_device));
    active_mic = choice.id;
    mic_replaced = choice.replaced && !choice.id.empty();
}

std::vector<MenuEntry> LibraryWindow::Impl::mic_entries() {
    std::vector<MenuEntry> list;
    MenuEntry head;
    head.label = mics.empty() ? L"No microphones found."
                              : L"Say something to see which one hears you";
    list.push_back(std::move(head));
    for (size_t i = 0; i < mics.size(); ++i) {
        MenuEntry e;
        e.id = L"mic:" + std::to_wstring(i);
        e.label = utf8_to_wide(mics[i].name);
        e.checked = mics[i].id == active_mic;
        e.meter = mics[i].id;
        e.keeps_open = true;
        e.act = [this, id = mics[i].id] {
            settings->audio.mic_device = wide_to_utf8(id);
            store_settings();
            list_mics();
            if (menu.kind == L"mics") menu.entries = mic_entries();
        };
        list.push_back(std::move(e));
    }
    return list;
}

void LibraryWindow::Impl::mic_menu() {
    if (menu.owner == L"mic-pick") return close_menu();
    list_mics();
    const Item* i = item(L"mic-pick");
    if (!i) return;
    open_menu(L"mic-pick", L"mics", i->rect, mic_entries(), 300);
    listen_to_mics(true);
}

void LibraryWindow::Impl::listen_to_mics(bool on) {
    mic_preview.reset();
    KillTimer(hwnd, kLevelTimer);
    shown_levels.clear();
    {
        std::lock_guard<std::mutex> lock(level_mutex);
        levels.clear();
    }
    if (!on) return;
    std::vector<std::wstring> ids;
    // Listening to a Bluetooth headset would ruin its sound just to draw a bar.
    for (const auto& d : mics)
        if (!d.bluetooth) ids.push_back(d.id);
    mic_preview = audio::MicPreview::start(ids, [this](const std::wstring& mic, int percent) {
        std::lock_guard<std::mutex> lock(level_mutex);
        levels[mic] = percent;
    });
    SetTimer(hwnd, kLevelTimer, 100, nullptr);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::draw_settings() {
    const float w = canvas.width(), h = canvas.height();
    const float head = 55, foot = 59, nav = w < 700 ? 122.f : 180.f;
    page_area = {nav, head, w - nav, h - head - foot};
    const float side = w < 700 ? 16.f : 28.f;
    const float left = nav + side;
    const float width = std::min(620.f, page_area.w - 2 * side);

    if (motion && std::fabs(page_target - page_scroll) > .5f) {
        page_scroll += (page_target - page_scroll) * (1 - std::exp(-20 * dt));
        animating = true;
    } else {
        page_scroll = page_target;
    }
    const Rect whole = clip_now;
    canvas.clip(page_area);
    clip_now = page_area;
    float y = head + 24 - page_scroll;

    // A box of rows: its height is only known afterwards, so the last frame's is used.
    int box_number = 0;
    float box_top = 0;
    const auto begin_box = [&] {
        box_top = y;
        const std::wstring key = L"box" + std::to_wstring(page * 10 + box_number);
        const Rect box{left, y, width, box_heights[key]};
        canvas.fill(box, 12, rgb(0xFFFFFF, .035f));
        canvas.stroke(box, 12, c.line);
    };
    const auto end_box = [&] {
        const std::wstring key = L"box" + std::to_wstring(page * 10 + box_number++);
        if (std::fabs(box_heights[key] - (y - box_top)) > .5f) {
            box_heights[key] = y - box_top;
            dirty = true;  // once more, with the right height
        }
        y += 14;
    };
    // Draws the words of a row and returns the room for its control.
    const auto row = [&](const std::wstring& name, const std::wstring& note, float control,
                         const std::wstring& note_id = {}) {
        if (y > box_top + 1) canvas.fill({left + 16, y, width - 32, 1}, 0, c.line);
        const float words = width - 32 - control - 16;
        TextStyle fine{12, 400, c.muted};
        fine.wrap = true;
        const float note_h = note.empty() ? 0 : canvas.measure(note, fine, words).height;
        const float height = note.empty() ? 52.f : std::max(52.f, 20 + note_h + 22);
        const float top = y + (height - 20 - note_h) / 2;
        canvas.text(name, {left + 16, top, words, 20}, {14, 400, c.text});
        if (!note.empty()) label(note_id, note, {left + 16, top + 20, words, note_h + 2}, fine);
        const Rect room{left + width - 16 - control, y, control, height};
        y += height;
        return room;
    };
    const auto switch_row = [&](const wchar_t* id, const std::wstring& name,
                                const std::wstring& note, bool* value) {
        const Rect r = row(name, note, 42);
        toggle(id, name, {left, r.y, width - 16, r.h}, value);
    };
    const auto heading = [&](const wchar_t* text) {
        canvas.text(text, {left, y, width, 28}, {18, 600, c.text});
        y += 42;
    };
    const auto middle = [](const Rect& r, float height) {
        return Rect{r.x, r.y + (r.h - height) / 2, r.w, height};
    };
    const auto note = [&](const wchar_t* id, const std::wstring& text) {
        if (text.empty()) return;
        TextStyle fine{13, 400, c.muted};
        fine.wrap = true;
        const float height = canvas.measure(text, fine, width - 4).height + 2;
        label(id, text, {left + 2, y, width - 4, height}, fine);
        y += height + 10;
    };
    const auto unit_field = [&](const wchar_t* id, const std::wstring& name,
                                const std::wstring& hint, const wchar_t* unit) {
        const Rect r = middle(row(name, hint, 150), 34);
        const float unit_w = *unit ? canvas.measure(unit, {13}).width + 10 : 0;
        field(id, name, {r.x + (*unit ? 150 - 80 - unit_w : 70), r.y, 80, r.h}, L"", true);
        canvas.text(unit, {r.right() - unit_w + 10, r.y, unit_w, r.h}, {13, 400, c.muted});
    };
    const auto volume_row = [&](const wchar_t* id, int* value, bool enabled) {
        const Rect r = middle(row(L"Volume in clips", L"", 230), 24);
        slider(id, L"Volume in clips", {r.x, r.y, 176, r.h}, *value, 0, 200, 5,
               [value](double to) { *value = static_cast<int>(std::lround(to)); }, enabled);
        items.back().value = std::to_wstring(*value) + L"%";
        Color ink = c.muted;
        ink.a = enabled ? 1.f : .42f;
        canvas.text(items.back().value, {r.right() - 46, r.y, 46, r.h},
                    {13, 400, ink, Align::kRight});
    };

    if (page == 0) {
        heading(L"Recording");
        begin_box();
        unit_field(L"s-replay", L"Replay length", L"How much of the past a clip keeps", L"seconds");
        canvas.fill({left + 16, y, width - 32, 1}, 0, c.line);
        static constexpr std::pair<int, const wchar_t*> lengths[] = {
            {30, L"30 s"}, {60, L"1 min"}, {120, L"2 min"}, {300, L"5 min"}, {600, L"10 min"}};
        float x = left + 16;
        for (const auto& [seconds, name] : lengths) {
            const std::wstring id = L"replay-" + std::to_wstring(seconds);
            const Rect chip{x, y + 11, canvas.measure(name, {13}).width + 26, 30};
            x += chip.w + 8;
            const bool on = number(L"s-replay", 0) == seconds;
            const float over = anim(L"h:" + id, hovered(id) ? 1.f : 0.f, 18);
            canvas.fill(chip, 15, on ? rgb(0xC4DFF7, .16f) : rgb(0xFFFFFF, .045f + .045f * over));
            canvas.stroke(chip, 15, on ? c.accent : mix(c.line, c.line_strong, over));
            canvas.text(name, chip, {13, 400, on ? c.accent : c.text, Align::kCenter});
            ring(id, chip, 15);
            Item i;
            i.id = id;
            i.name = name;
            i.role = Role::kToggle;
            i.on = on;
            i.rect = chip;
            i.click = [this, value = seconds] { edits[L"s-replay"].set(std::to_wstring(value)); };
            add(std::move(i));
        }
        y += 52;
        end_box();

        begin_box();
        combo(L"s-quality", L"Quality", middle(row(L"Quality", L"", 170), 34),
              {L"Small files", L"Balanced", L"Sharpest", L"Custom"}, draft.quality,
              [this](int pick) {
                  draft.quality = pick;
                  if (pick == kCustom) return;
                  draft.resolution = kPresets[pick].resolution;
                  edits[L"s-fps"].set(std::to_wstring(kPresets[pick].fps));
                  edits[L"s-bitrate"].set(std::to_wstring(kPresets[pick].bitrate));
              });
        int at = 0;
        while (at < 4 && kResolutions[at] != draft.resolution) ++at;
        combo(L"s-resolution", L"Resolution", middle(row(L"Resolution", L"", 170), 34),
              {L"720p", L"1080p", L"1440p", L"4K", L"Same as screen"}, at, [this](int pick) {
                  draft.resolution = kResolutions[pick];
                  match_preset();
              });
        unit_field(L"s-fps", L"Frames per second", L"", L"");
        unit_field(L"s-bitrate", L"Bitrate", L"", L"Mbps");
        end_box();
        const double mb = number(L"s-replay", 0) * (number(L"s-bitrate", 0) + .2) / 8;
        wchar_t size[32];
        swprintf_s(size, mb >= 1000 ? L"%.1f GB" : L"%.0f MB", mb >= 1000 ? mb / 1024 : mb);
        note(L"s-estimate", std::wstring(L"A clip takes up to ") + size +
                                L". While recording, ClipLite keeps the same amount on your disk, "
                                L"not in memory.");
    } else if (page == 1) {
        heading(L"Audio");
        begin_box();
        switch_row(L"s-desktop", L"Desktop sound", L"Everything you hear", &draft.desktop);
        volume_row(L"s-desktop-volume", &draft.desktop_volume, draft.desktop);
        end_box();
        begin_box();
        switch_row(L"s-mic", L"Microphone", L"Your voice", &draft.mic);
        std::wstring device = mics.empty() ? L"No microphones found" : L"Current microphone";
        for (const auto& m : mics)
            if (m.id == active_mic) device = utf8_to_wide(m.name);
        picker(L"mic-pick", L"Choose microphone", device,
               middle(row(L"Device", L"", std::min(300.f, width * .55f)), 34),
               [this] { mic_menu(); }, draft.mic);
        volume_row(L"s-mic-volume", &draft.mic_volume, draft.mic);
        end_box();
        note(L"mic-note", mic_replaced ? L"The microphone you chose is not connected. This one is "
                                         L"used until it is back."
                                       : L"");
    } else if (page == 2) {
        const auto& r = settings->recording;
        std::wstring name = L"Display", about;
        if (r.source_mode == "window") {
            name = shortened(utf8_to_wide(r.source_window_title.empty() ? r.source_window_exe
                                                                        : r.source_window_title));
            about = L"The area of this window, with anything in front of it. Waits while it is "
                    L"closed or minimized.";
        } else {
            about = L"Display " + std::to_wstring(r.display_index + 1);
            for (const auto& [index, text] : displays) {
                if (index != r.display_index) continue;
                about = text;
                name = trimmed(text.substr(0, text.find(L'\u00B7')));
            }
            about = L"Everything on " + about;
        }
        heading(L"Capture");
        begin_box();
        picker(L"src-btn", L"Capture source", name,
               middle(row(L"Source", about, std::min(240.f, width * .45f),
                          L"capture-source-summary"),
                      34),
               [this] { source_menu(); });
        end_box();
        begin_box();
        switch_row(L"s-idlecap", L"Record all the time", L"Off: only while a game is running",
                   &draft.idle);
        switch_row(L"s-gamesmaster", L"Record games automatically", L"", &draft.games_on);
        end_box();
        canvas.text(L"Games", {left, y + 4, width, 24}, {14, 600, c.text});
        y += 36;
        begin_box();
        for (size_t i = 0; i < draft.games.size(); ++i)
            switch_row((L"s-game-" + std::to_wstring(i)).c_str(), utf8_to_wide(draft.games[i].first),
                       L"", &draft.games[i].second);
        if (draft.games.empty()) {
            canvas.text(L"Games appear here after you have played them once.",
                        {left + 16, y, width - 32, 52}, {13, 400, c.muted});
            y += 52;
        }
        end_box();
    } else {
        heading(L"General");
        begin_box();
        const Rect key = middle(
            row(L"Save clip hotkey",
                hotkey_note.empty() ? L"Works in every game and program" : hotkey_note, 170,
                L"hotkey-note"),
            34);
        const std::wstring id = L"s-hotkey";
        const std::wstring shown = listening              ? L"Press a key\u2026"
                                   : draft.hotkey.empty() ? L"(none)"
                                                          : draft.hotkey;
        canvas.fill(key, 8, listening ? rgb(0xC4DFF7, .1f) : rgb(0x1B1D22));
        canvas.stroke(key, 8, listening ? c.accent
                                        : mix(c.line, c.line_strong, hovered(id) ? 1.f : 0.f));
        canvas.text(shown, key, {13, 600, listening ? c.accent : c.text, Align::kCenter});
        Item i;
        i.id = id;
        i.name = L"Save clip hotkey";
        i.help = i.value = shown;
        i.rect = key;
        i.click = [this] { set_focus(L"s-hotkey", focus_ring); };
        add(std::move(i));
        switch_row(L"s-startup", L"Start with Windows", L"", &draft.startup);
        switch_row(L"s-notify", L"Notifications", L"", &draft.notify);
        switch_row(L"s-update", L"Update automatically", L"From GitHub, never during a game",
                   &draft.update);
        end_box();
        begin_box();
        button(L"open-folder", L"Open folder",
               middle(row(L"Clip folder", clip_dir, 110, L"clip-folder"), 34), Look::kSecondary,
               [this] {
                   std::error_code ec;
                   std::filesystem::create_directories(clip_dir, ec);
                   ShellExecuteW(hwnd, L"open", clip_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
               });
        end_box();
    }
    canvas.unclip();
    page_most = std::max(0.f, y + page_scroll + 10 - page_area.bottom());
    page_target = std::clamp(page_target, 0.f, page_most);
    if (const Item* i = item(reveal); i && i->visible.y == page_area.y) {
        if (i->rect.y < page_area.y + 10) page_target -= page_area.y + 10 - i->rect.y;
        if (i->rect.bottom() > page_area.bottom() - 10)
            page_target += i->rect.bottom() - page_area.bottom() + 10;
        page_target = std::clamp(page_target, 0.f, page_most);
        animating = true;
    }
    reveal.clear();
    scroll_bar(L"page-bar", page_area, page_scroll, page_most);
    clip_now = whole;

    // Head, categories and foot
    canvas.fill({0, head - 1, w, 1}, 0, c.line);
    canvas.fill({nav - 1, head, 1, h - head - foot}, 0, c.line);
    canvas.fill({0, h - foot, w, 1}, 0, c.line);
    label(L"settings-title", L"Settings", {20, 0, 200, head}, {16, 600, c.text});
    icon_button(L"set-close", L"Close settings", "M6 6 18 18 M6 18 18 6",
                {w - 46, head / 2 - 16, 32, 32}, [this] { close_settings(); });
    for (int n = 0; n < 4; ++n) {
        const std::wstring id = kTabs[n][0];
        const Rect tab{10, head + 14 + static_cast<float>(n) * 38, nav - 21, 35};
        const float lit = anim(L"h:" + id, page == n ? 1.f : hovered(id) ? .5f : 0.f, 18);
        canvas.fill(tab, 8, rgb(0xFFFFFF, .09f * lit));
        canvas.text(kTabs[n][1], {tab.x + 12, tab.y, tab.w - 16, tab.h},
                    {13, page == n ? 600 : 400, mix(c.muted, c.text, lit)});
        ring(id, tab, 8);
        Item i;
        i.id = id;
        i.name = kTabs[n][1];
        i.role = Role::kTab;
        i.rect = tab;
        i.on = page == n;
        i.click = [this, n] { select_page(n); };
        add(std::move(i));
    }
    const float by = h - foot + 13;
    button(L"set-cancel", L"Cancel", {w - 20 - 122 - 8 - 78, by, 78, 34}, Look::kSecondary,
           [this] { close_settings(); });
    button(L"set-save", L"Save settings", {w - 20 - 122, by, 122, 34}, Look::kPrimary,
           [this] { save_settings(); });
}

}  // namespace cliplite::ui
