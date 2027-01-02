#include "kova/pal/kova_window_shell.h"
#include "kova/pal/kova_sys_pal.h"
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#if defined(__APPLE__) || defined(KOVA_UI_HAS_GTK4_WINDOW_SHELL)
#include "window_scene.hpp"

namespace kova::ui_host::shell {
void generic_layout(ui::FrameArena& arena, float w, float h, bool dark,
                    const uint8_t* title, size_t len) {
    KovaMountOp bounds{};
    bounds.node_id = canvas;
    bounds.opcode = KOVA_MOUNT_SET_BOUNDS;
    bounds.payload.bounds.rect = {0, 0, w, h};
    arena.push(bounds);
    KovaMountOp name{};
    name.node_id = canvas;
    name.opcode = KOVA_MOUNT_SET_NAME;
    name.payload.name = arena.copy_string(len ? std::string_view(reinterpret_cast<const char*>(title), len)
                                              : std::string_view{});
    arena.push(name);
    KovaMountOp paint{};
    paint.node_id = canvas;
    paint.opcode = KOVA_MOUNT_SET_PAINT;
    paint.payload.paint = {dark ? 0x171d29ffu : 0xe9eef5ffu, dark ? 0xffffffffu : 0x10141dffu};
    arena.push(paint);
}
}
#endif

#ifndef _WIN32
bool kova_win_begin_file_drag(kova_win_shell_t*, const uint8_t*, size_t, bool) { return false; }
#ifndef KOVA_UI_HAS_GTK4_WINDOW_SHELL
bool kova_win_clipboard_set_files(const uint8_t*, size_t, bool) { return false; }
size_t kova_win_clipboard_get_files(uint8_t*, size_t, bool* cut) {
    if (cut) *cut = false;
    return 0;
}
#ifndef __APPLE__
void kova_win_set_cursor(kova_win_shell_t*, uint32_t) {}
#endif
void kova_win_set_appearance(kova_win_shell_t*, bool, uint32_t) {}
void kova_win_set_backdrop(kova_win_shell_t*, uint32_t) {}
size_t kova_win_poll_dropped_file(kova_win_shell_t*, uint8_t*, size_t) { return 0; }
#endif
#endif

void kova_win_rgba_to_bgra_rows(const uint8_t* src, size_t ss, uint8_t* dst, size_t ds,
                                 uint32_t width, uint32_t rows) {
    if (!src || !dst || !width || !rows || uint64_t(width)*4 > SIZE_MAX ||
        ss < size_t(width)*4 || ds < size_t(width)*4 ||
        ss > SIZE_MAX / rows || ds > SIZE_MAX / rows) return;
    for (size_t y = 0; y < rows; ++y) {
        auto* d = dst + y*ds;
        auto* s = src + y*ss;
        for (size_t x = 0; x < size_t(width)*4; x += 4) {
            const auto r = s[x];
            d[x] = s[x+2];
            d[x+1] = s[x+1];
            d[x+2] = r;
            d[x+3] = s[x+3];
        }
    }
}

bool kova_win_present_rgba_dirty(kova_win_shell_t* win, const uint8_t* pixels,
                                 uint32_t w, uint32_t h, uint32_t begin, uint32_t end) {
    return kova_win_present_subrect_dirty(win, pixels, w, h, 0, 0, w, h, begin, end);
}

bool kova_win_present_rgba(kova_win_shell_t* win, const uint8_t* pixels, uint32_t w, uint32_t h) {
    return kova_win_present_rgba_dirty(win, pixels, w, h, 0, h);
}

bool kova_win_save_png_rgba(const uint8_t* pixels, uint32_t w, uint32_t h,
                             const uint8_t* path, size_t len) try {
    if (!path || !len || memchr(path, 0, len)) return false;
    std::string name(reinterpret_cast<const char*>(path), len);
    size_t size = 0;
    auto* png = kova_pal_encode_png_rgba(pixels, w, h, &size);
    if (!png) return false;
    bool ok = kova_pal_fs_write_file(name.c_str(), png, size, false);
    kova_pal_free(png);
    return ok;
} catch (...) { return false; }

