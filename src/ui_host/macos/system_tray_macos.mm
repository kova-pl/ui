// macOS SystemTray host implementation using NSStatusBar / NSStatusItem / NSMenu.
// Aligns with frozen x/ui/platform_services.kova contract:
//   TrayIconSpec, TrayMenuItem (Action/Checkbox/Separator/Submenu), TrayEvent.

#import <Cocoa/Cocoa.h>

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
    if (!img) {
        img = [[NSImage alloc] initWithContentsOfFile:ns_id];
    }
    if (img) {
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
    if (!item || !menu) {
        return;
    }
    item.menu = menu;
    [item.button performClick:nil];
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
        @autoreleasepool {
            visible_ = visible;
            if (visible) {
                ensure_status_item();
                apply_icon_locked();
                rebuild_menu_locked();
                if (status_item_) {
                    status_item_.visible = YES;
                }
            } else if (status_item_) {
                status_item_.visible = NO;
            }
        }
    }

    [[nodiscard]] bool visible() const noexcept { return visible_; }

    void set_open_menu_on_left_click(bool enable) {
        open_menu_on_left_click_ = enable;
        if (target_) {
            target_.openMenuOnLeftClick = enable ? YES : NO;
        }
    }

    void set_icon(TrayIconSpec spec) {
        @autoreleasepool {
            icon_ = std::move(spec);
            if (visible_) {
                ensure_status_item();
            }
            apply_icon_locked();
        }
    }

    void set_menu(std::vector<TrayMenuItemSpec> items) {
        @autoreleasepool {
            menu_items_ = std::move(items);
            rebuild_menu_locked();
        }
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
            if (item.kind == TrayMenuItemKind::Action) {
                push_event(TrayEventRecord{TrayEventKind::MenuItemActivated, item_id, false});
                return true;
            }
            if (item.kind == TrayMenuItemKind::Checkbox) {
                item.checked = !item.checked;
                const bool next_checked = item.checked;
                rebuild_menu_locked();
                push_event(TrayEventRecord{TrayEventKind::CheckboxToggled, item_id, next_checked});
                return true;
            }
            return false;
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
        @autoreleasepool {
            if (target_) {
                target_.onButtonEvent = nil;
                target_.onMenuItemActivated = nil;
                target_.contextMenu = nil;
                target_.statusItem = nil;
                target_ = nil;
            }
            if (status_item_) {
                status_item_.menu = nil;
                [[NSStatusBar systemStatusBar] removeStatusItem:status_item_];
                status_item_ = nil;
            }
            visible_ = false;
        }
    }

