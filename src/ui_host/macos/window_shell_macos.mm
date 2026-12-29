// AppKit input and IOSurface presentation adapted from the supplied
// terminal window bridge. Application commands and layout stay in Kova.
#import <Cocoa/Cocoa.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>

@interface KovaShellTick : NSObject
@property(nonatomic) BOOL fired;
- (void)tick:(CADisplayLink*)link;
@end
@implementation KovaShellTick
- (void)tick:(CADisplayLink*)link { self.fired = YES; }
@end
#import <IOSurface/IOSurface.h>
#include "kova/ui_host/macos_host.hpp"
#include "../window_scene.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <mutex>
#include <new>
namespace shell = kova::ui_host::shell;
using kova::ui::GpuRenderer;
using kova::ui::GpuSurface;
using kova::ui::GpuViewHost;
using kova::ui::GpuViewport;
using kova::ui::NodeId;
using kova::ui::PrimitiveKind;
using kova::ui::Role;
using kova::ui::TextInputClient;
using kova::ui::TextPoint;
using kova::ui::TextSelection;
using kova::ui::Utf16Range;
using kova::ui_host::MacOsActivationPolicy;
using kova::ui_host::MacOsDesktopEvent;
using kova::ui_host::MacOsEventKind;
using kova::ui_host::MacOsHostOptions;
using kova::ui_host::MacOsNativeHost;

namespace {

constexpr uint32_t kEvCap = 512;

struct EvRing {
    kova_win_event_c_t items[kEvCap] = {};
    uint32_t head = 0;
    uint32_t tail = 0;
    void push(const kova_win_event_c_t& ev) {
        uint32_t next = (head + 1u) % kEvCap;
        if (next == tail) tail = (tail + 1u) % kEvCap;
        items[head] = ev;
        head = next;
    }
    bool pop(kova_win_event_c_t* out) {
        if (head == tail) return false;
        *out = items[tail];
        tail = (tail + 1u) % kEvCap;
        return true;
    }
};

size_t clamp_utf8_len(const char* s, size_t n, size_t cap) {
    if (n <= cap) return n;
    size_t len = cap;
    while (len > 0 && ((uint8_t)s[len] & 0xc0u) == 0x80u) len--;
    return len;
}

uint32_t translate_mods(NSEventModifierFlags flags) {
    uint32_t m = 0;
    if (flags & NSEventModifierFlagShift)   m |= KOVA_WIN_MOD_SHIFT;
    if (flags & NSEventModifierFlagControl) m |= KOVA_WIN_MOD_CTRL;
    if (flags & NSEventModifierFlagOption)  m |= KOVA_WIN_MOD_ALT;
    if (flags & NSEventModifierFlagCommand) m |= KOVA_WIN_MOD_SUPER;
    return m;
}

uint32_t translate_vkey(NSEvent* event) {
    switch (event.keyCode) {
        case 36: case 76: return KOVA_WIN_VKEY_ENTER;
        case 48: return KOVA_WIN_VKEY_TAB;
        case 53: return KOVA_WIN_VKEY_ESC;
        case 51: return KOVA_WIN_VKEY_BACKSPACE;
        case 117: return KOVA_WIN_VKEY_DELETE;
        case 115: return KOVA_WIN_VKEY_HOME;
        case 119: return KOVA_WIN_VKEY_END;
        case 116: return KOVA_WIN_VKEY_PAGE_UP;
        case 121: return KOVA_WIN_VKEY_PAGE_DOWN;
        case 123: return KOVA_WIN_VKEY_LEFT;
        case 124: return KOVA_WIN_VKEY_RIGHT;
        case 126: return KOVA_WIN_VKEY_UP;
        case 125: return KOVA_WIN_VKEY_DOWN;
        default: break;
    }
    NSString* chars = event.charactersIgnoringModifiers;
    if (chars.length > 0) {
        unichar ch = [chars characterAtIndex:0];
        if (ch >= 0x20 && ch <= 0x7e) return (uint32_t)ch;
    }
    return 0;
}

std::string utf16_to_utf8(std::u16string_view u16) {
    if (u16.empty()) return {};
    @autoreleasepool {
        NSString* ns = [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(u16.data())
                                                     length:u16.size()];
        const char* c = ns ? ns.UTF8String : "";
        return c ? std::string(c) : std::string();
    }
}

/* Bridges double-buffered IOSurface frames into MacOsNativeHost's GpuViewHost / CADisplayLink. */
class ShellGpuRenderer final : public GpuRenderer {
public:
    void publish_surface(std::shared_ptr<const GpuSurface> surf) {
        std::lock_guard<std::mutex> lk(mu_);
        latest_ = std::move(surf);
    }
    void resize(GpuViewport viewport) noexcept override {
        std::lock_guard<std::mutex> lk(mu_);
        vp_ = viewport;
    }
    std::shared_ptr<const GpuSurface> render(std::stop_token) noexcept override {
        std::lock_guard<std::mutex> lk(mu_);
        return latest_;
    }
private:
    std::mutex mu_;
    GpuViewport vp_{};
    std::shared_ptr<const GpuSurface> latest_;
};

} // namespace

