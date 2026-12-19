// macOS Desktop OS Shell integration (KOV-1780):
// open_url, reveal_in_file_manager, Carbon global shortcuts,
// multi-display DPI/workspace enumeration, and system appearance live watch.
#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

extern "C" {

enum {
    KOVA_SHELL_OK = 0,
    KOVA_SHELL_ERR_INVALID_ARG = -1,
    KOVA_SHELL_ERR_DISALLOWED_URL = -2,
    KOVA_SHELL_ERR_SHORTCUT_CONFLICT = -3,
    KOVA_SHELL_ERR_NOT_FOUND = -4,
    KOVA_SHELL_ERR_OS_FAILURE = -5,
    KOVA_SHELL_ERR_UNSUPPORTED = -6,
};

enum {
    KOVA_APPEARANCE_LIGHT = 0,
    KOVA_APPEARANCE_DARK = 1,
    KOVA_APPEARANCE_HIGH_CONTRAST = 2,
};

enum {
    KOVA_MOD_SHIFT = 1,
    KOVA_MOD_CTRL = 2,
    KOVA_MOD_ALT = 4,
    KOVA_MOD_SUPER = 8,
};

typedef struct kova_display_metrics_c {
    uint64_t display_id;
    float x;
    float y;
    float w;
    float h;
    float work_x;
    float work_y;
    float work_w;
    float work_h;
    float scale_factor;
    uint32_t primary;
    uint32_t _pad;
} kova_display_metrics_c_t;

typedef void (*kova_appearance_callback_t)(uint32_t appearance, void* user_data);

} // extern "C"

namespace {

constexpr size_t kMaxShellInputBytes = 4096;
constexpr OSType kHotKeySignature = 'KVSH';

bool is_shell_metachar(unsigned char c) noexcept {
    switch (c) {
        case '`':
        case '$':
        case ';':
        case '|':
        case '<':
        case '>':
        case '"':
        case '\'':
        case '\\':
        case '(':
        case ')':
        case '{':
        case '}':
            return true;
        default:
            return false;
    }
}

int32_t validate_url_impl(std::string_view url) noexcept {
    if (url.empty() || url.size() > kMaxShellInputBytes) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f || is_shell_metachar(c)) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
    }
    const size_t colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    std::string scheme;
    scheme.reserve(colon);
    for (size_t i = 0; i < colon; ++i) {
        scheme.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(url[i]))));
    }
    if (scheme == "https" || scheme == "http") {
        if (colon + 3 >= url.size() || url[colon + 1] != '/' || url[colon + 2] != '/') {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        const char host_first = url[colon + 3];
        if (host_first == '/' || host_first == '?' || host_first == '#' ||
            host_first == '@' || host_first == ':') {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        return KOVA_SHELL_OK;
    }
    if (scheme == "mailto") {
        const std::string_view body = url.substr(colon + 1);
        if (body.empty()) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        const size_t q = body.find('?');
        const std::string_view addr = (q == std::string_view::npos) ? body : body.substr(0, q);
        const size_t at = addr.find('@');
        if (at == std::string_view::npos || at == 0 || at + 1 >= addr.size()) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        return KOVA_SHELL_OK;
    }
    return KOVA_SHELL_ERR_DISALLOWED_URL;
}

int32_t validate_path_impl(std::string_view path) noexcept {
    if (path.empty() || path.size() > kMaxShellInputBytes) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    for (unsigned char c : path) {
        if (c < 0x20 || c == 0x7f || is_shell_metachar(c)) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
    }
    return KOVA_SHELL_OK;
}

UInt32 to_carbon_mods(uint8_t mods) noexcept {
    UInt32 out = 0;
    if (mods & KOVA_MOD_SHIFT) out |= shiftKey;
    if (mods & KOVA_MOD_CTRL) out |= controlKey;
    if (mods & KOVA_MOD_ALT) out |= optionKey;
    if (mods & KOVA_MOD_SUPER) out |= cmdKey;
    return out;
}

struct HotKeyEntry {
    uint64_t user_id = 0;
    uint32_t key_code = 0;
    uint8_t mods = 0;
    UInt32 carbon_id = 0;
    EventHotKeyRef ref = nullptr;
};

struct ShellGlobals {
    std::mutex mu;
    std::unordered_map<uint64_t, HotKeyEntry> shortcuts;
    std::unordered_map<UInt32, uint64_t> carbon_to_user;
    std::deque<uint64_t> triggered_ids;
    UInt32 next_carbon_id = 1;
    EventHandlerRef handler_ref = nullptr;

    std::mutex watch_mu;
    kova_appearance_callback_t appearance_cb = nullptr;
    void* appearance_user_data = nullptr;
    __strong id theme_observer = nil;
    __strong id contrast_observer = nil;
    std::atomic<uint32_t> last_appearance{KOVA_APPEARANCE_LIGHT};
};

ShellGlobals& globals() {
    static ShellGlobals* g = new ShellGlobals();
    return *g;
}

OSStatus hotkey_event_handler(EventHandlerCallRef, EventRef event, void*) {
    EventHotKeyID hk_id{};
    const OSStatus st = GetEventParameter(
        event,
        kEventParamDirectObject,
        typeEventHotKeyID,
        nullptr,
        sizeof(hk_id),
        nullptr,
        &hk_id);
    if (st != noErr || hk_id.signature != kHotKeySignature) {
        return eventNotHandledErr;
    }
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.mu);
    const auto it = g.carbon_to_user.find(hk_id.id);
    if (it != g.carbon_to_user.end()) {
        g.triggered_ids.push_back(it->second);
    }
    return noErr;
}

