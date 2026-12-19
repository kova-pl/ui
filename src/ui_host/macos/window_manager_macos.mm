// Multi-window AppKit WindowManager for Kova UI Desktop (KOV-1778).
// Upgrades single-window host storage to an unordered_map<uint64_t, NSWindow*>
// with NSWindowStyleMaskFullSizeContentView frameless drag regions,
// beginSheet:/child modal attachment, windowShouldClose veto hooks,
// backing-scale DPI change events, and multi-display off-screen bounds clamping.

#import <Cocoa/Cocoa.h>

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

namespace kova::ui_host {

enum class MacWindowKind : uint8_t {
    Normal = 0,
    Modal = 1,
    Tool = 2,
    Frameless = 3,
};

struct MacWindowBounds {
    float x = 0.0f;
    float y = 0.0f;
    float w = 800.0f;
    float h = 600.0f;
    bool maximized = false;
};

struct MacDragRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

struct MacWindowConfig {
    std::string title;
    MacWindowKind kind = MacWindowKind::Normal;
    MacWindowBounds bounds{};
    uint64_t parent_id = 0;
    bool resizable = true;
    float min_w = 160.0f;
    float min_h = 120.0f;
    bool visible = true;
    bool close_veto_enabled = false;
    bool present_as_sheet = false;
    float frameless_titlebar_h = 36.0f;
};

enum class MacWmEventKind : uint8_t {
    Created = 0,
    Closed = 1,
    CloseVetoed = 2,
    Focused = 3,
    BoundsChanged = 4,
    DpiChanged = 5,
};

struct MacWmEvent {
    MacWmEventKind kind = MacWmEventKind::Created;
    uint64_t window_id = 0;
    float backing_scale = 1.0f;
    MacWindowBounds bounds{};
};

using MacCloseVetoCallback = std::function<bool(uint64_t window_id)>;

class MacOsWindowManager;

namespace {

constexpr bool is_finite_f(float v) noexcept {
    return std::isfinite(v);
}

bool contains_pt(const MacDragRect& r, float x, float y) noexcept {
    return r.w > 0.0f && r.h > 0.0f &&
           x >= r.x && x < (r.x + r.w) &&
           y >= r.y && y < (r.y + r.h);
}

NSRect clamp_nsrect_to_screens(NSRect desired, float min_w, float min_h, bool maximized) {
    const CGFloat eff_min_w = (is_finite_f(min_w) && min_w > 1.0f) ? min_w : 1.0;
    const CGFloat eff_min_h = (is_finite_f(min_h) && min_h > 1.0f) ? min_h : 1.0;
    CGFloat w = std::max<CGFloat>(desired.size.width, eff_min_w);
    CGFloat h = std::max<CGFloat>(desired.size.height, eff_min_h);
    CGFloat x = desired.origin.x;
    CGFloat y = desired.origin.y;

    NSArray<NSScreen*>* screens = [NSScreen screens];
    if (screens.count == 0) {
        return NSMakeRect(x, y, w, h);
    }

    NSScreen* best_screen = nil;
    CGFloat best_area = 0.0;
    NSRect probe = NSMakeRect(x, y, w, h);
    for (NSScreen* s in screens) {
        NSRect vis = s.visibleFrame;
        NSRect inter = NSIntersectionRect(probe, vis);
        CGFloat area = inter.size.width * inter.size.height;
        if (area > best_area) {
            best_area = area;
            best_screen = s;
        }
    }
    if (!best_screen) {
        best_screen = [NSScreen mainScreen] ?: screens.firstObject;
    }

    NSRect vis = best_screen.visibleFrame;
    if (w > vis.size.width) w = vis.size.width;
    if (h > vis.size.height) h = vis.size.height;
    if (maximized) {
        return vis;
    }

    const CGFloat max_x = vis.origin.x + vis.size.width - w;
    const CGFloat max_y = vis.origin.y + vis.size.height - h;
    x = std::clamp(x, vis.origin.x, max_x);
    y = std::clamp(y, vis.origin.y, max_y);
    return NSMakeRect(x, y, w, h);
}

MacWindowBounds bounds_from_nswindow(NSWindow* win) {
    NSRect frame = win.frame;
    return MacWindowBounds{
        static_cast<float>(frame.origin.x),
        static_cast<float>(frame.origin.y),
        static_cast<float>(frame.size.width),
        static_cast<float>(frame.size.height),
        static_cast<bool>(win.zoomed),
    };
}

} // namespace

} // namespace kova::ui_host

@interface KovaFramelessDragView : NSView {
@public
    float titlebarHeight;
    std::vector<kova::ui_host::MacDragRect> dragRegions;
    std::vector<kova::ui_host::MacDragRect> excludeRegions;
}
- (BOOL)isFlipped;
- (BOOL)isPointInDragRegion:(NSPoint)localPt;
@end

