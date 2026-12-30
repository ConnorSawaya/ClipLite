#include <windows.h>

#include <uiautomation.h>
#include <wrl/implements.h>

#include <algorithm>
#include <iterator>

#include "items.h"

namespace cliplite::ui {

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;

namespace {

// Outlives the window as long as another program holds one of our elements.
struct Link {
    AccessHost* host = nullptr;
};
using LinkPtr = std::shared_ptr<Link>;

void set_text(VARIANT* out, const std::wstring& s) {
    out->vt = VT_BSTR;
    out->bstrVal = SysAllocString(s.c_str());
}
void set_bool(VARIANT* out, bool b) {
    out->vt = VT_BOOL;
    out->boolVal = b ? VARIANT_TRUE : VARIANT_FALSE;
}

using ProviderFlags = Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>;

// The window (empty id) or one of its items.
class Element
    : public Microsoft::WRL::RuntimeClass<
          ProviderFlags, IRawElementProviderSimple, IRawElementProviderFragment,
          IRawElementProviderFragmentRoot, IInvokeProvider, IToggleProvider, IValueProvider,
          IRangeValueProvider, ISelectionItemProvider> {
public:
    Element(LinkPtr link, std::wstring id) : link_(std::move(link)), id_(std::move(id)) {}

    // IRawElementProviderSimple
    STDMETHODIMP get_ProviderOptions(ProviderOptions* out) override {
        *out = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider |
                                            ProviderOptions_UseComThreading);
        return S_OK;
    }
    STDMETHODIMP GetPatternProvider(PATTERNID pattern, IUnknown** out) override {
        *out = nullptr;
        if (root()) return S_OK;
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        bool has = false;
        switch (pattern) {
            case UIA_InvokePatternId:
                has = item->role == Role::kButton || item->role == Role::kCombo ||
                      item->role == Role::kMenuItem;
                break;
            case UIA_TogglePatternId: has = item->role == Role::kToggle; break;
            case UIA_SelectionItemPatternId: has = item->role == Role::kTab; break;
            case UIA_ValuePatternId:
                has = item->role == Role::kEdit || item->role == Role::kCombo ||
                      (item->role == Role::kButton && !item->value.empty());
                break;
            case UIA_RangeValuePatternId: has = item->role == Role::kSlider; break;
            default: break;
        }
        if (has) *out = CastToUnknown();
        if (*out) (*out)->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetPropertyValue(PROPERTYID property, VARIANT* out) override {
        VariantInit(out);
        if (root()) {
            if (property == UIA_ControlTypePropertyId) {
                out->vt = VT_I4;
                out->lVal = UIA_WindowControlTypeId;
            }
            return S_OK;
        }
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        const bool usable = item->role != Role::kText;
        switch (property) {
            case UIA_AutomationIdPropertyId: set_text(out, item->id); break;
            case UIA_NamePropertyId: set_text(out, item->name); break;
            case UIA_HelpTextPropertyId: set_text(out, item->help); break;
            case UIA_IsEnabledPropertyId: set_bool(out, item->enabled); break;
            case UIA_IsKeyboardFocusablePropertyId: set_bool(out, usable && item->enabled); break;
            case UIA_HasKeyboardFocusPropertyId:
                set_bool(out, usable && link_->host->focused_id() == id_);
                break;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId: set_bool(out, true); break;
            case UIA_IsOffscreenPropertyId:
                set_bool(out, !item->rect.overlaps(item->visible));
                break;
            case UIA_LiveSettingPropertyId:
                if (item->id == L"status-text") {
                    out->vt = VT_I4;
                    out->lVal = Polite;
                }
                break;
            case UIA_ControlTypePropertyId: {
                static const std::pair<Role, long> types[] = {
                    {Role::kText, UIA_TextControlTypeId},
                    {Role::kButton, UIA_ButtonControlTypeId},
                    {Role::kToggle, UIA_CheckBoxControlTypeId},
                    {Role::kTab, UIA_TabItemControlTypeId},
                    {Role::kCombo, UIA_ComboBoxControlTypeId},
                    {Role::kSlider, UIA_SliderControlTypeId},
                    {Role::kEdit, UIA_EditControlTypeId},
                    {Role::kMenuItem, UIA_MenuItemControlTypeId}};
                out->vt = VT_I4;
                for (const auto& [role, type] : types)
                    if (role == item->role) out->lVal = type;
                break;
            }
            default: break;
        }
        return S_OK;
    }
    STDMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** out) override {
        *out = nullptr;
        if (!link_->host) return UIA_E_ELEMENTNOTAVAILABLE;
        return root() ? UiaHostProviderFromHwnd(link_->host->window(), out) : S_OK;
    }

