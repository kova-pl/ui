// Win32 SystemTray host implementation using Shell_NotifyIconW + hidden message
// window + TrackPopupMenuEx, with reliable NIM_DELETE on destroy and process exit.
// Aligns with frozen x/ui/platform_services.kova contract:
//   TrayIconSpec, TrayMenuItem (Action/Checkbox/Separator/Submenu), TrayEvent.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace kova::ui_host {

enum class Win32TrayMenuItemKind : uint8_t {
    Action = 0,
    Checkbox = 1,
    Separator = 2,
    Submenu = 3,
};

struct Win32TrayMenuItemSpec {
    uint64_t id = 0;
    uint64_t parent_id = 0;
    Win32TrayMenuItemKind kind = Win32TrayMenuItemKind::Action;
    std::string label;
    bool enabled = true;
    bool checked = false;
    std::string shortcut_hint;
};

struct Win32TrayIconSpec {
    std::string icon_id;
    std::string tooltip;
    bool template_icon = false;
    std::string badge_text;
};

enum class Win32TrayEventKind : uint8_t {
    None = 0,
    IconClicked = 1,
    IconDoubleClicked = 2,
    IconRightClicked = 3,
    MenuItemActivated = 4,
    CheckboxToggled = 5,
};

struct Win32TrayEventRecord {
    Win32TrayEventKind kind = Win32TrayEventKind::None;
    uint64_t item_id = 0;
    bool checked = false;
};

#ifdef _WIN32
namespace {

constexpr UINT kTrayCallbackMsg = WM_APP + 0x101u;
constexpr wchar_t kTrayWindowClass[] = L"KovaSystemTrayHiddenMsgWindow";

std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::mutex g_active_trays_mu;
std::vector<void*> g_active_trays;
std::atomic<bool> g_atexit_registered{false};
std::atomic<UINT> g_next_tray_uid{1};

void cleanup_all_win32_trays_on_exit();

void register_active_tray(void* instance) {
    {
        std::lock_guard<std::mutex> lock(g_active_trays_mu);
        g_active_trays.push_back(instance);
    }
    bool expected = false;
    if (g_atexit_registered.compare_exchange_strong(expected, true)) {
        std::atexit(cleanup_all_win32_trays_on_exit);
    }
}

void unregister_active_tray(void* instance) {
    std::lock_guard<std::mutex> lock(g_active_trays_mu);
    g_active_trays.erase(
        std::remove(g_active_trays.begin(), g_active_trays.end(), instance),
        g_active_trays.end());
}

}  // namespace
#endif

class Win32SystemTray {
public:
    Win32SystemTray() {
#ifdef _WIN32
        uid_ = g_next_tray_uid.fetch_add(1, std::memory_order_relaxed);
        register_active_tray(this);
#endif
    }

    ~Win32SystemTray() {
        destroy();
#ifdef _WIN32
        unregister_active_tray(this);
#endif
    }

    Win32SystemTray(const Win32SystemTray&) = delete;
    Win32SystemTray& operator=(const Win32SystemTray&) = delete;

    void set_visible(bool visible) {
        visible_ = visible;
#ifdef _WIN32
        if (visible) {
            if (ensure_message_window()) {
                sync_notify_icon(true);
            }
        } else {
            remove_notify_icon();
        }
#endif
    }

    [[nodiscard]] bool visible() const noexcept { return visible_; }

    void set_icon(Win32TrayIconSpec spec) {
        icon_ = std::move(spec);
#ifdef _WIN32
        reload_icon_handle();
        if (visible_ && ensure_message_window()) {
            sync_notify_icon(false);
        }
#endif
    }

    void set_menu(std::vector<Win32TrayMenuItemSpec> items) {
        menu_items_ = std::move(items);
    }

