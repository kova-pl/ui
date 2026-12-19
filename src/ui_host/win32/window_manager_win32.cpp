// Multi-window Win32 WindowManager for Kova UI Desktop (KOV-1778).
// Maintains an HWND handle table (unordered_map<uint64_t, HWND>) with
// WM_NCHITTEST frameless drag/resize hit-testing, WS_EX_TOOLWINDOW & owner
// modal windows, WM_DPICHANGED handling, WM_CLOSE close-veto hooks, and
// multi-monitor off-screen bounds clamping.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#endif

namespace kova::ui_host {

enum class WinWindowKind : uint8_t {
    Normal = 0,
    Modal = 1,
    Tool = 2,
    Frameless = 3,
};

struct WinWindowBounds {
    float x = 0.0f;
    float y = 0.0f;
    float w = 800.0f;
    float h = 600.0f;
    bool maximized = false;
};

struct WinDragRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

struct WinWindowConfig {
    std::string title;
    WinWindowKind kind = WinWindowKind::Normal;
    WinWindowBounds bounds{};
    uint64_t parent_id = 0;
    bool resizable = true;
    float min_w = 160.0f;
    float min_h = 120.0f;
    bool visible = true;
    bool close_veto_enabled = false;
    float frameless_titlebar_h = 36.0f;
    float frameless_resize_border = 6.0f;
};

enum class WinWmEventKind : uint8_t {
    Created = 0,
    Closed = 1,
    CloseVetoed = 2,
    Focused = 3,
    BoundsChanged = 4,
    DpiChanged = 5,
};

struct WinWmEvent {
    WinWmEventKind kind = WinWmEventKind::Created;
    uint64_t window_id = 0;
    uint32_t dpi = 96;
    float scale_factor = 1.0f;
    WinWindowBounds bounds{};
};

enum class WinNcHitZone : int32_t {
    Client = 1,      // HTCLIENT
    Caption = 2,     // HTCAPTION
    Left = 10,       // HTLEFT
    Right = 11,      // HTRIGHT
    Top = 12,        // HTTOP
    TopLeft = 13,    // HTTOPLEFT
    TopRight = 14,   // HTTOPRIGHT
    Bottom = 15,     // HTBOTTOM
    BottomLeft = 16, // HTBOTTOMLEFT
    BottomRight = 17 // HTBOTTOMRIGHT
};

using WinCloseVetoCallback = std::function<bool(uint64_t window_id)>;

namespace {

constexpr uint32_t kBaseDpi = 96;

bool contains_pt(const WinDragRect& r, float x, float y) noexcept {
    return r.w > 0.0f && r.h > 0.0f &&
           x >= r.x && x < (r.x + r.w) &&
           y >= r.y && y < (r.y + r.h);
}

WinNcHitZone evaluate_frameless_nchittest(
    float local_x,
    float local_y,
    float width,
    float height,
    bool resizable,
    bool maximized,
    float resize_border,
    float titlebar_height,
    const std::vector<WinDragRect>& drag_regions,
    const std::vector<WinDragRect>& exclude_regions) noexcept {
    if (local_x < 0.0f || local_y < 0.0f || local_x >= width || local_y >= height) {
        return WinNcHitZone::Client;
    }

    if (resizable && !maximized && resize_border > 0.0f) {
        const bool on_left = local_x < resize_border;
        const bool on_right = local_x >= (width - resize_border);
        const bool on_top = local_y < resize_border;
        const bool on_bottom = local_y >= (height - resize_border);
        if (on_top && on_left) return WinNcHitZone::TopLeft;
        if (on_top && on_right) return WinNcHitZone::TopRight;
        if (on_bottom && on_left) return WinNcHitZone::BottomLeft;
        if (on_bottom && on_right) return WinNcHitZone::BottomRight;
        if (on_left) return WinNcHitZone::Left;
        if (on_right) return WinNcHitZone::Right;
        if (on_top) return WinNcHitZone::Top;
        if (on_bottom) return WinNcHitZone::Bottom;
    }

    for (const auto& ex : exclude_regions) {
        if (contains_pt(ex, local_x, local_y)) {
            return WinNcHitZone::Client;
        }
    }

    if (!drag_regions.empty()) {
        for (const auto& dr : drag_regions) {
            if (contains_pt(dr, local_x, local_y)) {
                return WinNcHitZone::Caption;
            }
        }
        return WinNcHitZone::Client;
    }

    if (titlebar_height > 0.0f && local_y < titlebar_height) {
        return WinNcHitZone::Caption;
    }
    return WinNcHitZone::Client;
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

struct MonitorWorkRect {
    RECT work{};
    bool primary = false;
};

BOOL CALLBACK collect_monitors_proc(HMONITOR mon, HDC, LPRECT, LPARAM lparam) {
    auto* list = reinterpret_cast<std::vector<MonitorWorkRect>*>(lparam);
    MONITORINFO mi{};
    mi.cbSize = sizeof(MONITORINFO);
    if (GetMonitorInfoW(mon, &mi)) {
        list->push_back(MonitorWorkRect{mi.rcWork, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
    }
    return TRUE;
}

RECT clamp_rect_to_monitors(const WinWindowBounds& b, float min_w, float min_h) {
    const int eff_min_w = std::max(1, static_cast<int>(std::lround(min_w)));
    const int eff_min_h = std::max(1, static_cast<int>(std::lround(min_h)));
    int w = std::max(eff_min_w, static_cast<int>(std::lround(b.w)));
    int h = std::max(eff_min_h, static_cast<int>(std::lround(b.h)));
    int x = static_cast<int>(std::lround(b.x));
    int y = static_cast<int>(std::lround(b.y));

    std::vector<MonitorWorkRect> mons;
    EnumDisplayMonitors(nullptr, nullptr, collect_monitors_proc, reinterpret_cast<LPARAM>(&mons));
    if (mons.empty()) {
        return RECT{x, y, x + w, y + h};
    }

    const RECT probe{x, y, x + w, y + h};
    size_t best_idx = 0;
    int64_t best_area = -1;
    size_t primary_idx = 0;
    for (size_t i = 0; i < mons.size(); ++i) {
        if (mons[i].primary) primary_idx = i;
        RECT inter{};
        if (IntersectRect(&inter, &probe, &mons[i].work)) {
            int64_t area = static_cast<int64_t>(inter.right - inter.left) *
                           static_cast<int64_t>(inter.bottom - inter.top);
            if (area > best_area) {
                best_area = area;
                best_idx = i;
            }
        }
    }
    const RECT& work = (best_area > 0) ? mons[best_idx].work : mons[primary_idx].work;
    const int work_w = std::max<int>(1, work.right - work.left);
    const int work_h = std::max<int>(1, work.bottom - work.top);
    if (w > work_w) w = work_w;
    if (h > work_h) h = work_h;
    if (b.maximized) {
        return work;
    }
    x = std::clamp<int>(x, work.left, work.right - w);
    y = std::clamp<int>(y, work.top, work.bottom - h);
    return RECT{x, y, x + w, y + h};
}

WinWindowBounds bounds_from_hwnd(HWND hwnd) {
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    return WinWindowBounds{
        static_cast<float>(rc.left),
        static_cast<float>(rc.top),
        static_cast<float>(rc.right - rc.left),
        static_cast<float>(rc.bottom - rc.top),
        IsZoomed(hwnd) != FALSE,
    };
}

uint32_t query_hwnd_dpi(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    auto fn = u32 ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(u32, "GetDpiForWindow")) : nullptr;
    UINT dpi = fn ? fn(hwnd) : kBaseDpi;
    return dpi == 0 ? kBaseDpi : std::clamp<uint32_t>(dpi, 48u, 960u);
}
#endif

} // namespace

class Win32WindowManager {
public:
    Win32WindowManager() = default;
    ~Win32WindowManager() {
        close_all();
    }

    Win32WindowManager(const Win32WindowManager&) = delete;
    Win32WindowManager& operator=(const Win32WindowManager&) = delete;

    void set_close_veto_callback(WinCloseVetoCallback cb) {
        std::lock_guard<std::mutex> lock(mu_);
        close_veto_cb_ = std::move(cb);
    }

    uint64_t create_window(const WinWindowConfig& cfg) {
        if (!std::isfinite(cfg.bounds.x) || !std::isfinite(cfg.bounds.y) ||
            !std::isfinite(cfg.bounds.w) || !std::isfinite(cfg.bounds.h) ||
            cfg.bounds.w <= 0.0f || cfg.bounds.h <= 0.0f) {
            return 0;
        }

#ifdef _WIN32
        ensure_window_class();
        HWND parent_hwnd = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (cfg.parent_id != 0) {
                auto it = windows_.find(cfg.parent_id);
                if (it == windows_.end()) {
                    return 0;
                }
                parent_hwnd = it->second;
            }
        }

        DWORD style = WS_OVERLAPPEDWINDOW;
        DWORD ex_style = 0;
        if (!cfg.resizable) {
            style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
        }
        if (cfg.kind == WinWindowKind::Frameless) {
            style = WS_POPUP | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | (cfg.resizable ? WS_THICKFRAME : 0);
        } else if (cfg.kind == WinWindowKind::Tool) {
            style = WS_POPUP | WS_CAPTION | WS_SYSMENU | (cfg.resizable ? WS_THICKFRAME : 0);
            ex_style |= WS_EX_TOOLWINDOW;
        } else if (cfg.kind == WinWindowKind::Modal) {
            style = WS_POPUP | WS_CAPTION | WS_SYSMENU | (cfg.resizable ? WS_THICKFRAME : 0);
            ex_style |= WS_EX_DLGMODALFRAME;
        }

        const RECT rc = clamp_rect_to_monitors(cfg.bounds, cfg.min_w, cfg.min_h);
        const uint64_t id = next_id_++;

        {
            std::lock_guard<std::mutex> lock(mu_);
            Entry entry{};
            entry.id = id;
            entry.kind = cfg.kind;
            entry.parent_id = cfg.parent_id;
            entry.resizable = cfg.resizable;
            entry.close_veto_enabled = cfg.close_veto_enabled;
            entry.min_w = cfg.min_w;
            entry.min_h = cfg.min_h;
            entry.titlebar_h = cfg.frameless_titlebar_h;
            entry.resize_border = cfg.frameless_resize_border;
            entry.dpi = kBaseDpi;
            entries_.emplace(id, std::move(entry));
        }

        std::wstring title_w = utf8_to_wide(cfg.title);
        HWND hwnd = CreateWindowExW(
            ex_style,
            kWindowClassName,
            title_w.c_str(),
            style,
            rc.left,
            rc.top,
            rc.right - rc.left,
            rc.bottom - rc.top,
            parent_hwnd,
            nullptr,
            GetModuleHandleW(nullptr),
            this);

        if (!hwnd) {
            std::lock_guard<std::mutex> lock(mu_);
            entries_.erase(id);
            return 0;
        }

        const uint32_t dpi = query_hwnd_dpi(hwnd);
        {
            std::lock_guard<std::mutex> lock(mu_);
            windows_.emplace(id, hwnd);
            hwnd_to_id_.emplace(hwnd, id);
            entries_[id].dpi = dpi;
        }

        if (cfg.kind == WinWindowKind::Modal && parent_hwnd != nullptr) {
            EnableWindow(parent_hwnd, FALSE);
        }
        if (cfg.visible) {
            ShowWindow(hwnd, cfg.bounds.maximized ? SW_SHOWMAXIMIZED : SW_SHOW);
            UpdateWindow(hwnd);
        }

        push_event(WinWmEvent{
            .kind = WinWmEventKind::Created,
            .window_id = id,
            .dpi = dpi,
            .scale_factor = static_cast<float>(dpi) / static_cast<float>(kBaseDpi),
            .bounds = bounds_from_hwnd(hwnd),
        });
        return id;
#else
        std::lock_guard<std::mutex> lock(mu_);
        if (cfg.parent_id != 0 && entries_.find(cfg.parent_id) == entries_.end()) {
            return 0;
        }
        const uint64_t id = next_id_++;
        Entry entry{};
        entry.id = id;
        entry.kind = cfg.kind;
        entry.parent_id = cfg.parent_id;
        entry.resizable = cfg.resizable;
        entry.close_veto_enabled = cfg.close_veto_enabled;
        entry.min_w = cfg.min_w;
        entry.min_h = cfg.min_h;
        entry.titlebar_h = cfg.frameless_titlebar_h;
        entry.resize_border = cfg.frameless_resize_border;
        entry.dpi = kBaseDpi;
        entry.headless_bounds = cfg.bounds;
        entries_.emplace(id, std::move(entry));
        events_.push_back(WinWmEvent{
            .kind = WinWmEventKind::Created,
            .window_id = id,
            .dpi = kBaseDpi,
            .scale_factor = 1.0f,
            .bounds = cfg.bounds,
        });
        return id;
#endif
    }

    bool set_frameless_drag_regions(
        uint64_t id,
        std::vector<WinDragRect> drag_regions,
        std::vector<WinDragRect> exclude_regions) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            return false;
        }
        it->second.drag_regions = std::move(drag_regions);
        it->second.exclude_regions = std::move(exclude_regions);
        return true;
    }

