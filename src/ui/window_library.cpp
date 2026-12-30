// The library, the player and what can be done with a clip.

#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>

#include "cliplite/log.h"
#include "cliplite/util/win_utf8.h"
#include "window_impl.h"

namespace cliplite::ui {

using util::utf8_to_wide;
using util::wide_to_utf8;

namespace {

constexpr int kFileTries = 30;  // 100 ms apart: a player lets go of a file late
constexpr int kNewPicturesPerFrame = 3;

constexpr char kSearch[] = "M16.5 16.5 20.5 20.5";
constexpr char kGrid[] = "M3 3H10V10H3Z M14 3H21V10H14Z M3 14H10V21H3Z M14 14H21V21H14Z";
constexpr char kList[] = "M9 5H21 M9 12H21 M9 19H21 M3 5H5 M3 12H5 M3 19H5";
constexpr char kGear[] = "m9 3-1 3-3 1-2 5 2 5 3 1 1 3h6l1-3 3-1 2-5-2-5-3-1-1-3Z";
constexpr char kPlay[] = "M8 5.5V18.5L19 12Z";
constexpr char kPause[] = "M7 5H10V19H7Z M14 5H17V19H14Z";
constexpr char kClose[] = "M6 6 18 18 M6 18 18 6";
constexpr char kSpeaker[] = "M4 9.5V14.5H7.5L12 18.5V5.5L7.5 9.5Z M15.5 9.5V14.5 M18.5 7V17";
constexpr char kSilent[] = "M4 9.5V14.5H7.5L12 18.5V5.5L7.5 9.5Z M15.5 9.5 20.5 14.5 M15.5 14.5 20.5 9.5";
constexpr char kFull[] = "M4 9V4H9 M15 4H20V9 M20 15V20H15 M9 20H4V15";
constexpr char kSmall[] = "M9 4V9H4 M20 9H15V4 M15 20V15H20 M4 15H9V20";

std::wstring date_text(const SYSTEMTIME& t, const wchar_t* format) {
    wchar_t buf[80]{};
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &t, format, buf, 80, nullptr);
    return buf;
}

std::wstring length_text(int seconds) {
    if (seconds >= 120 && seconds % 60 == 0) return std::to_wstring(seconds / 60) + L" minutes";
    return seconds == 60 ? L"minute" : std::to_wstring(seconds) + L" seconds";
}

int compare(const std::wstring& a, const std::wstring& b) {
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS,
                           a.c_str(), -1, b.c_str(), -1, nullptr, nullptr, 0) - CSTR_EQUAL;
}

std::wstring clock_text(double seconds) {
    const int total = static_cast<int>(std::max(seconds, 0.0));
    wchar_t buf[24];
    if (total >= 3600)
        swprintf_s(buf, L"%d:%02d:%02d", total / 3600, total / 60 % 60, total % 60);
    else
        swprintf_s(buf, L"%d:%02d", total / 60, total % 60);
    return buf;
}

}  // namespace

std::wstring clip_title(const ClipFile& clip) {
    // Clips without a game carry the app's own name.
    if (clip.game == "ClipLite") return L"Desktop";
    return clip.game.empty() ? clip.id : utf8_to_wide(clip.game);
}

// "Today 14:05", "Yesterday 21:30", "Mon 18:00", "Aug 22, 10:00"
std::wstring clip_date(const ClipFile& clip) {
    if (clip.time_ms <= 0) return utf8_to_wide(clip.date);
    const time_t then = static_cast<time_t>(clip.time_ms / 1000);
    const time_t now = std::time(nullptr);
    std::tm a{}, b{};
    localtime_s(&a, &then);
    localtime_s(&b, &now);
    SYSTEMTIME t{};
    t.wYear = static_cast<WORD>(a.tm_year + 1900);
    t.wMonth = static_cast<WORD>(a.tm_mon + 1);
    t.wDay = static_cast<WORD>(a.tm_mday);
    t.wDayOfWeek = static_cast<WORD>(a.tm_wday);
    t.wHour = static_cast<WORD>(a.tm_hour);
    t.wMinute = static_cast<WORD>(a.tm_min);
    wchar_t clock[40]{};
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, nullptr, clock, 40);
    std::tm day_a = a, day_b = b;
    for (std::tm* d : {&day_a, &day_b}) {
        d->tm_hour = 12;  // noon: no day is shorter because of summer time
        d->tm_min = d->tm_sec = 0;
        d->tm_isdst = -1;
    }
    const long days = std::lround(std::difftime(std::mktime(&day_b), std::mktime(&day_a)) / 86400);
    if (days == 0) return std::wstring(L"Today ") + clock;
    if (days == 1) return std::wstring(L"Yesterday ") + clock;
    if (days > 1 && days < 7) return date_text(t, L"ddd") + L" " + clock;
    return date_text(t, a.tm_year == b.tm_year ? L"MMM d" : L"MMM d, yyyy") + L", " + clock;
}