struct kova_win_shell {
    static constexpr uint32_t kSurfaceCount = 3u;
    std::unique_ptr<MacOsNativeHost> host;
    std::shared_ptr<GpuViewHost> gpu_host;
    ShellGpuRenderer* gpu_renderer = nullptr; /* owned by gpu_host */
    NSWindow* window = nil;
    id local_monitor = nil;
    id colors_monitor = nil;
    id accessibility_monitor = nil;
    NSTrackingArea* tracking = nil;
    NSCursor* cursor = NSCursor.arrowCursor;
    EvRing queue;
    IOSurfaceRef surfaces[kSurfaceCount] = {NULL, NULL, NULL};
    std::shared_ptr<const GpuSurface> wrapped_surfaces[kSurfaceCount];
    uint32_t last_surf_idx = 0;
    uint32_t surf_w = 0;
    uint32_t surf_h = 0;
    uint32_t pending_y0[kSurfaceCount] = {0, 0, 0};
    uint32_t pending_y1[kSurfaceCount] = {0, 0, 0};
    bool surf_initialized[kSurfaceCount] = {false, false, false};
    uint32_t width_px = 0;
    uint32_t height_px = 0;
    float scale = 1.0f;
    bool resize_pending = false;
    uint32_t origin_x = 0, origin_y = 0, copy_w = 0, copy_h = 0;
    kova::ui::Rect ime_caret = {16.0f, 16.0f, 2.0f, 16.0f};
    std::u16string marked_u16;
    Utf16Range marked_sel = {0, 0};
};


static void push_utf8_event(kova_win_shell_t* win, uint32_t kind, std::string_view text, uint32_t cursor) {
    do {
        kova_win_event_c_t ev{};
        ev.kind = kind;
        ev.utf8_len = uint32_t(clamp_utf8_len(text.data(), text.size(), sizeof ev.utf8_bytes));
        ev.preedit_cursor = std::min(cursor, ev.utf8_len);
        if (ev.utf8_len) memcpy(ev.utf8_bytes, text.data(), ev.utf8_len);
        win->queue.push(ev);
        text.remove_prefix(ev.utf8_len);
    } while (kind == KOVA_WIN_EV_TEXT && !text.empty());
}
static bool ensure_iosurfaces(kova_win_shell_t* win, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > 16384u || h > 16384u) return false;
    bool all_ready = (win->surf_w == w && win->surf_h == h);
    for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
        if (!win->surfaces[i]) all_ready = false;
    }
    if (all_ready) return true;
    for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
        win->wrapped_surfaces[i].reset();
        if (win->surfaces[i]) { CFRelease(win->surfaces[i]); win->surfaces[i] = NULL; }
        win->surf_initialized[i] = false;
        win->pending_y0[i] = 0;
        win->pending_y1[i] = h;
    }
    NSDictionary* props = @{
        (__bridge id)kIOSurfaceWidth: @(w),
        (__bridge id)kIOSurfaceHeight: @(h),
        (__bridge id)kIOSurfaceBytesPerElement: [NSNumber numberWithInt:4],
        (__bridge id)kIOSurfaceBytesPerRow: @((uint64_t)w * 4ull),
        (__bridge id)kIOSurfacePixelFormat: [NSNumber numberWithUnsignedInt:kCVPixelFormatType_32BGRA],
    };
    for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
        win->surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!win->surfaces[i]) {
            for (uint32_t j = 0; j < i; ++j) {
                win->wrapped_surfaces[j].reset();
                CFRelease(win->surfaces[j]);
                win->surfaces[j] = NULL;
            }
            win->surf_w = 0;
            win->surf_h = 0;
            return false;
        }
        win->wrapped_surfaces[i] = kova::ui_host::macos_gpu_surface(win->surfaces[i]);
    }
    win->surf_w = w;
    win->surf_h = h;
    win->last_surf_idx = 0;
    return true;
}


bool kova_win_supported(void) { return true; }

bool kova_win_system_dark_mode(void) {
    @autoreleasepool {
        if (@available(macOS 10.14, *)) {
            NSAppearance* appearance = NSApp.effectiveAppearance ?: NSAppearance.currentAppearance;
            return [[appearance bestMatchFromAppearancesWithNames:
                @[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]] isEqualToString:NSAppearanceNameDarkAqua];
        }
        return false;
    }
}

bool kova_win_system_reduced_motion(void) {
    return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
}