    // IRawElementProviderFragment
    STDMETHODIMP Navigate(NavigateDirection direction, IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!link_->host) return UIA_E_ELEMENTNOTAVAILABLE;
        const std::vector<Item>& all = link_->host->current_items();
        std::vector<const Item*> shown;
        for (const Item& i : all)
            if (i.role != Role::kNone) shown.push_back(&i);
        if (root()) {
            if (shown.empty()) return S_OK;
            if (direction == NavigateDirection_FirstChild) return give(shown.front()->id, out);
            if (direction == NavigateDirection_LastChild) return give(shown.back()->id, out);
            return S_OK;
        }
        if (direction == NavigateDirection_Parent) return give({}, out);
        const auto me = std::find_if(shown.begin(), shown.end(),
                                     [this](const Item* i) { return i->id == id_; });
        if (me == shown.end()) return S_OK;
        if (direction == NavigateDirection_NextSibling && std::next(me) != shown.end())
            return give((*std::next(me))->id, out);
        if (direction == NavigateDirection_PreviousSibling && me != shown.begin())
            return give((*std::prev(me))->id, out);
        return S_OK;
    }
    STDMETHODIMP GetRuntimeId(SAFEARRAY** out) override {
        *out = nullptr;
        if (root()) return S_OK;
        const size_t hash = std::hash<std::wstring>()(id_);
        int parts[] = {UiaAppendRuntimeId, static_cast<int>(hash), static_cast<int>(hash >> 32)};
        *out = SafeArrayCreateVector(VT_I4, 0, 3);
        for (LONG i = 0; *out && i < 3; ++i) SafeArrayPutElement(*out, &i, &parts[i]);
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP get_BoundingRectangle(UiaRect* out) override {
        *out = {};
        if (root()) return S_OK;
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        const float s = link_->host->dpi_scale();
        POINT corner{};
        ClientToScreen(link_->host->window(), &corner);
        *out = {corner.x + item->rect.x * s, corner.y + item->rect.y * s, item->rect.w * s,
                item->rect.h * s};
        return S_OK;
    }
    STDMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** out) override {
        *out = nullptr;
        return S_OK;
    }
    STDMETHODIMP SetFocus() override {
        if (!find()) return root() ? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
        link_->host->focus_item(id_);
        return S_OK;
    }
    STDMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** out) override {
        *out = nullptr;
        if (!link_->host) return UIA_E_ELEMENTNOTAVAILABLE;
        return Make<Element>(link_, std::wstring()).CopyTo(out);
    }

    // IRawElementProviderFragmentRoot
    STDMETHODIMP ElementProviderFromPoint(double x, double y,
                                          IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!link_->host) return UIA_E_ELEMENTNOTAVAILABLE;
        POINT corner{};
        ClientToScreen(link_->host->window(), &corner);
        const float s = link_->host->dpi_scale();
        const float px = static_cast<float>(x - corner.x) / s;
        const float py = static_cast<float>(y - corner.y) / s;
        const auto& all = link_->host->current_items();
        for (auto i = all.rbegin(); i != all.rend(); ++i) {
            if (!i->rect.contains(px, py) || !i->visible.contains(px, py)) continue;
            return give(i->role == Role::kNone ? std::wstring() : i->id, out);
        }
        return give({}, out);
    }
    STDMETHODIMP GetFocus(IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!link_->host) return UIA_E_ELEMENTNOTAVAILABLE;
        const std::wstring id = link_->host->focused_id();
        return id.empty() ? S_OK : give(id, out);
    }

    // What can be done with it
    STDMETHODIMP Invoke() override { return press(); }
    STDMETHODIMP Toggle() override { return press(); }
    STDMETHODIMP get_ToggleState(ToggleState* out) override {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = item->on ? ToggleState_On : ToggleState_Off;
        return S_OK;
    }
    STDMETHODIMP Select() override { return press(); }
    STDMETHODIMP AddToSelection() override { return press(); }
    STDMETHODIMP RemoveFromSelection() override { return UIA_E_INVALIDOPERATION; }
    STDMETHODIMP get_IsSelected(BOOL* out) override {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = item->on;
        return S_OK;
    }
    STDMETHODIMP get_SelectionContainer(IRawElementProviderSimple** out) override {
        *out = nullptr;
        return S_OK;
    }
    STDMETHODIMP SetValue(LPCWSTR text) override {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!item->enabled) return UIA_E_ELEMENTNOTENABLED;
        if (!item->write) return UIA_E_INVALIDOPERATION;
        link_->host->set_item(id_, std::wstring(text ? text : L""));
        return S_OK;
    }
    STDMETHODIMP get_Value(BSTR* out) override {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = SysAllocString(item->value.c_str());
        return S_OK;
    }
    STDMETHODIMP get_IsReadOnly(BOOL* out) override {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = !item->write && !item->slide;
        return S_OK;
    }
    STDMETHODIMP SetValue(double number) override {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!item->enabled) return UIA_E_ELEMENTNOTENABLED;
        link_->host->set_item(id_, std::clamp(number, item->low, item->high));
        return S_OK;
    }
    STDMETHODIMP get_Value(double* out) override { return number(&Item::number, out); }
    STDMETHODIMP get_Maximum(double* out) override { return number(&Item::high, out); }
    STDMETHODIMP get_Minimum(double* out) override { return number(&Item::low, out); }
    STDMETHODIMP get_LargeChange(double* out) override { return number(&Item::step, out); }
    STDMETHODIMP get_SmallChange(double* out) override { return number(&Item::step, out); }

