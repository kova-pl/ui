// Win32 SystemTray host implementation using Shell_NotifyIconW + hidden tool
// window + TrackPopupMenuEx, with reliable NIM_DELETE on destroy and process exit.
// Aligns with frozen x/ui/platform_services.kova contract:
//   TrayIconSpec, TrayMenuItem (Action/Checkbox/Separator/Submenu), TrayEvent.

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <memory>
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

namespace {

constexpr size_t kMaxTrayMenuItems = 1024;
constexpr int kMaxSubmenuDepth = 8;

[[maybe_unused]] bool is_safe_local_icon_path(std::string_view p) noexcept {
    if (p.empty()) {
        return false;
    }
    for (char ch : p) {
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (uch < 0x20u || uch == 0x7fu) {
            return false;
        }
    }
    if (p.size() >= 2 && ((p[0] == '\\' && p[1] == '\\') || (p[0] == '/' && p[1] == '/'))) {
        return false;
    }
    if (p.rfind("/dev/", 0) == 0 || p.rfind("/net/", 0) == 0 || p.rfind("/proc/", 0) == 0) {
        return false;
    }
    size_t pos = 0;
    while (pos <= p.size()) {
        size_t sep = p.find_first_of("/\\", pos);
        const std::string_view seg =
            (sep == std::string_view::npos) ? p.substr(pos) : p.substr(pos, sep - pos);
        if (seg == "..") {
            return false;
        }
        if (sep == std::string_view::npos) {
            break;
        }
        pos = sep + 1;
    }
    const size_t dot = p.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= p.size()) {
        return false;
    }
    const std::string_view ext = p.substr(dot);
    if (ext.size() != 4) {
        return false;
    }
    return ext[0] == '.' &&
           std::tolower(static_cast<unsigned char>(ext[1])) == 'i' &&
           std::tolower(static_cast<unsigned char>(ext[2])) == 'c' &&
           std::tolower(static_cast<unsigned char>(ext[3])) == 'o';
}

#ifdef _WIN32

constexpr UINT kTrayCallbackMsg = WM_APP + 0x101u;
constexpr UINT kTrayDestroyMsg = WM_APP + 0x102u;
constexpr wchar_t kTrayWindowClass[] = L"KovaSystemTrayHiddenMsgWindow";

std::wstring tray_utf8_to_wide(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > static_cast<size_t>(INT_MAX)) {
        return {};
    }
    const int src_len = static_cast<int>(utf8.size());
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), src_len, nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), src_len, out.data(), needed);
    if (written <= 0) {
        return {};
    }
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

#endif

}  // namespace

class Win32SystemTray {
public:
    Win32SystemTray() {
#ifdef _WIN32
        lifetime_ = std::make_shared<TrayLifetime>();
        lifetime_->tray = this;
        lifetime_->alive = true;
        uid_ = g_next_tray_uid.fetch_add(1, std::memory_order_relaxed);
        register_active_tray(this);
#endif
    }

    ~Win32SystemTray() {
#ifdef _WIN32
        unregister_active_tray(this);
#endif
        destroy();
    }

    Win32SystemTray(const Win32SystemTray&) = delete;
    Win32SystemTray& operator=(const Win32SystemTray&) = delete;

    void set_visible(bool visible) {
#ifdef _WIN32
        LiveTrayLease lease(lifetime_);
        if (!lease) {
            return;
        }
#endif
        std::lock_guard<std::mutex> lock(state_mu_);
#ifdef _WIN32
        if (!lease.still_alive()) {
            return;
        }
#endif
        visible_ = visible;
#ifdef _WIN32
        if (visible) {
            if (ensure_message_window_locked()) {
                sync_notify_icon_locked(false);
            }
        } else {
            remove_notify_icon_locked();
        }
#endif
    }

    [[nodiscard]] bool visible() const noexcept {
        std::lock_guard<std::mutex> lock(state_mu_);
        return visible_;
    }

