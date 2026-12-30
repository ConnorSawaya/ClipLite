// Mouse, keyboard and what accessibility programs ask for.

#include <windows.h>

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwctype>

#include "cliplite/hotkeys.h"
#include "cliplite/util/win_utf8.h"
#include "window_impl.h"

namespace cliplite::ui {

namespace {
bool down(int vk) { return GetKeyState(vk) < 0; }
bool starts_with(const std::wstring& s, const wchar_t* what) { return s.rfind(what, 0) == 0; }
}  // namespace

const Item* LibraryWindow::Impl::item(const std::wstring& id) const {
    if (id.empty()) return nullptr;
    for (const Item& i : items)
        if (i.id == id) return &i;
    return nullptr;
}

const Item* LibraryWindow::Impl::hit(float x, float y) const {
    for (auto i = items.rbegin(); i != items.rend(); ++i) {
        const Rect area{i->rect.x - i->reach, i->rect.y, i->rect.w + 2 * i->reach, i->rect.h};
        if (i->role == Role::kText || !area.contains(x, y) || !i->visible.contains(x, y))
            continue;
        if (!menu.owner.empty() && !i->menu) return nullptr;
        return &*i;
    }
    return nullptr;
}

void LibraryWindow::Impl::set_focus(const std::wstring& id, bool ring) {
    focus_ring = ring;
    if (focus != id) {
        const std::wstring before = focus;
        focus = id;
        caret_on = true;
        if (before == L"s-hotkey" && listening) stop_listening();
        if (id == L"s-hotkey" && !listening) {
            listening = true;
            hotkey_note = L"Esc keeps the old one, Backspace turns it off";
            changed(1);  // or the current key would save a clip
        }
        if (const auto e = edits.find(id); e != edits.end()) {
            e->second.anchor = 0;
            e->second.caret = e->second.text.size();
        }
        if (access) access->focus_changed(id);
    }
    touch();
}

void LibraryWindow::Impl::stop_listening() {
    if (!listening) return;
    listening = false;
    changed(2);
    touch();
}

// ---------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------

float LibraryWindow::Impl::field_x(const Item& i, float x) const {
    const auto e = edits.find(i.id);
    const float pad = i.id == L"search" ? 0.f : 10.f;
    return x - i.rect.x - pad + (e == edits.end() ? 0 : e->second.scroll);
}

void LibraryWindow::Impl::drag_slider(const Item& i, float x) {
    const float pad = i.pad;
    const double share =
        std::clamp((x - i.rect.x - pad) / std::max(i.rect.w - 2 * pad, 1.f), 0.f, 1.f);
    double value = i.low + share * (i.high - i.low);
    if (i.step > 0 && !i.smooth) value = i.low + std::round((value - i.low) / i.step) * i.step;
    const auto slide = i.slide;
    if (slide) slide(std::clamp(value, i.low, i.high));
    touch();
}

void LibraryWindow::Impl::mouse_move(float x, float y) {
    const bool moved = x != mouse_x || y != mouse_y;
    mouse_x = x;
    mouse_y = y;
    if (!tracking) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
        tracking = TrackMouseEvent(&t) != FALSE;
    }
    if (moved && !playing_id.empty()) show_controls();
    if (pressed == L"grid-bar" || pressed == L"page-bar") {
        const bool grid = pressed == L"grid-bar";
        const Rect& area = grid ? grid_area : page_area;
        const float most = grid ? grid_most : page_most;
        const float height = std::max(area.h * area.h / (area.h + most), 36.f);
        const float to = std::clamp((y - grab - area.y) / std::max(area.h - height, 1.f), 0.f, 1.f);
        (grid ? grid_scroll : page_scroll) = (grid ? grid_target : page_target) = to * most;
        return touch();
    }
    if (const Item* held = item(pressed)) {
        if (held->role == Role::kSlider) return drag_slider(*held, x);
        if (held->role == Role::kEdit) {
            EditField& e = edits[held->id];
            e.caret = canvas.index_at(e.text, {13}, field_x(*held, x));
            return touch();
        }
    }
    const Item* over = hit(x, y);
    const std::wstring id = over ? over->id : L"";
    if (id != hover) {
        hover = id;
        touch();
    }
}

