// Multi-window AppKit WindowManager for Kova UI Desktop (KOV-1778).
#import <Cocoa/Cocoa.h>
#if !__has_feature(objc_arc)
#error "window_manager_macos.mm requires -fobjc-arc"
#endif
#include <algorithm>
#include <type_traits>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace kova::ui_host {

enum class MacWindowKind : uint8_t { Normal = 0, Modal = 1, Tool = 2, Frameless = 3 };
struct MacWindowBounds { float x = 0, y = 0, w = 800, h = 600; bool maximized = false; };
struct MacDragRect { float x = 0, y = 0, w = 0, h = 0; };
struct MacWindowConfig {
    std::string title; MacWindowKind kind = MacWindowKind::Normal; MacWindowBounds bounds{};
    uint64_t parent_id = 0; bool resizable = true; float min_w = 160, min_h = 120;
    bool visible = true, close_veto_enabled = false, present_as_sheet = false; float frameless_titlebar_h = 36;
};
enum class MacWmEventKind : uint8_t { Created = 0, Closed = 1, CloseVetoed = 2, Focused = 3, BoundsChanged = 4, DpiChanged = 5 };
struct MacWmEvent { MacWmEventKind kind = MacWmEventKind::Created; uint64_t window_id = 0; float backing_scale = 1; MacWindowBounds bounds{}; };
using MacCloseVetoCallback = std::function<bool(uint64_t)>;
class MacOsWindowManager;

struct MacWmLifetime {
    std::mutex mu;
    MacOsWindowManager* manager = nullptr;
    bool alive = false;
    size_t in_flight = 0;
    std::condition_variable cv;
};

inline std::unordered_map<const MacWmLifetime*, size_t>& mac_thread_local_depths() {
    thread_local std::unordered_map<const MacWmLifetime*, size_t> depths;
    return depths;
}

inline size_t mac_thread_depth(const MacWmLifetime* state) noexcept {
    if (!state) return 0;
    auto& m = mac_thread_local_depths();
    auto it = m.find(state);
    return it == m.end() ? 0 : it->second;
}

inline void inc_mac_thread_depth(const MacWmLifetime* state) {
    if (state) ++mac_thread_local_depths()[state];
}

inline void dec_mac_thread_depth(const MacWmLifetime* state) noexcept {
    if (!state) return;
    auto& m = mac_thread_local_depths();
    auto it = m.find(state);
    if (it != m.end()) {
        if (it->second <= 1) m.erase(it);
        else --it->second;
    }
}

struct LiveManagerLease {
    std::shared_ptr<MacWmLifetime> state;
    MacOsWindowManager* mgr = nullptr;

    explicit LiveManagerLease(std::shared_ptr<MacWmLifetime> s) : state(std::move(s)) {
        if (!state) return;
        std::lock_guard<std::mutex> lock(state->mu);
        if (state->alive && state->manager) {
            ++state->in_flight;
            mgr = state->manager;
            inc_mac_thread_depth(state.get());
        }
    }
    ~LiveManagerLease() {
        if (mgr && state) {
            dec_mac_thread_depth(state.get());
            std::lock_guard<std::mutex> lock(state->mu);
            if (--state->in_flight == 0 || !state->alive) state->cv.notify_all();
        }
    }
    LiveManagerLease(const LiveManagerLease&) = delete;
    LiveManagerLease& operator=(const LiveManagerLease&) = delete;
    explicit operator bool() const noexcept { return mgr != nullptr; }
    [[nodiscard]] bool still_alive() const noexcept {
        if (!state) return false;
        std::lock_guard<std::mutex> lock(state->mu);
        return state->alive && state->manager != nullptr;
    }
};