@implementation KovaFramelessDragView
- (BOOL)isFlipped {
    return YES;
}

- (BOOL)isPointInDragRegion:(NSPoint)localPt {
    const float px = static_cast<float>(localPt.x);
    const float py = static_cast<float>(localPt.y);
    for (const auto& ex : excludeRegions) {
        if (kova::ui_host::contains_pt(ex, px, py)) {
            return NO;
        }
    }
    if (!dragRegions.empty()) {
        for (const auto& dr : dragRegions) {
            if (kova::ui_host::contains_pt(dr, px, py)) {
                return YES;
            }
        }
        return NO;
    }
    return titlebarHeight > 0.0f && py >= 0.0f && py < titlebarHeight;
}

- (void)mouseDown:(NSEvent*)event {
    NSPoint localPt = [self convertPoint:event.locationInWindow fromView:nil];
    if ([self isPointInDragRegion:localPt] && self.window != nil) {
        [self.window performWindowDragWithEvent:event];
        return;
    }
    [super mouseDown:event];
}
@end

@interface KovaManagedWindowDelegate : NSObject <NSWindowDelegate> {
@public
    uint64_t windowId;
    kova::ui_host::MacOsWindowManager* manager;
}
@end

namespace kova::ui_host {

class MacOsWindowManager {
public:
    MacOsWindowManager() = default;
    ~MacOsWindowManager() {
        close_all();
    }

    MacOsWindowManager(const MacOsWindowManager&) = delete;
    MacOsWindowManager& operator=(const MacOsWindowManager&) = delete;

    void set_close_veto_callback(MacCloseVetoCallback cb) {
        std::lock_guard<std::mutex> lock(mu_);
        close_veto_cb_ = std::move(cb);
    }

    uint64_t create_window(const MacWindowConfig& cfg) {
        if (!is_finite_f(cfg.bounds.x) || !is_finite_f(cfg.bounds.y) ||
            !is_finite_f(cfg.bounds.w) || !is_finite_f(cfg.bounds.h) ||
            cfg.bounds.w <= 0.0f || cfg.bounds.h <= 0.0f) {
            return 0;
        }

        NSWindow* parent_win = nil;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (cfg.parent_id != 0) {
                auto it = windows_.find(cfg.parent_id);
                if (it == windows_.end()) {
                    return 0;
                }
                parent_win = it->second;
            }
        }

        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable;
        if (cfg.resizable) {
            style |= NSWindowStyleMaskResizable;
        }
        if (cfg.kind == MacWindowKind::Frameless) {
            style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                    NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView;
            if (cfg.resizable) {
                style |= NSWindowStyleMaskResizable;
            }
        } else if (cfg.kind == MacWindowKind::Tool) {
            style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                    NSWindowStyleMaskUtilityWindow;
            if (cfg.resizable) {
                style |= NSWindowStyleMaskResizable;
            }
        } else if (cfg.kind == MacWindowKind::Modal) {
            style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;
            if (cfg.resizable) {
                style |= NSWindowStyleMaskResizable;
            }
        }

        NSRect initial = clamp_nsrect_to_screens(
            NSMakeRect(cfg.bounds.x, cfg.bounds.y, cfg.bounds.w, cfg.bounds.h),
            cfg.min_w, cfg.min_h, cfg.bounds.maximized);