uint32_t kova_win_system_accent_rgba(void) {
    @autoreleasepool {
        if (@available(macOS 10.14, *)) {
            NSColor* c = [NSColor.controlAccentColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            auto channel = [](CGFloat x) { return uint32_t(std::lround(std::clamp(x, 0., 1.) * 255)); };
            if (c) return (channel(c.redComponent) << 24) | (channel(c.greenComponent) << 16) |
                          (channel(c.blueComponent) << 8) | 255u;
        }
        return 0x3B82F6FFu;
    }
}

uint32_t kova_win_refresh_rate_hz(kova_win_shell_t* win) {
    if (@available(macOS 12.0, *)) {
        if (win && win->window.screen.maximumFramesPerSecond > 0)
            return uint32_t(win->window.screen.maximumFramesPerSecond);
    }
    return 60;
}

bool kova_win_wait_vblank(kova_win_shell_t* win) {
    if (!win || !win->window.screen || win->window.miniaturized) return false;
    @autoreleasepool {
        if (@available(macOS 14.0, *)) {
            KovaShellTick* tick = [KovaShellTick new];
            CADisplayLink* link = [win->window.screen displayLinkWithTarget:tick selector:@selector(tick:)];
            NSRunLoop* loop = NSRunLoop.currentRunLoop;
            NSString* mode = @"KovaShellFrameWait";
            [link addToRunLoop:loop forMode:mode];
            NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:0.1];
            while (!tick.fired && deadline.timeIntervalSinceNow > 0 &&
                   [loop runMode:mode beforeDate:deadline]) {}
            [link invalidate];
            return tick.fired;
        }
        return false;
    }
}
bool kova_win_uses_kova_ui_host(void) { return true; }

uint32_t kova_win_host_scene_node_count(const kova_win_shell_t* win) {
    if (!win || !win->host) return 0u;
    return (uint32_t)win->host->node_count();
}