namespace {
constexpr bool is_finite_f(float v) noexcept { return std::isfinite(v); }
bool valid_bounds(const MacWindowBounds& b) noexcept {
    return is_finite_f(b.x) && is_finite_f(b.y) && is_finite_f(b.w) && is_finite_f(b.h) && b.w > 0 && b.h > 0;
}
float sanitize_dim(float v, float fb) noexcept { return (is_finite_f(v) && v > 0) ? v : fb; }
bool contains_pt(const MacDragRect& r, float x, float y) noexcept {
    return is_finite_f(r.x) && is_finite_f(r.y) && is_finite_f(r.w) && is_finite_f(r.h) &&
           r.w > 0 && r.h > 0 && x >= r.x && x < (r.x + r.w) && y >= r.y && y < (r.y + r.h);
}
CGFloat primary_screen_height() {
    NSArray<NSScreen*>* s = [NSScreen screens];
    return s.count > 0 ? s.firstObject.frame.size.height : 0.0;
}
NSRect top_left_to_cocoa(const MacWindowBounds& b) {
    const CGFloat rh = primary_screen_height();
    return NSMakeRect(b.x, rh > 0 ? (rh - b.y - b.h) : b.y, b.w, b.h);
}
MacWindowBounds cocoa_to_top_left(NSRect f, bool maximized) {
    const CGFloat rh = primary_screen_height();
    return {static_cast<float>(f.origin.x), static_cast<float>(rh > 0 ? (rh - f.origin.y - f.size.height) : f.origin.y),
            static_cast<float>(f.size.width), static_cast<float>(f.size.height), maximized};
}
NSRect clamp_nsrect_to_screens(NSRect d, float min_w, float min_h, bool maximized) {
    CGFloat w = std::max<CGFloat>(d.size.width, std::max<CGFloat>(1, sanitize_dim(min_w, 160)));
    CGFloat h = std::max<CGFloat>(d.size.height, std::max<CGFloat>(1, sanitize_dim(min_h, 120)));
    CGFloat x = d.origin.x, y = d.origin.y;
    NSArray<NSScreen*>* screens = [NSScreen screens];
    if (screens.count == 0) return NSMakeRect(x, y, w, h);
    NSScreen* best = nil; CGFloat best_area = 0;
    NSRect probe = NSMakeRect(x, y, w, h);
    for (NSScreen* s in screens) {
        NSRect inter = NSIntersectionRect(probe, s.visibleFrame);
        CGFloat area = inter.size.width * inter.size.height;
        if (area > best_area) { best_area = area; best = s; }
    }
    if (!best) best = [NSScreen mainScreen] ?: screens.firstObject;
    NSRect vis = best.visibleFrame;
    w = std::min(w, vis.size.width); h = std::min(h, vis.size.height);
    if (maximized) return vis;
    x = std::clamp<CGFloat>(x, vis.origin.x, std::max<CGFloat>(vis.origin.x, vis.origin.x + vis.size.width - w));
    y = std::clamp<CGFloat>(y, vis.origin.y, std::max<CGFloat>(vis.origin.y, vis.origin.y + vis.size.height - h));
    return NSMakeRect(x, y, w, h);
}
MacWindowBounds bounds_from_nswindow(NSWindow* w) { return cocoa_to_top_left(w.frame, static_cast<bool>(w.zoomed)); }
float backing_scale_of(NSWindow* w) { return static_cast<float>((w && w.backingScaleFactor > 0) ? w.backingScaleFactor : 1.0); }
} // namespace
} // namespace kova::ui_host

@interface KovaFramelessDragView : NSView {
@public
    std::mutex regionMu;
    float titlebarHeight;
    std::vector<kova::ui_host::MacDragRect> dragRegions, excludeRegions;
}
- (BOOL)isFlipped;
- (BOOL)isPointInDragRegion:(NSPoint)localPt;
@end

