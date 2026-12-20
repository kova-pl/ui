// Multi-window Win32 WindowManager for Kova UI Desktop (KOV-1778).
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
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

enum class WinWindowKind : uint8_t { Normal = 0, Modal = 1, Tool = 2, Frameless = 3 };
struct WinWindowBounds { float x = 0, y = 0, w = 800, h = 600; bool maximized = false; };
struct WinDragRect { float x = 0, y = 0, w = 0, h = 0; };
struct WinWindowConfig {
    std::string title; WinWindowKind kind = WinWindowKind::Normal; WinWindowBounds bounds{};
    uint64_t parent_id = 0; bool resizable = true; float min_w = 160, min_h = 120;
    bool visible = true, close_veto_enabled = false; float frameless_titlebar_h = 36, frameless_resize_border = 6;
};
enum class WinWmEventKind : uint8_t { Created = 0, Closed = 1, CloseVetoed = 2, Focused = 3, BoundsChanged = 4, DpiChanged = 5 };
struct WinWmEvent { WinWmEventKind kind = WinWmEventKind::Created; uint64_t window_id = 0; uint32_t dpi = 96; float scale_factor = 1; WinWindowBounds bounds{}; };
enum class WinNcHitZone : int32_t { Client = 1, Caption = 2, Left = 10, Right = 11, Top = 12, TopLeft = 13, TopRight = 14, Bottom = 15, BottomLeft = 16, BottomRight = 17 };
using WinCloseVetoCallback = std::function<bool(uint64_t)>;

namespace {
constexpr uint32_t kBaseDpi = 96;
bool valid_bounds(const WinWindowBounds& b) noexcept {
    return std::isfinite(b.x) && std::isfinite(b.y) && std::isfinite(b.w) && std::isfinite(b.h) && b.w > 0 && b.h > 0;
}
float sanitize_dim(float v, float fb) noexcept { return (std::isfinite(v) && v > 0) ? v : fb; }
bool contains_pt(const WinDragRect& r, float x, float y) noexcept {
    return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.w) && std::isfinite(r.h) &&
           r.w > 0 && r.h > 0 && x >= r.x && x < (r.x + r.w) && y >= r.y && y < (r.y + r.h);
}
WinNcHitZone evaluate_frameless_nchittest(
    float lx, float ly, float w, float h, bool resizable, bool maximized, float border, float tbh,
    const std::vector<WinDragRect>& drags, const std::vector<WinDragRect>& excls) noexcept {
    if (!std::isfinite(lx) || !std::isfinite(ly) || !std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0 || lx < 0 || ly < 0 || lx >= w || ly >= h)
        return WinNcHitZone::Client;
    const float eb = (std::isfinite(border) && border > 0) ? std::min(border, std::min(w, h) * 0.25f) : 0.0f;
    if (resizable && !maximized && eb > 0) {
        const bool l = lx < eb, r = lx >= (w - eb), t = ly < eb, b = ly >= (h - eb);
        if (t && l) { return WinNcHitZone::TopLeft; } if (t && r) { return WinNcHitZone::TopRight; }
        if (b && l) { return WinNcHitZone::BottomLeft; } if (b && r) { return WinNcHitZone::BottomRight; }
        if (l) { return WinNcHitZone::Left; } if (r) { return WinNcHitZone::Right; }
        if (t) { return WinNcHitZone::Top; } if (b) { return WinNcHitZone::Bottom; }
    }
    for (const auto& ex : excls) if (contains_pt(ex, lx, ly)) return WinNcHitZone::Client;
    if (!drags.empty()) {
        for (const auto& dr : drags) if (contains_pt(dr, lx, ly)) return WinNcHitZone::Caption;
        return WinNcHitZone::Client;
    }
    return (std::isfinite(tbh) && tbh > 0 && ly < tbh) ? WinNcHitZone::Caption : WinNcHitZone::Client;
}
#ifdef _WIN32
constexpr int kCoordLimit = 10000000;
int clamp_float_to_int(float v, int lo, int hi) noexcept {
    if (!std::isfinite(v)) return lo;
    return static_cast<int>(std::llround(std::clamp<double>(static_cast<double>(v), static_cast<double>(lo), static_cast<double>(hi))));
}
std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}
struct MonitorWorkRect { RECT work{}; bool primary = false; };
BOOL CALLBACK collect_monitors_proc(HMONITOR mon, HDC, LPRECT, LPARAM lp) {
    try {
        auto* list = reinterpret_cast<std::vector<MonitorWorkRect>*>(lp);
        if (!list) return FALSE;
        MONITORINFO mi{sizeof(MONITORINFO), {}, {}, 0};
        if (GetMonitorInfoW(mon, &mi)) list->push_back({mi.rcWork, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
        return TRUE;
    } catch (...) { return FALSE; }
}
uint32_t query_hwnd_dpi(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    auto fn = u32 ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(u32, "GetDpiForWindow")) : nullptr;
    UINT dpi = (fn && hwnd) ? fn(hwnd) : kBaseDpi;
    return dpi == 0 ? kBaseDpi : std::clamp<uint32_t>(dpi, 48u, 960u);
}
RECT clamp_rect_to_monitors(const WinWindowBounds& b, float min_w, float min_h, float scale) {
    const float s = (std::isfinite(scale) && scale > 0.1f) ? scale : 1.0f;
    const int mw = std::max(1, clamp_float_to_int(sanitize_dim(min_w, 160) * s, 1, kCoordLimit));
    const int mh = std::max(1, clamp_float_to_int(sanitize_dim(min_h, 120) * s, 1, kCoordLimit));
    int w = std::max(mw, clamp_float_to_int(b.w * s, 1, kCoordLimit));
    int h = std::max(mh, clamp_float_to_int(b.h * s, 1, kCoordLimit));
    int x = clamp_float_to_int(b.x * s, -kCoordLimit, kCoordLimit), y = clamp_float_to_int(b.y * s, -kCoordLimit, kCoordLimit);
    std::vector<MonitorWorkRect> mons;
    EnumDisplayMonitors(nullptr, nullptr, collect_monitors_proc, reinterpret_cast<LPARAM>(&mons));
    if (mons.empty()) return RECT{x, y, x + w, y + h};
    const RECT probe{x, y, x + w, y + h};
    size_t best_idx = 0, primary_idx = 0; int64_t best_area = -1;
    for (size_t i = 0; i < mons.size(); ++i) {
        if (mons[i].primary) primary_idx = i;
        RECT inter{};
        if (IntersectRect(&inter, &probe, &mons[i].work)) {
            int64_t area = static_cast<int64_t>(inter.right - inter.left) * (inter.bottom - inter.top);
            if (area > best_area) { best_area = area; best_idx = i; }
        }
    }
    const RECT& work = (best_area > 0) ? mons[best_idx].work : mons[primary_idx].work;
    w = std::min<int>(w, std::max<int>(1, static_cast<int>(work.right - work.left)));
    h = std::min<int>(h, std::max<int>(1, static_cast<int>(work.bottom - work.top)));
    if (b.maximized) return work;
    x = std::clamp<int>(x, static_cast<int>(work.left), std::max<int>(static_cast<int>(work.left), static_cast<int>(work.right) - w));
    y = std::clamp<int>(y, static_cast<int>(work.top), std::max<int>(static_cast<int>(work.top), static_cast<int>(work.bottom) - h));
    return RECT{x, y, x + w, y + h};
}
WinWindowBounds bounds_from_hwnd(HWND hwnd, uint32_t dpi) noexcept {
    RECT rc{}; GetWindowRect(hwnd, &rc);
    const float s = static_cast<float>(std::clamp<uint32_t>(dpi, 48u, 960u)) / static_cast<float>(kBaseDpi);
    return {static_cast<float>(rc.left) / s, static_cast<float>(rc.top) / s,
            static_cast<float>(rc.right - rc.left) / s, static_cast<float>(rc.bottom - rc.top) / s, IsZoomed(hwnd) != FALSE};
}
#endif
} // namespace