kova_win_shell_t* kova_win_create(const uint8_t* title_utf8, size_t title_len,
                                  uint32_t width_px, uint32_t height_px) {
    if (width_px == 0 || height_px == 0 || width_px > 16384u || height_px > 16384u) return NULL;
    @autoreleasepool {
        [NSApplication sharedApplication];
        CGFloat sc = NSScreen.mainScreen ? NSScreen.mainScreen.backingScaleFactor : 2.0;
        if (sc <= 0.0) sc = 1.0;
        uint32_t log_w = (uint32_t)std::max<long>(1L, std::lround((double)width_px / sc));
        uint32_t log_h = (uint32_t)std::max<long>(1L, std::lround((double)height_px / sc));

        kova_win_shell_t* win = new (std::nothrow) kova_win_shell();
        if (!win) return NULL;

        try {
            MacOsHostOptions opts{};
            opts.title = (title_utf8 && title_len > 0)
                ? std::string(reinterpret_cast<const char*>(title_utf8), title_len)
                : std::string("Kova");
            opts.width = log_w;
            opts.height = log_h;
            opts.activation_policy = MacOsActivationPolicy::Regular;
            opts.non_activating_panel = false;

            win->host = std::make_unique<MacOsNativeHost>(opts);
            void* raw_win = win->host->create_window();
            if (!raw_win) { delete win; return NULL; }
            win->window = (__bridge NSWindow*)raw_win;
            win->window.acceptsMouseMovedEvents = YES;
            [win->window center];
            [NSApp activateIgnoringOtherApps:YES];

            CGFloat actual_sc = win->window.backingScaleFactor > 0.0 ? win->window.backingScaleFactor : sc;
            NSRect bounds = win->window.contentView.bounds;
            shell::layout(*win->host, bounds.size.width, bounds.size.height, true);


            auto renderer = std::make_unique<ShellGpuRenderer>();
            win->gpu_renderer = renderer.get();
            win->gpu_host = std::make_shared<GpuViewHost>(std::move(renderer));
            win->host->set_gpu_view(shell::canvas, win->gpu_host);

            /* Bind kova-ui's native <NSTextInputClient> (KovaTextInputView) for CJK IME preedit & text commit. */
            auto client = std::make_shared<TextInputClient>();
            client->replace_text = [win](std::optional<Utf16Range>, std::u16string_view u16) {
                win->marked_u16.clear();
                win->marked_sel = {0, 0};
                push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, "", 0);
                std::string u8 = utf16_to_utf8(u16);
                if (!u8.empty()) push_utf8_event(win, KOVA_WIN_EV_TEXT, u8, 0);
            };
            client->set_marked_text = [win](std::optional<Utf16Range>, std::u16string_view u16, Utf16Range sel) {
                win->marked_u16.assign(u16.begin(), u16.end());
                win->marked_sel = sel;
                std::string full_u8 = utf16_to_utf8(win->marked_u16);
                uint32_t pref_end = std::min<uint32_t>(sel.start, (uint32_t)win->marked_u16.size());
                std::string pref_u8 = utf16_to_utf8(std::u16string_view(win->marked_u16).substr(0, pref_end));
                push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, full_u8, (uint32_t)pref_u8.size());
            };
            client->unmark_text = [win]() {
                win->marked_u16.clear();
                win->marked_sel = {0, 0};
                push_utf8_event(win, KOVA_WIN_EV_IME_PREEDIT, "", 0);
            };
            client->insert_newline = [win]() {
                kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_KEYDOWN; ev.key_code = KOVA_WIN_VKEY_ENTER;
                win->queue.push(ev);
            };
            client->delete_backward = [win]() {
                kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_KEYDOWN; ev.key_code = KOVA_WIN_VKEY_BACKSPACE;
                win->queue.push(ev);
            };
            client->delete_forward = [win]() {
                kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_KEYDOWN; ev.key_code = KOVA_WIN_VKEY_DELETE;
                win->queue.push(ev);
            };
            client->selection = []() { return TextSelection{0, 0}; };
            client->marked_range = [win]() -> std::optional<Utf16Range> {
                if (win->marked_u16.empty()) return std::nullopt;
                return Utf16Range{0, (uint32_t)win->marked_u16.size()};
            };
            client->text_for_range = [win](Utf16Range r) -> std::u16string {
                if (r.start >= win->marked_u16.size() || r.start >= r.end) return {};
                return win->marked_u16.substr(r.start, std::min<size_t>(r.end - r.start, win->marked_u16.size() - r.start));
            };
            client->bounds_for_range = [win](Utf16Range) -> std::optional<kova::ui::Rect> { return win->ime_caret; };
            client->character_index_at = [](TextPoint) -> std::optional<uint32_t> { return 0u; };
            client->document_length = [win]() { return win->marked_u16.size(); };

            win->host->bind_text_input(shell::canvas, client);
            win->host->focus_text_input(shell::canvas);

            /* Bridge raw desktop events (arrows/Tab/Esc/Ctrl/Cmd shortcuts, mouse, wheel) not yet in MacOsEventKind. */
            NSView* trackedView = (__bridge NSView*)win->host->native_view();
            win->tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                options:NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways |
                        NSTrackingInVisibleRect | NSTrackingEnabledDuringMouseDrag
                owner:trackedView userInfo:nil];
            [trackedView addTrackingArea:win->tracking];
            NSEventMask mask = NSEventMaskMouseExited | NSEventMaskMouseEntered |
                               NSEventMaskOtherMouseDown | NSEventMaskOtherMouseUp | NSEventMaskOtherMouseDragged |
                               NSEventMaskKeyDown | NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp |
                               NSEventMaskRightMouseDown | NSEventMaskRightMouseUp | NSEventMaskRightMouseDragged | NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged |
                               NSEventMaskScrollWheel;
            win->local_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent*(NSEvent* e) {
                if (!win || !win->window || e.window != win->window) return e;
                NSView* root = (__bridge NSView*)win->host->native_view();
                if (e.type == NSEventTypeMouseExited || e.type == NSEventTypeMouseEntered) {
                    if (e.trackingArea != win->tracking) return e;
                    if (e.type == NSEventTypeMouseExited) {
                        kova_win_event_c_t leave{};
                        leave.kind = KOVA_WIN_EV_MOUSE_LEAVE;
                        win->queue.push(leave);
                        [NSCursor.arrowCursor set];
                    } else {
                        [win->cursor set];
                    }
                    return e;
                }
                if (e.type == NSEventTypeScrollWheel) {
                    kova_win_event_c_t ev{};
                    ev.kind = KOVA_WIN_EV_WHEEL;
                    ev.mods = translate_mods(e.modifierFlags);
                    NSPoint p = root ? [root convertPoint:e.locationInWindow fromView:nil] : e.locationInWindow;
                    ev.mouse_x = (float)p.x;
                    ev.mouse_y = (float)p.y;
                    ev.delta_x = (int32_t)llround(e.scrollingDeltaX);
                    ev.delta_y = (int32_t)llround(e.scrollingDeltaY);
                    win->queue.push(ev);
                    return nil;
                }
                if (e.type == NSEventTypeLeftMouseDown || e.type == NSEventTypeLeftMouseUp ||
                    e.type == NSEventTypeRightMouseDown || e.type == NSEventTypeRightMouseUp ||
                    e.type == NSEventTypeRightMouseDragged || e.type == NSEventTypeMouseMoved ||
                    e.type == NSEventTypeOtherMouseDown || e.type == NSEventTypeOtherMouseUp ||
                    e.type == NSEventTypeOtherMouseDragged || e.type == NSEventTypeLeftMouseDragged) {
                    NSPoint p = root ? [root convertPoint:e.locationInWindow fromView:nil] : e.locationInWindow;
                    kova_win_event_c_t ev{};
                    if (e.type == NSEventTypeOtherMouseDown || e.type == NSEventTypeOtherMouseUp) {
                        if (e.buttonNumber < KOVA_WIN_MOUSE_MIDDLE) return e;
                        ev.kind = e.type == NSEventTypeOtherMouseDown ? KOVA_WIN_EV_MOUSE_DOWN : KOVA_WIN_EV_MOUSE_UP;
                        ev.mouse_button = uint32_t(e.buttonNumber);
                    }
                    else if (e.type == NSEventTypeLeftMouseDown) { ev.kind = KOVA_WIN_EV_MOUSE_DOWN; ev.mouse_button = KOVA_WIN_MOUSE_LEFT; }
                    else if (e.type == NSEventTypeRightMouseDown) { ev.kind = KOVA_WIN_EV_MOUSE_DOWN; ev.mouse_button = KOVA_WIN_MOUSE_RIGHT; }
                    else if (e.type == NSEventTypeRightMouseUp) { ev.kind = KOVA_WIN_EV_MOUSE_UP; ev.mouse_button = KOVA_WIN_MOUSE_RIGHT; }
                    else if (e.type == NSEventTypeLeftMouseUp) { ev.kind = KOVA_WIN_EV_MOUSE_UP; ev.mouse_button = KOVA_WIN_MOUSE_LEFT; }
                    else { ev.kind = KOVA_WIN_EV_MOUSE_MOVE; ev.mouse_button = KOVA_WIN_MOUSE_LEFT; }
                    ev.mods = translate_mods(e.modifierFlags);
                    ev.mouse_x = (float)p.x;
                    ev.mouse_y = (float)p.y;
                    ev.click_count = (uint32_t)e.clickCount;
                    win->queue.push(ev);
                    if (e.type == NSEventTypeLeftMouseDown) win->host->focus_text_input(shell::canvas);
                    return e;
                }
                if (e.type == NSEventTypeKeyDown) {
                    uint32_t mods = translate_mods(e.modifierFlags);
                    uint32_t vkey = translate_vkey(e);
                    uint32_t vkey_low = (vkey >= 'A' && vkey <= 'Z') ? (vkey + 32u) : vkey;
                    /* Always let macOS AppKit handle standard system shortcuts (Cmd+Q/H/M/W/Tab/Space/`). */
                    bool is_sys_shortcut = MacOsNativeHost::is_system_shortcut(vkey_low, static_cast<uint8_t>(mods)) ||
                                           (mods == KOVA_WIN_MOD_SUPER && vkey_low == 'w');
                    if (is_sys_shortcut) return e;
                    bool composing = !win->marked_u16.empty();
                    bool has_ctrl_cmd = (mods & (KOVA_WIN_MOD_CTRL | KOVA_WIN_MOD_SUPER)) != 0;
                    bool is_nav_key = (vkey == KOVA_WIN_VKEY_UP || vkey == KOVA_WIN_VKEY_DOWN ||
                                       vkey == KOVA_WIN_VKEY_LEFT || vkey == KOVA_WIN_VKEY_RIGHT ||
                                       vkey == KOVA_WIN_VKEY_HOME || vkey == KOVA_WIN_VKEY_END ||
                                       vkey == KOVA_WIN_VKEY_PAGE_UP || vkey == KOVA_WIN_VKEY_PAGE_DOWN ||
                                       vkey == KOVA_WIN_VKEY_TAB || vkey == KOVA_WIN_VKEY_ESC);
                    bool is_mod_edit = ((mods & (KOVA_WIN_MOD_SHIFT | KOVA_WIN_MOD_ALT)) != 0) &&
                                       (vkey == KOVA_WIN_VKEY_ENTER || vkey == KOVA_WIN_VKEY_BACKSPACE);
                    if (!composing && (has_ctrl_cmd || is_nav_key || is_mod_edit)) {
                        if (vkey != 0) {
                            kova_win_event_c_t ev{};
                            ev.kind = KOVA_WIN_EV_KEYDOWN;
                            ev.key_code = vkey;
                            ev.mods = mods;
                            win->queue.push(ev);
                        }
                        return nil;
                    }
                    /* Let KovaTextInputView (<NSTextInputClient>) handle plain text, IME, Enter, Backspace, Delete. */
                    return e;
                }
                return e;
            }];

            win->width_px = (uint32_t)std::max(1L, std::lround(bounds.size.width * actual_sc));
            win->height_px = (uint32_t)std::max(1L, std::lround(bounds.size.height * actual_sc));
            win->scale = (float)actual_sc;
            win->resize_pending = true;
            auto changed = ^(NSNotification*) {
                auto& q = win->queue;
                for (auto i=q.tail; i!=q.head; i=(i+1)%kEvCap)
                    if (q.items[i].kind == KOVA_WIN_EV_THEME_CHANGE) return;
                q.push({KOVA_WIN_EV_THEME_CHANGE});
                kova_win_wake(win);
            };
            win->colors_monitor = [NSNotificationCenter.defaultCenter
                addObserverForName:NSSystemColorsDidChangeNotification object:nil
                queue:NSOperationQueue.mainQueue usingBlock:changed];
            win->accessibility_monitor = [NSWorkspace.sharedWorkspace.notificationCenter
                addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification object:nil
                queue:NSOperationQueue.mainQueue usingBlock:changed];
            return win;
        } catch (...) {
            kova_win_destroy(win);
            return NULL;
        }
    }
}