std::wstring clip_size(uint64_t bytes) {
    static const wchar_t* const units[] = {L"KB", L"MB", L"GB", L"TB"};
    double value = static_cast<double>(bytes) / 1024;
    int unit = 0;
    while (value >= 1024 && unit < 3) {
        value /= 1024;
        ++unit;
    }
    wchar_t buf[40];
    swprintf_s(buf, value >= 100 || unit == 0 ? L"%.0f %s" : L"%.1f %s", value, units[unit]);
    return buf;
}

void LibraryWindow::Impl::sort_clips() {
    const std::wstring& all = edits[L"search"].text;
    const size_t from = all.find_first_not_of(L' ');
    const std::wstring q =
        from == std::wstring::npos ? L"" : all.substr(from, all.find_last_not_of(L' ') - from + 1);
    visible.clear();
    for (const auto& clip : clips) {
        const std::wstring words = clip_title(clip) + L" " + clip.id;
        if (q.empty() ||
            FindStringOrdinal(FIND_FROMSTART, words.c_str(), -1, q.c_str(), -1, TRUE) >= 0)
            visible.push_back(&clip);
    }
    if (sort == 1) std::reverse(visible.begin(), visible.end());
    if (sort == 2) {
        std::stable_sort(visible.begin(), visible.end(), [](const ClipFile* a, const ClipFile* b) {
            const int by_title = compare(clip_title(*a), clip_title(*b));
            return by_title != 0 ? by_title < 0 : compare(a->id, b->id) < 0;
        });
    }
    touch();
}

// ---------------------------------------------------------------------------
// Library
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::draw_library() {
    const float w = canvas.width(), h = canvas.height();
    const bool narrow = w < 860;
    const float side = narrow ? 14.f : 20.f;
    const float top = narrow ? 126.f : 90.f;
    grid_area = {0, top - 20, w, h - top + 20};
    const Rect area{side, top, w - 2 * side, h - top};

    if (visible.empty()) {
        grid_most = grid_scroll = grid_target = 0;
        draw_empty(area);
        draw_bar();
        return;
    }
    const float gap_x = 20, gap_y = list_view ? 0.f : 26.f;
    columns = list_view ? 1 : std::max(1, static_cast<int>((area.w + gap_x) / (270 + gap_x)));
    const float card_w = (area.w - gap_x * (columns - 1)) / columns;
    const float card_h = list_view ? 93.f : std::round(card_w * 9 / 16) + 54;
    const int rows = (static_cast<int>(visible.size()) + columns - 1) / columns;
    const float content = top + rows * (card_h + gap_y) - gap_y + 24;
    grid_most = std::max(0.f, content - h);
    grid_target = std::clamp(grid_target, 0.f, grid_most);

    if (reveal.rfind(L"card:", 0) == 0 || reveal.rfind(L"more:", 0) == 0) {
        for (size_t n = 0; n < visible.size(); ++n) {
            if (visible[n]->id != reveal.substr(5)) continue;
            const float y = static_cast<float>(static_cast<int>(n) / columns) * (card_h + gap_y);
            if (y < grid_target) grid_target = std::max(0.f, y - 6);
            if (y + card_h > grid_target + h - top - 16)
                grid_target = std::min(grid_most, y + card_h - (h - top) + 24);
        }
    }
    reveal.clear();
    if (motion && std::fabs(grid_target - grid_scroll) > .5f) {
        grid_scroll += (grid_target - grid_scroll) * (1 - std::exp(-20 * dt));
        animating = true;
    } else {
        grid_scroll = grid_target;
    }

    for (size_t n = 0; n < visible.size(); ++n) {
        const int row = static_cast<int>(n) / columns, column = static_cast<int>(n) % columns;
        draw_card(*visible[n], {side + column * (card_w + gap_x),
                                top + row * (card_h + gap_y) - grid_scroll, card_w, card_h});
    }
    draw_bar();
    scroll_bar(L"grid-bar", grid_area, grid_scroll, grid_most);
}