void LibraryWindow::Impl::mouse_down(float x, float y, bool twice) {
    SetCapture(hwnd);
    mouse_move(x, y);
    const Item* i = hit(x, y);
    if (!menu.owner.empty() && !i) {
        // Outside the menu: only closes it.
        close_menu();
        focus_ring = false;
        pressed.clear();
        return;
    }
    pressed = i ? i->id : L"";
    if (!i) return set_focus(L"", false);
    if (i->role == Role::kNone) {
        if (pressed == L"grid-bar" || pressed == L"page-bar") grab = y - i->rect.y;
        else if (!i->menu) set_focus(L"", false);
        return touch();
    }
    if (!i->enabled) return;
    const Item copy = *i;  // the focus may rebuild nothing, but callbacks can
    if (twice && copy.id == L"video") {
        player.toggle();  // undo what the first click did
        pressed.clear();
        return set_full_screen(!full_screen);
    }
    if (!copy.menu) set_focus(copy.id, false);
    if (copy.role == Role::kEdit) {
        EditField& e = edits[copy.id];
        if (twice) {
            e.anchor = 0;
            e.caret = e.text.size();
            pressed.clear();
        } else {
            e.caret = canvas.index_at(e.text, {13}, field_x(copy, x));
            if (!down(VK_SHIFT)) e.anchor = e.caret;
        }
    } else if (copy.role == Role::kSlider) {
        drag_slider(copy, x);
    }
    touch();
}

void LibraryWindow::Impl::mouse_up(float x, float y) {
    const std::wstring was = std::exchange(pressed, {});
    ReleaseCapture();  // clears `pressed` as well
    const Item* i = hit(x, y);
    if (i && !was.empty() && i->id == was && i->role != Role::kSlider && i->role != Role::kEdit)
        click(*i);
    touch();
}

void LibraryWindow::Impl::click(const Item& i) {
    if (!i.enabled || !i.click) return;
    const auto act = i.click;  // the list of items may change under it
    act();
    touch();
}

void LibraryWindow::Impl::right_click(float x, float y) {
    if (!menu.owner.empty()) close_menu();
    const Item* i = hit(x, y);
    if (!i) return;
    for (const wchar_t* kind : {L"card:", L"more:"}) {
        if (!starts_with(i->id, kind)) continue;
        const std::wstring id = i->id.substr(5);
        set_focus(L"card:" + id, false);
        return card_menu(id, {x, y - 6, 0, 0}, true);
    }
}