void kova_win_destroy(kova_win_shell_t* win) {
    if (!win) return;
    @autoreleasepool {
        if (win->colors_monitor) [NSNotificationCenter.defaultCenter removeObserver:win->colors_monitor];
        if (win->accessibility_monitor)
            [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:win->accessibility_monitor];
        if (win->tracking && win->host) {
            NSView* view = (__bridge NSView*)win->host->native_view();
            [view removeTrackingArea:win->tracking];
            win->tracking = nil;
        }
        if (win->local_monitor) {
            [NSEvent removeMonitor:win->local_monitor];
            win->local_monitor = nil;
        }
        if (win->host) {
            win->host->bind_text_input(shell::canvas, nullptr);
            win->host->set_gpu_view(shell::canvas, nullptr);
            win->host->close_window();
            win->host.reset();
        }
        win->gpu_renderer = nullptr;
        win->gpu_host.reset();
        win->window = nil;
        for (uint32_t i = 0; i < kova_win_shell::kSurfaceCount; ++i) {
            win->wrapped_surfaces[i].reset();
            if (win->surfaces[i]) { CFRelease(win->surfaces[i]); win->surfaces[i] = NULL; }
        }
        delete win;
    }
}

void kova_win_set_title(kova_win_shell_t* win, const uint8_t* title_utf8, size_t title_len) {
    if (!win || !win->window || (!title_utf8 && title_len)) return;
    @autoreleasepool {
        NSString* t = !title_len ? @"" : [[NSString alloc] initWithBytes:title_utf8 length:title_len encoding:NSUTF8StringEncoding];
        if (t) win->window.title = t;
    }
}