void LibraryWindow::Impl::draw_card(const ClipFile& clip, const Rect& r) {
    const std::wstring id = L"card:" + clip.id;
    const std::wstring more = L"more:" + clip.id;
    const Rect thumb = list_view ? Rect{r.x, r.y + 10, 128, 72}
                                 : Rect{r.x, r.y, r.w, std::round(r.w * 9 / 16)};
    const Rect dots = list_view ? Rect{r.right() - 34, r.y + 31, 30, 30}
                                : Rect{r.right() - 30, thumb.bottom() + 9, 30, 30};
    const std::wstring title = clip_title(clip);

    if (r.bottom() > 0 && r.y < canvas.height()) {
        const bool lit = hovered(id) || hovered(more) || menu.owner == id || menu.owner == more ||
                         (focus_ring && (focus == id || focus == more));
        const float over = anim(L"c:" + clip.id, lit ? 1.f : 0.f, 12);
        const float radius = list_view ? 8.f : 12.f;
        canvas.fill(thumb, radius, c.panel);
        if (!clip.picture.empty()) {
            auto found = pictures.find(clip.picture);
            if (found == pictures.end()) {
                if (new_pictures < kNewPicturesPerFrame) {
                    ++new_pictures;
                    found = pictures.emplace(clip.picture,
                                             std::pair{canvas.load(clip.picture), frame_number}).first;
                } else {
                    animating = true;  // with the next frame
                }
            }
            if (found != pictures.end()) {
                found->second.second = frame_number;
                canvas.image(found->second.first.Get(), thumb, radius, 1 + .03f * over);
            }
        } else {
            canvas.icon(kPlay, {thumb.x + thumb.w / 2 - 17, thumb.y + thumb.h / 2 - 17, 34, 34},
                        rgb(0xB8BCC5, .5f), 0, true);
        }
        canvas.rim(thumb, radius, .3f);
        if (over > .01f) {
            const float size = (list_view ? 32.f : 48.f) * (.88f + .12f * over);
            const float cx = thumb.x + thumb.w / 2, cy = thumb.y + thumb.h / 2;
            canvas.circle(cx, cy, size / 2, rgb(0x141518, .6f * over));
            canvas.ring({cx - size / 2, cy - size / 2, size, size}, rgb(0xFFFFFF, .4f * over), 1);
            const float mark = size * .42f;
            canvas.icon(kPlay, {cx - mark / 2, cy - mark / 2, mark, mark}, rgb(0xFFFFFF, over), 1.2f,
                        true);
        }
        const TextStyle badge{12, 600, c.text, Align::kCenter};
        const float width = canvas.measure(clip.dur, badge).width + 14;
        if (!list_view || !lit) {
            const Rect tag{thumb.right() - width - (list_view ? 5 : 8),
                           thumb.bottom() - 21 - (list_view ? 5 : 8), width, 21};
            canvas.fill(tag, 6, rgb(0, .72f));
            canvas.text(clip.dur, tag, badge);
        }
        const float x = list_view ? thumb.right() + 16 : r.x + 2;
        const float y = list_view ? r.y + 26 : thumb.bottom() + 10;
        const float room = (list_view ? r.right() - 40 : r.right() - 34) - x;
        canvas.text(title, {x, y, room, 20}, {14, 600, c.text});
        canvas.text(clip_date(clip) + L" \u00B7 " + clip_size(clip.size), {x, y + 21, room, 18},
                    {12, 400, c.muted});
        if (list_view) canvas.fill({r.x, r.bottom() - 1, r.w, 1}, 0, c.line);
        if (over > .01f) {
            const float on = hovered(more) || menu.owner == more ? 1.f : 0.f;
            if (on > 0) canvas.fill(dots, 8, rgb(0xFFFFFF, .09f));
            Color ink = on > 0 ? c.text : c.muted;
            ink.a = over;
            for (int d = -1; d <= 1; ++d)
                canvas.circle(dots.x + 15 + d * 5.f, dots.y + 15, 1.5f, ink);
        }
        ring(id, thumb, radius);
        ring(more, dots, 8);
    }

    // Below the command bar a card can't be clicked.
    const Rect whole = clip_now;
    clip_now = grid_area;
    Item card;
    card.id = id;
    card.name = L"Play " + title + L", " + clip.dur;
    card.help = clip.id;
    card.rect = r;
    card.click = [this, clip_id = clip.id] { play(clip_id); };
    add(std::move(card));
    Item actions;
    actions.id = more;
    actions.name = L"Actions for " + title;
    actions.help = clip.id;
    actions.rect = dots;
    actions.click = [this, clip_id = clip.id, dots] { card_menu(clip_id, dots, false); };
    add(std::move(actions));
    clip_now = whole;
}

