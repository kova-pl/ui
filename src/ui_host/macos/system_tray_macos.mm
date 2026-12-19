// macOS SystemTray host implementation using NSStatusBar / NSStatusItem / NSMenu.
// Aligns with frozen x/ui/platform_services.kova contract:
//   TrayIconSpec, TrayMenuItem (Action/Checkbox/Separator/Submenu), TrayEvent.

#import <Cocoa/Cocoa.h>
#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kova::ui_host {

enum class TrayMenuItemKind : uint8_t {
    Action = 0,
    Checkbox = 1,
    Separator = 2,
    Submenu = 3,
};

struct TrayMenuItemSpec {
    uint64_t id = 0;
    uint64_t parent_id = 0;
    TrayMenuItemKind kind = TrayMenuItemKind::Action;
    std::string label;
    bool enabled = true;
    bool checked = false;
    std::string shortcut_hint;
};

struct TrayIconSpec {
    std::string icon_id;
    std::string tooltip;
    bool template_icon = false;
    std::string badge_text;
};

enum class TrayEventKind : uint8_t {
    None = 0,
    IconClicked = 1,
    IconDoubleClicked = 2,
    IconRightClicked = 3,
    MenuItemActivated = 4,
    CheckboxToggled = 5,
};

struct TrayEventRecord {
    TrayEventKind kind = TrayEventKind::None;
    uint64_t item_id = 0;
    bool checked = false;
};

namespace {

constexpr size_t kMaxTrayMenuItems = 1024;
constexpr size_t kMaxMenuDepth = 8;

bool is_safe_local_icon_path(std::string_view p) noexcept {
    if (p.empty()) {
        return false;
    }
    for (char c : p) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7fu) {
            return false;
        }
    }
    // Reject UNC, network, and device/special filesystem prefixes.
    if (p.size() >= 2 && ((p[0] == '\\' && p[1] == '\\') || (p[0] == '/' && p[1] == '/'))) {
        return false;
    }
    if (p.starts_with("/dev/") || p.starts_with("/net/") || p.starts_with("/proc/")) {
        return false;
    }
    // Reject any ".." path traversal segment.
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
    // Require a valid macOS icon/image extension (case-insensitive).
    const size_t last_sep = p.find_last_of("/\\");
    const std::string_view filename =
        (last_sep == std::string_view::npos) ? p : p.substr(last_sep + 1);
    const size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return false;
    }
    const std::string_view raw_ext = filename.substr(dot);
    if (raw_ext.size() < 4 || raw_ext.size() > 5) {
        return false;
    }
    std::string ext;
    ext.reserve(raw_ext.size());
    for (char c : raw_ext) {
        ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return ext == ".png" || ext == ".pdf" || ext == ".icns" || ext == ".ico" ||
           ext == ".tiff" || ext == ".tif";
}

NSString* to_ns_string(std::string_view sv) {
    if (sv.empty()) {
        return @"";
    }
    NSString* s = [[NSString alloc] initWithBytes:sv.data()
                                           length:sv.size()
                                         encoding:NSUTF8StringEncoding];
    return s ?: @"";
}

struct ParsedShortcut {
    std::string key_equivalent;
    NSEventModifierFlags modifiers = 0;
};