void kova_win_sync_generic_chrome(kova_win_shell_t* s, float w, float h, bool dark,
                                  const uint8_t* title, size_t len) try {
    if (!s || (!title && len) || len > INT_MAX || !(w > 0 && h > 0) ||
        !std::isfinite(w) || !std::isfinite(h)) return;
    kova::ui::FrameArena arena(4096 + len);
    shell::generic_layout(arena, w, h, dark, title, len);
    @autoreleasepool {
        s->host->apply(arena.seal());
        kova_win_set_title(s, title, len);
    }
} catch (...) {}

static void drain_host_events(kova_win_shell_t* win) {
    if (!win || !win->host) return;
    while (auto hev = win->host->next_desktop_event()) {
        if (hev->kind == MacOsEventKind::CloseRequested) {

            kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_CLOSE;
            win->queue.push(ev);
        } else if (hev->kind == MacOsEventKind::Resize && hev->backing_w > 0 && hev->backing_h > 0) {
            win->width_px = hev->backing_w;
            win->height_px = hev->backing_h;
            win->scale = hev->backing_scale > 0.1f ? hev->backing_scale : 1.0f;
            win->resize_pending = true;
            shell::layout(*win->host, win->width_px/win->scale, win->height_px/win->scale, false);
            kova_win_event_c_t ev{};
            ev.kind = KOVA_WIN_EV_RESIZE;
            ev.width_px = hev->backing_w;
            ev.height_px = hev->backing_h;
            ev.scale = win->scale;
            win->queue.push(ev);
        } else if (hev->kind == MacOsEventKind::Focus || hev->kind == MacOsEventKind::Blur) {
            kova_win_event_c_t ev{}; ev.kind = KOVA_WIN_EV_FOCUS;
            ev.key_code = hev->kind == MacOsEventKind::Focus;
            win->queue.push(ev);
        }
    }
}

bool kova_win_wake(kova_win_shell_t* win) {
    if (!win) return false;
    @autoreleasepool {
        NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
            location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
            context:nil subtype:0 data1:0 data2:0];
        if (!event || !NSApp) return false;
        [NSApp postEvent:event atStart:NO];
        return true;
    }
}

bool kova_win_wait_events(kova_win_shell_t* win, uint32_t timeout_ms) {
    if (!win) return false;
    @autoreleasepool {
        drain_host_events(win);
        NSDate* limit = timeout_ms == 0 || win->queue.head != win->queue.tail
            ? [NSDate distantPast]
            : [NSDate dateWithTimeIntervalSinceNow:(double)timeout_ms / 1000.0];
        NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit inMode:NSDefaultRunLoopMode dequeue:YES];
        bool any = false;
        while (ev) {
            any = true;
            [NSApp sendEvent:ev];
            ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast] inMode:NSDefaultRunLoopMode dequeue:YES];
        }
        [NSApp updateWindows];
        drain_host_events(win);
        return any || (win->queue.head != win->queue.tail);
    }
}

bool kova_win_poll_event(kova_win_shell_t* win, kova_win_event_c_t* out_ev) {
    if (!win || !out_ev) return false;
    drain_host_events(win);
    return win->queue.pop(out_ev);
}

bool kova_win_poll_resize(kova_win_shell_t* win, uint32_t* out_w_px, uint32_t* out_h_px, float* out_scale) {
    if (!win || !win->resize_pending) return false;
    win->resize_pending = false;
    if (out_w_px) *out_w_px = win->width_px;
    if (out_h_px) *out_h_px = win->height_px;
    if (out_scale) *out_scale = win->scale;
    return true;
}