void LibraryWindow::Impl::wheel(float x, float y, float notches) {
    const float by = -notches * 100;
    if (!menu.owner.empty()) {
        if (menu.rect.contains(x, y)) menu.scroll = std::clamp(menu.scroll + by, 0.f, menu.most);
        else if (menu.kind == L"card") close_menu();
    } else if (!playing_id.empty()) {
        volume = std::clamp(volume + notches * .05, 0.0, 1.0);
        muted = false;
        player.set_volume(volume, muted);
        show_controls();
    } else if (settings_open) {
        page_target = std::clamp(page_target + by, 0.f, page_most);
    } else if (rename_id.empty()) {
        grid_target = std::clamp(grid_target + by, 0.f, grid_most);
    }
    touch();
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::move_focus(int step) {
    std::vector<std::wstring> stops;
    for (const Item& i : items) {
        if (i.id.empty() || i.role == Role::kText || i.role == Role::kNone || !i.enabled) continue;
        if (!menu.owner.empty() && !i.menu) continue;
        stops.push_back(i.id);
    }
    if (stops.empty()) return;
    const auto at = std::find(stops.begin(), stops.end(), focus);
    const int count = static_cast<int>(stops.size());
    const int now = at == stops.end() ? (step > 0 ? -1 : 0) : static_cast<int>(at - stops.begin());
    const std::wstring next = stops[static_cast<size_t>((now + step + count) % count)];
    set_focus(next, true);
    reveal = next;
}

void LibraryWindow::Impl::escape() {
    if (!menu.owner.empty()) close_menu();
    else if (!rename_id.empty()) close_rename();
    else if (full_screen) set_full_screen(false);
    else if (settings_open) close_settings();
    else if (!playing_id.empty()) close_player();
    else if (focus == L"search" && !edits[L"search"].text.empty()) {
        edits[L"search"].set(L"");
        edits[L"search"].changed();
    } else {
        set_focus(L"", false);
    }
    touch();
}

void LibraryWindow::Impl::replace_selection(EditField& e, const std::wstring& with) {
    const size_t from = std::min(e.anchor, e.caret), to = std::max(e.anchor, e.caret);
    std::wstring clean;
    for (const wchar_t ch : with)
        if (ch >= 32 && ch != 127 && (!e.digits || (ch >= L'0' && ch <= L'9'))) clean += ch;
    const size_t room = e.most - std::min(e.most, e.text.size() - (to - from));
    if (clean.size() > room) clean.resize(room);
    e.text.replace(from, to - from, clean);
    e.caret = e.anchor = from + clean.size();
    caret_on = true;
    if (e.changed) e.changed();
    touch();
}

bool LibraryWindow::Impl::edit_key(EditField& e, WPARAM vk, bool ctrl, bool shift) {
    const auto word = [&e](size_t at, int step) {
        const auto space = [&e](size_t i) { return iswspace(e.text[i]) != 0; };
        if (step < 0) {
            while (at > 0 && space(at - 1)) --at;
            while (at > 0 && !space(at - 1)) --at;
        } else {
            while (at < e.text.size() && !space(at)) ++at;
            while (at < e.text.size() && space(at)) ++at;
        }
        return at;
    };
    const auto step = [&](int by) {
        if (ctrl) return word(e.caret, by);
        size_t at = e.caret;
        if (by < 0 && at > 0) {
            --at;
            if (at > 0 && IS_LOW_SURROGATE(e.text[at])) --at;
        } else if (by > 0 && at < e.text.size()) {
            ++at;
            if (at < e.text.size() && IS_LOW_SURROGATE(e.text[at])) ++at;
        }
        return at;
    };
    const auto go = [&](size_t to) {
        e.caret = to;
        if (!shift) e.anchor = to;
        caret_on = true;
        touch();
        return true;
    };
    const size_t low = std::min(e.anchor, e.caret), high = std::max(e.anchor, e.caret);
    switch (vk) {
        case VK_LEFT: return go(!shift && low != high && !ctrl ? low : step(-1));
        case VK_RIGHT: return go(!shift && low != high && !ctrl ? high : step(1));
        case VK_HOME: return go(0);
        case VK_END: return go(e.text.size());
        case VK_BACK:
        case VK_DELETE:
            if (low == high) e.anchor = step(vk == VK_BACK ? -1 : 1);
            replace_selection(e, L"");
            return true;
        default: break;
    }
    if (!ctrl) return false;
    if (vk == 'A') {
        e.anchor = 0;
        e.caret = e.text.size();
        touch();
        return true;
    }
    if ((vk == 'C' || vk == 'X') && low != high && OpenClipboard(hwnd)) {
        const std::wstring part = e.text.substr(low, high - low);
        EmptyClipboard();
        if (HGLOBAL memory = GlobalAlloc(GHND, (part.size() + 1) * sizeof(wchar_t))) {
            std::copy(part.begin(), part.end(), static_cast<wchar_t*>(GlobalLock(memory)));
            GlobalUnlock(memory);
            if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
        }
        CloseClipboard();
        if (vk == 'X') replace_selection(e, L"");
        return true;
    }
    if (vk == 'V' && OpenClipboard(hwnd)) {
        std::wstring part;
        if (const HANDLE memory = GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* text = static_cast<const wchar_t*>(GlobalLock(memory))) {
                part.assign(text, wcsnlen(text, GlobalSize(memory) / sizeof(wchar_t)));
                GlobalUnlock(memory);
            }
        }
        CloseClipboard();
        part = part.substr(0, part.find_first_of(L"\r\n"));
        replace_selection(e, part);
        return true;
    }
    return false;
}

