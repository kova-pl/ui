#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "win32_accessibility.hpp"

#include <oleauto.h>
#include <uiautomationcore.h>
#include <uiautomationclient.h>
#include <uiautomationcoreapi.h>

#include <algorithm>
#include <climits>
#include <ranges>

namespace kovar::ui_host::detail {

std::shared_ptr<const UiaTree> UiaWindow::read() const {
    const auto window = hwnd();
    if (!window || !SendMessageW(window, query_message, reinterpret_cast<WPARAM>(this), 0)) return {};
    const std::lock_guard lock(mutex_);
    return hwnd() ? tree_ : nullptr;
}

void UiaWindow::publish(std::shared_ptr<const UiaTree> tree) {
    const std::lock_guard lock(mutex_);
    tree_ = std::move(tree);
}

void UiaWindow::disconnect() {
    if (const auto window = hwnd_.exchange(nullptr)) {
        publish(nullptr);
        UiaReturnRawElementProvider(window, 0, 0, nullptr);
    }
}

namespace {

HRESULT bstr(std::string_view text, BSTR* value) {
    const auto wide = utf8_to_utf16(text);
    if (wide.size() > UINT_MAX) return E_OUTOFMEMORY;
    *value = SysAllocStringLen(reinterpret_cast<const wchar_t*>(wide.data()), UINT(wide.size()));
    return *value ? S_OK : E_OUTOFMEMORY;
}

class Provider final : public IRawElementProviderSimple, public IRawElementProviderFragment,
                       public IRawElementProviderFragmentRoot, public IValueProvider {
public:
    explicit Provider(std::shared_ptr<UiaWindow> window, NodeId surface = ui::kNoNode,
                      std::string key = {})
        : window_(std::move(window)), surface_(surface), key_(std::move(key)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        *result = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(IRawElementProviderSimple)) {
            *result = static_cast<IRawElementProviderSimple*>(this);
        } else if (iid == __uuidof(IRawElementProviderFragment)) {
            *result = static_cast<IRawElementProviderFragment*>(this);
        } else if (iid == __uuidof(IRawElementProviderFragmentRoot) && !surface_) {
            *result = static_cast<IRawElementProviderFragmentRoot*>(this);
        } else if (iid == __uuidof(IValueProvider) && surface_) {
            *result = static_cast<IValueProvider*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --refs_;
        if (!refs) delete this;
        return refs;
    }

    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* result) override {
        *result = ProviderOptions_ServerSideProvider;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID pattern, IUnknown** result) override {
        *result = nullptr;
        if (!surface_ || pattern != UIA_ValuePatternId) return S_OK;
        return read([&](const UiaTree& tree, size_t i) {
            if (!tree.nodes[i].value.empty()) {
                *result = static_cast<IValueProvider*>(this);
                AddRef();
            }
            return S_OK;
        });
    }

    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* result) override {
        VariantInit(result);
        if (!surface_) return S_OK; // The HWND provider supplies window properties.
        return read([&](const UiaTree& tree, size_t i) {
            const auto& node = tree.nodes[i];
            const auto boolean = [&](bool value) {
                result->vt = VT_BOOL;
                result->boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
                return S_OK;
            };
            const auto text = [&](std::string_view value) {
                if (value.empty()) return S_OK;
                const auto hr = bstr(value, &result->bstrVal);
                if (SUCCEEDED(hr)) result->vt = VT_BSTR;
                return hr;
            };
            switch (id) {
            case UIA_ControlTypePropertyId:
                result->vt = VT_I4;
                result->lVal = win32_uia_role(node.role).control_type_id;
                break;
            case UIA_NamePropertyId: return text(node.name);
            case UIA_AutomationIdPropertyId: return text(node.key);
            case UIA_LocalizedControlTypePropertyId: return text(node.metadata.role_description);
            case UIA_ValueValuePropertyId: return text(node.value);
            case UIA_ValueIsReadOnlyPropertyId: return boolean(true);
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId: return boolean(node.role != Role::None);
            case UIA_HasKeyboardFocusPropertyId: return boolean(node.key.empty() && node.surface == tree.focus);
            case UIA_IsKeyboardFocusablePropertyId: return boolean(false);
            case UIA_IsOffscreenPropertyId: return boolean(node.bounds.w <= 0 || node.bounds.h <= 0);
            case UIA_HeadingLevelPropertyId:
                if (node.metadata.heading_level) {
                    result->vt = VT_I4;
                    result->lVal = 80050 + *node.metadata.heading_level; // HeadingLevel1 is 80051.
                }
                break;
            }
            return S_OK;
        });
    }

    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** result) override {
        *result = nullptr;
        if (surface_) return S_OK;
        const auto window = window_->hwnd();
        return window ? UiaHostProviderFromHwnd(window, result) : UIA_E_ELEMENTNOTAVAILABLE;
    }

    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection direction, IRawElementProviderFragment** result) override {
        *result = nullptr;
        return read([&](const UiaTree& tree, size_t i) {
            const auto& node = tree.nodes[i];
            switch (direction) {
            case NavigateDirection_Parent:
                if (surface_) *result = fragment(tree.nodes[node.parent]);
                break;
            case NavigateDirection_FirstChild:
            case NavigateDirection_LastChild:
                if (!node.children.empty()) *result = fragment(tree.nodes[
                    direction == NavigateDirection_FirstChild ? node.children.front() : node.children.back()]);
                break;
            case NavigateDirection_NextSibling:
            case NavigateDirection_PreviousSibling:
                if (surface_) {
                    const auto& siblings = tree.nodes[node.parent].children;
                    const auto position = std::ranges::find(siblings, i);
                    if (direction == NavigateDirection_NextSibling && position + 1 != siblings.end()) {
                        *result = fragment(tree.nodes[*(position + 1)]);
                    } else if (direction == NavigateDirection_PreviousSibling && position != siblings.begin()) {
                        *result = fragment(tree.nodes[*(position - 1)]);
                    }
                }
                break;
            }
            return S_OK;
        });
    }

    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** result) override {
        *result = nullptr;
        if (!surface_) return S_OK;
        if (key_.size() > LONG_MAX - 3) return E_INVALIDARG;
        auto* ids = SafeArrayCreateVector(VT_I4, 0, ULONG(3 + key_.size()));
        if (!ids) return E_OUTOFMEMORY;
        LONG* data = nullptr;
        const auto hr = SafeArrayAccessData(ids, reinterpret_cast<void**>(&data));
        if (FAILED(hr)) {
            SafeArrayDestroy(ids);
            return hr;
        }
        data[0] = UiaAppendRuntimeId;
        data[1] = static_cast<LONG>(surface_);
        data[2] = LONG(key_.size());
        std::ranges::copy(key_, data + 3);
        SafeArrayUnaccessData(ids);
        *result = ids;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* result) override {
        *result = {};
        return read([&](const UiaTree& tree, size_t i) -> HRESULT {
            POINT origin{};
            if (!ClientToScreen(window_->hwnd(), &origin)) return UIA_E_ELEMENTNOTAVAILABLE;
            const auto [x, y, w, h] = tree.nodes[i].bounds;
            *result = {double(origin.x) + x, double(origin.y) + y, w, h};
            return S_OK;
        });
    }

    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** result) override {
        *result = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetFocus() override { return UIA_E_NOTSUPPORTED; }

    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** result) override {
        *result = nullptr;
        if (!window_->hwnd()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!surface_) {
            *result = this;
            AddRef();
        } else {
            *result = new (std::nothrow) Provider(window_);
            if (!*result) return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y,
                                                        IRawElementProviderFragment** result) override {
        *result = nullptr;
        return read([&](const UiaTree& tree, size_t) -> HRESULT {
            POINT origin{};
            if (!ClientToScreen(window_->hwnd(), &origin)) return UIA_E_ELEMENTNOTAVAILABLE;
            x -= origin.x;
            y -= origin.y;
            for (const auto& node : std::views::reverse(tree.nodes)) {
                const auto bounds = node.bounds;
                if (x >= bounds.x && x < bounds.x + bounds.w && y >= bounds.y && y < bounds.y + bounds.h) {
                    *result = fragment(node);
                    break;
                }
            }
            return S_OK;
        });
    }

    HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** result) override {
        *result = nullptr;
        return read([&](const UiaTree& tree, size_t) {
            if (tree.focus) {
                for (const auto& node : tree.nodes) {
                    if (node.surface == tree.focus && node.key.empty()) {
                        *result = fragment(node);
                        break;
                    }
                }
            }
            return S_OK;
        });
    }

    HRESULT STDMETHODCALLTYPE SetValue(LPCWSTR) override { return UIA_E_NOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* result) override { *result = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Value(BSTR* result) override {
        *result = nullptr;
        return read([&](const UiaTree& tree, size_t i) { return bstr(tree.nodes[i].value, result); });
    }

private:
    template <typename Read>
    HRESULT read(Read read_node) const noexcept {
        try {
            const auto tree = window_->read();
            if (!tree || tree->nodes.empty()) return UIA_E_ELEMENTNOTAVAILABLE;
            for (size_t i = 0; i < tree->nodes.size(); ++i) {
                const auto& node = tree->nodes[i];
                if (node.surface == surface_ && node.key == key_) return read_node(*tree, i);
            }
            return UIA_E_ELEMENTNOTAVAILABLE;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

    Provider* fragment(const UiaNode& node) const { return new Provider(window_, node.surface, node.key); }

    std::atomic<ULONG> refs_{1};
    std::shared_ptr<UiaWindow> window_;
    NodeId surface_;
    std::string key_;
};

} // namespace

bool is_uia_root_request(LPARAM object_id) noexcept {
    return static_cast<LONG>(object_id) == UiaRootObjectId;
}

LRESULT uia_window_provider(const std::shared_ptr<UiaWindow>& window, WPARAM wparam, LPARAM lparam) {
    auto* provider = new Provider(window);
    const auto result = UiaReturnRawElementProvider(window->hwnd(), wparam, lparam, provider);
    provider->Release();
    return result;
}

} // namespace kovar::ui_host::detail