    bool set_close_veto(uint64_t id, bool veto) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            return false;
        }
        it->second.close_veto_enabled = veto;
        return true;
    }

    WinNcHitZone hit_test(uint64_t id, float local_x, float local_y) const {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end() || it->second.kind != WinWindowKind::Frameless) {
            return WinNcHitZone::Client;
        }
#ifdef _WIN32
        auto wit = windows_.find(id);
        if (wit == windows_.end()) {
            return WinNcHitZone::Client;
        }
        const WinWindowBounds b = bounds_from_hwnd(wit->second);
#else
        const WinWindowBounds b = it->second.headless_bounds;
#endif
        return evaluate_frameless_nchittest(
            local_x,
            local_y,
            b.w,
            b.h,
            it->second.resizable,
            b.maximized,
            it->second.resize_border,
            it->second.titlebar_h,
            it->second.drag_regions,
            it->second.exclude_regions);
    }

    bool force_close(uint64_t id) {
#ifdef _WIN32
        HWND hwnd = nullptr;
        HWND owner_to_reenable = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto wit = windows_.find(id);
            auto eit = entries_.find(id);
            if (wit == windows_.end() || eit == entries_.end()) {
                return false;
            }
            hwnd = wit->second;
            if (eit->second.kind == WinWindowKind::Modal && eit->second.parent_id != 0) {
                auto pit = windows_.find(eit->second.parent_id);
                if (pit != windows_.end()) {
                    owner_to_reenable = pit->second;
                }
            }
            eit->second.close_veto_enabled = false;
        }
        if (owner_to_reenable != nullptr) {
            EnableWindow(owner_to_reenable, TRUE);
            SetForegroundWindow(owner_to_reenable);
        }
        DestroyWindow(hwnd);
        return true;