// A key pressed in the hotkey field. True when it was used.
bool LibraryWindow::Impl::hotkey_key(WPARAM vk) {
    if (!listening || vk == VK_TAB) return false;
    const auto finish = [this] {
        hotkey_note.clear();
        set_focus(L"", false);
        return true;
    };
    if (vk == VK_ESCAPE) return finish();
    if (vk == VK_BACK) {
        draft.hotkey.clear();
        return finish();
    }
    if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN)
        return true;  // wait for the real key
    Hotkey key;
    key.vk = static_cast<uint32_t>(vk);
    const std::string name = to_string(key);
    if (name.empty() || !parse_hotkey(name)) {
        hotkey_note = L"That key can't be used. Try another one.";
        touch();
        return true;
    }
    if (down(VK_CONTROL)) key.modifiers |= Hotkey::ModCtrl;
    if (down(VK_MENU)) key.modifiers |= Hotkey::ModAlt;
    if (down(VK_SHIFT)) key.modifiers |= Hotkey::ModShift;
    const bool harmless = (vk >= VK_F1 && vk <= VK_F24) || (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE) ||
                          vk == VK_INSERT || vk == VK_PAUSE || vk == VK_SCROLL ||
                          vk == VK_SNAPSHOT || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME ||
                          vk == VK_END;
    if (!harmless && !(key.modifiers & (Hotkey::ModCtrl | Hotkey::ModAlt))) {
        // It would no longer type anywhere.
        hotkey_note = L"Hold Ctrl or Alt together with " + util::utf8_to_wide(name) + L".";
        touch();
        return true;
    }
    draft.hotkey = util::utf8_to_wide(to_string(key));
    return finish();
}

bool LibraryWindow::Impl::key_down(WPARAM vk) {
    if (hotkey_key(vk)) return true;
    const bool ctrl = down(VK_CONTROL), shift = down(VK_SHIFT);
    if (vk == VK_TAB) {
        if (!menu.owner.empty()) close_menu();
        move_focus(shift ? -1 : 1);
        return true;
    }
    if (vk == VK_ESCAPE) {
        escape();
        return true;
    }
    if (!menu.owner.empty()) {
        if (vk == VK_UP || vk == VK_DOWN) move_focus(vk == VK_UP ? -1 : 1);
        else if (vk == VK_HOME || vk == VK_END) {
            focus.clear();
            move_focus(vk == VK_HOME ? 1 : -1);
        } else if (vk == VK_RETURN || vk == VK_SPACE) {
            if (const Item* i = item(focus)) click(*i);
        }
        // Keep the marked entry in sight.
        if (const Item* i = item(focus)) {
            if (i->rect.y < menu.rect.y + 6) menu.scroll -= menu.rect.y + 6 - i->rect.y;
            if (i->rect.bottom() > menu.rect.bottom() - 6)
                menu.scroll += i->rect.bottom() - menu.rect.bottom() + 6;
        }
        touch();
        return true;
    }
    const Item* i = item(focus);
    if (i && i->role == Role::kEdit) {
        if (edit_key(edits[i->id], vk, ctrl, shift)) return true;
        if ((vk == VK_UP || vk == VK_DOWN) && i->move) {
            const auto move = i->move;
            move(vk == VK_UP ? -1 : 1);
            touch();
            return true;
        }
        if (vk == VK_RETURN && i->id == L"rename-input") submit_rename();
        return vk == VK_RETURN;
    }
    if (!playing_id.empty() && rename_id.empty() && !ctrl) {
        // As in every player, except where the focus gives the key another meaning.
        const bool on_slider = i && i->role == Role::kSlider;
        const bool on_button = i && i->role == Role::kButton && i->id != L"video";
        const auto used = [this] {
            show_controls();
            touch();
            return true;
        };
        if ((vk == VK_SPACE && !on_button) || vk == 'K') return player.toggle(), used();
        if (vk == 'M') return muted = !muted, player.set_volume(volume, muted), used();
        if (vk == 'F' || vk == VK_F11) return set_full_screen(!full_screen), used();
        if ((vk == VK_LEFT || vk == VK_RIGHT) && (!on_slider || i->id == L"pv-seek"))
            return player.seek(player.position() + (vk == VK_LEFT ? -5 : 5)), used();
        if ((vk == VK_UP || vk == VK_DOWN) && !on_slider) {
            volume = std::clamp(volume + (vk == VK_UP ? .05 : -.05), 0.0, 1.0);
            muted = false;
            return player.set_volume(volume, muted), used();
        }
    }
    if (ctrl && vk == 'F' && !settings_open && playing_id.empty() && rename_id.empty()) {
        set_focus(L"search", true);
        return true;
    }
    if (i) {
        if (vk == VK_RETURN || vk == VK_SPACE) {
            focus_ring = true;
            if (i->role == Role::kToggle || i->role == Role::kButton || i->role == Role::kTab ||
                i->role == Role::kCombo)
                click(*i);
            return true;
        }
        if (i->role == Role::kSlider && vk >= VK_LEFT && vk <= VK_DOWN) {
            const bool less = vk == VK_LEFT || vk == VK_DOWN;
            const auto slide = i->slide;
            slide(std::clamp(i->number + (less ? -i->step : i->step), i->low, i->high));
            touch();
            return true;
        }
        if ((vk == VK_UP || vk == VK_DOWN) && i->move) {
            const auto move = i->move;
            move(vk == VK_UP ? -1 : 1);
            touch();
            return true;
        }
        if (i->role == Role::kTab && (vk == VK_UP || vk == VK_DOWN)) {
            select_page((page + (vk == VK_UP ? 3 : 1)) % 4);
            static const wchar_t* const tabs[] = {L"set-nav-recording", L"set-nav-audio",
                                                  L"set-nav-capture", L"set-nav-general"};
            set_focus(tabs[page], true);
            return true;
        }
        if (starts_with(i->id, L"card:") || starts_with(i->id, L"more:")) {
            const std::wstring id = i->id.substr(5);
            if (vk == VK_APPS || (vk == VK_F10 && shift)) {
                card_menu(id, i->rect, true);
                return true;
            }
            if (vk == VK_F2) return open_rename(id), true;
            if (vk == VK_DELETE) return clip_action(L"delete", id), true;
            int at = 0;
            const int count = static_cast<int>(visible.size());
            while (at < count && visible[static_cast<size_t>(at)]->id != id) ++at;
            const int across = list_view ? 1 : columns;
            int to = at;
            if (vk == VK_LEFT) to = at - 1;
            if (vk == VK_RIGHT) to = at + 1;
            if (vk == VK_UP) to = at - across;
            if (vk == VK_DOWN) to = at + across;
            if (to != at) {
                if (to >= 0 && to < count) {
                    set_focus(L"card:" + visible[static_cast<size_t>(to)]->id, true);
                    reveal = focus;
                }
                return true;
            }
        }
    }
    float by = 0;
    const Rect& area = settings_open ? page_area : grid_area;
    if (vk == VK_PRIOR) by = -area.h * .85f;
    if (vk == VK_NEXT) by = area.h * .85f;
    if (vk == VK_HOME) by = -1e6f;
    if (vk == VK_END) by = 1e6f;
    if (vk == VK_UP) by = -80;
    if (vk == VK_DOWN) by = 80;
    if (by != 0 && playing_id.empty() && rename_id.empty()) {
        float& target = settings_open ? page_target : grid_target;
        target = std::clamp(target + by, 0.f, settings_open ? page_most : grid_most);
        touch();
        return true;
    }
    return false;
}

