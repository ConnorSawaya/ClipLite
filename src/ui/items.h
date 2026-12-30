#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "canvas.h"

namespace cliplite::ui {

enum class Role { kNone, kText, kButton, kToggle, kTab, kCombo, kSlider, kEdit, kMenuItem };

// Something on the window that can be used or read aloud. The window makes the
// list anew each time it draws itself; `id` ties an item to its earlier self.
struct Item {
    std::wstring id;
    Role role = Role::kButton;
    std::wstring name;
    Rect rect;
    Rect visible;        // the part of the window that shows it
    std::wstring help;   // tooltip
    std::wstring value;  // what a combo, edit field or slider holds
    bool enabled = true;
    bool on = false;
    bool menu = false;  // belongs to the open menu
    double number = 0, low = 0, high = 0, step = 1;  // slider
    bool smooth = false;  // dragging it is not held to whole steps
    float pad = 0;        // from the ends of the rect to where the knob can go
    float reach = 0;      // can be grabbed this far left and right of the rect as well
    std::function<void()> click;
    std::function<void(double)> slide;
    std::function<void(int)> move;  // arrow keys on a combo or number field: -1, +1
    std::function<void(const std::wstring&)> write;
};

// The window, as accessibility programs see it.
class AccessHost {
public:
    virtual ~AccessHost() = default;
    virtual HWND window() const = 0;
    virtual const std::vector<Item>& current_items() = 0;  // up to date
    virtual float dpi_scale() const = 0;
    virtual std::wstring focused_id() const = 0;
    virtual void focus_item(const std::wstring& id) = 0;
    // Done a moment later, so that a dialog can't block the program that asks.
    virtual void press_item(const std::wstring& id) = 0;
    virtual void set_item(const std::wstring& id, const std::wstring& text) = 0;
    virtual void set_item(const std::wstring& id, double number) = 0;
};

// Makes the window's items known to screen readers and other tools (UI Automation).
class Accessibility {
public:
    explicit Accessibility(AccessHost* host);
    ~Accessibility();
    LRESULT get_object(WPARAM wp, LPARAM lp);
    void focus_changed(const std::wstring& id);
    void announce(const std::wstring& text);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cliplite::ui
