// macOS Desktop OS Shell integration (KOV-1780):
// open_url, reveal_in_file_manager, Carbon global shortcuts,
// multi-display DPI/workspace enumeration (top-left origin), and
// main-queue serialized system appearance live watch.
#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <dispatch/dispatch.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string_view>
#include <type_traits>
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
constexpr size_t kMaxTriggeredIds = 256;
constexpr uint8_t kAllowedMods =
    KOVA_MOD_SHIFT | KOVA_MOD_CTRL | KOVA_MOD_ALT | KOVA_MOD_SUPER;
constexpr OSType kHotKeySignature = 'KVSH';

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<unsigned char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<unsigned char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

bool is_ascii_alpha(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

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

bool is_path_metachar(unsigned char c) noexcept {
    if (c < 0x20 || c == 0x7f) {
        return true;
    }
    switch (c) {
        case '`':
        case '$':
        case ';':
        case '|':
        case '<':
        case '>':
        case '"':
        case '\'':
            return true;
        default:
            return false;
    }
}

bool is_local_absolute_path(std::string_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    // Single-slash POSIX absolute path (rejects UNC/network "//...").
    if (path[0] == '/') {
        return path.size() == 1 || path[1] != '/';
    }
    // Windows drive-letter absolute path "[A-Za-z]:\" or "[A-Za-z]:/" (rejects "\\..." UNC/device).
    if (path.size() >= 3 &&
        is_ascii_alpha(static_cast<unsigned char>(path[0])) &&
        path[1] == ':' &&
        (path[2] == '\\' || path[2] == '/')) {
        return true;
    }
    return false;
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
    if (colon == std::string_view::npos || (colon != 4 && colon != 5 && colon != 6)) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    const std::string_view scheme = url.substr(0, colon);
    if (ascii_iequals(scheme, "https") || ascii_iequals(scheme, "http")) {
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
    if (ascii_iequals(scheme, "mailto")) {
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
    if (!is_local_absolute_path(path)) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    for (unsigned char c : path) {
        if (is_path_metachar(c)) {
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

template <typename Fn>
auto run_on_main_sync(Fn fn) -> decltype(fn()) {
    if ([NSThread isMainThread]) {
        return fn();
    }
    using Ret = decltype(fn());
    if constexpr (std::is_void_v<Ret>) {
        dispatch_sync(dispatch_get_main_queue(), ^{
            fn();
        });
    } else {
        __block Ret result{};
        dispatch_sync(dispatch_get_main_queue(), ^{
            result = fn();
        });
        return result;
    }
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
    uint64_t watch_generation = 0;
    __strong id theme_observer = nil;
    __strong id contrast_observer = nil;
    std::atomic<uint32_t> last_appearance{KOVA_APPEARANCE_LIGHT};
};

ShellGlobals& globals() {
    static ShellGlobals* g = new ShellGlobals();
    return *g;
}

OSStatus hotkey_event_handler(EventHandlerCallRef, EventRef event, void*) {
    try {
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
            while (g.triggered_ids.size() >= kMaxTriggeredIds) {
                g.triggered_ids.pop_front();
            }
            g.triggered_ids.push_back(it->second);
        }
        return noErr;
    } catch (...) {
        return eventNotHandledErr;
    }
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

uint32_t query_macos_appearance_on_main() noexcept {
    try {
        @autoreleasepool {
            @try {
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
            } @catch (NSException*) {
                return KOVA_APPEARANCE_LIGHT;
            }
        }
    } catch (...) {
        return KOVA_APPEARANCE_LIGHT;
    }
}

void dispatch_appearance_change_on_main(uint64_t expected_generation) noexcept {
    try {
        @autoreleasepool {
            @try {
                auto& g = globals();
                kova_appearance_callback_t cb = nullptr;
                void* ud = nullptr;
                {
                    std::lock_guard<std::mutex> lock(g.watch_mu);
                    if (g.watch_generation != expected_generation || g.appearance_cb == nullptr) {
                        return;
                    }
                    cb = g.appearance_cb;
                    ud = g.appearance_user_data;
                }
                const uint32_t next = query_macos_appearance_on_main();
                const uint32_t prev = g.last_appearance.exchange(next, std::memory_order_acq_rel);
                if (prev == next) {
                    return;
                }
                cb(next, ud);
            } @catch (NSException*) {
            }
        }
    } catch (...) {
    }
}

} // namespace

extern "C" {

int32_t kova_desktop_shell_validate_url(const char* url_utf8, size_t url_len) {
    try {
        if (url_utf8 == nullptr) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        return validate_url_impl(std::string_view(url_utf8, url_len));
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_open_url(const char* url_utf8, size_t url_len) {
    try {
        if (url_utf8 == nullptr) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        const int32_t v = validate_url_impl(std::string_view(url_utf8, url_len));
        if (v != KOVA_SHELL_OK) {
            return v;
        }
        return run_on_main_sync([url_utf8, url_len]() noexcept -> int32_t {
            try {
                @autoreleasepool {
                    @try {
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
                    } @catch (NSException*) {
                        return KOVA_SHELL_ERR_OS_FAILURE;
                    }
                }
            } catch (...) {
                return KOVA_SHELL_ERR_OS_FAILURE;
            }
        });
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_reveal_in_file_manager(const char* path_utf8, size_t path_len) {
    try {
        if (path_utf8 == nullptr) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        const int32_t v = validate_path_impl(std::string_view(path_utf8, path_len));
        if (v != KOVA_SHELL_OK) {
            return v;
        }
        return run_on_main_sync([path_utf8, path_len]() noexcept -> int32_t {
            try {
                @autoreleasepool {
                    @try {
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
                    } @catch (NSException*) {
                        return KOVA_SHELL_ERR_OS_FAILURE;
                    }
                }
            } catch (...) {
                return KOVA_SHELL_ERR_OS_FAILURE;
            }
        });
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_register_shortcut(uint64_t id, uint32_t key_code, uint8_t mods) {
    try {
        if (id == 0 || key_code == 0 || (mods & ~kAllowedMods) != 0) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        return run_on_main_sync([id, key_code, mods]() noexcept -> int32_t {
            try {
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
                try {
                    g.shortcuts.emplace(id, HotKeyEntry{id, key_code, mods, carbon_id, ref});
                    g.carbon_to_user.emplace(carbon_id, id);
                } catch (...) {
                    g.shortcuts.erase(id);
                    g.carbon_to_user.erase(carbon_id);
                    UnregisterEventHotKey(ref);
                    return KOVA_SHELL_ERR_OS_FAILURE;
                }
                return KOVA_SHELL_OK;
            } catch (...) {
                return KOVA_SHELL_ERR_OS_FAILURE;
            }
        });
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_unregister_shortcut(uint64_t id) {
    try {
        return run_on_main_sync([id]() noexcept -> int32_t {
            try {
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
            } catch (...) {
                return KOVA_SHELL_ERR_OS_FAILURE;
            }
        });
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_poll_triggered_shortcut(uint64_t* out_id) {
    try {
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
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

size_t kova_desktop_shell_enumerate_displays(
    kova_display_metrics_c_t* out_displays,
    size_t capacity) {
    try {
        return run_on_main_sync([out_displays, capacity]() noexcept -> size_t {
            try {
                @autoreleasepool {
                    @try {
                        NSArray<NSScreen*>* screens = [NSScreen screens];
                        const size_t total = static_cast<size_t>(screens.count);
                        if (out_displays == nullptr || capacity == 0 || total == 0) {
                            return total;
                        }
                        const CGDirectDisplayID main_cg_id = CGMainDisplayID();
                        const CGFloat ref_h = screens[0].frame.size.height;
                        const size_t count = std::min(total, capacity);
                        for (size_t i = 0; i < count; ++i) {
                            NSScreen* sc = screens[i];
                            const NSRect frame = sc.frame;
                            const NSRect visible = sc.visibleFrame;
                            NSNumber* num = sc.deviceDescription[@"NSScreenNumber"];
                            const uint64_t disp_id =
                                num != nil ? num.unsignedLongLongValue : static_cast<uint64_t>(i + 1);
                            const CGFloat scale =
                                sc.backingScaleFactor > 0.0 ? sc.backingScaleFactor : 1.0;
                            // Convert AppKit bottom-left origin to top-left origin matching Kova WindowBounds.
                            const CGFloat flipped_y = ref_h - (frame.origin.y + frame.size.height);
                            const CGFloat flipped_work_y =
                                ref_h - (visible.origin.y + visible.size.height);
                            const uint32_t is_primary =
                                ((num != nil) ? (static_cast<CGDirectDisplayID>(disp_id) == main_cg_id)
                                              : (i == 0))
                                    ? 1u
                                    : 0u;
                            out_displays[i] = kova_display_metrics_c_t{
                                disp_id,
                                static_cast<float>(frame.origin.x),
                                static_cast<float>(flipped_y),
                                static_cast<float>(frame.size.width),
                                static_cast<float>(frame.size.height),
                                static_cast<float>(visible.origin.x),
                                static_cast<float>(flipped_work_y),
                                static_cast<float>(visible.size.width),
                                static_cast<float>(visible.size.height),
                                static_cast<float>(scale),
                                is_primary,
                                0u,
                            };
                        }
                        return total;
                    } @catch (NSException*) {
                        return 0;
                    }
                }
            } catch (...) {
                return 0;
            }
        });
    } catch (...) {
        return 0;
    }
}

uint32_t kova_desktop_shell_get_appearance(void) {
    try {
        return run_on_main_sync([]() noexcept -> uint32_t {
            return query_macos_appearance_on_main();
        });
    } catch (...) {
        return KOVA_APPEARANCE_LIGHT;
    }
}

int32_t kova_desktop_shell_start_appearance_watch(
    kova_appearance_callback_t cb,
    void* user_data) {
    try {
        if (cb == nullptr) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        return run_on_main_sync([cb, user_data]() noexcept -> int32_t {
            try {
                @autoreleasepool {
                    @try {
                        auto& g = globals();
                        std::lock_guard<std::mutex> lock(g.watch_mu);
                        if (g.theme_observer != nil) {
                            [[NSDistributedNotificationCenter defaultCenter]
                                removeObserver:g.theme_observer];
                            g.theme_observer = nil;
                        }
                        if (g.contrast_observer != nil) {
                            [[[NSWorkspace sharedWorkspace] notificationCenter]
                                removeObserver:g.contrast_observer];
                            g.contrast_observer = nil;
                        }
                        const uint64_t gen = ++g.watch_generation;
                        g.appearance_cb = cb;
                        g.appearance_user_data = user_data;
                        g.last_appearance.store(
                            query_macos_appearance_on_main(), std::memory_order_release);

                        // Defer effectiveAppearance query to the next main queue turn so AppKit
                        // finishes updating NSApp.effectiveAppearance before we sample it.
                        g.theme_observer = [[NSDistributedNotificationCenter defaultCenter]
                            addObserverForName:@"AppleInterfaceThemeChangedNotification"
                                        object:nil
                                         queue:[NSOperationQueue mainQueue]
                                    usingBlock:^(NSNotification*) {
                                        dispatch_async(dispatch_get_main_queue(), ^{
                                            dispatch_appearance_change_on_main(gen);
                                        });
                                    }];

                        g.contrast_observer = [[[NSWorkspace sharedWorkspace] notificationCenter]
                            addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                                        object:nil
                                         queue:[NSOperationQueue mainQueue]
                                    usingBlock:^(NSNotification*) {
                                        dispatch_async(dispatch_get_main_queue(), ^{
                                            dispatch_appearance_change_on_main(gen);
                                        });
                                    }];
                        return KOVA_SHELL_OK;
                    } @catch (NSException*) {
                        return KOVA_SHELL_ERR_OS_FAILURE;
                    }
                }
            } catch (...) {
                return KOVA_SHELL_ERR_OS_FAILURE;
            }
        });
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

void kova_desktop_shell_stop_appearance_watch(void) {
    try {
        run_on_main_sync([]() noexcept -> void {
            try {
                @autoreleasepool {
                    @try {
                        auto& g = globals();
                        std::lock_guard<std::mutex> lock(g.watch_mu);
                        ++g.watch_generation;
                        if (g.theme_observer != nil) {
                            [[NSDistributedNotificationCenter defaultCenter]
                                removeObserver:g.theme_observer];
                            g.theme_observer = nil;
                        }
                        if (g.contrast_observer != nil) {
                            [[[NSWorkspace sharedWorkspace] notificationCenter]
                                removeObserver:g.contrast_observer];
                            g.contrast_observer = nil;
                        }
                        g.appearance_cb = nullptr;
                        g.appearance_user_data = nullptr;
                    } @catch (NSException*) {
                    }
                }
            } catch (...) {
            }
        });
    } catch (...) {
    }
}

} // extern "C"