void LibraryWindow::Impl::typed(wchar_t ch) {
    if (ch < 32 || ch == 127 || listening || !menu.owner.empty()) return;
    const Item* i = item(focus);
    if (i && i->role == Role::kEdit) replace_selection(edits[i->id], std::wstring(1, ch));
}

// ---------------------------------------------------------------------------
// Accessibility
// ---------------------------------------------------------------------------

const std::vector<Item>& LibraryWindow::Impl::current_items() {
    if (dirty && open && !drawing && !IsIconic(hwnd)) frame();
    return items;
}

void LibraryWindow::Impl::focus_item(const std::wstring& id) {
    set_focus(id, true);
    reveal = id;
}

void LibraryWindow::Impl::press_item(const std::wstring& id) {
    later.push_back([this, id] {
        current_items();
        if (const Item* i = item(id)) {
            const Item copy = *i;
            // As with the mouse, using anything else closes the menu.
            if (!menu.owner.empty() && !copy.menu && menu.owner != id) close_menu();
            click(copy);
        }
    });
    PostMessageW(hwnd, WM_WINDOW_LATER, 0, 0);
}

void LibraryWindow::Impl::set_item(const std::wstring& id, const std::wstring& text) {
    if (const Item* i = item(id); i && i->write) {
        const auto write = i->write;
        write(text);
        touch();
    }
}

void LibraryWindow::Impl::set_item(const std::wstring& id, double number) {
    if (const Item* i = item(id); i && i->slide) {
        const auto slide = i->slide;
        slide(number);
        touch();
    }
}

}  // namespace cliplite::ui