ParsedShortcut parse_shortcut_hint(std::string_view hint) {
    ParsedShortcut out{};
    if (hint.empty()) {
        return out;
    }
    size_t pos = 0;
    std::string last_token;
    while (pos <= hint.size()) {
        const size_t plus = hint.find('+', pos);
        const std::string_view raw =
            (plus == std::string_view::npos) ? hint.substr(pos) : hint.substr(pos, plus - pos);
        std::string tok;
        tok.reserve(raw.size());
        for (char c : raw) {
            if (!std::isspace(static_cast<unsigned char>(c))) {
                tok.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
        }
        if (tok == "cmd" || tok == "command" || tok == "meta" || tok == "super") {
            out.modifiers |= NSEventModifierFlagCommand;
        } else if (tok == "shift") {
            out.modifiers |= NSEventModifierFlagShift;
        } else if (tok == "alt" || tok == "opt" || tok == "option") {
            out.modifiers |= NSEventModifierFlagOption;
        } else if (tok == "ctrl" || tok == "control") {
            out.modifiers |= NSEventModifierFlagControl;
        } else if (!tok.empty()) {
            last_token = std::move(tok);
        }
        if (plus == std::string_view::npos) {
            break;
        }
        pos = plus + 1;
    }
    if (last_token.size() == 1) {
        out.key_equivalent = std::move(last_token);
    }
    return out;
}

NSImage* resolve_tray_image(const TrayIconSpec& spec) {
    if (spec.icon_id.empty()) {
        return nil;
    }
    NSString* ns_id = to_ns_string(spec.icon_id);
    NSString* ns_desc = to_ns_string(spec.tooltip.empty() ? spec.icon_id : spec.tooltip);
    NSImage* img = nil;
    if (@available(macOS 11.0, *)) {
        img = [NSImage imageWithSystemSymbolName:ns_id accessibilityDescription:ns_desc];
    }
    if (!img) {
        img = [NSImage imageNamed:ns_id];
    }
    if (!img && is_safe_local_icon_path(spec.icon_id)) {
        img = [[NSImage alloc] initWithContentsOfFile:ns_id];
    }
    if (img) {
        // Copy before mutating template property to avoid polluting AppKit's
        // process-wide imageNamed: shared cache.
        img = (NSImage*)[img copy];
        // Use Objective-C setter message because `template` is a C++ keyword.
        [img setTemplate:(spec.template_icon ? YES : NO)];
    }
    return img;
}

}  // namespace

}  // namespace kova::ui_host

@interface KovaSystemTrayTarget : NSObject <NSMenuDelegate>
@property (nonatomic, weak) NSStatusItem* statusItem;
@property (nonatomic, strong, nullable) NSMenu* contextMenu;
@property (nonatomic, assign) BOOL openMenuOnLeftClick;
@property (nonatomic, copy, nullable) void (^onButtonEvent)(kova::ui_host::TrayEventKind kind);
@property (nonatomic, copy, nullable) void (^onMenuItemActivated)(uint64_t itemId);
- (void)handleStatusButtonClick:(id)sender;
- (void)handleMenuItemAction:(NSMenuItem*)sender;
- (void)popUpContextMenu;
@end

@implementation KovaSystemTrayTarget

- (void)popUpContextMenu {
    NSStatusItem* item = self.statusItem;
    NSMenu* menu = self.contextMenu;
    if (!item || !menu || menu.numberOfItems == 0) {
        return;
    }
    item.menu = menu;
    [item.button performClick:nil];
    // Guarantee item.menu is cleared even if menuDidClose: does not fire
    // (e.g., headless/no-window environments or cancelled tracking).
    if (item.menu == menu) {
        item.menu = nil;
    }
}

- (void)handleStatusButtonClick:(id)sender {
    (void)sender;
    NSEvent* ev = [NSApp currentEvent];
    const BOOL is_right =
        ev && (ev.type == NSEventTypeRightMouseUp ||
               ((ev.modifierFlags & NSEventModifierFlagControl) != 0));
    if (is_right) {
        if (self.onButtonEvent) {
            self.onButtonEvent(kova::ui_host::TrayEventKind::IconRightClicked);
        }
        [self popUpContextMenu];
        return;
    }
    const BOOL is_double = ev && ev.clickCount >= 2;
    if (self.onButtonEvent) {
        self.onButtonEvent(is_double ? kova::ui_host::TrayEventKind::IconDoubleClicked
                                     : kova::ui_host::TrayEventKind::IconClicked);
    }
    if (self.openMenuOnLeftClick && self.contextMenu) {
        [self popUpContextMenu];
    }
}