@implementation KovaFramelessDragView
- (BOOL)isFlipped { return YES; }
- (BOOL)isPointInDragRegion:(NSPoint)localPt {
    try {
        if (!self.window || self.window.zoomed || (self.window.styleMask & NSWindowStyleMaskFullScreen) != 0) return NO;
        const float px = static_cast<float>(localPt.x), py = static_cast<float>(localPt.y);
        if (!kova::ui_host::is_finite_f(px) || !kova::ui_host::is_finite_f(py)) return NO;
        std::lock_guard<std::mutex> lock(regionMu);
        for (const auto& ex : excludeRegions) if (kova::ui_host::contains_pt(ex, px, py)) return NO;
        if (!dragRegions.empty()) {
            for (const auto& dr : dragRegions) if (kova::ui_host::contains_pt(dr, px, py)) return YES;
            return NO;
        }
        return kova::ui_host::is_finite_f(titlebarHeight) && titlebarHeight > 0 && py >= 0 && py < titlebarHeight;
    } catch (...) { return NO; }
}
- (NSView*)hitTest:(NSPoint)point {
    try {
        NSPoint lp = [self convertPoint:point fromView:self.superview];
        if (NSPointInRect(lp, self.bounds) && [self isPointInDragRegion:lp]) return self;
    } catch (...) {}
    return [super hitTest:point];
}
- (void)mouseDown:(NSEvent*)event {
    try {
        NSPoint lp = [self convertPoint:event.locationInWindow fromView:nil];
        if ([self isPointInDragRegion:lp] && self.window) { [self.window performWindowDragWithEvent:event]; return; }
    } catch (...) {}
    [super mouseDown:event];
}
@end

@interface KovaManagedWindowDelegate : NSObject <NSWindowDelegate> {
@public
    uint64_t windowId;
    std::shared_ptr<kova::ui_host::MacWmLifetime> lifetime;
}
@end

namespace kova::ui_host {

class MacOsWindowManager {
public:
    MacOsWindowManager() : lifetime_(std::make_shared<MacWmLifetime>()) {
        lifetime_->manager = this;
        lifetime_->alive = true;
    }
    ~MacOsWindowManager() {
        std::shared_ptr<MacWmLifetime> life = lifetime_;
        if (life) {
            std::lock_guard<std::mutex> lock(life->mu);
            life->alive = false;
            life->manager = nullptr;
        }
        auto teardown_on_main = [this]() {
            std::vector<NSWindow*> all_windows;
            std::vector<KovaManagedWindowDelegate*> all_delegates;
            std::vector<uint64_t> roots;
            {
                std::lock_guard<std::mutex> lock(mu_);
                all_windows.reserve(windows_.size());
                all_delegates.reserve(entries_.size());
                for (auto& [id, win] : windows_) {
                    (void)id;
                    if (win) all_windows.push_back(win);
                }
                for (auto& [id, e] : entries_) {
                    if (e.delegate) all_delegates.push_back(e.delegate);
                    if (e.parent_id == 0 || windows_.find(e.parent_id) == windows_.end()) roots.push_back(id);
                }
            }
            for (NSWindow* win : all_windows) win.delegate = nil;
            for (KovaManagedWindowDelegate* del : all_delegates) del->lifetime.reset();
            for (uint64_t id : roots) force_close_on_main(id, false);
            std::vector<NSWindow*> leftover_windows;
            {
                std::lock_guard<std::mutex> lock(mu_);
                for (auto& [id, win] : windows_) {
                    (void)id;
                    if (win) leftover_windows.push_back(win);
                }
                windows_.clear();
                entries_.clear();
            }
            for (NSWindow* win : leftover_windows) {
                win.delegate = nil;
                [win close];
            }
        };
        run_on_main_sync(teardown_on_main);
        if (life) {
            std::unique_lock<std::mutex> lock(life->mu);
            const size_t self_depth = mac_thread_depth(life.get());
            life->cv.wait(lock, [&] { return life->in_flight <= self_depth; });
        }
    }
    MacOsWindowManager(const MacOsWindowManager&) = delete;
    MacOsWindowManager& operator=(const MacOsWindowManager&) = delete;

    void set_close_veto_callback(MacCloseVetoCallback cb) { std::lock_guard<std::mutex> lock(mu_); close_veto_cb_ = std::move(cb); }