class Win32WindowManager {
public:
    Win32WindowManager() : lifetime_(std::make_shared<WinWmLifetime>()) {
        lifetime_->mgr = this;
        lifetime_->alive = true;
    }
    ~Win32WindowManager() {
        destroying_.store(true, std::memory_order_release);
        std::shared_ptr<WinWmLifetime> life = lifetime_;
        if (life) {
            std::lock_guard<std::mutex> lock(life->mu);
            life->alive = false;
            life->mgr = nullptr;
        }
#ifdef _WIN32
        struct DestroyItem { HWND hwnd = nullptr; HWND modal_owner = nullptr; };
        std::vector<DestroyItem> to_destroy;
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::vector<uint64_t> roots;
            for (const auto& [id, e] : entries_) {
                if (e.parent_id == 0 || entries_.find(e.parent_id) == entries_.end()) roots.push_back(id);
            }
            std::vector<uint64_t> order;
            for (uint64_t r : roots) collect_descendants_bottom_up_locked(r, order);
            for (uint64_t wid : order) {
                HWND h = nullptr;
                if (auto wit = windows_.find(wid); wit != windows_.end()) h = wit->second;
                HWND owner = nullptr;
                if (auto eit = entries_.find(wid); eit != entries_.end()) {
                    if (eit->second.kind == WinWindowKind::Modal && eit->second.parent_id != 0) {
                        if (auto pit = windows_.find(eit->second.parent_id); pit != windows_.end()) owner = pit->second;
                    }
                }
                if (h) to_destroy.push_back({h, owner});
                if (h) hwnd_to_id_.erase(h);
                windows_.erase(wid);
                entries_.erase(wid);
            }
            for (const auto& [id, h] : windows_) {
                (void)id;
                if (h) to_destroy.push_back({h, nullptr});
            }
            windows_.clear();
            hwnd_to_id_.clear();
            entries_.clear();
        }
        for (const auto& item : to_destroy) {
            destroy_hwnd_sync(item.hwnd);
            unbind_wm_hwnd(item.hwnd);
            if (item.modal_owner && IsWindow(item.modal_owner)) {
                EnableWindow(item.modal_owner, TRUE);
            }
        }
#else
        {
            std::lock_guard<std::mutex> lock(mu_);
            entries_.clear();
        }
#endif
        if (life) {
            std::unique_lock<std::mutex> lock(life->mu);
            const size_t self_depth = current_thread_depth(life.get());
            life->cv.wait(lock, [&] { return life->in_flight <= self_depth; });
        }
    }
    Win32WindowManager(const Win32WindowManager&) = delete;
    Win32WindowManager& operator=(const Win32WindowManager&) = delete;

    void set_close_veto_callback(WinCloseVetoCallback cb) { std::lock_guard<std::mutex> lock(mu_); close_veto_cb_ = std::move(cb); }

    uint64_t create_window(const WinWindowConfig& cfg) {
        LiveWinWmLease lease(lifetime_);
        if (!lease || !valid_bounds(cfg.bounds)) return 0;
        const float min_w = sanitize_dim(cfg.min_w, 160), min_h = sanitize_dim(cfg.min_h, 120);
        const float border = (std::isfinite(cfg.frameless_resize_border) && cfg.frameless_resize_border >= 0) ? cfg.frameless_resize_border : 6.0f;
#ifdef _WIN32
        ensure_window_class();
        HWND parent_hwnd = nullptr; uint32_t init_dpi = kBaseDpi;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (cfg.parent_id != 0) {
                auto it = windows_.find(cfg.parent_id);
                if (it == windows_.end()) return 0;
                parent_hwnd = it->second; init_dpi = query_hwnd_dpi(parent_hwnd);
            }
        }
        DWORD style = WS_OVERLAPPEDWINDOW, ex_style = 0;
        if (!cfg.resizable) style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
        if (cfg.kind == WinWindowKind::Frameless) style = WS_POPUP | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | (cfg.resizable ? WS_THICKFRAME : 0);
        else if (cfg.kind == WinWindowKind::Tool) { style = WS_POPUP | WS_CAPTION | WS_SYSMENU | (cfg.resizable ? WS_THICKFRAME : 0); ex_style |= WS_EX_TOOLWINDOW; }
        else if (cfg.kind == WinWindowKind::Modal) { style = WS_POPUP | WS_CAPTION | WS_SYSMENU | (cfg.resizable ? WS_THICKFRAME : 0); ex_style |= WS_EX_DLGMODALFRAME; }
        const RECT rc = clamp_rect_to_monitors(cfg.bounds, min_w, min_h, static_cast<float>(init_dpi) / kBaseDpi);
        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            id = next_id_++;
            entries_.emplace(id, Entry{id, cfg.kind, cfg.parent_id, cfg.resizable, cfg.close_veto_enabled,
                min_w, min_h, sanitize_dim(cfg.frameless_titlebar_h, 36), border, init_dpi, cfg.bounds, {}, {}});
        }
        CreateParams params{lifetime_, id};
        std::wstring title_w = utf8_to_wide(cfg.title);
        HWND hwnd = CreateWindowExW(ex_style, kWindowClassName, title_w.c_str(), style,
            rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, parent_hwnd, nullptr, GetModuleHandleW(nullptr), &params);
        if (!lease.still_alive()) {
            if (hwnd) {
                destroy_hwnd_sync(hwnd);
                unbind_wm_hwnd(hwnd);
            }
            return 0;
        }
        if (!hwnd) {
            std::lock_guard<std::mutex> lock(mu_);
            if (auto wit = windows_.find(id); wit != windows_.end()) { hwnd_to_id_.erase(wit->second); windows_.erase(wit); }
            entries_.erase(id); return 0;
        }
        const uint32_t dpi = query_hwnd_dpi(hwnd);
        bool aborted = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!lease.still_alive() || destroying_.load(std::memory_order_acquire)) {
                hwnd_to_id_.erase(hwnd);
                windows_.erase(id);
                entries_.erase(id);
                aborted = true;
            } else {
                windows_[id] = hwnd; hwnd_to_id_[hwnd] = id;
                if (auto it = entries_.find(id); it != entries_.end()) it->second.dpi = dpi;
            }
        }
        if (aborted) {
            destroy_hwnd_sync(hwnd);
            unbind_wm_hwnd(hwnd);
            return 0;
        }
        if (cfg.kind == WinWindowKind::Modal && parent_hwnd) EnableWindow(parent_hwnd, FALSE);
        if (cfg.visible) { ShowWindow(hwnd, cfg.bounds.maximized ? SW_SHOWMAXIMIZED : SW_SHOW); UpdateWindow(hwnd); }
        push_event({WinWmEventKind::Created, id, dpi, static_cast<float>(dpi) / kBaseDpi, bounds_from_hwnd(hwnd, dpi)});
        return id;