- (void)handleMenuItemAction:(NSMenuItem*)sender {
    if (!sender || !sender.enabled) {
        return;
    }
    NSNumber* num = [sender.representedObject isKindOfClass:NSNumber.class]
                        ? (NSNumber*)sender.representedObject
                        : nil;
    if (num && self.onMenuItemActivated) {
        self.onMenuItemActivated(num.unsignedLongLongValue);
    }
}

- (void)menuDidClose:(NSMenu*)menu {
    NSStatusItem* item = self.statusItem;
    if (item && item.menu == menu) {
        item.menu = nil;
    }
}

@end

namespace kova::ui_host {

class MacOsSystemTray {
public:
    MacOsSystemTray() = default;
    ~MacOsSystemTray() { destroy(); }

    MacOsSystemTray(const MacOsSystemTray&) = delete;
    MacOsSystemTray& operator=(const MacOsSystemTray&) = delete;

    void set_visible(bool visible) {
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            visible_.store(visible, std::memory_order_release);
        }
        dispatch_ui_sync();
    }

    [[nodiscard]] bool visible() const noexcept {
        return visible_.load(std::memory_order_acquire);
    }

    void set_open_menu_on_left_click(bool enable) {
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            open_menu_on_left_click_ = enable;
        }
        dispatch_ui_sync();
    }

    void set_icon(TrayIconSpec spec) {
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            icon_ = std::move(spec);
        }
        dispatch_ui_sync();
    }

    void set_menu(std::vector<TrayMenuItemSpec> items) {
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            menu_items_ = std::move(items);
        }
        dispatch_ui_sync();
    }

    bool activate_menu_item(uint64_t item_id) {
        std::optional<TrayEventRecord> ev_to_push;
        bool needs_menu_rebuild = false;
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
                if (item.kind == TrayMenuItemKind::Action) {
                    ev_to_push = TrayEventRecord{
                        TrayEventKind::MenuItemActivated, item_id, false};
                    break;
                }
                if (item.kind == TrayMenuItemKind::Checkbox) {
                    item.checked = !item.checked;
                    ev_to_push = TrayEventRecord{
                        TrayEventKind::CheckboxToggled, item_id, item.checked};
                    needs_menu_rebuild = true;
                    break;
                }
                return false;
            }
        }
        if (needs_menu_rebuild) {
            dispatch_ui_sync();
        }
        if (ev_to_push.has_value()) {
            push_event(*ev_to_push);
            return true;
        }
        return false;
    }

    void push_event(TrayEventRecord ev) {
        std::lock_guard<std::mutex> lock(events_mu_);
        events_.push_back(ev);
    }

    std::optional<TrayEventRecord> poll_event() {
        std::lock_guard<std::mutex> lock(events_mu_);
        if (events_.empty()) {
            return std::nullopt;
        }
        TrayEventRecord ev = events_.front();
        events_.pop_front();
        return ev;
    }

    void destroy() {
        alive_->store(nullptr, std::memory_order_release);
        NSStatusItem* item_to_remove = nil;
        KovaSystemTrayTarget* target_to_clear = nil;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            visible_.store(false, std::memory_order_release);
            target_to_clear = target_;
            target_ = nil;
            item_to_remove = status_item_;
            status_item_ = nil;
        }
        auto cleanup_block = ^{
            @autoreleasepool {
                if (target_to_clear) {
                    target_to_clear.onButtonEvent = nil;
                    target_to_clear.onMenuItemActivated = nil;
                    target_to_clear.contextMenu = nil;
                    target_to_clear.statusItem = nil;
                }
                if (item_to_remove) {
                    item_to_remove.menu = nil;
                    [[NSStatusBar systemStatusBar] removeStatusItem:item_to_remove];
                }
            }
        };
        if ([NSThread isMainThread]) {
            cleanup_block();
        } else {
            CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, cleanup_block);
            CFRunLoopWakeUp(CFRunLoopGetMain());
        }
    }