    void set_icon(Win32TrayIconSpec spec) {
#ifdef _WIN32
        LiveTrayLease lease(lifetime_);
        if (!lease) {
            return;
        }
#endif
        std::lock_guard<std::mutex> lock(state_mu_);
#ifdef _WIN32
        if (!lease.still_alive()) {
            return;
        }
#endif
        icon_ = std::move(spec);
#ifdef _WIN32
        reload_icon_handle_locked();
        if (visible_ && ensure_message_window_locked()) {
            sync_notify_icon_locked(false);
        }
#endif
    }

    void set_menu(std::vector<Win32TrayMenuItemSpec> items) {
        std::lock_guard<std::mutex> lock(state_mu_);
        menu_items_ = std::move(items);
    }

    bool activate_menu_item(uint64_t item_id) {
        std::optional<Win32TrayEventRecord> pending_ev;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            for (auto& item : menu_items_) {
                if (item.id != item_id) {
                    continue;
                }
                if (!item.enabled) {
                    return false;
                }
                if (item.parent_id != 0 && is_parent_disabled_locked(item.parent_id)) {
                    return false;
                }
                if (item.kind == Win32TrayMenuItemKind::Action) {
                    pending_ev = Win32TrayEventRecord{Win32TrayEventKind::MenuItemActivated, item_id, false};
                    break;
                }
                if (item.kind == Win32TrayMenuItemKind::Checkbox) {
                    item.checked = !item.checked;
                    pending_ev = Win32TrayEventRecord{Win32TrayEventKind::CheckboxToggled, item_id, item.checked};
                    break;
                }
                return false;
            }
        }
        if (pending_ev.has_value()) {
            push_event(*pending_ev);
            return true;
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
#ifdef _WIN32
        std::shared_ptr<TrayLifetime> life = lifetime_;
        if (life) {
            std::lock_guard<std::mutex> lock(life->mu);
            life->alive = false;
            life->tray = nullptr;
        }
        destroying_.store(true, std::memory_order_release);
        HWND hwnd_to_destroy = nullptr;
        DWORD tid = 0;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            visible_ = false;
            remove_notify_icon_locked();
            if (owned_hicon_) {
                DestroyIcon(owned_hicon_);
                owned_hicon_ = nullptr;
            }
            hwnd_to_destroy = hwnd_;
            tid = owner_tid_;
            hwnd_ = nullptr;
            owner_tid_ = 0;
        }
        if (hwnd_to_destroy) {
            if (IsWindow(hwnd_to_destroy)) {
                if (tid == 0) {
                    tid = GetWindowThreadProcessId(hwnd_to_destroy, nullptr);
                }
                if (tid != 0 && tid != GetCurrentThreadId()) {
                    // Synchronously unbind HWND lifetime and destroy HWND on the owning thread.
                    SendMessageW(hwnd_to_destroy, kTrayDestroyMsg, 0, 0);
                } else {
                    EndMenu();
                    unbind_tray_hwnd(hwnd_to_destroy);
                    SetWindowLongPtrW(hwnd_to_destroy, GWLP_USERDATA, 0);
                    DestroyWindow(hwnd_to_destroy);
                }
            }
            unbind_tray_hwnd(hwnd_to_destroy);
        }
        // Wait for any in-flight WndProc callback on other threads (e.g. unwinding
        // from a nested modal TrackPopupMenuEx loop) before Win32SystemTray is freed.
        if (life) {
            std::unique_lock<std::mutex> lock(life->mu);
            const size_t self_depth = current_thread_depth(life.get());
            life->cv.wait(lock, [&] { return life->in_flight <= self_depth; });
        }
#else
        std::lock_guard<std::mutex> lock(state_mu_);
        visible_ = false;
#endif
    }

#ifdef _WIN32
    [[nodiscard]] HWND message_window_handle() const noexcept {
        std::lock_guard<std::mutex> lock(state_mu_);
        return hwnd_;
    }

    void emergency_delete_icon() noexcept {
        try {
            std::lock_guard<std::mutex> lock(state_mu_);
            remove_notify_icon_locked();
        } catch (...) {
        }
    }
#endif