    bool activate_menu_item(uint64_t item_id) {
        for (auto& item : menu_items_) {
            if (item.id != item_id) {
                continue;
            }
            if (!item.enabled) {
                return false;
            }
            if (item.parent_id != 0 && is_parent_disabled(item.parent_id)) {
                return false;
            }
            if (item.kind == Win32TrayMenuItemKind::Action) {
                push_event(Win32TrayEventRecord{Win32TrayEventKind::MenuItemActivated, item_id, false});
                return true;
            }
            if (item.kind == Win32TrayMenuItemKind::Checkbox) {
                item.checked = !item.checked;
                const bool next_checked = item.checked;
                push_event(Win32TrayEventRecord{Win32TrayEventKind::CheckboxToggled, item_id, next_checked});
                return true;
            }
            return false;
        }
        return false;
    }

    void push_event(Win32TrayEventRecord ev) {
        std::lock_guard<std::mutex> lock(events_mu_);
        events_.push_back(ev);
    }

    std::optional<Win32TrayEventRecord> poll_event() {
        std::lock_guard<std::mutex> lock(events_mu_);
        if (events_.empty()) {
            return std::nullopt;
        }
        Win32TrayEventRecord ev = events_.front();
        events_.pop_front();
        return ev;
    }

    void destroy() {
        visible_ = false;
#ifdef _WIN32
        remove_notify_icon();
        if (owned_hicon_) {
            DestroyIcon(owned_hicon_);
            owned_hicon_ = nullptr;
        }
        if (hwnd_) {
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
#endif
    }

#ifdef _WIN32
    void emergency_delete_icon() noexcept {
        if (icon_added_ && hwnd_) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = uid_;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            icon_added_ = false;
        }
    }
#endif

private:
    bool is_parent_disabled(uint64_t parent_id) const {
        for (const auto& item : menu_items_) {
            if (item.id == parent_id) {
                return !item.enabled;
            }
        }
        return false;
    }

#ifdef _WIN32
    static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Win32SystemTray*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self) {
            if (self->taskbar_created_msg_ != 0 && msg == self->taskbar_created_msg_) {
                if (self->visible_) {
                    self->icon_added_ = false;
                    self->sync_notify_icon(true);
                }
                return 0;
            }
            if (msg == kTrayCallbackMsg) {
                self->handle_tray_message(LOWORD(lp));
                return 0;
            }
            if (msg == WM_DESTROY) {
                self->remove_notify_icon();
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    bool ensure_message_window() {
        if (hwnd_) {
            return true;
        }
        HINSTANCE hinst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &Win32SystemTray::tray_wnd_proc;
        wc.hInstance = hinst;
        wc.lpszClassName = kTrayWindowClass;
        if (!GetClassInfoExW(hinst, kTrayWindowClass, &wc)) {
            RegisterClassExW(&wc);
        }
        taskbar_created_msg_ = RegisterWindowMessageW(L"TaskbarCreated");
        hwnd_ = CreateWindowExW(
            0, kTrayWindowClass, L"KovaTray", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hinst, nullptr);
        if (!hwnd_) {
            return false;
        }
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        return true;
    }

    void reload_icon_handle() {
        if (owned_hicon_) {
            DestroyIcon(owned_hicon_);
            owned_hicon_ = nullptr;
        }
        if (!icon_.icon_id.empty()) {
            const std::wstring wide_path = utf8_to_wide(icon_.icon_id);
            if (!wide_path.empty()) {
                HANDLE h = LoadImageW(
                    nullptr,
                    wide_path.c_str(),
                    IMAGE_ICON,
                    GetSystemMetrics(SM_CXSMICON),
                    GetSystemMetrics(SM_CYSMICON),
                    LR_LOADFROMFILE);
                if (h) {
                    owned_hicon_ = static_cast<HICON>(h);
                }
            }
        }
    }

    HICON effective_hicon() const noexcept {
        return owned_hicon_ ? owned_hicon_ : LoadIconW(nullptr, IDI_APPLICATION);
    }

    void sync_notify_icon(bool force_add) {
        if (!hwnd_) {
            return;
        }
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = uid_;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        nid.uCallbackMessage = kTrayCallbackMsg;
        nid.hIcon = effective_hicon();

        std::string tip_utf8 = icon_.tooltip;
        if (!icon_.badge_text.empty()) {
            if (!tip_utf8.empty()) {
                tip_utf8 += " ";
            }
            tip_utf8 += "[" + icon_.badge_text + "]";
        }
        const std::wstring tip_w = utf8_to_wide(tip_utf8);
        constexpr size_t kTipCap = (sizeof(nid.szTip) / sizeof(nid.szTip[0])) - 1;
        const size_t copy_len = std::min(tip_w.size(), kTipCap);
        std::wmemcpy(nid.szTip, tip_w.data(), copy_len);
        nid.szTip[copy_len] = L'\0';

        if (!icon_added_ || force_add) {
            if (Shell_NotifyIconW(NIM_ADD, &nid)) {
                icon_added_ = true;
                nid.uVersion = NOTIFYICON_VERSION_4;
                Shell_NotifyIconW(NIM_SETVERSION, &nid);
            }
        } else {
            Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    }

    void remove_notify_icon() noexcept {
        if (icon_added_ && hwnd_) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = uid_;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            icon_added_ = false;
        }
    }

    HMENU build_hmenu_for_parent(
        uint64_t parent_id,
        int depth,
        UINT& next_cmd_id,
        std::unordered_map<UINT, uint64_t>& cmd_to_item) const {
        if (depth > 8) {
            return nullptr;
        }
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return nullptr;
        }
        for (const auto& item : menu_items_) {
            if (item.parent_id != parent_id) {
                continue;
            }
            if (item.kind == Win32TrayMenuItemKind::Separator) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                continue;
            }
            std::string display = item.label;
            if (!item.shortcut_hint.empty()) {
                display += "\t" + item.shortcut_hint;
            }
            const std::wstring label_w = utf8_to_wide(display);
            UINT flags = MF_STRING;
            if (!item.enabled) {
                flags |= MF_GRAYED | MF_DISABLED;
            }
            if (item.kind == Win32TrayMenuItemKind::Submenu) {
                HMENU sub = build_hmenu_for_parent(item.id, depth + 1, next_cmd_id, cmd_to_item);
                if (sub) {
                    AppendMenuW(menu, flags | MF_POPUP, reinterpret_cast<UINT_PTR>(sub), label_w.c_str());
                }
                continue;
            }
            if (item.kind == Win32TrayMenuItemKind::Checkbox && item.checked) {
                flags |= MF_CHECKED;
            }
            if (next_cmd_id >= 65000u) {
                continue;
            }
            const UINT cmd = next_cmd_id++;
            cmd_to_item.emplace(cmd, item.id);
            AppendMenuW(menu, flags, static_cast<UINT_PTR>(cmd), label_w.c_str());
        }
        return menu;
    }

    void show_context_menu() {
        if (!hwnd_ || menu_items_.empty()) {
            return;
        }
        UINT next_cmd = 1000u;
        std::unordered_map<UINT, uint64_t> cmd_to_item;
        HMENU menu = build_hmenu_for_parent(0, 0, next_cmd, cmd_to_item);
        if (!menu) {
            return;
        }
        POINT pt{};
        GetCursorPos(&pt);
        // Required per Win32 KB135788 so clicking outside dismisses the popup menu.
        SetForegroundWindow(hwnd_);
        const UINT flags = TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY;
        const BOOL chosen = TrackPopupMenuEx(menu, flags, pt.x, pt.y, hwnd_, nullptr);
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);
        if (chosen > 0) {
            const auto it = cmd_to_item.find(static_cast<UINT>(chosen));
            if (it != cmd_to_item.end()) {
                (void)activate_menu_item(it->second);
            }
        }
    }

    void handle_tray_message(UINT tray_ev) {
        switch (tray_ev) {
            case WM_LBUTTONUP:
            case NIN_SELECT:
                push_event(Win32TrayEventRecord{Win32TrayEventKind::IconClicked, 0, false});
                break;
            case WM_LBUTTONDBLCLK:
                push_event(Win32TrayEventRecord{Win32TrayEventKind::IconDoubleClicked, 0, false});
                break;
            case WM_RBUTTONUP:
            case WM_CONTEXTMENU:
                push_event(Win32TrayEventRecord{Win32TrayEventKind::IconRightClicked, 0, false});
                show_context_menu();
                break;
            default:
                break;
        }
    }

    HWND hwnd_ = nullptr;
    HICON owned_hicon_ = nullptr;
    UINT uid_ = 1;
    UINT taskbar_created_msg_ = 0;
    bool icon_added_ = false;
