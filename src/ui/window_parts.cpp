// The controls the window is made of. Each call draws one and adds it to the list
// of items that mouse, keyboard and screen readers work with.

#include <algorithm>
#include <cmath>

#include "window_impl.h"

namespace cliplite::ui {

namespace {
constexpr char kCaret[] = "m7 10 5 5 5-5";
constexpr float kMenuPad = 6;
}  // namespace

float LibraryWindow::Impl::anim(const std::wstring& id, float target, float speed) {
    const auto [it, fresh] = anims.try_emplace(id, target);
    float& v = it->second;
    if (fresh || !motion) return v = target;
    v += (target - v) * (1 - std::exp(-speed * dt));
    if (std::fabs(target - v) < .004f) v = target;
    else animating = true;
    return v;
}

void LibraryWindow::Impl::add(Item i) {
    i.visible = clip_now;
    items.push_back(std::move(i));
}

void LibraryWindow::Impl::blocker(const Rect& r) {
    Item i;
    i.role = Role::kNone;
    i.rect = r;
    add(std::move(i));
}

void LibraryWindow::Impl::ring(const std::wstring& id, const Rect& r, float radius) {
    if (focus_ring && focus == id) canvas.stroke(r.inset(-3), radius + 3, c.accent, 2);
}

void LibraryWindow::Impl::label(const std::wstring& id, const std::wstring& s, const Rect& r,
                                const TextStyle& st) {
    canvas.text(s, r, st);
    if (id.empty() || s.empty()) return;
    Item i;
    i.id = id;
    i.role = Role::kText;
    i.name = s;
    i.rect = r;
    add(std::move(i));
}

void LibraryWindow::Impl::button(const std::wstring& id, const std::wstring& text, const Rect& r,
                                 Look look, std::function<void()> act, bool enabled) {
    const float over = anim(L"h:" + id, enabled && hovered(id) ? 1.f : 0.f, 18);
    const bool down = enabled && pressed == id && hovered(id);
    const float dim = enabled ? 1 : .42f;
    TextStyle st{13, look == Look::kPrimary ? 600 : 400, c.text, Align::kCenter};
    if (look == Look::kPrimary) {
        Color base = mix(rgb(0xE9ECF1), rgb(0xFFFFFF), over);
        if (down) base = rgb(0xCDD2DC);
        base.a = dim;
        canvas.fill(r, 9, base);
        st.color = c.ink;
        st.color.a = enabled ? 1.f : .6f;
    } else {
        canvas.fill(r, 8, down ? rgb(0, .15f) : rgb(0xFFFFFF, (.045f + .045f * over) * dim));
        canvas.stroke(r, 8, mix(c.line, c.line_strong, over));
        st.color.a = dim;
    }
    canvas.text(text, r, st);
    ring(id, r, 8);
    Item i;
    i.id = id;
    i.name = text;
    i.rect = r;
    i.enabled = enabled;
    i.click = std::move(act);
    add(std::move(i));
}

void LibraryWindow::Impl::icon_button(const std::wstring& id, const std::wstring& name,
                                      const char* shape, const Rect& r, std::function<void()> act,
                                      bool on, Role role) {
    const float over = anim(L"h:" + id, hovered(id) || on ? 1.f : 0.f, 18);
    canvas.fill(r, 8, rgb(0xFFFFFF, (on ? .09f : .08f) * over));
    const float size = 18;
    canvas.icon(shape, {r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, size, size},
                mix(c.muted, c.text, over));
    ring(id, r, 8);
    Item i;
    i.id = id;
    i.name = i.help = name;
    i.role = role;
    i.on = on;
    i.rect = r;
    i.click = std::move(act);
    add(std::move(i));
}

void LibraryWindow::Impl::toggle(const std::wstring& id, const std::wstring& name, const Rect& r,
                                 bool* value, std::function<void()> then) {
    const float on = anim(L"t:" + id, *value ? 1.f : 0.f, 18);
    const Rect track{r.right() - 42, r.y + (r.h - 25) / 2, 42, 25};
    canvas.fill(track, 12.5f, mix(rgb(0xFFFFFF, .15f), rgb(0x6BA7D9), on));
    canvas.stroke(track, 12.5f, rgb(0xFFFFFF, .1f));
    const float x = track.x + 12.5f + 17 * on;
    canvas.circle(x, track.y + 13.5f, 9.5f, rgb(0, .25f));
    canvas.circle(x, track.y + 12.5f, 9.5f, c.text);
    ring(id, track, 12.5f);
    Item i;
    i.id = id;
    i.name = name;
    i.role = Role::kToggle;
    i.rect = r;  // the whole row
    i.on = *value;
    i.click = [value, then = std::move(then)] {
        *value = !*value;
        if (then) then();
    };
    add(std::move(i));
}

void LibraryWindow::Impl::slider(const std::wstring& id, const std::wstring& name, const Rect& r,
                                 double value, double low, double high, double step,
                                 std::function<void(double)> set, bool enabled, bool thumb) {
    const float share =
        high > low ? static_cast<float>(std::clamp((value - low) / (high - low), 0.0, 1.0)) : 0;
    const float dim = enabled ? 1 : .4f;
    const bool active = enabled && (hovered(id) || pressed == id);
    const float over = anim(L"h:" + id, active ? 1.f : 0.f, 18);
    const float height = thumb ? 5 : 4 + 2 * over;
    const float radius = thumb ? 9.5f : 5 + 2 * over;
    const float pad = radius;
    const float y = r.y + r.h / 2;
    const float x = r.x + pad + (r.w - 2 * pad) * share;
    canvas.fill({r.x, y - height / 2, r.w, height}, height / 2, rgb(0xFFFFFF, .2f * dim));
    canvas.fill({r.x, y - height / 2, x - r.x, height}, height / 2,
                rgb(0xC4DFF7, dim));
    if (thumb) canvas.circle(x, y + 1, radius, rgb(0, .3f * dim));
    canvas.circle(x, y, radius, enabled ? c.text : rgb(0x8A8D94));
    ring(id, r, 6);
    Item i;
    i.id = id;
    i.name = name;
    i.role = Role::kSlider;
    i.rect = r;
    i.enabled = enabled;
    i.number = value;
    i.low = low;
    i.high = high;
    i.step = step;
    i.pad = pad;
    i.slide = std::move(set);
    add(std::move(i));
}

void LibraryWindow::Impl::field(const std::wstring& id, const std::wstring& name, const Rect& r,
                                const std::wstring& hint, bool framed, Align align) {
    EditField& e = edits[id];
    const bool focused = focus == id;
    if (framed) {
        canvas.fill(r, 8, rgb(0x1B1D22));
        canvas.stroke(r, 8, focused ? c.accent : mix(c.line, c.line_strong, hovered(id) ? 1.f : 0));
    }
    const Rect inner{r.x + (framed ? 10 : 0), r.y, r.w - (framed ? 20 : 0), r.h};
    TextStyle st{13, 400, c.text};
    const float width = canvas.measure(e.text, st).width;
    const float caret = canvas.caret_x(e.text, st, e.caret);
    if (!focused) e.scroll = 0;
    else if (caret - e.scroll > inner.w - 2) e.scroll = caret - inner.w + 2;
    else if (caret < e.scroll) e.scroll = caret;
    if (width <= inner.w) e.scroll = align == Align::kRight ? width - inner.w : 0;

    canvas.clip(inner);
    if (focused && e.anchor != e.caret) {
        const float a = canvas.caret_x(e.text, st, std::min(e.anchor, e.caret));
        const float b = canvas.caret_x(e.text, st, std::max(e.anchor, e.caret));
        canvas.fill({inner.x + a - e.scroll, r.y + (r.h - 20) / 2, b - a, 20}, 2,
                    rgb(0xC4DFF7, .35f));
    }
    if (e.text.empty()) {
        TextStyle quiet = st;
        quiet.color = c.muted;
        canvas.text(hint, inner, quiet);
    } else {
        canvas.text(e.text, {inner.x - e.scroll, r.y, width + 4, r.h}, st);
    }
    if (focused && caret_on) {
        const float x = std::min(inner.x + caret - e.scroll, inner.right() - 1);
        canvas.fill({x, r.y + (r.h - 17) / 2, 1.2f, 17}, 0, c.accent);
    }
    canvas.unclip();

    Item i;
    i.id = id;
    i.name = name;
    i.role = Role::kEdit;
    i.rect = r;
    i.value = e.text;
    i.write = [this, id](const std::wstring& s) {
        EditField& f = edits[id];
        f.anchor = 0;
        f.caret = f.text.size();
        replace_selection(f, s);
    };
    if (e.digits) {
        i.move = [this, id](int by) {
            EditField& f = edits[id];
            f.set(std::to_wstring(std::max(1, number(id, 0) - by)));  // Down is +1 for lists
            if (f.changed) f.changed();
        };
    }
    add(std::move(i));
}

void LibraryWindow::Impl::combo(const std::wstring& id, const std::wstring& name, const Rect& r,
                                std::vector<std::wstring> options, int current,
                                std::function<void(int)> pick, bool framed) {
    const bool shown = menu.owner == id;
    const float over = anim(L"h:" + id, hovered(id) || shown ? 1.f : 0.f, 18);
    if (framed) {
        canvas.fill(r, 8, rgb(0x1B1D22));
        canvas.stroke(r, 8, mix(c.line, c.line_strong, over));
    } else {
        canvas.fill(r, 7, rgb(0xFFFFFF, .07f * over));
    }
    const std::wstring value =
        current >= 0 && current < static_cast<int>(options.size()) ? options[current] : L"";
    canvas.text(value, {r.x + 10, r.y, r.w - 32, r.h}, {13, 400, c.text});
    canvas.icon(kCaret, {r.right() - 22, r.y + (r.h - 14) / 2, 14, 14}, c.muted, 2);
    ring(id, r, 8);
    Item i;
    i.id = id;
    i.name = name;
    i.role = Role::kCombo;
    i.rect = r;
    i.value = value;
    const int count = static_cast<int>(options.size());
    i.move = [pick, current, count](int by) {
        const int next = std::clamp(current + by, 0, count - 1);
        if (next != current) pick(next);
    };
    i.write = [pick, options](const std::wstring& s) {
        for (size_t n = 0; n < options.size(); ++n)
            if (options[n] == s) pick(static_cast<int>(n));
    };
    i.click = [this, id, r, options, current, pick] {
        if (menu.owner == id) return close_menu();
        std::vector<MenuEntry> list;
        for (size_t n = 0; n < options.size(); ++n) {
            MenuEntry m;
            m.id = id + L":" + std::to_wstring(n);
            m.label = options[n];
            m.checked = static_cast<int>(n) == current;
            m.act = [pick, n] { pick(static_cast<int>(n)); };
            list.push_back(std::move(m));
        }
        open_menu(id, L"combo", r, std::move(list), std::max(r.w, 150.f));
    };
    add(std::move(i));
}

void LibraryWindow::Impl::picker(const std::wstring& id, const std::wstring& name,
                                 const std::wstring& value, const Rect& r,
                                 std::function<void()> act, bool enabled) {
    const float over = anim(L"h:" + id, enabled && (hovered(id) || menu.owner == id) ? 1.f : 0.f, 18);
    const float dim = enabled ? 1 : .42f;
    canvas.fill(r, 8, rgb(0xFFFFFF, (.045f + .045f * over) * dim));
    canvas.stroke(r, 8, mix(c.line, c.line_strong, over));
    Color ink = c.text;
    ink.a = dim;
    canvas.text(value, {r.x + 11, r.y, r.w - 36, r.h}, {13, 400, ink});
    canvas.icon(kCaret, {r.right() - 24, r.y + (r.h - 14) / 2, 14, 14}, c.muted, 2);
    ring(id, r, 8);
    Item i;
    i.id = id;
    i.name = name;
    i.help = value;
    i.rect = r;
    i.enabled = enabled;
    i.click = std::move(act);
    add(std::move(i));
}

void LibraryWindow::Impl::scroll_bar(const std::wstring& id, const Rect& area, float scroll,
                                     float most) {
    if (most <= 0) return;
    const float share = area.h / (area.h + most);
    const float height = std::max(area.h * share, 36.f);
    const Rect thumb{area.right() - 9, area.y + (area.h - height) * (scroll / most), 9, height};
    const float over = anim(L"h:" + id, hovered(id) || pressed == id ? 1.f : 0.f, 18);
    canvas.fill({thumb.x + 2, thumb.y + 2, 5, thumb.h - 4}, 2.5f,
                rgb(0xD2D7E1, .25f + .2f * over));
    Item i;
    i.id = id;
    i.role = Role::kNone;
    i.rect = thumb;
    add(std::move(i));
}

// ---------------------------------------------------------------------------
// Menu and toast
// ---------------------------------------------------------------------------

void LibraryWindow::Impl::open_menu(const std::wstring& owner, const std::wstring& kind,
                                    const Rect& anchor, std::vector<MenuEntry> entries,
                                    float min_width, bool at_point) {
    if (!menu.owner.empty()) close_menu();
    menu = {};
    menu.owner = owner;
    menu.kind = kind;
    menu.anchor = anchor;
    menu.at_point = at_point;
    menu.min_width = min_width;
    menu.entries = std::move(entries);
    anims[L"menu"] = 0;
    const std::wstring first = [this] {
        for (const auto& e : menu.entries)
            if (e.checked && !e.id.empty()) return e.id;
        for (const auto& e : menu.entries)
            if (!e.id.empty()) return e.id;
        return std::wstring();
    }();
    set_focus(first, focus_ring);
    touch();
}

void LibraryWindow::Impl::close_menu() {
    if (menu.owner.empty()) return;
    const std::wstring owner = menu.owner;
    if (menu.kind == L"mics") listen_to_mics(false);
    menu = {};
    set_focus(owner, focus_ring);
    touch();
}

void LibraryWindow::Impl::draw_menu() {
    if (menu.owner.empty()) return;
    clip_now = {0, 0, canvas.width(), canvas.height()};
    const TextStyle name{13, 400, c.text};
    const TextStyle fine{12, 400, c.muted};
    float width = menu.min_width;
    float height = 0;
    const auto row_height = [](const MenuEntry& e) {
        return e.id.empty() ? 32.f : e.sub.empty() ? 35.f : 52.f;
    };
    for (const auto& e : menu.entries) {
        const float extra = 18 + (e.checked ? 26.f : 0.f) + (e.meter.empty() ? 0.f : 84.f);
        width = std::max(width, canvas.measure(e.label, e.id.empty() ? fine : name).width + extra);
        if (!e.sub.empty()) width = std::max(width, canvas.measure(e.sub, fine).width + extra);
        height += row_height(e);
    }
    width = std::min({width + 2 * kMenuPad + 4, 400.f, canvas.width() - 16});
    const float content = height;
    height += 2 * kMenuPad;

    // Below its button when it fits, else on the side with more room.
    const Rect& a = menu.anchor;
    const float below = canvas.height() - a.bottom() - 14;
    const float above = a.y - 14;
    const bool up = !menu.at_point && height > below && above > below;
    height = std::min(height, menu.at_point ? canvas.height() - 16 : std::max(above, below));
    Rect r{menu.at_point ? a.x : a.right() - width, up ? a.y - height - 6 : a.bottom() + 6, width,
           height};
    r.x = std::clamp(r.x, 8.f, std::max(8.f, canvas.width() - width - 8));
    r.y = std::clamp(r.y, 8.f, std::max(8.f, canvas.height() - height - 8));
    menu.rect = r;
    menu.most = std::max(0.f, content + 2 * kMenuPad - height);
    menu.scroll = std::clamp(menu.scroll, 0.f, menu.most);

    const float shown = anim(L"menu", 1, 22);
    r.y += (1 - shown) * 8;
    canvas.shadow(r, 12, 22, .5f);
    canvas.glass(r, 12, rgb(0x2C2F36, .88f), rgb(0x1E2025, .92f), transparency);
    canvas.rim(r, 12, .34f);

    canvas.clip(r.inset(1));
    clip_now = r.inset(1);
    Item shade;  // clicks between the entries do nothing
    shade.role = Role::kNone;
    shade.rect = r;
    shade.menu = true;
    add(std::move(shade));
    float y = r.y + kMenuPad - menu.scroll;
    for (const auto& e : menu.entries) {
        const Rect row{r.x + kMenuPad, y, r.w - 2 * kMenuPad, row_height(e)};
        y += row.h;
        if (e.id.empty()) {
            TextStyle head = fine;
            canvas.text(e.label, {row.x + 9, row.y + 3, row.w - 18, row.h - 3}, head);
            continue;
        }
        const bool lit = hovered(e.id) || focus == e.id;
        if (lit || e.checked) canvas.fill(row, 6, rgb(0xFFFFFF, lit ? .1f : .06f));
        TextStyle st = name;
        if (e.danger) st.color = c.danger;
        float right = row.right() - 9;
        if (e.checked) {
            canvas.icon("M5 12.5 10 17.5 19.5 7", {right - 15, row.y + (row.h - 15) / 2, 15, 15},
                        c.accent, 2.4f);
            right -= 26;
        }
        if (!e.meter.empty()) {
            const float level = anim(L"m:" + e.meter, shown_levels[e.meter] / 100, 20);
            const Rect bar{right - 72, row.y + row.h / 2 - 2, 72, 4};
            canvas.fill(bar, 2, rgb(0x0B0C0E));
            if (level > .02f) canvas.fill({bar.x, bar.y, bar.w * level, bar.h}, 2, c.ok);
            right -= 84;
        }
        const Rect words{row.x + 9, row.y, right - row.x - 9, row.h};
        if (e.sub.empty()) {
            canvas.text(e.label, words, st);
        } else {
            canvas.text(e.label, {words.x, row.y + 7, words.w, 20}, st);
            canvas.text(e.sub, {words.x, row.y + 26, words.w, 18}, fine);
        }
        if (focus_ring && focus == e.id) canvas.stroke(row, 6, c.accent, 2);
        Item i;
        i.id = e.id;
        i.name = e.label;
        i.help = e.sub;
        i.role = Role::kMenuItem;
        i.rect = row;
        i.on = e.checked;
        i.menu = true;
        i.click = [this, act = e.act, stay = e.keeps_open] {
            if (!stay) close_menu();
            if (act) act();
        };
        add(std::move(i));
    }
    canvas.unclip();
    if (menu.most > 0) {
        const float share = r.h / (r.h + menu.most);
        canvas.fill({r.right() - 6, r.y + 6 + (r.h - 12) * (1 - share) * menu.scroll / menu.most, 3,
                     (r.h - 12) * share},
                    1.5f, rgb(0xD2D7E1, .35f));
    }
    clip_now = {0, 0, canvas.width(), canvas.height()};
}

void LibraryWindow::Impl::toast(const std::wstring& text) {
    if (!open) return;
    toast_text = text;
    toast_until = GetTickCount64() + 3200;
    anims[L"toast"] = 0;
    if (access) access->announce(text);
    touch();
}

void LibraryWindow::Impl::draw_toast() {
    if (toast_text.empty()) return;
    const bool there = GetTickCount64() < toast_until;
    const float shown = anim(L"toast", there ? 1.f : 0.f, 14);
    if (!there && shown <= .01f) {
        toast_text.clear();
        return;
    }
    TextStyle st{13, 400, c.text, Align::kCenter};
    const float width =
        std::min({canvas.measure(toast_text, st).width + 34, 520.f, canvas.width() - 40});
    const Rect r{(canvas.width() - width) / 2, canvas.height() - 66 + (1 - shown) * 10, width, 44};
    st.color.a = shown;
    canvas.fill(r, 10, rgb(0x26282E, .97f * shown));
    canvas.stroke(r, 10, rgb(0xEBEEF4, .3f * shown));
    label(L"toast", toast_text, {r.x + 12, r.y, r.w - 24, r.h}, st);
}

}  // namespace cliplite::ui