#else
        std::lock_guard<std::mutex> lock(mu_);
        if (cfg.parent_id != 0 && entries_.find(cfg.parent_id) == entries_.end()) return 0;
        const uint64_t id = next_id_++;
        entries_.emplace(id, Entry{id, cfg.kind, cfg.parent_id, cfg.resizable, cfg.close_veto_enabled,
            min_w, min_h, sanitize_dim(cfg.frameless_titlebar_h, 36), border, kBaseDpi, cfg.bounds, {}, {}});
        events_.push_back({WinWmEventKind::Created, id, kBaseDpi, 1.0f, cfg.bounds});
        return id;
#endif
    }

    bool set_bounds(uint64_t id, const WinWindowBounds& bounds) {
        LiveWinWmLease lease(lifetime_);
        if (!lease || !valid_bounds(bounds)) return false;
#ifdef _WIN32
        HWND hwnd = nullptr; float min_w = 160, min_h = 120; uint32_t dpi = kBaseDpi;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto wit = windows_.find(id); auto eit = entries_.find(id);
            if (wit == windows_.end() || eit == entries_.end()) return false;
            hwnd = wit->second; min_w = eit->second.min_w; min_h = eit->second.min_h; dpi = eit->second.dpi;
        }
        const RECT rc = clamp_rect_to_monitors(bounds, min_w, min_h, static_cast<float>(dpi) / kBaseDpi);
        SetWindowPos(hwnd, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, SWP_NOZORDER | SWP_NOACTIVATE);
        ShowWindow(hwnd, bounds.maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
        return true;
#else
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) return false;
        WinWindowBounds nb = bounds;
        nb.w = std::max(nb.w, it->second.min_w); nb.h = std::max(nb.h, it->second.min_h);
        it->second.headless_bounds = nb;
        events_.push_back({WinWmEventKind::BoundsChanged, id, it->second.dpi, static_cast<float>(it->second.dpi) / kBaseDpi, nb});
        return true;