private:
    bool is_parent_disabled(uint64_t parent_id) const {
        for (const auto& item : menu_items_) {
            if (item.id == parent_id) {
                return !item.enabled;
            }
        }
        return false;
    }

    void ensure_status_item() {
        if (status_item_) {
            return;
        }
        status_item_ = [[NSStatusBar systemStatusBar]
            statusItemWithLength:NSVariableStatusItemLength];
        target_ = [[KovaSystemTrayTarget alloc] init];
        target_.statusItem = status_item_;
        target_.openMenuOnLeftClick = open_menu_on_left_click_ ? YES : NO;
        MacOsSystemTray* self_ptr = this;
        target_.onButtonEvent = ^(TrayEventKind kind) {
            self_ptr->push_event(TrayEventRecord{kind, 0, false});
        };
        target_.onMenuItemActivated = ^(uint64_t item_id) {
            (void)self_ptr->activate_menu_item(item_id);
        };
        if (NSStatusBarButton* btn = status_item_.button) {
            btn.target = target_;
            btn.action = @selector(handleStatusButtonClick:);
            [btn sendActionOn:(NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp)];
        }
    }

    void apply_icon_locked() {
        if (!status_item_) {
            return;
        }
        NSStatusBarButton* btn = status_item_.button;
        if (!btn) {
            return;
        }
        btn.image = resolve_tray_image(icon_);
        btn.toolTip = to_ns_string(icon_.tooltip);
        btn.title = to_ns_string(icon_.badge_text);
        btn.imagePosition =
            icon_.badge_text.empty() ? NSImageOnly : NSImageLeading;
    }

    NSMenu* build_menu_for_parent(uint64_t parent_id, int depth) {
        if (depth > 8) {
            return nil;
        }
        NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
        menu.autoenablesItems = NO;
        if (parent_id == 0 && target_) {
            menu.delegate = target_;
        }
        for (const auto& item : menu_items_) {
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
            if (action != nullptr && target_) {
                mi.target = target_;
            }
            if (item.kind == TrayMenuItemKind::Checkbox) {
                mi.state = item.checked ? NSControlStateValueOn : NSControlStateValueOff;
            } else if (item.kind == TrayMenuItemKind::Submenu) {
                NSMenu* sub = build_menu_for_parent(item.id, depth + 1);
                if (sub) {
                    mi.submenu = sub;
                }
            }
            [menu addItem:mi];
        }
        return menu;
    }

    void rebuild_menu_locked() {
        if (!target_) {
            return;
        }
        if (menu_items_.empty()) {
            target_.contextMenu = nil;
            return;
        }
        target_.contextMenu = build_menu_for_parent(0, 0);
    }

    NSStatusItem* status_item_ = nil;
    KovaSystemTrayTarget* target_ = nil;
    bool visible_ = false;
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

uintptr_t kova_macos_tray_create(void) {
    auto* tray = new kova::ui_host::MacOsSystemTray();
    return reinterpret_cast<uintptr_t>(tray);
}

void kova_macos_tray_destroy(uintptr_t handle) {
    if (!handle) {
        return;
    }
    auto* tray = reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle);
    delete tray;
}

void kova_macos_tray_set_visible(uintptr_t handle, bool visible) {
    if (!handle) {
        return;
    }
    reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->set_visible(visible);
}

void kova_macos_tray_set_icon(
    uintptr_t handle,
    const char* icon_id_utf8,
    const char* tooltip_utf8,
    bool template_icon,
    const char* badge_text_utf8) {
    if (!handle) {
        return;
    }
    kova::ui_host::TrayIconSpec spec;
    spec.icon_id = icon_id_utf8 ? icon_id_utf8 : "";
    spec.tooltip = tooltip_utf8 ? tooltip_utf8 : "";
    spec.template_icon = template_icon;
    spec.badge_text = badge_text_utf8 ? badge_text_utf8 : "";
    reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->set_icon(std::move(spec));
}

void kova_macos_tray_set_menu(
    uintptr_t handle,
    const kova_tray_menu_item_c_t* items,
    size_t count) {
    if (!handle) {
        return;
    }
    std::vector<kova::ui_host::TrayMenuItemSpec> vec;
    vec.reserve(count);
    for (size_t i = 0; i < count && items != nullptr; ++i) {
        kova::ui_host::TrayMenuItemSpec s;
        s.id = items[i].id;
        s.parent_id = items[i].parent_id;
        s.kind = items[i].kind <= 3
                     ? static_cast<kova::ui_host::TrayMenuItemKind>(items[i].kind)
                     : kova::ui_host::TrayMenuItemKind::Action;
        s.enabled = items[i].enabled != 0;
        s.checked = items[i].checked != 0;
        s.label = items[i].label_utf8 ? items[i].label_utf8 : "";
        s.shortcut_hint = items[i].shortcut_hint_utf8 ? items[i].shortcut_hint_utf8 : "";
        vec.push_back(std::move(s));
    }
    reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->set_menu(std::move(vec));
}

bool kova_macos_tray_poll_event(uintptr_t handle, kova_tray_event_c_t* out_ev) {
    if (!handle || !out_ev) {
        return false;
    }
    auto ev = reinterpret_cast<kova::ui_host::MacOsSystemTray*>(handle)->poll_event();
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