void LibraryWindow::Impl::draw_empty(const Rect& area) {
    std::wstring title = L"No clips yet", words;
    const int seconds = settings ? settings->recording.replay_duration_sec : 60;
    if (!clips_loaded) {
        title = L"Looking for clips\u2026";
    } else if (!clips.empty()) {
        title = L"No matches";
        words = L"Try a different search.";
    } else if (!status.hotkey.empty() && status.hotkey_problem.empty()) {
        words = L"Something good happened? Press " + status.hotkey + L" and the last " +
                length_text(seconds) + L" land here.";
    } else {
        words = L"Choose Clip Now to save the last " + length_text(seconds) + L".";
    }
    const float y = area.y + std::max(60.f, area.h / 2 - 90);
    const float cx = canvas.width() / 2;
    canvas.stroke({cx - 17, y, 34, 30}, 8, c.muted, 1.8f);
    canvas.icon(kPlay, {cx - 8, y + 7, 16, 16}, c.muted, 2);
    label(L"empty-title", title, {area.x, y + 44, area.w, 28}, {18, 600, c.text, Align::kCenter});
    label(L"empty-sub", words, {area.x, y + 76, area.w, 24}, {14, 400, c.muted, Align::kCenter});
}

void LibraryWindow::Impl::draw_bar() {
    const float w = canvas.width();
    const bool narrow = w < 860, medium = w < 1080;
    const Rect bar = narrow ? Rect{10, 10, w - 20, 100} : Rect{16, 12, w - 32, 56};
    // Cards vanish into the background behind the bar instead of beside it.
    canvas.fill_down({0, 0, w, bar.y + bar.h / 2}, 0, c.bg, rgb(0x141518, .85f));
    canvas.glass(bar, 18, rgb(0x3E414A, .62f), rgb(0x22242A, .72f),
                 transparency && grid_scroll > 1);
    canvas.rim(bar, 18, .5f);
    blocker(bar);

    const float mid = narrow ? bar.y + 30 : bar.y + 28;
    float x = bar.right() - (narrow ? 11.f : 12.f);
    x -= 32;
    icon_button(L"btn-settings", L"Settings", kGear, {x, mid - 16, 32, 32},
                [this] { open_settings(); });
    canvas.ring({x + 13.5f, mid - 2.5f, 5, 5}, c.muted, 1.4f);

    // Clip Now
    const bool key = !status.hotkey.empty() && status.hotkey_problem.empty();
    const TextStyle strong{13, 600, c.ink};
    const TextStyle fine{11, 400, rgb(0x4F5560), Align::kCenter};
    const float key_w = key ? canvas.measure(status.hotkey, fine).width + 10 : 0;
    const float clip_w = 13 + 6 + 9 + canvas.measure(L"Clip Now", strong).width +
                         (key ? key_w + 8 : 0) + 13;
    x -= 12 + clip_w;
    {
        const std::wstring id = L"btn-clipnow";
        const Rect r{x, mid - 17, clip_w, 34};
        const bool enabled = status.recording;
        const float over = anim(L"h:" + id, enabled && hovered(id) ? 1.f : 0.f, 18);
        Color base = pressed == id && hovered(id) ? rgb(0xCDD2DC)
                                                  : mix(rgb(0xE9ECF1), rgb(0xFFFFFF), over);
        base.a = enabled ? 1 : .42f;
        canvas.fill(r, 9, base);
        canvas.circle(r.x + 16, mid, 3, rgb(0xD44756));
        canvas.text(L"Clip Now", {r.x + 28, r.y, r.w - 28, r.h}, strong);
        if (key) {
            const Rect cap{r.right() - 13 - key_w, mid - 9, key_w, 18};
            canvas.stroke(cap, 4, rgb(0x141518, .2f));
            canvas.text(status.hotkey, cap, fine);
        }
        ring(id, r, 9);
        Item i;
        i.id = id;
        i.name = L"Clip Now";
        i.help = enabled ? L"Save the latest replay" : status.text;
        i.rect = r;
        i.enabled = enabled;
        i.click = [this] {
            if (clip_request) clip_request();
        };
        add(std::move(i));
    }

    // Recorder status
    const Color tone = status.recording ? c.text : status.problem ? c.warn : c.muted;
    const TextStyle say{13, 400, tone};
    const float status_w = std::min(canvas.measure(status.text, say).width, narrow ? 230.f : 190.f);
    x -= 12 + status_w;
    label(L"status-text", status.text, {x, mid - 11, status_w, 22}, say);
    x -= 15;
    if (status.recording) {
        canvas.circle(x + 3.5f, mid, 7.5f, rgb(0xFF626D, .18f));
        canvas.circle(x + 3.5f, mid, 3.5f, rgb(0xFF626D));
    } else {
        canvas.circle(x + 3.5f, mid, 3.5f, status.problem ? c.warn : rgb(0x8C929C));
    }
    if (!narrow) {
        x -= 22;
        canvas.fill({x, mid - 18, 1, 36}, 0, c.line);
    }

    // Title
    const float left = bar.x + (narrow ? 16.f : 20.f);
    const TextStyle heading{20, 600, c.text};
    const float title_w = canvas.measure(L"Library", heading).width;
    label(L"library-title", L"Library", {left, mid - 15, title_w, 30}, heading);
    const float actions = x;

    // Search, order and layout
    const float row = narrow ? bar.y + 72 : mid;
    float right = narrow ? bar.right() - 11 : actions - 18;
    right -= 30;
    const auto layout = [this](bool list) {
        return [this, list] {
            list_view = list;
            grid_scroll = grid_target = 0;
        };
    };
    icon_button(L"view-list", L"List view", kList, {right, row - 15, 30, 30}, layout(true),
                list_view, Role::kToggle);
    right -= 32;
    icon_button(L"view-grid", L"Grid view", kGrid, {right, row - 15, 30, 30}, layout(false),
                !list_view, Role::kToggle);
    const std::vector<std::wstring> orders = {L"Newest first", L"Oldest first", L"Name"};
    right -= 9 + 116;
    combo(L"library-sort", L"Sort clips", {right, row - 16, 116, 32}, orders, sort,
          [this](int pick) {
              sort = pick;
              grid_scroll = grid_target = 0;
              sort_clips();
          },
          false);
    const float search_w = narrow ? right - 9 - left : medium ? 180.f : 220.f;
    right -= 9 + search_w;
    const Rect box{right, row - 16, search_w, 32};
    canvas.fill(box, 8, rgb(0xFFFFFF, .035f));
    canvas.stroke(box, 8, focus == L"search" ? c.accent : c.line, focus == L"search" ? 1.5f : 1);
    canvas.ring({box.x + 13, box.y + 9, 10, 10}, c.muted, 1.3f);
    canvas.icon(kSearch, {box.x + 9, box.y + 5, 18, 18}, c.muted, 1.8f);
    const bool some = !edits[L"search"].text.empty();
    field(L"search", L"Search clips", {box.x + 33, box.y, box.w - (some ? 62 : 43), box.h},
          L"Search clips", false);
    if (some) {
        icon_button(L"search-clear", L"Clear search", kClose,
                    {box.right() - 28, box.y + 4, 24, 24}, [this] {
                        edits[L"search"].set(L"");
                        edits[L"search"].changed();
                    });
    }

    if (!medium) {
        const TextStyle quiet{13, 400, c.muted};
        std::wstring count = std::to_wstring(clips.size()) + (clips.size() == 1 ? L" clip" : L" clips");
        if (!clips_loaded) count = L"Loading clips\u2026";
        else if (visible.size() != clips.size())
            count = std::to_wstring(visible.size()) + L" of " + count;
        uint64_t bytes = 0;
        for (const auto& clip : clips) bytes += clip.size;
        const std::wstring words = clips.empty() ? count : count + L"  \u00B7  " + clip_size(bytes);
        const float from = left + title_w + 12;
        label(L"library-count", words, {from, mid - 10, right - 12 - from, 24}, quiet);
    }
}