private:
    bool root() const { return id_.empty(); }
    const Item* find() const {
        if (!link_->host || root()) return nullptr;
        for (const Item& i : link_->host->current_items())
            if (i.id == id_ && i.role != Role::kNone) return &i;
        return nullptr;
    }
    HRESULT press() {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!item->enabled) return UIA_E_ELEMENTNOTENABLED;
        link_->host->press_item(id_);
        return S_OK;
    }
    HRESULT number(double Item::*field, double* out) {
        const Item* item = find();
        if (!item) return UIA_E_ELEMENTNOTAVAILABLE;
        *out = item->*field;
        return S_OK;
    }
    HRESULT give(const std::wstring& id, IRawElementProviderFragment** out) {
        return Make<Element>(link_, id).CopyTo(out);
    }

    const LinkPtr link_;
    const std::wstring id_;
};

}  // namespace

struct Accessibility::Impl {
    LinkPtr link = std::make_shared<Link>();
    ComPtr<IRawElementProviderSimple> element(const std::wstring& id) {
        ComPtr<IRawElementProviderSimple> out;
        Make<Element>(link, id).As(&out);
        return out;
    }
};

Accessibility::Accessibility(AccessHost* host) : impl_(std::make_unique<Impl>()) {
    impl_->link->host = host;
}

Accessibility::~Accessibility() {
    UiaReturnRawElementProvider(impl_->link->host->window(), 0, 0, nullptr);
    impl_->link->host = nullptr;
}

LRESULT Accessibility::get_object(WPARAM wp, LPARAM lp) {
    return UiaReturnRawElementProvider(impl_->link->host->window(), wp, lp,
                                       impl_->element({}).Get());
}

void Accessibility::focus_changed(const std::wstring& id) {
    if (!id.empty() && UiaClientsAreListening())
        UiaRaiseAutomationEvent(impl_->element(id).Get(), UIA_AutomationFocusChangedEventId);
}

void Accessibility::announce(const std::wstring& text) {
    if (!UiaClientsAreListening()) return;
    const BSTR words = SysAllocString(text.c_str());
    const BSTR kind = SysAllocString(L"toast");
    UiaRaiseNotificationEvent(impl_->element({}).Get(), NotificationKind_ActionCompleted,
                              NotificationProcessing_MostRecent, words, kind);
    SysFreeString(words);
    SysFreeString(kind);
}

}  // namespace cliplite::ui