private:
    bool is_parent_disabled_locked(uint64_t parent_id) const {
        std::array<uint64_t, kMaxSubmenuDepth> visited{};
        uint64_t cur = parent_id;
        for (int depth = 0; depth < kMaxSubmenuDepth && cur != 0; ++depth) {
            for (int i = 0; i < depth; ++i) {
                if (visited[static_cast<size_t>(i)] == cur) {
                    return false;
                }
            }
            visited[static_cast<size_t>(depth)] = cur;
            bool found = false;
            for (const auto& item : menu_items_) {
                if (item.id == cur) {
                    if (!item.enabled) {
                        return true;
                    }
                    cur = item.parent_id;
                    found = true;
                    break;
                }
            }
            if (!found) {
                return false;
            }
        }
        return false;
    }

#ifdef _WIN32
    struct TrayLifetime {
        std::mutex mu;
        std::condition_variable cv;
        Win32SystemTray* tray = nullptr;
        bool alive = false;
        size_t in_flight = 0;
    };

    static std::unordered_map<const TrayLifetime*, size_t>& thread_local_depths() {
        thread_local std::unordered_map<const TrayLifetime*, size_t> depths;
        return depths;
    }

    static size_t current_thread_depth(const TrayLifetime* state) noexcept {
        if (!state) {
            return 0;
        }
        auto& m = thread_local_depths();
        auto it = m.find(state);
        return it == m.end() ? 0 : it->second;
    }

    static void inc_thread_depth(const TrayLifetime* state) {
        if (state) {
            ++thread_local_depths()[state];
        }
    }

    static void dec_thread_depth(const TrayLifetime* state) noexcept {
        if (!state) {
            return;
        }
        auto& m = thread_local_depths();
        auto it = m.find(state);
        if (it != m.end()) {
            if (it->second <= 1) {
                m.erase(it);
            } else {
                --it->second;
            }
        }
    }

    struct LiveTrayLease {
        std::shared_ptr<TrayLifetime> state;
        Win32SystemTray* tray = nullptr;

        explicit LiveTrayLease(std::shared_ptr<TrayLifetime> s) : state(std::move(s)) {
            if (!state) {
                return;
            }
            std::lock_guard<std::mutex> lock(state->mu);
            if (state->alive && state->tray) {
                ++state->in_flight;
                tray = state->tray;
                inc_thread_depth(state.get());
            }
        }

        ~LiveTrayLease() {
            if (tray && state) {
                dec_thread_depth(state.get());
                std::lock_guard<std::mutex> lock(state->mu);
                if (--state->in_flight == 0 || !state->alive) {
                    state->cv.notify_all();
                }
            }
        }

        LiveTrayLease(const LiveTrayLease&) = delete;
        LiveTrayLease& operator=(const LiveTrayLease&) = delete;
        explicit operator bool() const noexcept { return tray != nullptr; }

        [[nodiscard]] bool still_alive() const noexcept {
            if (!state) {
                return false;
            }
            std::lock_guard<std::mutex> lock(state->mu);
            return state->alive && state->tray != nullptr;
        }
    };

    static std::mutex& tray_hwnd_map_mu() {
        static std::mutex mu;
        return mu;
    }

    static std::unordered_map<HWND, std::shared_ptr<TrayLifetime>>& tray_hwnd_map() {
        static std::unordered_map<HWND, std::shared_ptr<TrayLifetime>> map;
        return map;
    }

    static void bind_tray_hwnd(HWND hwnd, const std::shared_ptr<TrayLifetime>& life) {
        if (!hwnd || !life) {
            return;
        }
        std::lock_guard<std::mutex> lock(tray_hwnd_map_mu());
        tray_hwnd_map()[hwnd] = life;
    }

    static std::shared_ptr<TrayLifetime> lookup_tray_hwnd(HWND hwnd) {
        if (!hwnd) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(tray_hwnd_map_mu());
        auto it = tray_hwnd_map().find(hwnd);
        return it == tray_hwnd_map().end() ? nullptr : it->second;
    }

    static void unbind_tray_hwnd(HWND hwnd) {
        if (!hwnd) {
            return;
        }
        std::lock_guard<std::mutex> lock(tray_hwnd_map_mu());
        tray_hwnd_map().erase(hwnd);
    }

    static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        try {
            if (msg == kTrayDestroyMsg) {
                EndMenu();
                unbind_tray_hwnd(hwnd);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                if (IsWindow(hwnd)) {
                    DestroyWindow(hwnd);
                }
                return 1;
            }
            std::shared_ptr<TrayLifetime> life = lookup_tray_hwnd(hwnd);
            if (msg == WM_NCDESTROY) {
                unbind_tray_hwnd(hwnd);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                if (life) {
                    LiveTrayLease lease(std::move(life));
                    if (lease) {
                        std::lock_guard<std::mutex> lock(lease.tray->state_mu_);
                        if (lease.tray->hwnd_ == hwnd) {
                            lease.tray->hwnd_ = nullptr;
                            lease.tray->owner_tid_ = 0;
                        }
                    }
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (life) {
                LiveTrayLease lease(std::move(life));
                if (!lease) {
                    if (msg == WM_DESTROY) {
                        unbind_tray_hwnd(hwnd);
                        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                    }
                    return DefWindowProcW(hwnd, msg, wp, lp);
                }
                Win32SystemTray* self = lease.tray;
                if (self->taskbar_created_msg_ != 0 && msg == self->taskbar_created_msg_) {
                    std::lock_guard<std::mutex> lock(self->state_mu_);
                    if (self->visible_ && lease.still_alive()) {
                        self->icon_added_ = false;
                        self->notify_v4_ = false;
                        self->sync_notify_icon_locked(true);
                    }
                    return 0;
                }
                if (msg == kTrayCallbackMsg) {
                    self->handle_tray_message(LOWORD(lp), wp, lease);
                    return 0;
                }
                if (msg == WM_DESTROY) {
                    unbind_tray_hwnd(hwnd);
                    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                    std::lock_guard<std::mutex> lock(self->state_mu_);
                    self->remove_notify_icon_locked();
                    if (self->hwnd_ == hwnd) {
                        self->hwnd_ = nullptr;
                        self->owner_tid_ = 0;
                    }
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    bool ensure_message_window_locked() {
        if (destroying_.load(std::memory_order_acquire)) {
            return false;
        }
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
        // Top-level hidden tool window (never ShowWindow): no taskbar/Alt-Tab entry,
        // receives HWND_BROADCAST TaskbarCreated messages, and supports SetForegroundWindow.
        hwnd_ = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kTrayWindowClass,
            L"KovaTray",
            WS_POPUP,
            0, 0, 0, 0,
            nullptr,
            nullptr,
            hinst,
            nullptr);
        if (!hwnd_) {
            return false;
        }
        owner_tid_ = GetCurrentThreadId();
        bind_tray_hwnd(hwnd_, lifetime_);
        return true;
    }

    void reload_icon_handle_locked() {
        if (owned_hicon_) {
            DestroyIcon(owned_hicon_);
            owned_hicon_ = nullptr;
        }
        if (is_safe_local_icon_path(icon_.icon_id)) {
            const std::wstring wide_path = tray_utf8_to_wide(icon_.icon_id);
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

    HICON effective_hicon_locked() const noexcept {
        return owned_hicon_ ? owned_hicon_ : LoadIconW(nullptr, IDI_APPLICATION);
    }

    void sync_notify_icon_locked(bool force_add) {
        if (!hwnd_) {
            return;
        }
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = uid_;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        nid.uCallbackMessage = kTrayCallbackMsg;
        nid.hIcon = effective_hicon_locked();

        std::string tip_utf8 = icon_.tooltip;
        if (!icon_.badge_text.empty()) {
            if (!tip_utf8.empty()) {
                tip_utf8 += " ";
            }
            tip_utf8 += "[" + icon_.badge_text + "]";
        }
        const std::wstring tip_w = tray_utf8_to_wide(tip_utf8);
        constexpr size_t kTipCap = (sizeof(nid.szTip) / sizeof(nid.szTip[0])) - 1;
        size_t copy_len = std::min(tip_w.size(), kTipCap);
        if (copy_len > 0 && tip_w[copy_len - 1] >= 0xD800 && tip_w[copy_len - 1] <= 0xDBFF) {
            --copy_len;
        }
        std::wmemcpy(nid.szTip, tip_w.data(), copy_len);
        nid.szTip[copy_len] = L'\0';

        if (icon_added_ && !force_add) {
            if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
                return;
            }
        }
        notify_v4_ = false;
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            icon_added_ = true;
            NOTIFYICONDATAW ver_nid{};
            ver_nid.cbSize = sizeof(ver_nid);
            ver_nid.hWnd = hwnd_;
            ver_nid.uID = uid_;
            ver_nid.uVersion = NOTIFYICON_VERSION_4;
            notify_v4_ = (Shell_NotifyIconW(NIM_SETVERSION, &ver_nid) != FALSE);
        } else {
            icon_added_ = false;
        }
    }

    void remove_notify_icon_locked() noexcept {
        notify_v4_ = false;
        if (icon_added_ && hwnd_) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = uid_;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            icon_added_ = false;
        }
    }

    static HMENU build_hmenu_for_parent(
        const std::vector<Win32TrayMenuItemSpec>& items,
        uint64_t parent_id,
        int depth,
        std::array<uint64_t, kMaxSubmenuDepth + 1>& ancestors,
        UINT& next_cmd_id,
        std::unordered_map<UINT, uint64_t>& cmd_to_item) {
        if (depth > kMaxSubmenuDepth) {
            return nullptr;
        }
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return nullptr;
        }
        for (const auto& item : items) {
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
            const std::wstring label_w = tray_utf8_to_wide(display);
            UINT flags = MF_STRING;
            if (!item.enabled) {
                flags |= MF_GRAYED | MF_DISABLED;
            }
            if (item.kind == Win32TrayMenuItemKind::Submenu) {
                bool valid_sub = (item.id != 0 && item.id != parent_id && depth < kMaxSubmenuDepth);
                for (int a = 0; valid_sub && a <= depth; ++a) {
                    if (ancestors[static_cast<size_t>(a)] == item.id) {
                        valid_sub = false;
                    }
                }
                if (valid_sub) {
                    ancestors[static_cast<size_t>(depth + 1)] = item.id;
                    HMENU sub = build_hmenu_for_parent(
                        items, item.id, depth + 1, ancestors, next_cmd_id, cmd_to_item);
                    if (sub) {
                        if (!AppendMenuW(menu, flags | MF_POPUP, reinterpret_cast<UINT_PTR>(sub), label_w.c_str())) {
                            DestroyMenu(sub);
                        }
                    }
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

    void show_context_menu(POINT pt, const LiveTrayLease& lease) {
        HWND hwnd = nullptr;
        std::vector<Win32TrayMenuItemSpec> items_snapshot;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            hwnd = hwnd_;
            items_snapshot = menu_items_;
        }
        if (!hwnd || items_snapshot.empty()) {
            return;
        }
        UINT next_cmd = 1000u;
        std::unordered_map<UINT, uint64_t> cmd_to_item;
        std::array<uint64_t, kMaxSubmenuDepth + 1> ancestors{};
        ancestors[0] = 0;
        HMENU menu = build_hmenu_for_parent(items_snapshot, 0, 0, ancestors, next_cmd, cmd_to_item);
        if (!menu) {
            return;
        }
        // Required per Win32 KB135788 so clicking outside dismisses the popup menu.
        SetForegroundWindow(hwnd);
        const UINT flags = TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY;
        const BOOL chosen = TrackPopupMenuEx(menu, flags, pt.x, pt.y, hwnd, nullptr);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);
        if (!lease.still_alive()) {
            return;
        }
        if (chosen > 0) {
            const auto it = cmd_to_item.find(static_cast<UINT>(chosen));
            if (it != cmd_to_item.end()) {
                (void)activate_menu_item(it->second);
            }
        }
    }

    void handle_tray_message(UINT tray_ev, WPARAM wp, const LiveTrayLease& lease) {
        bool is_v4 = false;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            is_v4 = notify_v4_;
        }
        if (is_v4) {
            switch (tray_ev) {
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    push_event(Win32TrayEventRecord{Win32TrayEventKind::IconClicked, 0, false});
                    break;
                case WM_LBUTTONDBLCLK:
                    push_event(Win32TrayEventRecord{Win32TrayEventKind::IconDoubleClicked, 0, false});
                    break;
                case WM_CONTEXTMENU: {
                    POINT pt{
                        static_cast<LONG>(static_cast<short>(LOWORD(wp))),
                        static_cast<LONG>(static_cast<short>(HIWORD(wp))),
                    };
                    if (pt.x == 0 && pt.y == 0) {
                        POINT cur{};
                        if (GetCursorPos(&cur)) {
                            pt = cur;
                        }
                    }
                    push_event(Win32TrayEventRecord{Win32TrayEventKind::IconRightClicked, 0, false});
                    show_context_menu(pt, lease);
                    break;
                }
                default:
                    break;
            }
            return;
        }

        switch (tray_ev) {
            case WM_LBUTTONUP:
                push_event(Win32TrayEventRecord{Win32TrayEventKind::IconClicked, 0, false});
                break;
            case WM_LBUTTONDBLCLK:
                push_event(Win32TrayEventRecord{Win32TrayEventKind::IconDoubleClicked, 0, false});
                break;
            case WM_RBUTTONUP: {
                POINT pt{};
                GetCursorPos(&pt);
                push_event(Win32TrayEventRecord{Win32TrayEventKind::IconRightClicked, 0, false});
                show_context_menu(pt, lease);
                break;
            }
            default:
                break;
        }
    }

    HWND hwnd_ = nullptr;
    DWORD owner_tid_ = 0;
    HICON owned_hicon_ = nullptr;
    UINT uid_ = 1;
    UINT taskbar_created_msg_ = 0;
    bool icon_added_ = false;
    bool notify_v4_ = false;
    std::atomic<bool> destroying_{false};
    std::shared_ptr<TrayLifetime> lifetime_;
#endif

    mutable std::mutex state_mu_;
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

uintptr_t kova_win32_tray_create(void) noexcept {
    try {
        auto* tray = new kova::ui_host::Win32SystemTray();
        return reinterpret_cast<uintptr_t>(tray);
    } catch (...) {
        return 0;
    }
}

void kova_win32_tray_destroy(uintptr_t handle) noexcept {
    if (!handle) {
        return;
    }
    try {
        delete reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle);
    } catch (...) {
    }
}

void kova_win32_tray_set_visible(uintptr_t handle, bool visible) noexcept {
    if (!handle) {
        return;
    }
    try {
        reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle)->set_visible(visible);
    } catch (...) {
    }
}

void kova_win32_tray_set_icon(
    uintptr_t handle,
    const char* icon_id_utf8,
    const char* tooltip_utf8,
    bool template_icon,
    const char* badge_text_utf8) noexcept {
    if (!handle) {
        return;
    }
    try {
        kova::ui_host::Win32TrayIconSpec spec;
        spec.icon_id = icon_id_utf8 ? icon_id_utf8 : "";
        spec.tooltip = tooltip_utf8 ? tooltip_utf8 : "";
        spec.template_icon = template_icon;
        spec.badge_text = badge_text_utf8 ? badge_text_utf8 : "";
        reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle)->set_icon(std::move(spec));
    } catch (...) {
    }
}

