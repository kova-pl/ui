#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "win32_accessibility.hpp"
#include <oleauto.h>
#include <uiautomationclient.h>
#include <uiautomationcore.h>
#include <uiautomationcoreapi.h>
#include <algorithm>
#include <climits>
#include <ranges>
namespace kova::ui_host::detail {
std::shared_ptr<const UiaTree> UiaWindow::read() const {
    const auto w = hwnd();
    if (!w || !SendMessageW(w, query_message, reinterpret_cast<WPARAM>(this), 0)) return {};
    const std::lock_guard lk(mutex_);
    return hwnd() ? tree_ : nullptr;
}
void UiaWindow::publish(std::shared_ptr<const UiaTree> t) { const std::lock_guard lk(mutex_); tree_ = std::move(t); }
void UiaWindow::disconnect() {
    if (const auto w = hwnd_.exchange(nullptr)) { publish(nullptr); UiaReturnRawElementProvider(w, 0, 0, nullptr); }
}
namespace {
HRESULT bstr(std::string_view text, BSTR* val) {
    const auto wide = utf8_to_utf16(text);
    if (wide.size() > UINT_MAX) return E_OUTOFMEMORY;
    *val = SysAllocStringLen(reinterpret_cast<const wchar_t*>(wide.data()), UINT(wide.size()));
    return *val ? S_OK : E_OUTOFMEMORY;
}
class Provider final : public IRawElementProviderSimple, public IRawElementProviderFragment,
                       public IRawElementProviderFragmentRoot, public IValueProvider {
public:
    explicit Provider(std::shared_ptr<UiaWindow> win, NodeId surf = ui::kNoNode, std::string key = {})
        : window_(std::move(win)), surface_(surf), key_(std::move(key)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override {
        *out = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(IRawElementProviderSimple)) *out = static_cast<IRawElementProviderSimple*>(this);
        else if (iid == __uuidof(IRawElementProviderFragment)) *out = static_cast<IRawElementProviderFragment*>(this);
        else if (iid == __uuidof(IRawElementProviderFragmentRoot) && !surface_) *out = static_cast<IRawElementProviderFragmentRoot*>(this);
        else if (iid == __uuidof(IValueProvider) && surface_) *out = static_cast<IValueProvider*>(this);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { const ULONG r = --refs_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* r) noexcept override { *r = ProviderOptions_ServerSideProvider; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID pat, IUnknown** out) noexcept override {
        *out = nullptr;
        if (!surface_ || pat != UIA_ValuePatternId) return S_OK;
        return read([&](const UiaTree& t, size_t i) {
            if (!t.nodes[i].value.empty()) { *out = static_cast<IValueProvider*>(this); AddRef(); }
            return S_OK;
        });
    }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* out) noexcept override {
        VariantInit(out);
        if (!surface_) return S_OK;
        return read([&](const UiaTree& t, size_t i) {
            const auto& n = t.nodes[i];
            const auto flag = [&](bool v) { out->vt = VT_BOOL; out->boolVal = v ? VARIANT_TRUE : VARIANT_FALSE; return S_OK; };
            const auto str = [&](std::string_view v) {
                if (v.empty()) return S_OK;
                const auto hr = bstr(v, &out->bstrVal);
                if (SUCCEEDED(hr)) out->vt = VT_BSTR;
                return hr;
            };
            switch (id) {
            case UIA_ControlTypePropertyId: out->vt = VT_I4; out->lVal = win32_uia_role(n.role).control_type_id; break;
            case UIA_NamePropertyId: return str(n.name);
            case UIA_AutomationIdPropertyId: return str(n.key);
            case UIA_LocalizedControlTypePropertyId: return str(n.metadata.role_description);
            case UIA_ValueValuePropertyId: return str(n.value);
            case UIA_ValueIsReadOnlyPropertyId: return flag(true);
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId: return flag(n.role != Role::None);
            case UIA_HasKeyboardFocusPropertyId: return flag(n.key.empty() && n.surface == t.focus);
            case UIA_IsKeyboardFocusablePropertyId: return flag(false);
            case UIA_IsOffscreenPropertyId: return flag(n.bounds.w <= 0 || n.bounds.h <= 0);
            case UIA_HeadingLevelPropertyId:
                if (n.metadata.heading_level) { out->vt = VT_I4; out->lVal = 80050 + *n.metadata.heading_level; }
                break;
            }
            return S_OK;
        });
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** out) noexcept override {
        *out = nullptr;
        if (surface_) return S_OK;
        const auto w = window_->hwnd();
        return w ? UiaHostProviderFromHwnd(w, out) : UIA_E_ELEMENTNOTAVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection dir, IRawElementProviderFragment** out) noexcept override {
        *out = nullptr;
        return read([&](const UiaTree& t, size_t i) {
            const auto& n = t.nodes[i];
            switch (dir) {
            case NavigateDirection_Parent: if (surface_) *out = fragment(t.nodes[n.parent]); break;
            case NavigateDirection_FirstChild:
            case NavigateDirection_LastChild:
                if (!n.children.empty()) *out = fragment(t.nodes[dir == NavigateDirection_FirstChild ? n.children.front() : n.children.back()]);
                break;
            case NavigateDirection_NextSibling:
            case NavigateDirection_PreviousSibling:
                if (surface_) {
                    const auto& sibs = t.nodes[n.parent].children;
                    const auto pos = std::ranges::find(sibs, i);
                    if (dir == NavigateDirection_NextSibling && pos + 1 != sibs.end()) *out = fragment(t.nodes[*(pos + 1)]);
                    else if (dir == NavigateDirection_PreviousSibling && pos != sibs.begin()) *out = fragment(t.nodes[*(pos - 1)]);
                }
                break;
            }
            return S_OK;
        });
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** out) noexcept override {
        *out = nullptr;
        if (!surface_) return S_OK;
        if (key_.size() > LONG_MAX - 3) return E_INVALIDARG;
        auto* ids = SafeArrayCreateVector(VT_I4, 0, ULONG(3 + key_.size()));
        if (!ids) return E_OUTOFMEMORY;
        LONG* d = nullptr;
        const auto hr = SafeArrayAccessData(ids, reinterpret_cast<void**>(&d));
        if (FAILED(hr)) { SafeArrayDestroy(ids); return hr; }
        d[0] = UiaAppendRuntimeId; d[1] = LONG(surface_); d[2] = LONG(key_.size());
        std::ranges::copy(key_, d + 3);
        SafeArrayUnaccessData(ids); *out = ids; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* out) noexcept override {
        *out = {};
        return read([&](const UiaTree& t, size_t i) -> HRESULT {
            POINT o{}; if (!ClientToScreen(window_->hwnd(), &o)) return UIA_E_ELEMENTNOTAVAILABLE;
            const auto [x, y, w, h] = t.nodes[i].bounds;
            *out = {double(o.x) + x, double(o.y) + y, w, h}; return S_OK;
        });
    }
    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** out) noexcept override { *out = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetFocus() noexcept override { return UIA_E_NOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** out) noexcept override {
        *out = nullptr;
        if (!window_->hwnd()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!surface_) { *out = this; AddRef(); }
        else { *out = new (std::nothrow) Provider(window_); if (!*out) return E_OUTOFMEMORY; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** out) noexcept override {
        *out = nullptr;
        return read([&](const UiaTree& t, size_t) -> HRESULT {
            POINT o{}; if (!ClientToScreen(window_->hwnd(), &o)) return UIA_E_ELEMENTNOTAVAILABLE;
            x -= o.x; y -= o.y;
            for (const auto& n : std::views::reverse(t.nodes)) {
                if (x >= n.bounds.x && x < n.bounds.x + n.bounds.w && y >= n.bounds.y && y < n.bounds.y + n.bounds.h) {
                    *out = fragment(n); break;
                }
            }
            return S_OK;
        });
    }
    HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** out) noexcept override {
        *out = nullptr;
        return read([&](const UiaTree& t, size_t) {
            if (t.focus) {
                for (const auto& n : t.nodes) if (n.surface == t.focus && n.key.empty()) { *out = fragment(n); break; }
            }
            return S_OK;
        });
    }
    HRESULT STDMETHODCALLTYPE SetValue(LPCWSTR) noexcept override { return UIA_E_NOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* out) noexcept override { *out = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Value(BSTR* out) noexcept override {
        *out = nullptr; return read([&](const UiaTree& t, size_t i) { return bstr(t.nodes[i].value, out); });
    }
private:
    template <typename F> HRESULT read(F fn) const noexcept {
        try {
            const auto t = window_->read();
            if (!t || t->nodes.empty()) return UIA_E_ELEMENTNOTAVAILABLE;
            for (size_t i = 0; i < t->nodes.size(); ++i)
                if (t->nodes[i].surface == surface_ && t->nodes[i].key == key_) return fn(*t, i);
            return UIA_E_ELEMENTNOTAVAILABLE;
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; } catch (...) { return E_FAIL; }
    }
    Provider* fragment(const UiaNode& n) const { return new Provider(window_, n.surface, n.key); }
    std::atomic<ULONG> refs_{1};
    std::shared_ptr<UiaWindow> window_;
    NodeId surface_;
    std::string key_;
};
} // namespace
bool is_uia_root_request(LPARAM object_id) noexcept { return static_cast<LONG>(object_id) == UiaRootObjectId; }
LRESULT uia_window_provider(const std::shared_ptr<UiaWindow>& win, WPARAM wp, LPARAM lp) {
    auto* p = new Provider(win);
    const auto r = UiaReturnRawElementProvider(win->hwnd(), wp, lp, p);
    p->Release();
    return r;
}
} // namespace kova::ui_host::detail