    uint64_t create_window(const MacWindowConfig& cfg) {
        if (![NSThread isMainThread] || !valid_bounds(cfg.bounds)) return 0;
        LiveManagerLease lease(lifetime_);
        if (!lease) return 0;
        const float min_w = sanitize_dim(cfg.min_w, 160), min_h = sanitize_dim(cfg.min_h, 120);
        NSWindow* parent_win = nil;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (cfg.parent_id != 0) {
                auto it = windows_.find(cfg.parent_id);
                if (it == windows_.end()) return 0;
                parent_win = it->second;
            }
        }
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
        if (cfg.kind == MacWindowKind::Frameless) style |= NSWindowStyleMaskFullSizeContentView;
        else if (cfg.kind == MacWindowKind::Tool) style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskUtilityWindow;
        else if (cfg.kind == MacWindowKind::Modal) style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;
        if (cfg.resizable) style |= NSWindowStyleMaskResizable;

        const NSRect frame_rect = clamp_nsrect_to_screens(top_left_to_cocoa(cfg.bounds), min_w, min_h, cfg.bounds.maximized);
        const NSRect content_rect = [NSWindow contentRectForFrameRect:frame_rect styleMask:style];
        NSWindow* win = nil;
        if (cfg.kind == MacWindowKind::Tool) {
            NSPanel* panel = [[NSPanel alloc] initWithContentRect:content_rect styleMask:style backing:NSBackingStoreBuffered defer:NO];
            panel.floatingPanel = YES; panel.becomesKeyOnlyIfNeeded = YES; win = panel;
        } else {
            win = [[NSWindow alloc] initWithContentRect:content_rect styleMask:style backing:NSBackingStoreBuffered defer:NO];
        }
        [win setFrame:frame_rect display:NO];
        win.releasedWhenClosed = NO;
        win.title = [NSString stringWithUTF8String:cfg.title.c_str()] ?: @"";
        win.contentMinSize = NSMakeSize(min_w, min_h);

        KovaFramelessDragView* dv = nil;
        if (cfg.kind == MacWindowKind::Frameless) {
            win.titlebarAppearsTransparent = YES; win.titleVisibility = NSWindowTitleHidden;
            dv = [[KovaFramelessDragView alloc] initWithFrame:win.contentView.bounds];
            dv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            dv->titlebarHeight = sanitize_dim(cfg.frameless_titlebar_h, 36);
            win.contentView = dv;
        }
        uint64_t id = 0;
        KovaManagedWindowDelegate* del = [[KovaManagedWindowDelegate alloc] init];
        {
            std::lock_guard<std::mutex> lock(mu_);
            id = next_id_++; del->windowId = id; del->lifetime = lifetime_;
            windows_.emplace(id, win);
            entries_.emplace(id, Entry{cfg.kind, cfg.parent_id, cfg.close_veto_enabled,
                (cfg.kind == MacWindowKind::Modal && cfg.present_as_sheet && parent_win != nil), min_w, min_h, del, dv});
        }
        win.delegate = del;
        if (cfg.visible) {
            if (cfg.kind == MacWindowKind::Modal && parent_win) {
                if (cfg.present_as_sheet) [parent_win beginSheet:win completionHandler:^(NSModalResponse) {}];
                else { [parent_win addChildWindow:win ordered:NSWindowAbove]; [win makeKeyAndOrderFront:nil]; }
            } else {
                if (parent_win && cfg.kind == MacWindowKind::Tool) [parent_win addChildWindow:win ordered:NSWindowAbove];
                [win makeKeyAndOrderFront:nil];
            }
        }
        push_event({MacWmEventKind::Created, id, backing_scale_of(win), bounds_from_nswindow(win)});
        return id;
    }