#else
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            return false;
        }
        WinWindowBounds b = it->second.headless_bounds;
        entries_.erase(it);
        events_.push_back(WinWmEvent{
            .kind = WinWmEventKind::Closed,
            .window_id = id,
            .dpi = kBaseDpi,
            .scale_factor = 1.0f,
            .bounds = b,
        });
        return true;
#endif
    }

    void close_all() {
        std::vector<uint64_t> ids;
        {
            std::lock_guard<std::mutex> lock(mu_);
            ids.reserve(entries_.size());
            for (const auto& [id, _] : entries_) {
                ids.push_back(id);
            }
        }
        for (uint64_t id : ids) {
            force_close(id);
        }
    }

    [[nodiscard]] size_t window_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return entries_.size();
    }

    std::optional<WinWmEvent> next_event() {
        std::lock_guard<std::mutex> lock(mu_);
        if (events_.empty()) {
            return std::nullopt;
        }
        WinWmEvent ev = events_.front();
        events_.pop_front();
        return ev;
    }

private:
    struct Entry {
        uint64_t id = 0;
        WinWindowKind kind = WinWindowKind::Normal;
        uint64_t parent_id = 0;
        bool resizable = true;
        bool close_veto_enabled = false;
        float min_w = 160.0f;
        float min_h = 120.0f;
        float titlebar_h = 36.0f;
        float resize_border = 6.0f;
        uint32_t dpi = kBaseDpi;
        WinWindowBounds headless_bounds{};
        std::vector<WinDragRect> drag_regions;
        std::vector<WinDragRect> exclude_regions;
    };

    void push_event(const WinWmEvent& ev) {
        std::lock_guard<std::mutex> lock(mu_);
        events_.push_back(ev);
    }