#endif

    bool visible_ = false;
    Win32TrayIconSpec icon_;
    std::vector<Win32TrayMenuItemSpec> menu_items_;
    std::mutex events_mu_;
    std::deque<Win32TrayEventRecord> events_;
};

#ifdef _WIN32
namespace {
void cleanup_all_win32_trays_on_exit() {
    std::lock_guard<std::mutex> lock(g_active_trays_mu);
    for (void* ptr : g_active_trays) {
        if (ptr) {
            static_cast<Win32SystemTray*>(ptr)->emergency_delete_icon();
        }
    }
    g_active_trays.clear();
}
}  // namespace
#endif

}  // namespace kova::ui_host

// =============================================================================
// C ABI exports for Kova FFI / Desktop Host integration
// =============================================================================

extern "C" {

typedef struct kova_win32_tray_menu_item_c {
    uint64_t id;
    uint64_t parent_id;
    uint8_t kind;
    uint8_t enabled;
    uint8_t checked;
    const char* label_utf8;
    const char* shortcut_hint_utf8;
} kova_win32_tray_menu_item_c_t;

typedef struct kova_win32_tray_event_c {
    uint8_t kind;
    uint8_t checked;
    uint64_t item_id;
} kova_win32_tray_event_c_t;

uintptr_t kova_win32_tray_create(void) {
    auto* tray = new kova::ui_host::Win32SystemTray();
    return reinterpret_cast<uintptr_t>(tray);
}

void kova_win32_tray_destroy(uintptr_t handle) {
    if (!handle) {
        return;
    }
    delete reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle);
}