    bool set_frameless_drag_regions(uint64_t id, std::vector<MacDragRect> drags, std::vector<MacDragRect> excls) {
        KovaFramelessDragView* dv = nil;
        { std::lock_guard<std::mutex> lock(mu_); auto it = entries_.find(id); if (it == entries_.end() || !it->second.drag_view) return false; dv = it->second.drag_view; }
        std::lock_guard<std::mutex> rlock(dv->regionMu);
        dv->dragRegions = std::move(drags); dv->excludeRegions = std::move(excls);
        return true;
    }

    bool set_close_veto(uint64_t id, bool veto) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end()) return false;
        it->second.close_veto_enabled = veto; return true;
    }

    bool set_bounds(uint64_t id, const MacWindowBounds& bounds) {
        if (!valid_bounds(bounds)) return false;
        std::shared_ptr<MacWmLifetime> life = lifetime_;
        auto op = [life, id, bounds]() -> bool {
            LiveManagerLease lease(life);
            if (!lease) return false;
            MacOsWindowManager* self = lease.mgr;
            NSWindow* win = nil; float min_w = 160, min_h = 120;
            {
                std::lock_guard<std::mutex> lock(self->mu_);
                auto wit = self->windows_.find(id); auto eit = self->entries_.find(id);
                if (wit == self->windows_.end() || eit == self->entries_.end()) return false;
                win = wit->second; min_w = eit->second.min_w; min_h = eit->second.min_h;
            }
            [win setFrame:clamp_nsrect_to_screens(top_left_to_cocoa(bounds), min_w, min_h, bounds.maximized) display:YES];
            return true;
        };
        return run_on_main_sync(op);
    }

    bool request_close(uint64_t id) {
        std::shared_ptr<MacWmLifetime> life = lifetime_;
        auto op = [life, id]() -> bool {
            LiveManagerLease lease(life);
            if (!lease) return false;
            MacOsWindowManager* self = lease.mgr;
            NSWindow* win = nil;
            {
                std::lock_guard<std::mutex> lock(self->mu_);
                auto it = self->windows_.find(id);
                if (it == self->windows_.end() || self->has_live_modal_child_locked(id)) return false;
                win = it->second;
            }
            const bool allowed = self->on_window_should_close(id, win);
            if (!lease.still_alive()) return false;
            return allowed ? self->force_close_on_main(id, true) : false;
        };
        return run_on_main_sync(op);
    }

    bool force_close(uint64_t id) {
        std::shared_ptr<MacWmLifetime> life = lifetime_;
        auto op = [life, id]() -> bool {
            LiveManagerLease lease(life);
            if (!lease) return false;
            return lease.mgr->force_close_on_main(id, true);
        };
        return run_on_main_sync(op);
    }

    void close_all() {
        std::shared_ptr<MacWmLifetime> life = lifetime_;
        auto op = [life]() {
            LiveManagerLease lease(life);
            if (!lease) return;
            MacOsWindowManager* self = lease.mgr;
            std::vector<uint64_t> roots;
            {
                std::lock_guard<std::mutex> lock(self->mu_);
                for (const auto& [id, e] : self->entries_) {
                    if (e.parent_id == 0 || self->windows_.find(e.parent_id) == self->windows_.end()) roots.push_back(id);
                }
            }
            for (uint64_t id : roots) {
                if (!lease.still_alive()) return;
                self->force_close_on_main(id, true);
            }
        };
        run_on_main_sync(op);
    }

    [[nodiscard]] size_t window_count() const { std::lock_guard<std::mutex> lock(mu_); return windows_.size(); }
    [[nodiscard]] NSWindow* native_window(uint64_t id) const {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = windows_.find(id);
        return it == windows_.end() ? nil : it->second;
    }
    std::optional<MacWmEvent> next_event() {
        std::lock_guard<std::mutex> lock(mu_);
        if (events_.empty()) return std::nullopt;
        MacWmEvent ev = events_.front(); events_.pop_front(); return ev;
    }

    bool on_window_should_close(uint64_t id, NSWindow* win) {
        LiveManagerLease lease(lifetime_);
        if (!lease) return true;
        bool veto = false, blocked = false; MacCloseVetoCallback cb;
        {
            std::lock_guard<std::mutex> lock(mu_);
            blocked = has_live_modal_child_locked(id);
            if (auto it = entries_.find(id); it != entries_.end()) veto = it->second.close_veto_enabled;
            cb = close_veto_cb_;
        }
        if (blocked) return false;
        if (!veto && cb) { try { if (cb(id)) veto = true; } catch (...) { veto = true; } }
        if (!lease.still_alive()) return true;
        if (veto) { push_event({MacWmEventKind::CloseVetoed, id, backing_scale_of(win), bounds_from_nswindow(win)}); return false; }
        return true;
    }

    void on_window_will_close(uint64_t id, NSWindow* win) {
        std::vector<uint64_t> children; NSWindow* sheet_parent = nil; bool is_sheet = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto& [cid, e] : entries_) if (e.parent_id == id && cid != id) children.push_back(cid);
            if (auto eit = entries_.find(id); eit != entries_.end()) {
                is_sheet = eit->second.is_sheet;
                if (eit->second.parent_id != 0) if (auto pit = windows_.find(eit->second.parent_id); pit != windows_.end()) sheet_parent = pit->second;
            }
        }
        for (uint64_t cid : children) force_close(cid);
        if (is_sheet && sheet_parent && win.sheetParent == sheet_parent) [sheet_parent endSheet:win];
        KovaManagedWindowDelegate* del = nil;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (auto eit = entries_.find(id); eit != entries_.end()) del = eit->second.delegate;
            windows_.erase(id); entries_.erase(id);
        }
        win.delegate = nil;
        if (del) del->lifetime.reset();
        const MacWindowBounds fb = bounds_from_nswindow(win); const float sc = backing_scale_of(win);
        push_event({MacWmEventKind::Closed, id, sc, fb});
    }

    void emit_window_event(MacWmEventKind kind, uint64_t id, NSWindow* win) { push_event({kind, id, backing_scale_of(win), bounds_from_nswindow(win)}); }