#endif
    }

    bool set_frameless_drag_regions(uint64_t id, std::vector<WinDragRect> drags, std::vector<WinDragRect> excls) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) return false;
        it->second.drag_regions = std::move(drags); it->second.exclude_regions = std::move(excls);
        return true;
    }

    bool set_close_veto(uint64_t id, bool veto) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) return false;
        it->second.close_veto_enabled = veto;
        return true;
    }

    WinNcHitZone hit_test(uint64_t id, float local_x, float local_y) const {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end() || it->second.kind != WinWindowKind::Frameless) return WinNcHitZone::Client;
#ifdef _WIN32
        auto wit = windows_.find(id);
        if (wit == windows_.end()) return WinNcHitZone::Client;
        const WinWindowBounds b = bounds_from_hwnd(wit->second, it->second.dpi);
#else
        const WinWindowBounds b = it->second.headless_bounds;
#endif
        return evaluate_frameless_nchittest(local_x, local_y, b.w, b.h, it->second.resizable, b.maximized,
            it->second.resize_border, it->second.titlebar_h, it->second.drag_regions, it->second.exclude_regions);
    }

    bool request_close(uint64_t id) {
        LiveWinWmLease lease(lifetime_);
        if (!lease) return false;
#ifdef _WIN32
        HWND hwnd = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto wit = windows_.find(id);
            if (wit == windows_.end() || has_live_modal_child_locked(id)) return false;
            hwnd = wit->second;
        }
        SendMessageW(hwnd, WM_CLOSE, 0, 0);
        if (!lease.still_alive()) return false;
        std::lock_guard<std::mutex> lock(mu_);
        return entries_.find(id) == entries_.end();
#else
        bool veto = false; WinCloseVetoCallback cb; uint32_t dpi = kBaseDpi; WinWindowBounds b{};
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = entries_.find(id);
            if (it == entries_.end() || has_live_modal_child_locked(id)) return false;
            veto = it->second.close_veto_enabled; dpi = it->second.dpi; b = it->second.headless_bounds; cb = close_veto_cb_;
        }
        if (!veto && cb) { try { if (cb(id)) veto = true; } catch (...) { veto = true; } }
        if (!lease.still_alive()) return false;
        if (veto) { push_event({WinWmEventKind::CloseVetoed, id, dpi, static_cast<float>(dpi) / kBaseDpi, b}); return false; }
        return force_close(id);