        NSWindow* win = nil;
        if (cfg.kind == MacWindowKind::Tool) {
            NSPanel* panel = [[NSPanel alloc] initWithContentRect:initial
                                                        styleMask:style
                                                          backing:NSBackingStoreBuffered
                                                            defer:NO];
            panel.floatingPanel = YES;
            panel.becomesKeyOnlyIfNeeded = YES;
            win = panel;
        } else {
            win = [[NSWindow alloc] initWithContentRect:initial
                                              styleMask:style
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
        }

        win.releasedWhenClosed = NO;
        win.title = [NSString stringWithUTF8String:cfg.title.c_str()] ?: @"";
        win.contentMinSize = NSMakeSize(std::max(1.0f, cfg.min_w), std::max(1.0f, cfg.min_h));

        KovaFramelessDragView* drag_view = nil;
        if (cfg.kind == MacWindowKind::Frameless) {
            win.titlebarAppearsTransparent = YES;
            win.titleVisibility = NSWindowTitleHidden;
            drag_view = [[KovaFramelessDragView alloc] initWithFrame:win.contentView.bounds];
            drag_view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            drag_view->titlebarHeight = cfg.frameless_titlebar_h;
            win.contentView = drag_view;
        }

        const uint64_t id = next_id_++;
        KovaManagedWindowDelegate* delegate = [[KovaManagedWindowDelegate alloc] init];
        delegate->windowId = id;
        delegate->manager = this;
        win.delegate = delegate;

        {
            std::lock_guard<std::mutex> lock(mu_);
            windows_.emplace(id, win);
            entries_.emplace(id, Entry{
                .kind = cfg.kind,
                .parent_id = cfg.parent_id,
                .close_veto_enabled = cfg.close_veto_enabled,
                .is_sheet = (cfg.kind == MacWindowKind::Modal && cfg.present_as_sheet && parent_win != nil),
                .min_w = cfg.min_w,
                .min_h = cfg.min_h,
                .delegate = delegate,
                .drag_view = drag_view,
            });
        }

        if (cfg.visible) {
            if (cfg.kind == MacWindowKind::Modal && parent_win != nil) {
                if (cfg.present_as_sheet) {
                    [parent_win beginSheet:win completionHandler:^(NSModalResponse) {}];
                } else {
                    [parent_win addChildWindow:win ordered:NSWindowAbove];
                    [win makeKeyAndOrderFront:nil];
                }
            } else {
                if (parent_win != nil && cfg.kind == MacWindowKind::Tool) {
                    [parent_win addChildWindow:win ordered:NSWindowAbove];
                }
                [win makeKeyAndOrderFront:nil];
            }
        }

        push_event(MacWmEvent{
            .kind = MacWmEventKind::Created,
            .window_id = id,
            .backing_scale = static_cast<float>(win.backingScaleFactor > 0.0 ? win.backingScaleFactor : 1.0),
            .bounds = bounds_from_nswindow(win),
        });
        return id;
    }

    bool set_frameless_drag_regions(
        uint64_t id,
        std::vector<MacDragRect> drag_regions,
        std::vector<MacDragRect> exclude_regions) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it == entries_.end() || it->second.drag_view == nil) {
            return false;
        }
        it->second.drag_view->dragRegions = std::move(drag_regions);
        it->second.drag_view->excludeRegions = std::move(exclude_regions);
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