void kova_win32_tray_set_menu(
    uintptr_t handle,
    const kova_win32_tray_menu_item_c_t* items,
    size_t count) noexcept {
    if (!handle) {
        return;
    }
    if (count > 0 && items == nullptr) {
        return;
    }
    try {
        const size_t safe_count = std::min(count, kova::ui_host::kMaxTrayMenuItems);
        std::vector<kova::ui_host::Win32TrayMenuItemSpec> vec;
        vec.reserve(safe_count);
        for (size_t i = 0; i < safe_count; ++i) {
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
    } catch (...) {
    }
}

bool kova_win32_tray_poll_event(uintptr_t handle, kova_win32_tray_event_c_t* out_ev) noexcept {
    if (out_ev != nullptr) {
        *out_ev = {};
    }
    if (!handle || !out_ev) {
        return false;
    }
    try {
        auto ev = reinterpret_cast<kova::ui_host::Win32SystemTray*>(handle)->poll_event();
        if (!ev.has_value()) {
            return false;
        }
        out_ev->kind = static_cast<uint8_t>(ev->kind);
        out_ev->checked = ev->checked ? 1 : 0;
        out_ev->item_id = ev->item_id;
        return true;
    } catch (...) {
        *out_ev = {};
        return false;
    }
}

}  // extern "C"