// ---------------------------------------------------------------------------
// Clip actions
// ---------------------------------------------------------------------------

std::vector<MenuEntry> LibraryWindow::Impl::clip_actions(const std::wstring& id, bool with_play) {
    std::vector<MenuEntry> list;
    const auto entry = [&](const wchar_t* what, const wchar_t* text, bool danger = false) {
        MenuEntry e;
        e.id = std::wstring(L"act-") + what;
        e.label = text;
        e.danger = danger;
        e.act = [this, name = std::wstring(what), id] { clip_action(name, id); };
        list.push_back(std::move(e));
    };
    if (with_play) entry(L"play", L"Play");
    entry(L"copy", L"Copy file");
    entry(L"rename", L"Rename");
    entry(L"open", L"Show in folder");
    entry(L"delete", L"Delete", true);
    return list;
}

void LibraryWindow::Impl::card_menu(const std::wstring& id, const Rect& at, bool point) {
    const std::wstring owner = (point ? L"card:" : L"more:") + id;
    if (menu.owner == owner && !point) return close_menu();
    open_menu(owner, L"card", at, clip_actions(id, true), 170, point);
}

void LibraryWindow::Impl::clip_action(const std::wstring& what, const std::wstring& id) {
    const ClipFile* clip = find(id);
    if (!clip) return;
    if (what == L"play") return play(id);
    if (what == L"rename") return open_rename(id);
    if (what == L"copy") {
        return toast(copy_clip(hwnd, clip->path)
                         ? L"Clip copied. Paste it into a chat or a folder."
                         : L"The clipboard is in use by another program. Try again.");
    }
    if (what == L"open") {
        const std::wstring args = L"/select,\"" + clip->path + L"\"";
        ShellExecuteW(hwnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        return;
    }
    if (what == L"delete") {
        jobs.push_back({clip->path, {}, 0});
        if (playing_id == id) close_player();  // or Windows will not move it
        run_jobs();
    }
}

// Renames and deletes. While a player still holds the file, tries again shortly.
void LibraryWindow::Impl::run_jobs() {
    std::vector<FileJob> waiting;
    bool done = false;
    for (FileJob& job : std::exchange(jobs, {})) {
        const FileResult r =
            job.new_path.empty() ? delete_clip(hwnd, job.path) : rename_clip(job.path, job.new_path);
        done = done || r.ok;
        if (!r.ok && !r.final && ++job.tries < kFileTries) waiting.push_back(job);
        else toast(r.message);
    }
    jobs = std::move(waiting);
    if (jobs.empty()) KillTimer(hwnd, kFileTimer);
    else SetTimer(hwnd, kFileTimer, 100, nullptr);
    if (done && scanner) scanner->scan();
}

void LibraryWindow::Impl::open_rename(const std::wstring& id) {
    if (!find(id)) return;
    if (full_screen) set_full_screen(false);
    rename_id = id;
    rename_error.clear();
    EditField& e = edits[L"rename-input"];
    e.most = 150;
    e.set(std::filesystem::path(id).stem().wstring());
    e.changed = [this] { rename_error.clear(); };
    set_focus(L"rename-input", false);
}

void LibraryWindow::Impl::close_rename() {
    const std::wstring id = std::exchange(rename_id, {});
    set_focus(playing_id.empty() ? L"card:" + id : L"pv-more", focus_ring);
}

void LibraryWindow::Impl::submit_rename() {
    const ClipFile* clip = find(rename_id);
    if (!clip) return close_rename();
    const std::wstring name = trimmed(edits[L"rename-input"].text);
    rename_error = name_problem(name);
    for (const auto& other : clips)
        if (other.id != rename_id && _wcsicmp(other.id.c_str(), (name + L".mp4").c_str()) == 0)
            rename_error = L"There already is a clip with that name.";
    if (!rename_error.empty()) return touch();
    const std::filesystem::path from(clip->path);
    const bool same = name == from.stem().wstring();
    if (!same) jobs.push_back({clip->path, (from.parent_path() / (name + L".mp4")).wstring(), 0});
    close_rename();
    if (same) return;
    close_player();
    run_jobs();
}

void LibraryWindow::Impl::draw_rename() {
    const float width = std::min(420.f, canvas.width() - 24);
    const Rect r{(canvas.width() - width) / 2, (canvas.height() - 190) / 2, width, 190};
    canvas.shadow(r, 16, 34, .5f);
    canvas.fill(r, 16, c.panel);
    canvas.stroke(r, 16, c.line);
    label(L"rename-title", L"Rename clip", {r.x + 20, r.y + 18, r.w - 40, 24}, {16, 600, c.text});
    field(L"rename-input", L"New name", {r.x + 20, r.y + 56, r.w - 40, 38}, L"", true);
    label(L"rename-error", rename_error, {r.x + 20, r.y + 98, r.w - 40, 22}, {13, 400, c.danger});
    button(L"rename-cancel", L"Cancel", {r.right() - 20 - 86 - 8 - 76, r.bottom() - 52, 76, 33},
           Look::kSecondary, [this] { close_rename(); });
    button(L"rename-ok", L"Rename", {r.right() - 20 - 86, r.bottom() - 52, 86, 33}, Look::kPrimary,
           [this] { submit_rename(); });
}

// ---------------------------------------------------------------------------
// Player
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::play(const std::wstring& id) {
    const ClipFile* clip = find(id);
    if (!clip || !canvas.ready()) return;
    video.Reset();
    playing_id = id;
    player.open(canvas.device(), clip->path, hwnd, WM_WINDOW_PLAYER);
    player.set_volume(volume, muted);
    set_focus(L"video", false);
    show_controls();
    touch();
}

void LibraryWindow::Impl::close_player() {
    if (playing_id.empty()) return;
    if (full_screen) set_full_screen(false);
    player.close();
    video.Reset();
    const std::wstring id = std::exchange(playing_id, {});
    changed(3);
    set_focus(L"card:" + id, focus_ring);
}

void LibraryWindow::Impl::show_controls() {
    controls_until = GetTickCount64() + 2500;
    touch();
}

void LibraryWindow::Impl::set_full_screen(bool on) {
    if (full_screen == on) return;
    full_screen = on;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (on) {
        GetWindowPlacement(hwnd, &before_full);
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor);
        const RECT& m = monitor.rcMonitor;
        SetWindowLongPtrW(hwnd, GWL_STYLE, style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW));
        SetWindowPos(hwnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd, &before_full);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    show_controls();
}