private:
    bool is_parent_disabled_locked(uint64_t parent_id) const {
        uint64_t cur = parent_id;
        std::array<uint64_t, kMaxMenuDepth> visited{};
        size_t depth = 0;
        while (cur != 0 && depth < visited.size()) {
            for (size_t i = 0; i < depth; ++i) {
                if (visited[i] == cur) {
                    return false;
                }
            }
            visited[depth++] = cur;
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

    void dispatch_ui_sync() {
        if ([NSThread isMainThread]) {
            sync_ui_on_main();
            return;
        }
        std::weak_ptr<std::atomic<MacOsSystemTray*>> weak_alive = alive_;
        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
            @autoreleasepool {
                auto guard = weak_alive.lock();
                MacOsSystemTray* self =
                    guard ? guard->load(std::memory_order_acquire) : nullptr;
                if (!self) {
                    return;
                }
                self->sync_ui_on_main();
            }
        });
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }

    void sync_ui_on_main() {
        @autoreleasepool {
            if (alive_->load(std::memory_order_acquire) == nullptr) {
                return;
            }
            bool vis = false;
            bool open_on_left = false;
            TrayIconSpec icon_snap;
            std::vector<TrayMenuItemSpec> menu_snap;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                vis = visible_.load(std::memory_order_acquire);
                open_on_left = open_menu_on_left_click_;
                icon_snap = icon_;
                menu_snap = menu_items_;
            }

            if (vis) {
                ensure_status_item_on_main(open_on_left);
            }

            NSStatusItem* item = nil;
            KovaSystemTrayTarget* tgt = nil;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                item = status_item_;
                tgt = target_;
            }
            if (tgt) {
                tgt.openMenuOnLeftClick = open_on_left ? YES : NO;
                if (menu_snap.empty()) {
                    tgt.contextMenu = nil;
                } else {
                    std::array<uint64_t, kMaxMenuDepth + 1> ancestors{};
                    tgt.contextMenu = build_menu_for_parent(menu_snap, tgt, 0, 0, ancestors);
                }
            }
            if (item) {
                if (NSStatusBarButton* btn = item.button) {
                    btn.image = resolve_tray_image(icon_snap);
                    btn.toolTip = to_ns_string(icon_snap.tooltip);
                    btn.title = to_ns_string(icon_snap.badge_text);
                    btn.imagePosition =
                        icon_snap.badge_text.empty() ? NSImageOnly : NSImageLeading;
                }
                item.visible = vis ? YES : NO;
            }
        }
    }

    void ensure_status_item_on_main(bool open_on_left) {
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            if (status_item_) {
                return;
            }
        }
        NSStatusItem* new_item = [[NSStatusBar systemStatusBar]
            statusItemWithLength:NSVariableStatusItemLength];
        KovaSystemTrayTarget* new_target = [[KovaSystemTrayTarget alloc] init];
        new_target.statusItem = new_item;
        new_target.openMenuOnLeftClick = open_on_left ? YES : NO;
        std::weak_ptr<std::atomic<MacOsSystemTray*>> weak_alive = alive_;
        new_target.onButtonEvent = ^(TrayEventKind kind) {
            auto guard = weak_alive.lock();
            MacOsSystemTray* self =
                guard ? guard->load(std::memory_order_acquire) : nullptr;
            if (!self) {
                return;
            }
            self->push_event(TrayEventRecord{kind, 0, false});
        };
        new_target.onMenuItemActivated = ^(uint64_t item_id) {
            auto guard = weak_alive.lock();
            MacOsSystemTray* self =
                guard ? guard->load(std::memory_order_acquire) : nullptr;
            if (!self) {
                return;
            }
            (void)self->activate_menu_item(item_id);
        };
        if (NSStatusBarButton* btn = new_item.button) {
            btn.target = new_target;
            btn.action = @selector(handleStatusButtonClick:);
            [btn sendActionOn:(NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp)];
        }
        bool discarded = false;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            if (alive_->load(std::memory_order_acquire) == nullptr || status_item_ != nil) {
                discarded = true;
            } else {
                status_item_ = new_item;
                target_ = new_target;
            }
        }
        if (discarded) {
            new_target.onButtonEvent = nil;
            new_target.onMenuItemActivated = nil;
            new_target.contextMenu = nil;
            new_target.statusItem = nil;
            new_item.menu = nil;
            [[NSStatusBar systemStatusBar] removeStatusItem:new_item];
        }
    }

    static NSMenu* build_menu_for_parent(
        const std::vector<TrayMenuItemSpec>& items,
        KovaSystemTrayTarget* target,
        uint64_t parent_id,
        int depth,
        std::array<uint64_t, kMaxMenuDepth + 1>& ancestors) {
        if (depth < 0 || depth > static_cast<int>(kMaxMenuDepth)) {
            return nil;
        }
        NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
        menu.autoenablesItems = NO;
        if (parent_id == 0 && target) {
            menu.delegate = target;
        }
        for (const auto& item : items) {
            if (item.parent_id != parent_id) {
                continue;
            }
            if (item.kind == TrayMenuItemKind::Separator) {
                [menu addItem:[NSMenuItem separatorItem]];
                continue;
            }
            const ParsedShortcut sc = parse_shortcut_hint(item.shortcut_hint);
            NSString* title = to_ns_string(item.label);
            NSString* key_eq = to_ns_string(sc.key_equivalent);
            SEL action = (item.kind == TrayMenuItemKind::Submenu)
                             ? nullptr
                             : @selector(handleMenuItemAction:);
            NSMenuItem* mi = [[NSMenuItem alloc] initWithTitle:title
                                                        action:action
                                                 keyEquivalent:key_eq];
            mi.keyEquivalentModifierMask = sc.modifiers;
            mi.enabled = item.enabled ? YES : NO;
            mi.representedObject = [NSNumber numberWithUnsignedLongLong:item.id];
            if (action != nullptr && target) {
                mi.target = target;
            }
            if (item.kind == TrayMenuItemKind::Checkbox) {
                mi.state = item.checked ? NSControlStateValueOn : NSControlStateValueOff;
            } else if (item.kind == TrayMenuItemKind::Submenu) {
                if (item.id != 0 && item.id != parent_id &&
                    depth < static_cast<int>(kMaxMenuDepth)) {
                    bool in_ancestors = false;
                    for (int i = 0; i < depth; ++i) {
                        if (ancestors[static_cast<size_t>(i)] == item.id) {
                            in_ancestors = true;
                            break;
                        }
                    }
                    if (!in_ancestors) {
                        ancestors[static_cast<size_t>(depth)] = item.id;
                        NSMenu* sub =
                            build_menu_for_parent(items, target, item.id, depth + 1, ancestors);
                        if (sub) {
                            mi.submenu = sub;
                        }
                    }
                }
            }
            [menu addItem:mi];
        }
        return menu;
    }

    std::shared_ptr<std::atomic<MacOsSystemTray*>> alive_{
        std::make_shared<std::atomic<MacOsSystemTray*>>(this)};
    mutable std::mutex state_mu_;
    NSStatusItem* status_item_ = nil;
    KovaSystemTrayTarget* target_ = nil;
    std::atomic<bool> visible_{false};
    bool open_menu_on_left_click_ = false;
    TrayIconSpec icon_;
    std::vector<TrayMenuItemSpec> menu_items_;
    std::mutex events_mu_;
    std::deque<TrayEventRecord> events_;
};

}  // namespace kova::ui_host

