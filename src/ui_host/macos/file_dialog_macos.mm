// SPDX-License-Identifier: Apache-2.0 OR MIT
// Cross-platform native file/directory dialog bridge — macOS AppKit backend (KOV-1777).
// Exports zero-exception C ABI `kova_macos_show_file_dialog` backed by NSOpenPanel / NSSavePanel.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#if defined(__APPLE__)
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#if defined(KOVA_MACOS_LINK_UTTYPE) && __has_include(<UniformTypeIdentifiers/UniformTypeIdentifiers.h>)
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#define KOVA_HAVE_UTTYPE 1
#else
#define KOVA_HAVE_UTTYPE 0
#endif
#endif

namespace {

[[maybe_unused]] constexpr uint32_t kModeOpenFile = 0, kModeOpenMultiple = 1, kModeOpenDirectory = 2, kModeSaveFile = 3;
[[maybe_unused]] constexpr uint32_t kFlagShowHidden = 1u << 0;
[[maybe_unused]] constexpr int32_t kStatusAccepted = 0, kStatusCancelled = 1, kStatusUnavailable = 2, kStatusError = -1, kStatusBufferTooSmall = -2;

int32_t write_payload(std::string_view payload, char* out_buf, size_t out_cap, size_t* out_len, int32_t ok_status) noexcept {
    if (payload.empty()) {
        if (out_len) *out_len = 0;
        if (out_buf && out_cap > 0) out_buf[0] = '\0';
        return ok_status;
    }
    if (ok_status == kStatusError) {
        if (!out_buf || out_cap == 0) { if (out_len) *out_len = 0; return kStatusError; }
        const size_t n = payload.size() <= out_cap ? payload.size() : (out_cap > 1 ? out_cap - 1 : out_cap);
        std::memcpy(out_buf, payload.data(), n);
        if (n < out_cap) out_buf[n] = '\0';
        if (out_len) *out_len = n;
        return kStatusError;
    }
    if (out_len) *out_len = payload.size();
    if (!out_buf || payload.size() > out_cap) return kStatusBufferTooSmall;
    std::memcpy(out_buf, payload.data(), payload.size());
    if (payload.size() < out_cap) out_buf[payload.size()] = '\0';
    return ok_status;
}

bool is_headless_env() noexcept {
    const char* env = std::getenv("KOVA_HEADLESS");
    if (env && env[0] == '1' && env[1] == '\0') return true;
#if defined(__APPLE__)
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (session == nullptr) return true;
    CFRelease(session);
#endif
    return false;
}

#if defined(__APPLE__)
struct ParsedFilters {
    std::vector<std::string> extensions;
    bool allow_all = false;
};

ParsedFilters parse_filters(const char* spec_utf8) {
    ParsedFilters out;
    if (!spec_utf8 || spec_utf8[0] == '\0') return out;
    std::string_view view(spec_utf8);
    for (size_t line_start = 0; line_start <= view.size();) {
        size_t line_end = view.find('\n', line_start);
        if (line_end == std::string_view::npos) line_end = view.size();
        std::string_view line = view.substr(line_start, line_end - line_start);
        if (!line.empty()) {
            size_t tab = line.find('\t');
            if (tab == std::string_view::npos) {
                out.allow_all = true;
            } else {
                bool line_has_ext = false;
                for (size_t pos = tab + 1; pos <= line.size();) {
                    size_t next = line.find('\t', pos);
                    if (next == std::string_view::npos) next = line.size();
                    std::string_view raw = line.substr(pos, next - pos);
                    if (raw == "*" || raw == "*.*" || raw == ".*") {
                        out.allow_all = true;
                        line_has_ext = true;
                    } else {
                        if (raw.size() >= 2 && raw[0] == '*' && raw[1] == '.') raw.remove_prefix(2);
                        while (!raw.empty() && raw.front() == '.') raw.remove_prefix(1);
                        if (!raw.empty() && raw.find_first_of(";*?:") == std::string_view::npos) {
                            out.extensions.emplace_back(raw);
                            line_has_ext = true;
                        }
                    }
                    if (next == line.size()) break;
                    pos = next + 1;
                }
                if (!line_has_ext) out.allow_all = true;
            }
        }
        if (line_end == view.size()) break;
        line_start = line_end + 1;
    }
    return out;
}

void apply_filters_to_panel(NSSavePanel* panel, const ParsedFilters& pf, uint32_t mode) {
    if (pf.allow_all || pf.extensions.empty()) {
        if (mode == kModeSaveFile) panel.allowsOtherFileTypes = YES;
        return;
    }
    NSMutableArray<NSString*>* ext_strings = [NSMutableArray array];
    for (const auto& ext : pf.extensions) {
        NSString* s = [NSString stringWithUTF8String:ext.c_str()];
        if (s != nil && s.length > 0 && ![ext_strings containsObject:s]) [ext_strings addObject:s];
    }
    if (ext_strings.count == 0) return;
#if KOVA_HAVE_UTTYPE
    if (@available(macOS 11.0, *)) {
        NSMutableArray<UTType*>* types = [NSMutableArray arrayWithCapacity:ext_strings.count];
        for (NSString* ext in ext_strings) {
            UTType* ut = [UTType typeWithFilenameExtension:ext];
            if (ut != nil) [types addObject:ut];
        }
        if (types.count > 0) panel.allowedContentTypes = types;
        return;
    }
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    panel.allowedFileTypes = ext_strings;
#pragma clang diagnostic pop
}

bool run_on_main_thread(void (^block)(void)) {
    if ([NSThread isMainThread]) {
        block();
        return true;
    }
    // Never dispatch_sync to the main queue unless NSApp's run loop is actively pumping.
    if (NSApp == nil || ![NSApp isRunning]) return false;
    dispatch_sync(dispatch_get_main_queue(), block);
    return true;
}
#endif

} // namespace