void LibraryWindow::Impl::draw_player() {
    const ClipFile* clip = find(playing_id);
    const float w = canvas.width(), h = canvas.height();
    const float aspect = player.aspect();
    Rect card, picture;
    if (full_screen) {
        picture = card = {0, 0, w, h};
        canvas.fill(card, 0, rgb(0));
    } else {
        const float pad = w < 860 ? 12.f : 18.f;
        card.w = std::min(1120.f, w - 2 * pad);
        const float tall = std::min(card.w * 9 / 16, h - 2 * pad - 66);
        card.h = tall + 64;
        card.x = (w - card.w) / 2;
        card.y = (h - card.h) / 2;
        picture = {card.x, card.y, card.w, tall};
        canvas.shadow(card, 14, 40, .5f);
        canvas.fill(card, 14, rgb(0x1C1E23));
        canvas.fill({picture.x, picture.y, picture.w, picture.h - 14}, 14, rgb(0));
        canvas.fill({picture.x, picture.y + 14, picture.w, picture.h - 14}, 0, rgb(0));
    }
    blocker(card);

    // As large as fits, in the clip's own shape.
    Rect shown = picture;
    if (picture.w / picture.h > aspect) shown.w = picture.h * aspect;
    else shown.h = picture.w / aspect;
    shown.x = picture.x + (picture.w - shown.w) / 2;
    shown.y = picture.y + (picture.h - shown.h) / 2;
    if (player.state() == ClipPlayer::State::kReady) {
        ID3D11Texture2D* const before = player.texture();
        player.update(static_cast<UINT>(std::lround(shown.w * canvas.scale())),
                      static_cast<UINT>(std::lround(shown.h * canvas.scale())));
        if (player.texture() && (player.texture() != before || !video))
            video = canvas.wrap(player.texture());
        const bool fills = !full_screen && shown.w > picture.w - 1;
        canvas.image(video.Get(), shown, fills ? 14.f : 0.f);
        if (fills && video) {
            // Only the upper corners are round.
            canvas.clip({shown.x, shown.y + shown.h / 2, shown.w, shown.h / 2 + 1});
            canvas.image(video.Get(), shown, 0);
            canvas.unclip();
        }
    }
    Item area;
    area.id = L"video";
    area.name = player.playing() ? L"Pause" : L"Play";
    area.rect = picture;
    area.click = [this] {
        player.toggle();
        show_controls();
    };
    add(std::move(area));

    if (player.state() == ClipPlayer::State::kFailed) {
        const float y = picture.y + picture.h / 2 - 50;
        label(L"pv-media-title", L"Unable to play this clip", {picture.x, y, picture.w, 24},
              {15, 600, c.text, Align::kCenter});
        label(L"pv-media-detail", L"Try again, or open the original file from More \u2192 Show in folder.",
              {picture.x + 20, y + 28, picture.w - 40, 22}, {13, 400, c.muted, Align::kCenter});
        button(L"pv-retry", L"Retry playback", {picture.x + picture.w / 2 - 62, y + 62, 124, 33},
               Look::kPrimary, [this] { play(std::wstring(playing_id)); });
    } else if (player.state() == ClipPlayer::State::kReady) {
        draw_controls(picture);
    }
    if (full_screen) return;

    const float y = picture.bottom() + 32;
    float right = card.right() - 14 - 32;
    icon_button(L"pv-close", L"Close player", kClose, {right, y - 16, 32, 32},
                [this] { close_player(); });
    right -= 8 + 84;
    const Rect more{right, y - 16, 84, 32};
    picker(L"pv-more", L"More", L"More", more, [this, more] {
        if (menu.owner == L"pv-more") return close_menu();
        open_menu(L"pv-more", L"clip", more, clip_actions(playing_id, false), 170);
    });
    if (!clip) return;
    label(L"pv-game", clip_title(*clip), {card.x + 16, y - 20, right - card.x - 32, 20},
          {14, 600, c.text});
    label(L"pv-sub",
          clip_date(*clip) + L" \u00B7 " + clip->dur + L" \u00B7 " + clip_size(clip->size),
          {card.x + 16, y + 1, right - card.x - 32, 18}, {12, 400, c.muted});
}

