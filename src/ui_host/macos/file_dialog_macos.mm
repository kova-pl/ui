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
#import <Foundation/Foundation.h>
#if __has_include(<UniformTypeIdentifiers/UniformTypeIdentifiers.h>)
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#define KOVA_HAVE_UTTYPE 1
#else
#define KOVA_HAVE_UTTYPE 0
#endif
#endif

namespace {

constexpr uint32_t kModeOpenFile = 0;
constexpr uint32_t kModeOpenMultiple = 1;
constexpr uint32_t kModeOpenDirectory = 2;
constexpr uint32_t kModeSaveFile = 3;

constexpr uint32_t kFlagShowHidden = 1u << 0;

constexpr int32_t kStatusAccepted = 0;
constexpr int32_t kStatusCancelled = 1;
constexpr int32_t kStatusUnavailable = 2;
constexpr int32_t kStatusError = -1;
constexpr int32_t kStatusBufferTooSmall = -2;

int32_t write_payload(
    std::string_view payload,
    char* out_buf,
    size_t out_cap,
    size_t* out_len,
    int32_t ok_status) noexcept {
    if (out_len != nullptr) {
        *out_len = payload.size();
    }
    if (payload.empty()) {
        if (out_buf != nullptr && out_cap > 0) {
            out_buf[0] = '\0';
        }
        return ok_status;
    }
    if (out_buf == nullptr || payload.size() > out_cap) {
        return ok_status == kStatusError ? kStatusError : kStatusBufferTooSmall;
    }
    std::memcpy(out_buf, payload.data(), payload.size());
    if (payload.size() < out_cap) {
        out_buf[payload.size()] = '\0';
    }
    return ok_status;
}

bool is_headless_env() noexcept {
    const char* env = std::getenv("KOVA_HEADLESS");
    return env != nullptr && env[0] == '1' && env[1] == '\0';
}

#if defined(__APPLE__)
struct ParsedFilter {
    std::string name;
    std::vector<std::string> extensions;
};

std::string normalize_ext(std::string_view raw) {
    while (!raw.empty() && raw.front() == '.') {
        raw.remove_prefix(1);
    }
    if (raw.empty() || raw == "*") {
        return {};
    }
    return std::string(raw);
}

std::vector<ParsedFilter> parse_filters(const char* spec_utf8) {
    std::vector<ParsedFilter> out;
    if (spec_utf8 == nullptr || spec_utf8[0] == '\0') {
        return out;
    }
    std::string_view view(spec_utf8);
    size_t line_start = 0;
    while (line_start <= view.size()) {
        size_t line_end = view.find('\n', line_start);
        if (line_end == std::string_view::npos) {
            line_end = view.size();
        }
        std::string_view line = view.substr(line_start, line_end - line_start);
        if (!line.empty()) {
            ParsedFilter f;
            size_t tab = line.find('\t');
            if (tab == std::string_view::npos) {
                f.name = std::string(line);
            } else {
                f.name = std::string(line.substr(0, tab));
                size_t pos = tab + 1;
                while (pos <= line.size()) {
                    size_t next = line.find('\t', pos);
                    if (next == std::string_view::npos) {
                        next = line.size();
                    }
                    std::string ext = normalize_ext(line.substr(pos, next - pos));
                    if (!ext.empty()) {
                        f.extensions.push_back(std::move(ext));
                    }
                    if (next == line.size()) {
                        break;
                    }
                    pos = next + 1;
                }
            }
            if (!f.name.empty()) {
                out.push_back(std::move(f));
            }
        }
        if (line_end == view.size()) {
            break;
        }
        line_start = line_end + 1;
    }
    return out;
}

void apply_filters_to_panel(NSSavePanel* panel, const std::vector<ParsedFilter>& filters) {
    if (filters.empty()) {
        return;
    }
    NSMutableArray<NSString*>* ext_strings = [NSMutableArray array];
    for (const auto& f : filters) {
        for (const auto& ext : f.extensions) {
            NSString* s = [NSString stringWithUTF8String:ext.c_str()];
            if (s != nil && s.length > 0 && ![ext_strings containsObject:s]) {
                [ext_strings addObject:s];
            }
        }
    }
    if (ext_strings.count == 0) {
        return;
    }
#if KOVA_HAVE_UTTYPE
    if (@available(macOS 11.0, *)) {
        NSMutableArray<UTType*>* types = [NSMutableArray arrayWithCapacity:ext_strings.count];
        for (NSString* ext in ext_strings) {
            UTType* ut = [UTType typeWithFilenameExtension:ext];
            if (ut != nil) {
                [types addObject:ut];
            }
        }
        if (types.count > 0) {
            panel.allowedContentTypes = types;
        }
        return;
    }
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    panel.allowedFileTypes = ext_strings;
#pragma clang diagnostic pop
}

void run_on_main_thread(void (^block)(void)) {
    if ([NSThread isMainThread]) {
        block();
    } else {
        dispatch_sync(dispatch_get_main_queue(), block);
    }
}
#endif

} // namespace