uint64_t kova_win_monotonic_ns() {
#ifdef _WIN32
    LARGE_INTEGER t, f;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart / f.QuadPart * 1000000000ULL +
           (t.QuadPart % f.QuadPart) * 1000000000ULL / f.QuadPart;
#else
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
#endif
}

uint64_t kova_win_monotonic_ms() { return kova_win_monotonic_ns() / 1000000; }

void kova_win_sleep_ms(uint32_t ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
}

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(KOVA_UI_HAS_GTK4_WINDOW_SHELL)
bool kova_win_supported() { return false; }
bool kova_win_system_dark_mode() { return false; }
bool kova_win_system_reduced_motion() { return false; }
uint32_t kova_win_system_accent_rgba() { return 0x3B82F6FFu; }
uint32_t kova_win_refresh_rate_hz(kova_win_shell_t*) { return 60u; }
bool kova_win_wait_vblank(kova_win_shell_t*) { return false; }
bool kova_win_uses_kova_ui_host() { return false; }
kova_win_shell_t* kova_win_create(const uint8_t*, size_t, uint32_t, uint32_t) { return nullptr; }
kova_win_shell_t* kova_win_create_owned(kova_win_shell_t*, const uint8_t*, size_t, uint32_t, uint32_t, uint32_t) { return nullptr; }
void kova_win_focus(kova_win_shell_t*) {}
void kova_win_set_topmost(kova_win_shell_t*, bool) {}
void kova_win_set_visible(kova_win_shell_t*, bool) {}
bool kova_win_is_visible(const kova_win_shell_t*) { return false; }
void kova_win_set_pos(kova_win_shell_t*, int32_t, int32_t) {}
bool kova_win_get_work_area(kova_win_shell_t*, int32_t*, int32_t*, int32_t*, int32_t*) { return false; }
bool kova_win_has_events(const kova_win_shell_t*) { return false; }
void kova_win_destroy(kova_win_shell_t*) {}
bool kova_win_tray_create(kova_win_shell_t*, const uint8_t*, size_t, const uint8_t*, uint32_t, uint32_t) { return false; }
bool kova_win_tray_set_tooltip(kova_win_shell_t*, const uint8_t*, size_t) { return false; }
bool kova_win_tray_set_icon_rgba(kova_win_shell_t*, const uint8_t*, uint32_t, uint32_t) { return false; }
bool kova_win_tray_get_anchor_rect(kova_win_shell_t*, int32_t*, int32_t*, int32_t*, int32_t*) { return false; }
void kova_win_tray_destroy(kova_win_shell_t*) {}
void kova_win_set_title(kova_win_shell_t*, const uint8_t*, size_t) {}
void kova_win_sync_generic_chrome(kova_win_shell_t*, float, float, bool, const uint8_t*, size_t) {}
uint32_t kova_win_host_scene_node_count(const kova_win_shell_t*) { return 0; }
bool kova_win_wait_events(kova_win_shell_t*, uint32_t) { return false; }
bool kova_win_wake(kova_win_shell_t*) { return false; }
bool kova_win_poll_event(kova_win_shell_t*, kova_win_event_c_t*) { return false; }
bool kova_win_poll_resize(kova_win_shell_t*, uint32_t*, uint32_t*, float*) { return false; }
bool kova_win_present_subrect_dirty(kova_win_shell_t*, const uint8_t*, uint32_t, uint32_t,
    uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
void kova_win_set_ime_caret_rect(kova_win_shell_t*, float, float, float, float) {}
int32_t kova_win_clipboard_set_rich(const char*, size_t, const char*, size_t, const char*, size_t) { return 0; }
int32_t kova_win_clipboard_get_format(int32_t, char*, size_t, size_t* out_len) {
    if (out_len) *out_len = 0;
    return 0;
}
void kova_win_clipboard_copy(const uint8_t*, size_t) {}
size_t kova_win_clipboard_paste(uint8_t*, size_t) { return 0; }
#endif