bool ensure_hotkey_handler_locked(ShellGlobals& g) {
    if (g.handler_ref != nullptr) {
        return true;
    }
    EventTypeSpec spec{};
    spec.eventClass = kEventClassKeyboard;
    spec.eventKind = kEventHotKeyPressed;
    const OSStatus st = InstallApplicationEventHandler(
        &hotkey_event_handler,
        1,
        &spec,
        nullptr,
        &g.handler_ref);
    return st == noErr;
}

uint32_t query_macos_appearance() {
    @autoreleasepool {
        if ([[NSWorkspace sharedWorkspace] accessibilityDisplayShouldIncreaseContrast]) {
            return KOVA_APPEARANCE_HIGH_CONTRAST;
        }
        if (NSApp != nil) {
            NSAppearance* eff = [NSApp effectiveAppearance];
            NSAppearanceName best = [eff bestMatchFromAppearancesWithNames:@[
                NSAppearanceNameAqua,
                NSAppearanceNameDarkAqua,
            ]];
            if (best != nil && [best isEqualToString:NSAppearanceNameDarkAqua]) {
                return KOVA_APPEARANCE_DARK;
            }
            return KOVA_APPEARANCE_LIGHT;
        }
        NSString* style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
        if (style != nil && [style caseInsensitiveCompare:@"Dark"] == NSOrderedSame) {
            return KOVA_APPEARANCE_DARK;
        }
        return KOVA_APPEARANCE_LIGHT;
    }
}

void dispatch_appearance_change() {
    const uint32_t next = query_macos_appearance();
    auto& g = globals();
    const uint32_t prev = g.last_appearance.exchange(next, std::memory_order_acq_rel);
    if (prev == next) {
        return;
    }
    kova_appearance_callback_t cb = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(g.watch_mu);
        cb = g.appearance_cb;
        ud = g.appearance_user_data;
    }
    if (cb != nullptr) {
        cb(next, ud);
    }
}

} // namespace

extern "C" {

int32_t kova_desktop_shell_validate_url(const char* url_utf8, size_t url_len) {
    if (url_utf8 == nullptr) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    return validate_url_impl(std::string_view(url_utf8, url_len));
}

int32_t kova_desktop_shell_open_url(const char* url_utf8, size_t url_len) {
    if (url_utf8 == nullptr) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    const int32_t v = validate_url_impl(std::string_view(url_utf8, url_len));
    if (v != KOVA_SHELL_OK) {
        return v;
    }
    @autoreleasepool {
        NSString* str = [[NSString alloc] initWithBytes:url_utf8
                                                 length:url_len
                                               encoding:NSUTF8StringEncoding];
        if (str == nil) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        NSURL* url = [NSURL URLWithString:str];
        if (url == nil) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        const BOOL ok = [[NSWorkspace sharedWorkspace] openURL:url];
        return ok ? KOVA_SHELL_OK : KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_reveal_in_file_manager(const char* path_utf8, size_t path_len) {
    if (path_utf8 == nullptr) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    const int32_t v = validate_path_impl(std::string_view(path_utf8, path_len));
    if (v != KOVA_SHELL_OK) {
        return v;
    }
    @autoreleasepool {
        NSString* path = [[NSString alloc] initWithBytes:path_utf8
                                                  length:path_len
                                                encoding:NSUTF8StringEncoding];
        if (path == nil) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        if (![[NSFileManager defaultManager] fileExistsAtPath:path]) {
            return KOVA_SHELL_ERR_NOT_FOUND;
        }
        NSURL* fileUrl = [NSURL fileURLWithPath:path];
        if (fileUrl == nil) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[fileUrl]];
        return KOVA_SHELL_OK;
    }
}

int32_t kova_desktop_shell_register_shortcut(uint64_t id, uint32_t key_code, uint8_t mods) {
    if (id == 0 || key_code == 0) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.mu);
    if (g.shortcuts.find(id) != g.shortcuts.end()) {
        return KOVA_SHELL_ERR_SHORTCUT_CONFLICT;
    }
    for (const auto& [existing_id, entry] : g.shortcuts) {
        (void)existing_id;
        if (entry.key_code == key_code && entry.mods == mods) {
            return KOVA_SHELL_ERR_SHORTCUT_CONFLICT;
        }
    }
    if (!ensure_hotkey_handler_locked(g)) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
    const UInt32 carbon_id = g.next_carbon_id++;
    EventHotKeyID hk_id{};
    hk_id.signature = kHotKeySignature;
    hk_id.id = carbon_id;
    EventHotKeyRef ref = nullptr;
    const OSStatus st = RegisterEventHotKey(
        static_cast<UInt32>(key_code),
        to_carbon_mods(mods),
        hk_id,
        GetApplicationEventTarget(),
        0,
        &ref);
    if (st == eventHotKeyExistsErr) {
        return KOVA_SHELL_ERR_SHORTCUT_CONFLICT;
    }
    if (st != noErr || ref == nullptr) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
    g.shortcuts.emplace(id, HotKeyEntry{id, key_code, mods, carbon_id, ref});
    g.carbon_to_user.emplace(carbon_id, id);
    return KOVA_SHELL_OK;
}

int32_t kova_desktop_shell_unregister_shortcut(uint64_t id) {
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.mu);
    const auto it = g.shortcuts.find(id);
    if (it == g.shortcuts.end()) {
        return KOVA_SHELL_ERR_NOT_FOUND;
    }
    if (it->second.ref != nullptr) {
        UnregisterEventHotKey(it->second.ref);
    }
    g.carbon_to_user.erase(it->second.carbon_id);
    g.shortcuts.erase(it);
    return KOVA_SHELL_OK;
}