// =============================================================================
// C ABI exports for Kova FFI / Desktop Host integration
// =============================================================================

extern "C" {

typedef struct kova_tray_menu_item_c {
    uint64_t id;
    uint64_t parent_id;
    uint8_t kind;
    uint8_t enabled;
    uint8_t checked;
    const char* label_utf8;
    const char* shortcut_hint_utf8;
} kova_tray_menu_item_c_t;

typedef struct kova_tray_event_c {
    uint8_t kind;
    uint8_t checked;
    uint64_t item_id;
} kova_tray_event_c_t;

uintptr_t kova_macos_tray_create(void) noexcept {
    try {
        @try {
            auto* tray = new kova::ui_host::MacOsSystemTray();
            return reinterpret_cast<uintptr_t>(tray);
        } @catch (...) {
            return 0;
        }
    } catch (...) {
        return 0;
    }
}

void kova_macos_tray_destroy(uintptr_t handle) noexcept {
    if (!handle) {
        return;
    }
    try {
        @try {
            auto* tray = reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle);
            delete tray;
        } @catch (...) {
        }
    } catch (...) {
    }
}

void kova_macos_tray_set_visible(uintptr_t handle, bool visible) noexcept {
    if (!handle) {
        return;
    }
    try {
        @try {
            reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->set_visible(visible);
        } @catch (...) {
        }
    } catch (...) {
    }
}