#endif
    }

    bool force_close(uint64_t id) {
        LiveWinWmLease lease(lifetime_);
        if (!lease) return false;
        std::vector<uint64_t> order;
#ifdef _WIN32
        std::vector<std::pair<uint64_t, HWND>> targets;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (entries_.find(id) == entries_.end()) return false;
            collect_descendants_bottom_up_locked(id, order);
            targets.reserve(order.size());
            for (uint64_t cid : order) {
                if (auto eit = entries_.find(cid); eit != entries_.end()) eit->second.close_veto_enabled = false;
                HWND h = nullptr;
                if (auto wit = windows_.find(cid); wit != windows_.end()) h = wit->second;
                targets.emplace_back(cid, h);
            }
        }
        for (const auto& [cid, h] : targets) {
            if (h && IsWindow(h)) destroy_hwnd_sync(h);
            if (!lease.still_alive()) return false;
            if (!h || !IsWindow(h)) {
                if (h) unbind_wm_hwnd(h);
                std::lock_guard<std::mutex> lock(mu_);
                if (h) hwnd_to_id_.erase(h);
                windows_.erase(cid);
                entries_.erase(cid);
            }
        }
        return true;
#else
        std::lock_guard<std::mutex> lock(mu_);
        if (entries_.find(id) == entries_.end()) return false;
        collect_descendants_bottom_up_locked(id, order);
        for (uint64_t cid : order) {
            auto it = entries_.find(cid);
            if (it == entries_.end()) continue;
            events_.push_back({WinWmEventKind::Closed, cid, it->second.dpi, static_cast<float>(it->second.dpi) / kBaseDpi, it->second.headless_bounds});
            entries_.erase(it);
        }
        return true;
#endif
    }

    void close_all() {
        std::vector<uint64_t> roots;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto& [id, e] : entries_) if (e.parent_id == 0 || entries_.find(e.parent_id) == entries_.end()) roots.push_back(id);
        }
        for (uint64_t id : roots) force_close(id);
    }

    [[nodiscard]] size_t window_count() const { std::lock_guard<std::mutex> lock(mu_); return entries_.size(); }
#ifdef _WIN32
    [[nodiscard]] HWND native_handle(uint64_t id) const {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = windows_.find(id);
        return it == windows_.end() ? nullptr : it->second;
    }
#endif

    std::optional<WinWmEvent> next_event() {
        std::lock_guard<std::mutex> lock(mu_);
        if (events_.empty()) return std::nullopt;
        WinWmEvent ev = events_.front(); events_.pop_front(); return ev;
    }

private:
    struct Entry {
        uint64_t id = 0; WinWindowKind kind = WinWindowKind::Normal; uint64_t parent_id = 0;
        bool resizable = true, close_veto_enabled = false;
        float min_w = 160, min_h = 120, titlebar_h = 36, resize_border = 6; uint32_t dpi = kBaseDpi;
        WinWindowBounds headless_bounds{}; std::vector<WinDragRect> drag_regions, exclude_regions;
    };

    bool has_live_modal_child_locked(uint64_t pid, uint64_t excl = 0) const {
        for (const auto& [cid, e] : entries_) if (cid != excl && e.parent_id == pid && e.kind == WinWindowKind::Modal) return true;
        return false;
    }
    void collect_descendants_bottom_up_locked(uint64_t root_id, std::vector<uint64_t>& out) const {
        for (const auto& [cid, e] : entries_) if (e.parent_id == root_id && cid != root_id) collect_descendants_bottom_up_locked(cid, out);
        out.push_back(root_id);
    }
    void push_event(const WinWmEvent& ev) { std::lock_guard<std::mutex> lock(mu_); events_.push_back(ev); }

    struct WinWmLifetime {
        std::mutex mu;
        std::condition_variable cv;
        Win32WindowManager* mgr = nullptr;
        bool alive = false;
        size_t in_flight = 0;
    };
    static std::unordered_map<const WinWmLifetime*, size_t>& thread_local_depths() {
        thread_local std::unordered_map<const WinWmLifetime*, size_t> depths;
        return depths;
    }
    static size_t current_thread_depth(const WinWmLifetime* state) noexcept {
        if (!state) return 0;
        auto& m = thread_local_depths();
        auto it = m.find(state);
        return it == m.end() ? 0 : it->second;
    }
    static void inc_thread_depth(const WinWmLifetime* state) {
        if (state) ++thread_local_depths()[state];
    }
    static void dec_thread_depth(const WinWmLifetime* state) noexcept {
        if (!state) return;
        auto& m = thread_local_depths();
        auto it = m.find(state);
        if (it != m.end()) {
            if (it->second <= 1) m.erase(it);
            else --it->second;
        }
    }
    struct LiveWinWmLease {
        std::shared_ptr<WinWmLifetime> state;
        Win32WindowManager* mgr = nullptr;
        explicit LiveWinWmLease(std::shared_ptr<WinWmLifetime> s) : state(std::move(s)) {
            if (!state) return;
            std::lock_guard<std::mutex> lock(state->mu);
            if (state->alive && state->mgr) {
                ++state->in_flight;
                mgr = state->mgr;
                inc_thread_depth(state.get());
            }
        }
        ~LiveWinWmLease() {
            if (mgr && state) {
                dec_thread_depth(state.get());
                std::lock_guard<std::mutex> lock(state->mu);
                if (--state->in_flight == 0 || !state->alive) state->cv.notify_all();
            }
        }
        LiveWinWmLease(const LiveWinWmLease&) = delete;
        LiveWinWmLease& operator=(const LiveWinWmLease&) = delete;
        explicit operator bool() const noexcept { return mgr != nullptr; }
        [[nodiscard]] bool still_alive() const noexcept {
            if (!state) return false;
            std::lock_guard<std::mutex> lock(state->mu);
            return state->alive && state->mgr != nullptr;
        }
    };