void kova_win32_tray_set_visible(uintptr_t handle, bool visible) {
    if (!handle) {
        return;
    }
    reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle)->set_visible(visible);
}

void kova_win32_tray_set_icon(
    uintptr_t handle,
    const char* icon_id_utf8,
    const char* tooltip_utf8,
    bool template_icon,
    const char* badge_text_utf8) {
    if (!handle) {
        return;
    }
    kova::ui_host::Win32TrayIconSpec spec;
    spec.icon_id = icon_id_utf8 ? icon_id_utf8 : "";
    spec.tooltip = tooltip_utf8 ? tooltip_utf8 : "";
    spec.template_icon = template_icon;
    spec.badge_text = badge_text_utf8 ? badge_text_utf8 : "";
    reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle)->set_icon(std::move(spec));
}

void kova_win32_tray_set_menu(
    uintptr_t handle,
    const kova_win32_tray_menu_item_c_t* items,
    size_t count) {
    if (!handle) {
        return;
    }
    std::vector<kova::ui_host::Win32TrayMenuItemSpec> vec;
    vec.reserve(count);
    for (size_t i = 0; i < count && items != nullptr; ++i) {
        kova::ui_host::Win32TrayMenuItemSpec s;
        s.id = items[i].id;
        s.parent_id = items[i].parent_id;
        s.kind = items[i].kind <= 3
                     ? static_cast<kova::ui_host::Win32TrayMenuItemKind>(items[i].kind)
                     : kova::ui_host::Win32TrayMenuItemKind::Action;
        s.enabled = items[i].enabled != 0;
        s.checked = items[i].checked != 0;
        s.label = items[i].label_utf8 ? items[i].label_utf8 : "";
        s.shortcut_hint = items[i].shortcut_hint_utf8 ? items[i].shortcut_hint_utf8 : "";
        vec.push_back(std::move(s));
    }
    reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle)->set_menu(std::move(vec));
}

bool kova_win32_tray_poll_event(uintptr_t handle, kova_win32_tray_event_c_t* out_ev) {
    if (!handle || !out_ev) {
        return false;
    }
    auto ev = reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle)->poll_event();
    if (!ev.has_value()) {
        out_ev->kind = 0;
        out_ev->checked = 0;
        out_ev->item_id = 0;
        return false;
    }
    out_ev->kind = static_cast<uint8_t>(ev->kind);
    out_ev->checked = ev->checked ? 1 : 0;
    out_ev->item_id = ev->item_id;
    return true;
}

}  // extern "C"