private:
    template <typename Fn>
    static auto run_on_main_sync(Fn& fn) {
        if ([NSThread isMainThread]) {
            return fn();
        }
        using Ret = decltype(fn());
        auto* fn_ptr = &fn;
        if constexpr (std::is_void_v<Ret>) {
            dispatch_sync(dispatch_get_main_queue(), ^{
                (*fn_ptr)();
            });
        } else {
            __block Ret result{};
            dispatch_sync(dispatch_get_main_queue(), ^{
                result = (*fn_ptr)();
            });
            return result;
        }
    }

    bool force_close_on_main(uint64_t id, bool emit_closed_event) {
        std::vector<uint64_t> order;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (windows_.find(id) == windows_.end()) return false;
            collect_descendants_bottom_up_locked(id, order);
        }
        for (uint64_t cid : order) {
            NSWindow *win = nil, *parent_win = nil;
            KovaManagedWindowDelegate* del = nil;
            bool is_sheet = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                auto wit = windows_.find(cid);
                auto eit = entries_.find(cid);
                if (wit == windows_.end() || eit == entries_.end()) continue;
                win = wit->second;
                del = eit->second.delegate;
                is_sheet = eit->second.is_sheet;
                eit->second.close_veto_enabled = false;
                if (eit->second.parent_id != 0) {
                    if (auto pit = windows_.find(eit->second.parent_id); pit != windows_.end()) parent_win = pit->second;
                }
            }
            if (is_sheet && parent_win) [parent_win endSheet:win];
            else if (parent_win) [parent_win removeChildWindow:win];
            [win close];
            // AppKit does not invoke windowWillClose: for never-shown or ordered-out windows.
            // Clean up deterministically if still registered so entries/delegates do not leak
            // and Closed events are never lost.
            bool still_registered = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                auto wit = windows_.find(cid);
                auto eit = entries_.find(cid);
                if (wit != windows_.end() || eit != entries_.end()) {
                    if (eit != entries_.end() && !del) del = eit->second.delegate;
                    windows_.erase(cid);
                    entries_.erase(cid);
                    still_registered = true;
                }
            }
            if (still_registered) {
                win.delegate = nil;
                if (del) del->lifetime.reset();
                if (emit_closed_event) {
                    bool is_alive = false;
                    if (lifetime_) {
                        std::lock_guard<std::mutex> llock(lifetime_->mu);
                        is_alive = lifetime_->alive;
                    }
                    if (is_alive) {
                        push_event({MacWmEventKind::Closed, cid, backing_scale_of(win), bounds_from_nswindow(win)});
                    }
                }
            }
        }
        return true;
    }

    struct Entry {
        MacWindowKind kind = MacWindowKind::Normal; uint64_t parent_id = 0; bool close_veto_enabled = false, is_sheet = false;
        float min_w = 160, min_h = 120; KovaManagedWindowDelegate* delegate = nil; KovaFramelessDragView* drag_view = nil;
    };
    bool has_live_modal_child_locked(uint64_t pid, uint64_t excl = 0) const {
        for (const auto& [cid, e] : entries_) if (cid != excl && e.parent_id == pid && e.kind == MacWindowKind::Modal) return true;
        return false;
    }
    void collect_descendants_bottom_up_locked(uint64_t root_id, std::vector<uint64_t>& out) const {
        for (const auto& [cid, e] : entries_) if (e.parent_id == root_id && cid != root_id) collect_descendants_bottom_up_locked(cid, out);
        out.push_back(root_id);
    }
    void push_event(const MacWmEvent& ev) { std::lock_guard<std::mutex> lock(mu_); events_.push_back(ev); }

    std::shared_ptr<MacWmLifetime> lifetime_;
    mutable std::mutex mu_; uint64_t next_id_ = 1;
    std::unordered_map<uint64_t, NSWindow*> windows_; std::unordered_map<uint64_t, Entry> entries_;
    std::deque<MacWmEvent> events_; MacCloseVetoCallback close_veto_cb_;
};

} // namespace kova::ui_host