bool kova_win_present_subrect_dirty(kova_win_shell_t* win, const uint8_t* fb_rgba, uint32_t fb_w_px,
                                    uint32_t fb_h_px, uint32_t src_x_px, uint32_t src_y_px,
                                    uint32_t rect_w_px, uint32_t rect_h_px,
                                    uint32_t dirty_y0_px, uint32_t dirty_y1_px) {
    if (!win || !win->host || !win->gpu_renderer || !win->gpu_host || !fb_rgba ||
        fb_w_px == 0 || fb_h_px == 0 || rect_w_px == 0 || rect_h_px == 0 ||
        (uint64_t)src_x_px + (uint64_t)rect_w_px > (uint64_t)fb_w_px ||
        (uint64_t)src_y_px + (uint64_t)rect_h_px > (uint64_t)fb_h_px) {
        return false;
    }
    @autoreleasepool {
        /* Match GpuMount::present()'s exact GpuViewport::from_logical(std::ceil) dimensions so frames are never dropped. */
        uint32_t target_w = rect_w_px;
        uint32_t target_h = rect_h_px;
        NSView* canvas = (__bridge NSView*)win->host->native_view_of(shell::canvas);
        if (canvas) {
            const CGFloat sc = canvas.window ? canvas.window.backingScaleFactor
                                             : (win->window ? win->window.backingScaleFactor : 1.0);
            const auto vp = GpuViewport::from_logical((float)canvas.bounds.size.width,
                                                      (float)canvas.bounds.size.height,
                                                      (float)(sc > 0.0 ? sc : 1.0));
            if (vp.pixel_width > 0 && vp.pixel_height > 0) {
                target_w = vp.pixel_width;
                target_h = vp.pixel_height;
            }
        }
        if (!ensure_iosurfaces(win, target_w, target_h)) return false;

        const uint32_t copy_w = std::min(rect_w_px, target_w);
        const uint32_t copy_h = std::min(rect_h_px, target_h);
        if (win->origin_x != src_x_px || win->origin_y != src_y_px ||
            win->copy_w != copy_w || win->copy_h != copy_h) {
            for (auto& ready : win->surf_initialized) ready = false;
            win->origin_x = src_x_px;
            win->origin_y = src_y_px;
            win->copy_w = copy_w;
            win->copy_h = copy_h;
        }
        uint32_t local_y0 = dirty_y0_px > src_y_px ? (dirty_y0_px - src_y_px) : 0u;
        uint32_t local_y1 = dirty_y1_px > src_y_px ? (dirty_y1_px - src_y_px) : copy_h;
        local_y0 = std::min(local_y0, copy_h);
        local_y1 = std::min(local_y1, copy_h);
        if (local_y1 <= local_y0) { local_y0 = 0; local_y1 = copy_h; }

        /* Pick an unreferenced surface from the 3-surface ring so we never overwrite a live front buffer or in-flight frame. */
        uint32_t idx = (win->last_surf_idx + 1u) % kova_win_shell::kSurfaceCount;
        bool picked = false;
        for (uint32_t k = 1u; k <= kova_win_shell::kSurfaceCount; ++k) {
            const uint32_t cand = (win->last_surf_idx + k) % kova_win_shell::kSurfaceCount;
            if (win->wrapped_surfaces[cand] && win->wrapped_surfaces[cand].use_count() == 1 &&
                !IOSurfaceIsInUse(win->surfaces[cand])) {
                idx = cand;
                picked = true;
                break;
            }
        }
        if (!picked) return false; // all surfaces are still in flight
        IOSurfaceRef surf = win->surfaces[idx];

        uint32_t copy_y0 = 0u;
        uint32_t copy_y1 = copy_h;
        if (win->surf_initialized[idx]) {
            copy_y0 = local_y0;
            copy_y1 = local_y1;
            if (win->pending_y1[idx] > win->pending_y0[idx]) {
                copy_y0 = std::min(copy_y0, win->pending_y0[idx]);
                copy_y1 = std::max(copy_y1, win->pending_y1[idx]);
            }
            if (copy_y1 > copy_h) copy_y1 = copy_h;
        }

        if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) {
            win->surf_initialized[idx] = false;
            return false;
        }
        uint8_t* dst = (uint8_t*)IOSurfaceGetBaseAddress(surf);
        size_t dst_stride = IOSurfaceGetBytesPerRow(surf);
        size_t src_stride = (size_t)fb_w_px * 4u;
        if (!dst || dst_stride < (size_t)target_w * 4u) {
            IOSurfaceUnlock(surf, 0, NULL);
            win->surf_initialized[idx] = false;
            return false;
        }
        if (copy_y1 > copy_y0) {
            const uint8_t* src_base = fb_rgba + (size_t)(src_y_px + copy_y0) * src_stride + (size_t)src_x_px * 4u;
            kova_win_rgba_to_bgra_rows(
                src_base, src_stride,
                dst + (size_t)copy_y0 * dst_stride, dst_stride,
                copy_w, copy_y1 - copy_y0);
            /* Zero-fill any 1px fractional-scale ceiling pad along right edge. */
            if (target_w > copy_w) {
                const size_t pad_bytes = (size_t)(target_w - copy_w) * 4u;
                const size_t x_off = (size_t)copy_w * 4u;
                for (uint32_t y = copy_y0; y < copy_y1; ++y) {
                    memset(dst + (size_t)y * dst_stride + x_off, 0, pad_bytes);
                }
            }
        }
        /* Zero-fill any 1px fractional-scale ceiling pad along bottom edge on first fill. */
        if (!win->surf_initialized[idx] && target_h > copy_h) {
            const size_t row_bytes = (size_t)target_w * 4u;
            for (uint32_t y = copy_h; y < target_h; ++y) {
                memset(dst + (size_t)y * dst_stride, 0, row_bytes);
            }
        }
        IOSurfaceUnlock(surf, 0, NULL);

        win->last_surf_idx = idx;
        win->surf_initialized[idx] = true;
        win->pending_y0[idx] = copy_h;
        win->pending_y1[idx] = 0u;
        for (uint32_t j = 0; j < kova_win_shell::kSurfaceCount; ++j) {
            if (j == idx || !win->surf_initialized[j]) continue;
            if (win->pending_y1[j] > win->pending_y0[j]) {
                win->pending_y0[j] = std::min(win->pending_y0[j], local_y0);
                win->pending_y1[j] = std::max(win->pending_y1[j], local_y1);
            } else {
                win->pending_y0[j] = local_y0;
                win->pending_y1[j] = local_y1;
            }
        }

        win->gpu_renderer->publish_surface(win->wrapped_surfaces[idx]);
        win->gpu_host->request_frame();
        (void)win->host->present_gpu_frames();
        return true;
    }
}