void LibraryWindow::Impl::draw_controls(const Rect& picture) {
    const bool busy = pressed == L"pv-seek" || pressed == L"pv-volume" || !menu.owner.empty();
    const bool wanted = !player.playing() || busy || focus_ring || GetTickCount64() < controls_until;
    const float shown = anim(L"controls", wanted ? 1.f : 0.f, 12);
    const float height = 84;
    const Rect r{picture.x, picture.bottom() - height, picture.w, height};
    if (shown > .01f) {
        canvas.fill_down(r, 0, rgb(0, 0), rgb(0, .78f * shown));
    }
    // Always there for the keyboard and for screen readers; hidden means unseen.
    if (shown <= .5f) return;
    blocker({r.x, r.y + 26, r.w, r.h - 26});
    const float y = r.bottom() - 24;
    const double length = player.duration(), at = std::min(player.position(), length);
    slider(L"pv-seek", L"Position", {r.x + 16, r.y + 28, r.w - 32, 18}, at, 0, length, 0,
           [this](double to) {
               player.seek(to);
               show_controls();
           },
           true, false);
    items.back().step = 5;  // for the arrow keys
    items.back().smooth = true;
    items.back().value = clock_text(at) + L" of " + clock_text(length);
    icon_button(L"pv-play", player.playing() ? L"Pause" : L"Play",
                player.playing() ? kPause : kPlay, {r.x + 12, y - 16, 32, 32}, [this] {
                    player.toggle();
                    show_controls();
                });
    icon_button(L"pv-mute", muted ? L"Sound on" : L"Mute", muted || volume <= 0 ? kSilent : kSpeaker,
                {r.x + 48, y - 16, 32, 32}, [this] {
                    muted = !muted;
                    if (!muted && volume <= 0) volume = 1;
                    player.set_volume(volume, muted);
                    show_controls();
                });
    slider(L"pv-volume", L"Volume", {r.x + 84, y - 16, 110, 32}, muted ? 0 : volume, 0, 1, 0,
           [this](double to) {
               volume = to;
               muted = false;
               player.set_volume(volume, muted);
               show_controls();
           },
           true, false);
    items.back().step = .05;
    items.back().smooth = true;
    items.back().reach = 4;
    label(L"pv-time", clock_text(at) + L" / " + clock_text(length), {r.x + 208, y - 11, 160, 22},
          {13, 400, c.text});
    icon_button(L"pv-full", full_screen ? L"Leave full screen" : L"Full screen",
                full_screen ? kSmall : kFull, {r.right() - 44, y - 16, 32, 32},
                [this] { set_full_screen(!full_screen); });
}

}  // namespace cliplite::ui