@implementation KovaManagedWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)s {
    try {
        kova::ui_host::LiveManagerLease lease(lifetime);
        return (!lease || lease.mgr->on_window_should_close(windowId, s)) ? YES : NO;
    } catch (...) { return NO; }
}
- (void)windowWillClose:(NSNotification*)n {
    try {
        kova::ui_host::LiveManagerLease lease(lifetime);
        if (lease && n.object) lease.mgr->on_window_will_close(windowId, n.object);
    } catch (...) {}
}
- (void)windowDidChangeBackingProperties:(NSNotification*)n {
    try {
        kova::ui_host::LiveManagerLease lease(lifetime);
        if (lease && n.object) lease.mgr->emit_window_event(kova::ui_host::MacWmEventKind::DpiChanged, windowId, n.object);
    } catch (...) {}
}
- (void)windowDidResize:(NSNotification*)n {
    try {
        kova::ui_host::LiveManagerLease lease(lifetime);
        if (lease && n.object) lease.mgr->emit_window_event(kova::ui_host::MacWmEventKind::BoundsChanged, windowId, n.object);
    } catch (...) {}
}
- (void)windowDidMove:(NSNotification*)n {
    try {
        kova::ui_host::LiveManagerLease lease(lifetime);
        if (lease && n.object) lease.mgr->emit_window_event(kova::ui_host::MacWmEventKind::BoundsChanged, windowId, n.object);
    } catch (...) {}
}
- (void)windowDidBecomeKey:(NSNotification*)n {
    try {
        kova::ui_host::LiveManagerLease lease(lifetime);
        if (lease && n.object) lease.mgr->emit_window_event(kova::ui_host::MacWmEventKind::Focused, windowId, n.object);
    } catch (...) {}
}
@end