#ifdef _WIN32
    struct CreateParams { std::shared_ptr<WinWmLifetime> lifetime; uint64_t id; };
    static constexpr const wchar_t* kWindowClassName = L"KovaUiManagedWindowClass";
    static constexpr UINT kDestroyWindowMsg = WM_APP + 0x201u;
    static std::mutex& wm_hwnd_map_mu() { static std::mutex mu; return mu; }
    static std::unordered_map<HWND, std::shared_ptr<WinWmLifetime>>& wm_hwnd_map() {
        static std::unordered_map<HWND, std::shared_ptr<WinWmLifetime>> map;
        return map;
    }
    static void bind_wm_hwnd(HWND hwnd, const std::shared_ptr<WinWmLifetime>& life) {
        if (!hwnd || !life) return;
        std::lock_guard<std::mutex> lock(wm_hwnd_map_mu());
        wm_hwnd_map()[hwnd] = life;
    }
    static std::shared_ptr<WinWmLifetime> lookup_wm_hwnd(HWND hwnd) {
        if (!hwnd) return nullptr;
        std::lock_guard<std::mutex> lock(wm_hwnd_map_mu());
        auto it = wm_hwnd_map().find(hwnd);
        return it == wm_hwnd_map().end() ? nullptr : it->second;
    }
    static void unbind_wm_hwnd(HWND hwnd) {
        if (!hwnd) return;
        std::lock_guard<std::mutex> lock(wm_hwnd_map_mu());
        wm_hwnd_map().erase(hwnd);
    }
    static void destroy_hwnd_sync(HWND h) noexcept {
        if (!h || !IsWindow(h)) return;
        const DWORD tid = GetWindowThreadProcessId(h, nullptr);
        if (tid != 0 && tid != GetCurrentThreadId()) {
            SendMessageW(h, kDestroyWindowMsg, 0, 0);
        } else {
            DestroyWindow(h);
        }
    }
    static void ensure_window_class() {
        static std::once_flag once;
        std::call_once(once, []() {
            WNDCLASSEXW wc{sizeof(WNDCLASSEXW), CS_HREDRAW | CS_VREDRAW, &Win32WindowManager::wnd_proc,
                0, 0, GetModuleHandleW(nullptr), nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kWindowClassName, nullptr};
            RegisterClassExW(&wc);
        });
    }
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        try {
            if (msg == kDestroyWindowMsg) {
                if (IsWindow(hwnd)) DestroyWindow(hwnd);
                return 1;
            }
            if (msg == WM_NCCREATE) {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
                auto* cp = cs ? reinterpret_cast<CreateParams*>(cs->lpCreateParams) : nullptr;
                if (cp && cp->lifetime) {
                    LiveWinWmLease lease(cp->lifetime);
                    if (!lease) return FALSE;
                    bind_wm_hwnd(hwnd, cp->lifetime);
                    std::lock_guard<std::mutex> lock(lease.mgr->mu_);
                    lease.mgr->windows_[cp->id] = hwnd;
                    lease.mgr->hwnd_to_id_[hwnd] = cp->id;
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            std::shared_ptr<WinWmLifetime> life = lookup_wm_hwnd(hwnd);
            if (msg == WM_NCDESTROY) {
                unbind_wm_hwnd(hwnd);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                if (life) {
                    LiveWinWmLease lease(std::move(life));
                    if (lease) {
                        std::lock_guard<std::mutex> lock(lease.mgr->mu_);
                        if (auto it = lease.mgr->hwnd_to_id_.find(hwnd); it != lease.mgr->hwnd_to_id_.end()) {
                            const uint64_t wid = it->second;
                            lease.mgr->hwnd_to_id_.erase(it);
                            lease.mgr->windows_.erase(wid);
                            lease.mgr->entries_.erase(wid);
                        }
                    }
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (!life) return DefWindowProcW(hwnd, msg, wp, lp);
            LiveWinWmLease lease(std::move(life));
            if (!lease) {
                if (msg == WM_DESTROY) {
                    unbind_wm_hwnd(hwnd);
                    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            return lease.mgr->handle_message(hwnd, msg, wp, lp, lease);
        } catch (...) { return msg == WM_CLOSE ? 0 : DefWindowProcW(hwnd, msg, wp, lp); }
    }
    LRESULT handle_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, const LiveWinWmLease& lease) {
        uint64_t id = 0;
        { std::lock_guard<std::mutex> lock(mu_); if (auto it = hwnd_to_id_.find(hwnd); it != hwnd_to_id_.end()) id = it->second; }
        if (id == 0) return DefWindowProcW(hwnd, msg, wp, lp);
        switch (msg) {
            case WM_NCHITTEST: {
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; RECT wr{}; GetWindowRect(hwnd, &wr);
                const float s = static_cast<float>(query_hwnd_dpi(hwnd)) / static_cast<float>(kBaseDpi);
                const WinNcHitZone z = hit_test(id, static_cast<float>(pt.x - wr.left) / s, static_cast<float>(pt.y - wr.top) / s);
                return z != WinNcHitZone::Client ? static_cast<LRESULT>(z) : DefWindowProcW(hwnd, msg, wp, lp);
            }
            case WM_GETMINMAXINFO: {
                if (auto* mmi = reinterpret_cast<MINMAXINFO*>(lp)) {
                    float mw = 160, mh = 120; uint32_t dpi = kBaseDpi;
                    { std::lock_guard<std::mutex> lock(mu_); if (auto it = entries_.find(id); it != entries_.end()) { mw = it->second.min_w; mh = it->second.min_h; dpi = it->second.dpi; } }
                    const float s = static_cast<float>(dpi) / static_cast<float>(kBaseDpi);
                    mmi->ptMinTrackSize.x = std::max(1, clamp_float_to_int(mw * s, 1, kCoordLimit));
                    mmi->ptMinTrackSize.y = std::max(1, clamp_float_to_int(mh * s, 1, kCoordLimit));
                    return 0;
                }
                break;
            }
            case WM_MOVE: case WM_SIZE:
                if (!IsIconic(hwnd) && !(msg == WM_SIZE && wp == SIZE_MINIMIZED)) {
                    const uint32_t dpi = query_hwnd_dpi(hwnd);
                    push_event({WinWmEventKind::BoundsChanged, id, dpi, static_cast<float>(dpi) / kBaseDpi, bounds_from_hwnd(hwnd, dpi)});
                }
                break;
            case WM_DPICHANGED: {
                const uint32_t nd = std::clamp<uint32_t>(LOWORD(wp), 48u, 960u);
                if (const auto* sug = reinterpret_cast<const RECT*>(lp); sug && sug->right > sug->left && sug->bottom > sug->top) {
                    SetWindowPos(hwnd, nullptr, sug->left, sug->top, std::max<int>(1, static_cast<int>(sug->right - sug->left)),
                        std::max<int>(1, static_cast<int>(sug->bottom - sug->top)), SWP_NOZORDER | SWP_NOACTIVATE);
                }
                { std::lock_guard<std::mutex> lock(mu_); if (auto it = entries_.find(id); it != entries_.end()) it->second.dpi = nd; }
                push_event({WinWmEventKind::DpiChanged, id, nd, static_cast<float>(nd) / kBaseDpi, bounds_from_hwnd(hwnd, nd)});
                return 0;
            }
            case WM_CLOSE: {
                bool veto = false, blocked = false; WinCloseVetoCallback cb; uint32_t dpi = kBaseDpi;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    blocked = has_live_modal_child_locked(id);
                    if (auto it = entries_.find(id); it != entries_.end()) { veto = it->second.close_veto_enabled; dpi = it->second.dpi; }
                    cb = close_veto_cb_;
                }
                if (blocked) return 0;
                if (!veto && cb) { try { if (cb(id)) veto = true; } catch (...) { veto = true; } }
                if (!lease.still_alive()) return 0;
                if (veto) { push_event({WinWmEventKind::CloseVetoed, id, dpi, static_cast<float>(dpi) / kBaseDpi, bounds_from_hwnd(hwnd, dpi)}); return 0; }
                force_close(id); return 0;
            }
            case WM_SETFOCUS: {
                const uint32_t dpi = query_hwnd_dpi(hwnd);
                push_event({WinWmEventKind::Focused, id, dpi, static_cast<float>(dpi) / kBaseDpi, bounds_from_hwnd(hwnd, dpi)});
                break;
            }
            case WM_DESTROY: {
                uint32_t dpi = kBaseDpi; HWND owner = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (auto it = entries_.find(id); it != entries_.end()) {
                        dpi = it->second.dpi;
                        if (it->second.kind == WinWindowKind::Modal && it->second.parent_id != 0 && !has_live_modal_child_locked(it->second.parent_id, id)) {
                            if (auto pit = windows_.find(it->second.parent_id); pit != windows_.end()) owner = pit->second;
                        }
                    }
                    hwnd_to_id_.erase(hwnd); windows_.erase(id); entries_.erase(id);
                }
                const WinWindowBounds fb = bounds_from_hwnd(hwnd, dpi);
                if (owner && IsWindow(owner)) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
                push_event({WinWmEventKind::Closed, id, dpi, static_cast<float>(dpi) / kBaseDpi, fb});
                return 0;
            }
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    std::unordered_map<uint64_t, HWND> windows_;
    std::unordered_map<HWND, uint64_t> hwnd_to_id_;
#endif
    std::shared_ptr<WinWmLifetime> lifetime_;
    std::atomic<bool> destroying_{false};
    mutable std::mutex mu_; uint64_t next_id_ = 1;
    std::unordered_map<uint64_t, Entry> entries_; std::deque<WinWmEvent> events_; WinCloseVetoCallback close_veto_cb_;
};

} // namespace kova::ui_host

extern "C" {
void* kova_win32_wm_create() { try { return new kova::ui_host::Win32WindowManager(); } catch (...) { return nullptr; } }
void kova_win32_wm_destroy(void* m) { try { delete static_cast<kova::ui_host::Win32WindowManager*>(m); } catch (...) {} }
uint64_t kova_win32_wm_open_window(void* m, const char* title, uint8_t kind, uint64_t pid, float x, float y, float w, float h,
    uint8_t max, uint8_t res, float mw, float mh, uint8_t vis, uint8_t veto, float tbh, float rb) {
    try {
        if (!m || kind > 3) return 0;
        return static_cast<kova::ui_host::Win32WindowManager*>(m)->create_window({title ? title : "",
            static_cast<kova::ui_host::WinWindowKind>(kind), {x, y, w, h, max != 0}, pid, res != 0, mw, mh, vis != 0, veto != 0, tbh, rb});
    } catch (...) { return 0; }
}
int32_t kova_win32_wm_set_bounds(void* m, uint64_t id, float x, float y, float w, float h, uint8_t max) {
    try { return m && static_cast<kova::ui_host::Win32WindowManager*>(m)->set_bounds(id, {x, y, w, h, max != 0}) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_win32_wm_set_drag_regions(void* m, uint64_t id, const float* d, size_t dc, const float* e, size_t ec) {
    try {
        if (!m || (dc > 0 && !d) || (ec > 0 && !e)) return 0;
        constexpr size_t kMaxDragRegions = 1024;
        const size_t safe_dc = std::min(dc, kMaxDragRegions);
        const size_t safe_ec = std::min(ec, kMaxDragRegions);
        std::vector<kova::ui_host::WinDragRect> drags, excls;
        drags.reserve(safe_dc);
        excls.reserve(safe_ec);
        for (size_t i = 0; i < safe_dc; ++i) drags.push_back({d[i*4], d[i*4+1], d[i*4+2], d[i*4+3]});
        for (size_t i = 0; i < safe_ec; ++i) excls.push_back({e[i*4], e[i*4+1], e[i*4+2], e[i*4+3]});
        return static_cast<kova::ui_host::Win32WindowManager*>(m)->set_frameless_drag_regions(id, std::move(drags), std::move(excls)) ? 1 : 0;
    } catch (...) { return 0; }
}
int32_t kova_win32_wm_set_close_veto(void* m, uint64_t id, uint8_t v) {
    try { return m && static_cast<kova::ui_host::Win32WindowManager*>(m)->set_close_veto(id, v != 0) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_win32_wm_request_close(void* m, uint64_t id) {
    try { return m && static_cast<kova::ui_host::Win32WindowManager*>(m)->request_close(id) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_win32_wm_force_close(void* m, uint64_t id) {
    try { return m && static_cast<kova::ui_host::Win32WindowManager*>(m)->force_close(id) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_win32_wm_hit_test(void* m, uint64_t id, float lx, float ly) {
    try { return m ? static_cast<int32_t>(static_cast<kova::ui_host::Win32WindowManager*>(m)->hit_test(id, lx, ly)) : 1; } catch (...) { return 1; }
}
int32_t kova_win32_wm_poll_event(void* m, uint8_t* k, uint64_t* id, uint32_t* dpi, float* sc, float* b, uint8_t* max) {
    try {
        if (!m) return 0;
        auto ev = static_cast<kova::ui_host::Win32WindowManager*>(m)->next_event();
        if (!ev) return 0;
        if (k) { *k = static_cast<uint8_t>(ev->kind); } if (id) { *id = ev->window_id; }
        if (dpi) { *dpi = ev->dpi; } if (sc) { *sc = ev->scale_factor; }
        if (b) { b[0] = ev->bounds.x; b[1] = ev->bounds.y; b[2] = ev->bounds.w; b[3] = ev->bounds.h; }
        if (max) *max = ev->bounds.maximized ? 1 : 0;
        return 1;
    } catch (...) { return 0; }
}
size_t kova_win32_wm_window_count(void* m) {
    try { return m ? static_cast<kova::ui_host::Win32WindowManager*>(m)->window_count() : 0; } catch (...) { return 0; }
}
} // extern "C"