void kova_win_set_ime_caret_rect(kova_win_shell_t* win, float x, float y, float w, float h) {
    if (!win) return;
    const kova::ui::Rect next = {x, y, w > 1.0f ? w : 2.0f, h > 1.0f ? h : 16.0f};
    const bool changed = (fabsf(next.x - win->ime_caret.x) > 0.5f ||
                          fabsf(next.y - win->ime_caret.y) > 0.5f ||
                          fabsf(next.w - win->ime_caret.w) > 0.5f ||
                          fabsf(next.h - win->ime_caret.h) > 0.5f);
    win->ime_caret = next;
    if (changed && win->host) {
        @autoreleasepool {
            NSView* canvas = (__bridge NSView*)win->host->native_view_of(shell::canvas);
            if (canvas && canvas.inputContext) {
                [canvas.inputContext invalidateCharacterCoordinates];
            }
        }
    }
}

static NSString* rich_type(int kind) {
    if (kind == 0) return NSPasteboardTypeString;
    if (kind == 1) return NSPasteboardTypeHTML;
    return kind == 2 ? @"public.comma-separated-values-text" : nil;
}

int32_t kova_win_clipboard_set_rich(const char* plain, size_t pn, const char* html, size_t hn,
                                    const char* csv, size_t cn) {
    @autoreleasepool {
        const char* values[] = {plain, html, csv};
        size_t lengths[] = {pn, hn, cn};
        NSPasteboardItem* item = [[NSPasteboardItem alloc] init];
        for (int i = 0; i < 3; ++i) {
            if (!values[i] && lengths[i]) return 0;
            NSString* s = [[NSString alloc] initWithBytes:values[i] length:lengths[i] encoding:NSUTF8StringEncoding];
            if (!s || ![item setString:s forType:rich_type(i)]) return 0;
        }
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        return [pb writeObjects:@[item]];
    }
}

int32_t kova_win_clipboard_get_format(int32_t kind, char* out, size_t cap, size_t* len) {
    @autoreleasepool {
        if (!len) return 0;
        *len = 0;
        if (!rich_type(kind)) return 0;
        NSString* s = [[NSPasteboard generalPasteboard] stringForType:rich_type(kind)];
        NSData* data = [s dataUsingEncoding:NSUTF8StringEncoding];
        if (!data) return 0;
        *len = data.length;
        if (out && cap < *len) return 0;
        if (out && *len) memcpy(out,data.bytes,*len);
        return 1;
    }
}

void kova_win_clipboard_copy(const uint8_t* utf8, size_t len) {
    if (!utf8 || len == 0) return;
    @autoreleasepool {
        NSString* s = [[NSString alloc] initWithBytes:utf8 length:len encoding:NSUTF8StringEncoding];
        if (!s) return;
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:s forType:NSPasteboardTypeString];
    }
}

size_t kova_win_clipboard_paste(uint8_t* out_buf, size_t cap) {

    @autoreleasepool {
        NSString* s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        if (!s || s.length == 0) return 0;
        const char* utf8 = s.UTF8String;
        if (!utf8) return 0;
        if (!out_buf) return strlen(utf8);
        size_t n = clamp_utf8_len(utf8, strlen(utf8), cap);
        memcpy(out_buf, utf8, n);
        return n;
    }
}

void kova_win_set_cursor(kova_win_shell_t* win, uint32_t kind) {
    if (!win) return;
    switch (kind) {
    case KOVA_WIN_CURSOR_POINTER: win->cursor = NSCursor.pointingHandCursor; break;
    case KOVA_WIN_CURSOR_TEXT: win->cursor = NSCursor.IBeamCursor; break;
    case KOVA_WIN_CURSOR_RESIZE_EW: win->cursor = NSCursor.resizeLeftRightCursor; break;
    case KOVA_WIN_CURSOR_RESIZE_NS: win->cursor = NSCursor.resizeUpDownCursor; break;
    case KOVA_WIN_CURSOR_MOVE: win->cursor = NSCursor.openHandCursor; break;
    case KOVA_WIN_CURSOR_NOT_ALLOWED: win->cursor = NSCursor.operationNotAllowedCursor; break;
    default: win->cursor = NSCursor.arrowCursor; break;
    }
    NSView* root = (__bridge NSView*)win->host->native_view();
    NSPoint point = [root convertPoint:win->window.mouseLocationOutsideOfEventStream fromView:nil];
    if (NSPointInRect(point, root.bounds)) [win->cursor set];
}