extern "C" {
void* kova_macos_wm_create() { try { return new kova::ui_host::MacOsWindowManager(); } catch (...) { return nullptr; } }
void kova_macos_wm_destroy(void* m) { try { delete static_cast<kova::ui_host::MacOsWindowManager*>(m); } catch (...) {} }
uint64_t kova_macos_wm_open_window(void* m, const char* title, uint8_t kind, uint64_t pid, float x, float y, float w, float h,
    uint8_t max, uint8_t res, float mw, float mh, uint8_t vis, uint8_t veto, uint8_t sheet, float tbh) {
    try {
        if (!m || kind > 3) return 0;
        return static_cast<kova::ui_host::MacOsWindowManager*>(m)->create_window({title ? title : "",
            static_cast<kova::ui_host::MacWindowKind>(kind), {x, y, w, h, max != 0}, pid, res != 0, mw, mh, vis != 0, veto != 0, sheet != 0, tbh});
    } catch (...) { return 0; }
}
int32_t kova_macos_wm_set_bounds(void* m, uint64_t id, float x, float y, float w, float h, uint8_t max) {
    try { return m && static_cast<kova::ui_host::MacOsWindowManager*>(m)->set_bounds(id, {x, y, w, h, max != 0}) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_macos_wm_set_drag_regions(void* m, uint64_t id, const float* d, size_t dc, const float* e, size_t ec) {
    try {
        if (!m || (dc > 0 && !d) || (ec > 0 && !e)) return 0;
        constexpr size_t kMaxDragRegions = 1024;
        const size_t safe_dc = std::min(dc, kMaxDragRegions);
        const size_t safe_ec = std::min(ec, kMaxDragRegions);
        std::vector<kova::ui_host::MacDragRect> drags, excls;
        drags.reserve(safe_dc);
        excls.reserve(safe_ec);
        for (size_t i = 0; i < safe_dc; ++i) drags.push_back({d[i*4], d[i*4+1], d[i*4+2], d[i*4+3]});
        for (size_t i = 0; i < safe_ec; ++i) excls.push_back({e[i*4], e[i*4+1], e[i*4+2], e[i*4+3]});
        return static_cast<kova::ui_host::MacOsWindowManager*>(m)->set_frameless_drag_regions(id, std::move(drags), std::move(excls)) ? 1 : 0;
    } catch (...) { return 0; }
}
int32_t kova_macos_wm_set_close_veto(void* m, uint64_t id, uint8_t v) {
    try { return m && static_cast<kova::ui_host::MacOsWindowManager*>(m)->set_close_veto(id, v != 0) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_macos_wm_request_close(void* m, uint64_t id) {
    try { return m && static_cast<kova::ui_host::MacOsWindowManager*>(m)->request_close(id) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_macos_wm_force_close(void* m, uint64_t id) {
    try { return m && static_cast<kova::ui_host::MacOsWindowManager*>(m)->force_close(id) ? 1 : 0; } catch (...) { return 0; }
}
int32_t kova_macos_wm_poll_event(void* m, uint8_t* k, uint64_t* id, float* sc, float* b, uint8_t* max) {
    try {
        if (!m) return 0;
        auto ev = static_cast<kova::ui_host::MacOsWindowManager*>(m)->next_event();
        if (!ev) return 0;
        if (k) { *k = static_cast<uint8_t>(ev->kind); } if (id) { *id = ev->window_id; } if (sc) *sc = ev->backing_scale;
        if (b) { b[0] = ev->bounds.x; b[1] = ev->bounds.y; b[2] = ev->bounds.w; b[3] = ev->bounds.h; }
        if (max) *max = ev->bounds.maximized ? 1 : 0;
        return 1;
    } catch (...) { return 0; }
}
size_t kova_macos_wm_window_count(void* m) {
    try { return m ? static_cast<kova::ui_host::MacOsWindowManager*>(m)->window_count() : 0; } catch (...) { return 0; }
}
} // extern "C"