int32_t kova_desktop_shell_poll_triggered_shortcut(uint64_t* out_id) {
    if (out_id == nullptr) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.mu);
    if (g.triggered_ids.empty()) {
        return 0;
    }
    *out_id = g.triggered_ids.front();
    g.triggered_ids.pop_front();
    return 1;
}

size_t kova_desktop_shell_enumerate_displays(
    kova_display_metrics_c_t* out_displays,
    size_t capacity) {
    @autoreleasepool {
        NSArray<NSScreen*>* screens = [NSScreen screens];
        const size_t total = static_cast<size_t>(screens.count);
        if (out_displays == nullptr || capacity == 0) {
            return total;
        }
        const CGDirectDisplayID main_cg_id = CGMainDisplayID();
        const size_t count = std::min(total, capacity);
        for (size_t i = 0; i < count; ++i) {
            NSScreen* sc = screens[i];
            const NSRect frame = sc.frame;
            const NSRect visible = sc.visibleFrame;
            NSNumber* num = sc.deviceDescription[@"NSScreenNumber"];
            const uint64_t disp_id = num != nil ? num.unsignedLongLongValue : static_cast<uint64_t>(i + 1);
            const CGFloat scale = sc.backingScaleFactor > 0.0 ? sc.backingScaleFactor : 1.0;
            out_displays[i] = kova_display_metrics_c_t{
                disp_id,
                static_cast<float>(frame.origin.x),
                static_cast<float>(frame.origin.y),
                static_cast<float>(frame.size.width),
                static_cast<float>(frame.size.height),
                static_cast<float>(visible.origin.x),
                static_cast<float>(visible.origin.y),
                static_cast<float>(visible.size.width),
                static_cast<float>(visible.size.height),
                static_cast<float>(scale),
                static_cast<uint32_t>((num != nil && static_cast<CGDirectDisplayID>(disp_id) == main_cg_id) || i == 0 ? 1 : 0),
                0u,
            };
        }
        return total;
    }
}

uint32_t kova_desktop_shell_get_appearance(void) {
    return query_macos_appearance();
}

int32_t kova_desktop_shell_start_appearance_watch(
    kova_appearance_callback_t cb,
    void* user_data) {
    if (cb == nullptr) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.watch_mu);
    if (g.theme_observer != nil) {
        [[NSDistributedNotificationCenter defaultCenter] removeObserver:g.theme_observer];
        g.theme_observer = nil;
    }
    if (g.contrast_observer != nil) {
        [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:g.contrast_observer];
        g.contrast_observer = nil;
    }
    g.appearance_cb = cb;
    g.appearance_user_data = user_data;
    g.last_appearance.store(query_macos_appearance(), std::memory_order_release);

    g.theme_observer = [[NSDistributedNotificationCenter defaultCenter]
        addObserverForName:@"AppleInterfaceThemeChangedNotification"
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification*) {
                    dispatch_appearance_change();
                }];

    g.contrast_observer = [[[NSWorkspace sharedWorkspace] notificationCenter]
        addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification*) {
                    dispatch_appearance_change();
                }];
    return KOVA_SHELL_OK;
}

void kova_desktop_shell_stop_appearance_watch(void) {
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.watch_mu);
    if (g.theme_observer != nil) {
        [[NSDistributedNotificationCenter defaultCenter] removeObserver:g.theme_observer];
        g.theme_observer = nil;
    }
    if (g.contrast_observer != nil) {
        [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:g.contrast_observer];
        g.contrast_observer = nil;
    }
    g.appearance_cb = nullptr;
    g.appearance_user_data = nullptr;
}

} // extern "C"