extern "C" int32_t kova_macos_show_file_dialog(
    uint32_t mode, const char* title_utf8, const char* default_dir_utf8, const char* default_name_utf8,
    const char* filters_spec_utf8, uint32_t flags, char* out_buf, size_t out_cap, size_t* out_len) noexcept {
    if (out_len) *out_len = 0;
    if (mode > kModeSaveFile) return write_payload("invalid file dialog mode", out_buf, out_cap, out_len, kStatusError);
    if (is_headless_env()) return kStatusUnavailable;

#if !defined(__APPLE__)
    (void)title_utf8; (void)default_dir_utf8; (void)default_name_utf8; (void)filters_spec_utf8; (void)flags;
    return kStatusUnavailable;
#else
    try {
        const ParsedFilters filters = parse_filters(filters_spec_utf8);
        const std::string title_str = title_utf8 ? std::string(title_utf8) : std::string();
        const std::string dir_str = default_dir_utf8 ? std::string(default_dir_utf8) : std::string();
        const std::string name_str = default_name_utf8 ? std::string(default_name_utf8) : std::string();
        const bool show_hidden = (flags & kFlagShowHidden) != 0;

        __block int32_t result_status = kStatusCancelled;
        __block std::string payload;

        const bool dispatched = run_on_main_thread(^{
            @autoreleasepool {
                @try {
                    if (NSApp == nil) [NSApplication sharedApplication];
                    if (NSApp == nil) { result_status = kStatusUnavailable; return; }
                    if (([NSApp keyWindow] != nil || [NSApp mainWindow] != nil) &&
                        [NSApp activationPolicy] == NSApplicationActivationPolicyProhibited) {
                        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
                    }

                    NSSavePanel* panel = nil;
                    NSOpenPanel* open_panel = nil;
                    if (mode == kModeSaveFile) {
                        panel = [NSSavePanel savePanel];
                        panel.canCreateDirectories = YES;
                    } else {
                        open_panel = [NSOpenPanel openPanel];
                        open_panel.canChooseFiles = (mode != kModeOpenDirectory) ? YES : NO;
                        open_panel.canChooseDirectories = (mode == kModeOpenDirectory) ? YES : NO;
                        open_panel.allowsMultipleSelection = (mode == kModeOpenMultiple) ? YES : NO;
                        open_panel.canCreateDirectories = (mode == kModeOpenDirectory) ? YES : NO;
                        panel = open_panel;
                    }

                    panel.showsHiddenFiles = show_hidden ? YES : NO;
                    if (!title_str.empty()) {
                        if (NSString* s = [NSString stringWithUTF8String:title_str.c_str()]) panel.title = s;
                    }
                    if (!dir_str.empty()) {
                        if (NSString* s = [NSString stringWithUTF8String:dir_str.c_str()]) {
                            panel.directoryURL = [NSURL fileURLWithPath:s isDirectory:YES];
                        }
                    }
                    if (!name_str.empty()) {
                        if (NSString* s = [NSString stringWithUTF8String:name_str.c_str()]) panel.nameFieldStringValue = s;
                    }
                    if (mode != kModeOpenDirectory) apply_filters_to_panel(panel, filters, mode);

                    if ([panel runModal] != NSModalResponseOK) { result_status = kStatusCancelled; return; }

                    if (mode == kModeSaveFile) {
                        NSURL* url = panel.URL;
                        const char* utf8 = (url != nil && url.path != nil) ? url.path.UTF8String : nullptr;
                        if (!utf8 || utf8[0] == '\0') {
                            result_status = kStatusError;
                            payload = "macOS save panel returned empty path";
                            return;
                        }
                        payload.assign(utf8);
                        result_status = kStatusAccepted;
                    } else {
                        NSArray<NSURL*>* urls = open_panel.URLs;
                        if (urls == nil || urls.count == 0) { result_status = kStatusCancelled; return; }
                        bool first = true;
                        for (NSURL* url in urls) {
                            const char* utf8 = (url != nil && url.path != nil) ? url.path.UTF8String : nullptr;
                            if (!utf8 || utf8[0] == '\0') continue;
                            if (!first) payload.push_back('\0');
                            payload.append(utf8);
                            first = false;
                        }
                        if (payload.empty()) {
                            result_status = kStatusError;
                            payload = "macOS open panel returned no valid paths";
                            return;
                        }
                        result_status = kStatusAccepted;
                    }
                } @catch (NSException* ex) {
                    result_status = kStatusError;
                    const char* reason = (ex != nil && ex.reason != nil) ? ex.reason.UTF8String : nullptr;
                    payload = (reason && reason[0] != '\0') ? reason : "AppKit NSException in file dialog";
                }
            }
        });
        if (!dispatched) return kStatusUnavailable;
        if (result_status == kStatusCancelled || result_status == kStatusUnavailable) return result_status;
        return write_payload(payload, out_buf, out_cap, out_len, result_status);
    } catch (...) {
        return write_payload("unhandled exception in macOS file dialog", out_buf, out_cap, out_len, kStatusError);
    }
#endif
}