#ifdef _WIN32
    static constexpr const wchar_t* kWindowClassName = L"KovaUiManagedWindowClass";

    static void ensure_window_class() {
        static std::once_flag once;
        std::call_once(once, []() {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(WNDCLASSEXW);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = &Win32WindowManager::wnd_proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kWindowClassName;
            RegisterClassExW(&wc);
        });
    }

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        Win32WindowManager* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = reinterpret_cast<Win32WindowManager*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<Win32WindowManager*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->handle_message(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handle_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = hwnd_to_id_.find(hwnd);
            if (it != hwnd_to_id_.end()) {
                id = it->second;
            }
        }
        if (id == 0) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        switch (msg) {
            case WM_NCHITTEST: {
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                RECT wr{};
                GetWindowRect(hwnd, &wr);
                const float lx = static_cast<float>(pt.x - wr.left);
                const float ly = static_cast<float>(pt.y - wr.top);
                WinNcHitZone z = hit_test(id, lx, ly);
                if (z != WinNcHitZone::Client) {
                    return static_cast<LRESULT>(z);
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            case WM_DPICHANGED: {
                const uint32_t new_dpi = std::clamp<uint32_t>(HIWORD(wp), 48u, 960u);
                const auto* suggested = reinterpret_cast<const RECT*>(lp);
                if (suggested != nullptr) {
                    SetWindowPos(
                        hwnd,
                        nullptr,
                        suggested->left,
                        suggested->top,
                        suggested->right - suggested->left,
                        suggested->bottom - suggested->top,
                        SWP_NOZORDER | SWP_NOACTIVATE);
                }
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (auto it = entries_.find(id); it != entries_.end()) {
                        it->second.dpi = new_dpi;
                    }
                }
                push_event(WinWmEvent{
                    .kind = WinWmEventKind::DpiChanged,
                    .window_id = id,
                    .dpi = new_dpi,
                    .scale_factor = static_cast<float>(new_dpi) / static_cast<float>(kBaseDpi),
                    .bounds = bounds_from_hwnd(hwnd),
                });
                return 0;
            }
            case WM_CLOSE: {
                bool veto = false;
                WinCloseVetoCallback cb;
                uint32_t dpi = kBaseDpi;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    auto it = entries_.find(id);
                    if (it != entries_.end()) {
                        veto = it->second.close_veto_enabled;
                        dpi = it->second.dpi;
                    }
                    cb = close_veto_cb_;
                }
                if (!veto && cb && cb(id)) {
                    veto = true;
                }
                if (veto) {
                    push_event(WinWmEvent{
                        .kind = WinWmEventKind::CloseVetoed,
                        .window_id = id,
                        .dpi = dpi,
                        .scale_factor = static_cast<float>(dpi) / static_cast<float>(kBaseDpi),
                        .bounds = bounds_from_hwnd(hwnd),
                    });
                    return 0;
                }
                force_close(id);
                return 0;
            }
            case WM_SETFOCUS: {
                const uint32_t dpi = query_hwnd_dpi(hwnd);
                push_event(WinWmEvent{
                    .kind = WinWmEventKind::Focused,
                    .window_id = id,
                    .dpi = dpi,
                    .scale_factor = static_cast<float>(dpi) / static_cast<float>(kBaseDpi),
                    .bounds = bounds_from_hwnd(hwnd),
                });
                break;
            }
            case WM_DESTROY: {
                WinWindowBounds final_b = bounds_from_hwnd(hwnd);
                uint32_t dpi = kBaseDpi;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (auto it = entries_.find(id); it != entries_.end()) {
                        dpi = it->second.dpi;
                    }
                    hwnd_to_id_.erase(hwnd);
                    windows_.erase(id);
                    entries_.erase(id);
                }
                push_event(WinWmEvent{
                    .kind = WinWmEventKind::Closed,
                    .window_id = id,
                    .dpi = dpi,
                    .scale_factor = static_cast<float>(dpi) / static_cast<float>(kBaseDpi),
                    .bounds = final_b,
                });
                return 0;
            }
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    std::unordered_map<uint64_t, HWND> windows_;
    std::unordered_map<HWND, uint64_t> hwnd_to_id_;
#endif

    mutable std::mutex mu_;
    uint64_t next_id_ = 1;
    std::unordered_map<uint64_t, Entry> entries_;
    std::deque<WinWmEvent> events_;
    WinCloseVetoCallback close_veto_cb_;
};

} // namespace kova::ui_host