void kova_macos_tray_set_icon(
    uintptr_t handle,
    const char* icon_id_utf8,
    const char* tooltip_utf8,
    bool template_icon,
    const char* badge_text_utf8) noexcept {
    if (!handle) {
        return;
    }
    try {
        @try {
            kova::ui_host::TrayIconSpec spec;
            spec.icon_id = icon_id_utf8 ? icon_id_utf8 : "";
            spec.tooltip = tooltip_utf8 ? tooltip_utf8 : "";
            spec.template_icon = template_icon;
            spec.badge_text = badge_text_utf8 ? badge_text_utf8 : "";
            reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->set_icon(std::move(spec));
        } @catch (...) {
        }
    } catch (...) {
    }
}

void kova_macos_tray_set_menu(
    uintptr_t handle,
    const kova_tray_menu_item_c_t* items,
    size_t count) noexcept {
    if (!handle) {
        return;
    }
    if (count > 0 && items == nullptr) {
        return;
    }
    try {
        @try {
            const size_t safe_count = std::min(count, kova::ui_host::kMaxTrayMenuItems);
            std::vector<kova::ui_host::TrayMenuItemSpec> vec;
            vec.reserve(safe_count);
            for (size_t i = 0; i < safe_count; ++i) {
                kova::ui_host::TrayMenuItemSpec s;
                s.id = items[i].id;
                s.parent_id = items[i].parent_id;
                s.kind = items[i].kind <= 3
                             ? static_cast<kova::ui_host::TrayMenuItemKind>(items[i].kind)
                             : kova::ui_host::TrayMenuItemKind::Action;
                s.enabled = items[i].enabled != 0;
                s.checked = items[i].checked != 0;
                s.label = items[i].label_utf8 ? items[i].label_utf8 : "";
                s.shortcut_hint =
                    items[i].shortcut_hint_utf8 ? items[i].shortcut_hint_utf8 : "";
                vec.push_back(std::move(s));
            }
            reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->set_menu(std::move(vec));
        } @catch (...) {
        }
    } catch (...) {
    }
}

bool kova_macos_tray_poll_event(uintptr_t handle, kova_tray_event_c_t* out_ev) noexcept {
    if (out_ev) {
        *out_ev = {};
    }
    if (!handle || !out_ev) {
        return false;
    }
    try {
        @try {
            auto ev = reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->poll_event();
            if (!ev.has_value()) {
                return false;
            }
            out_ev->kind = static_cast<uint8_t>(ev->kind);
            out_ev->checked = ev->checked ? 1 : 0;
            out_ev->item_id = ev->item_id;
            return true;
        } @catch (...) {
            *out_ev = {};
            return false;
        }
    } catch (...) {
        *out_ev = {};
        return false;
    }
}

}  // extern "C"