    bool set_bounds(uint64_t id, const MacWindowBounds& bounds) {
        NSWindow* win = nil;
        float min_w = 160.0f;
        float min_h = 120.0f;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto wit = windows_.find(id);
            auto eit = entries_.find(id);
            if (wit == windows_.end() || eit == entries_.end()) {
                return false;
            }
            win = wit->second;
            min_w = eit->second.min_w;
            min_h = eit->second.min_h;
        }
        NSRect clamped = clamp_nsrect_to_screens(
            NSMakeRect(bounds.x, bounds.y, bounds.w, bounds.h),
            min_w, min_h, bounds.maximized);
        [win setFrame:clamped display:YES];
        return true;
    }

    bool request_close(uint64_t id) {
        NSWindow* win = nil;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = windows_.find(id);
            if (it == windows_.end()) {
                return false;
            }
            win = it->second;
        }
        [win performClose:nil];
        return true;
    }

    bool force_close(uint64_t id) {
        NSWindow* win = nil;
        NSWindow* sheet_parent = nil;
        bool is_sheet = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto wit = windows_.find(id);
            auto eit = entries_.find(id);
            if (wit == windows_.end() || eit == entries_.end()) {
                return false;
            }
            win = wit->second;
            is_sheet = eit->second.is_sheet;
            if (eit->second.parent_id != 0) {
                auto pit = windows_.find(eit->second.parent_id);
                if (pit != windows_.end()) {
                    sheet_parent = pit->second;
                }
            }
            eit->second.close_veto_enabled = false;
        }
        if (is_sheet && sheet_parent != nil) {
            [sheet_parent endSheet:win];
        } else if (sheet_parent != nil) {
            [sheet_parent removeChildWindow:win];
        }
        [win close];
        return true;
    }

    void close_all() {
        std::vector<uint64_t> ids;
        {
            std::lock_guard<std::mutex> lock(mu_);
            ids.reserve(windows_.size());
            for (const auto& [id, _] : windows_) {
                ids.push_back(id);
            }
        }
        for (uint64_t id : ids) {
            force_close(id);
        }
    }

    [[nodiscard]] size_t window_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return windows_.size();
    }

    [[nodiscard]] NSWindow* native_window(uint64_t id) const {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = windows_.find(id);
        return it == windows_.end() ? nil : it->second;
    }

    std::optional<MacWmEvent> next_event() {
        std::lock_guard<std::mutex> lock(mu_);
        if (events_.empty()) {
            return std::nullopt;
        }
        MacWmEvent ev = events_.front();
        events_.pop_front();
        return ev;
    }

    // Internal delegate callbacks invoked by KovaManagedWindowDelegate.
    bool on_window_should_close(uint64_t id, NSWindow* win) {
        bool veto = false;
        MacCloseVetoCallback cb;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = entries_.find(id);
            if (it != entries_.end() && it->second.close_veto_enabled) {
                veto = true;
            }
            cb = close_veto_cb_;
        }
        if (!veto && cb && cb(id)) {
            veto = true;
        }
        if (veto) {
            push_event(MacWmEvent{
                .kind = MacWmEventKind::CloseVetoed,
                .window_id = id,
                .backing_scale = static_cast<float>(win.backingScaleFactor > 0.0 ? win.backingScaleFactor : 1.0),
                .bounds = bounds_from_nswindow(win),
            });
            return false;
        }
        return true;
    }

    void on_window_will_close(uint64_t id, NSWindow* win) {
        win.delegate = nil;
        MacWindowBounds final_bounds = bounds_from_nswindow(win);
        float scale = static_cast<float>(win.backingScaleFactor > 0.0 ? win.backingScaleFactor : 1.0);
        {
            std::lock_guard<std::mutex> lock(mu_);
            windows_.erase(id);
            entries_.erase(id);
        }
        push_event(MacWmEvent{
            .kind = MacWmEventKind::Closed,
            .window_id = id,
            .backing_scale = scale,
            .bounds = final_bounds,
        });
    }

    void on_backing_properties_changed(uint64_t id, NSWindow* win) {
        float scale = static_cast<float>(win.backingScaleFactor > 0.0 ? win.backingScaleFactor : 1.0);
        push_event(MacWmEvent{
            .kind = MacWmEventKind::DpiChanged,
            .window_id = id,
            .backing_scale = scale,
            .bounds = bounds_from_nswindow(win),
        });
    }

    void on_bounds_changed(uint64_t id, NSWindow* win) {
        float scale = static_cast<float>(win.backingScaleFactor > 0.0 ? win.backingScaleFactor : 1.0);
        push_event(MacWmEvent{
            .kind = MacWmEventKind::BoundsChanged,
            .window_id = id,
            .backing_scale = scale,
            .bounds = bounds_from_nswindow(win),
        });
    }

    void on_became_key(uint64_t id, NSWindow* win) {
        float scale = static_cast<float>(win.backingScaleFactor > 0.0 ? win.backingScaleFactor : 1.0);
        push_event(MacWmEvent{
            .kind = MacWmEventKind::Focused,
            .window_id = id,
            .backing_scale = scale,
            .bounds = bounds_from_nswindow(win),
        });
    }

private:
    struct Entry {
        MacWindowKind kind = MacWindowKind::Normal;
        uint64_t parent_id = 0;
        bool close_veto_enabled = false;
        bool is_sheet = false;
        float min_w = 160.0f;
        float min_h = 120.0f;
        KovaManagedWindowDelegate* delegate = nil;
        KovaFramelessDragView* drag_view = nil;
    };

    void push_event(const MacWmEvent& ev) {
        std::lock_guard<std::mutex> lock(mu_);
        events_.push_back(ev);
    }

    mutable std::mutex mu_;
    uint64_t next_id_ = 1;
    std::unordered_map<uint64_t, NSWindow*> windows_;
    std::unordered_map<uint64_t, Entry> entries_;
    std::deque<MacWmEvent> events_;
    MacCloseVetoCallback close_veto_cb_;
};

} // namespace kova::ui_host

@implementation KovaManagedWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
    if (!manager) {
        return YES;
    }
    return manager->on_window_should_close(windowId, sender) ? YES : NO;
}

- (void)windowWillClose:(NSNotification*)notification {
    NSWindow* sender = notification.object;
    if (manager && sender != nil) {
        manager->on_window_will_close(windowId, sender);
    }
}

- (void)windowDidChangeBackingProperties:(NSNotification*)notification {
    NSWindow* sender = notification.object;
    if (manager && sender != nil) {
        manager->on_backing_properties_changed(windowId, sender);
    }
}

- (void)windowDidResize:(NSNotification*)notification {
    NSWindow* sender = notification.object;
    if (manager && sender != nil) {
        manager->on_bounds_changed(windowId, sender);
    }
}

- (void)windowDidMove:(NSNotification*)notification {
    NSWindow* sender = notification.object;
    if (manager && sender != nil) {
        manager->on_bounds_changed(windowId, sender);
    }
}

- (void)windowDidBecomeKey:(NSNotification*)notification {
    NSWindow* sender = notification.object;
    if (manager && sender != nil) {
        manager->on_became_key(windowId, sender);
    }
}
@end