extern "C" int32_t kova_macos_show_file_dialog(
    uint32_t mode,
    const char* title_utf8,
    const char* default_dir_utf8,
    const char* default_name_utf8,
    const char* filters_spec_utf8,
    uint32_t flags,
    char* out_buf,
    size_t out_cap,
    size_t* out_len) noexcept {
    if (out_len != nullptr) {
        *out_len = 0;
    }
    if (mode > kModeSaveFile) {
        return write_payload("invalid file dialog mode", out_buf, out_cap, out_len, kStatusError);
    }
    if (is_headless_env()) {
        return kStatusUnavailable;
    }

#if !defined(__APPLE__)
    (void)title_utf8;
    (void)default_dir_utf8;
    (void)default_name_utf8;
    (void)filters_spec_utf8;
    (void)flags;
    return kStatusUnavailable;
#else
    try {
        const auto filters = parse_filters(filters_spec_utf8);
        const std::string title_str = title_utf8 != nullptr ? std::string(title_utf8) : std::string();
        const std::string dir_str = default_dir_utf8 != nullptr ? std::string(default_dir_utf8) : std::string();
        const std::string name_str = default_name_utf8 != nullptr ? std::string(default_name_utf8) : std::string();
        const bool show_hidden = (flags & kFlagShowHidden) != 0;

        __block int32_t result_status = kStatusCancelled;
        __block std::string payload;

        run_on_main_thread(^{
            @autoreleasepool {
                if (NSApp == nil) {
                    [NSApplication sharedApplication];
                }
                if (NSApp == nil) {
                    result_status = kStatusUnavailable;
                    return;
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
                    NSString* ns_title = [NSString stringWithUTF8String:title_str.c_str()];
                    if (ns_title != nil) {
                        panel.title = ns_title;
                    }
                }
                if (!dir_str.empty()) {
                    NSString* ns_dir = [NSString stringWithUTF8String:dir_str.c_str()];
                    if (ns_dir != nil) {
                        panel.directoryURL = [NSURL fileURLWithPath:ns_dir isDirectory:YES];
                    }
                }
                if (!name_str.empty()) {
                    NSString* ns_name = [NSString stringWithUTF8String:name_str.c_str()];
                    if (ns_name != nil) {
                        panel.nameFieldStringValue = ns_name;
                    }
                }
                if (mode != kModeOpenDirectory) {
                    apply_filters_to_panel(panel, filters);
                }

                const NSModalResponse resp = [panel runModal];
                if (resp != NSModalResponseOK) {
                    result_status = kStatusCancelled;
                    return;
                }

                if (mode == kModeSaveFile) {
                    NSURL* url = panel.URL;
                    const char* utf8 = (url != nil && url.path != nil) ? url.path.UTF8String : nullptr;
                    if (utf8 == nullptr || utf8[0] == '\0') {
                        result_status = kStatusError;
                        payload = "macOS save panel returned empty path";
                        return;
                    }
                    payload.assign(utf8);
                    result_status = kStatusAccepted;
                } else {
                    NSArray<NSURL*>* urls = open_panel.URLs;
                    if (urls == nil || urls.count == 0) {
                        result_status = kStatusCancelled;
                        return;
                    }
                    bool first = true;
                    for (NSURL* url in urls) {
                        const char* utf8 = (url != nil && url.path != nil) ? url.path.UTF8String : nullptr;
                        if (utf8 == nullptr || utf8[0] == '\0') {
                            continue;
                        }
                        if (!first) {
                            payload.push_back('\0');
                        }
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
            }
        });

        if (result_status == kStatusCancelled || result_status == kStatusUnavailable) {
            return result_status;
        }
        return write_payload(payload, out_buf, out_cap, out_len, result_status);
    } catch (...) {
        return write_payload("unhandled exception in macOS file dialog", out_buf, out_cap, out_len, kStatusError);
    }
#endif
}
