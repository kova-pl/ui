#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Window shell ABI v1. Use the UI thread for all window operations except wake.
 * Inputs are borrowed for the call. Destroy each successful create once.
 * Poll after wait (zero timeout pumps without blocking). FOCUS key_code
 * is 1 for focus, 0 for blur. Pointer/caret coordinates are logical,
 * resize and framebuffer sizes physical. Preedit cursor counts UTF-8 bytes.
 * Clipboard paste(NULL,0) queries size. No trailing NUL is counted.
 */
#define KOVA_WINDOW_SHELL_ABI 1

typedef struct kova_win_shell kova_win_shell_t;

enum {
    KOVA_WIN_EV_MOUSE_LEAVE = 12,
    KOVA_WIN_EV_THEME_CHANGE = 13, /* re-read system preferences */
    KOVA_WIN_EV_TRAY_CLICK = 14,   /* left-click on tray icon; screen x,y in delta_x/delta_y */
    KOVA_WIN_EV_TRAY_RCLICK = 15,  /* right-click on tray icon; screen x,y in delta_x/delta_y */
    KOVA_WIN_EV_TRAY_DBLCLICK = 16, /* double-click on tray icon; screen x,y in delta_x/delta_y */
    KOVA_WIN_MOUSE_LEFT = 0,
    KOVA_WIN_MOUSE_RIGHT = 1,
    KOVA_WIN_MOUSE_MIDDLE = 2,
    KOVA_WIN_MOUSE_X1 = 3,
    KOVA_WIN_MOUSE_X2 = 4,
    KOVA_WIN_MOUSE_EXTRA_BASE = 5,
    KOVA_WIN_CURSOR_DEFAULT = 0,
    KOVA_WIN_CURSOR_POINTER = 1,
    KOVA_WIN_CURSOR_TEXT = 2,
    KOVA_WIN_CURSOR_RESIZE_EW = 3,
    KOVA_WIN_CURSOR_RESIZE_NS = 4,
    KOVA_WIN_CURSOR_MOVE = 5,
    KOVA_WIN_CURSOR_NOT_ALLOWED = 6,
};

enum {
    KOVA_WIN_EV_NONE = 0,
    KOVA_WIN_EV_KEYDOWN = 1,
    KOVA_WIN_EV_TEXT = 2,
    KOVA_WIN_EV_IME_PREEDIT = 3,
    KOVA_WIN_EV_WHEEL = 4,
    KOVA_WIN_EV_RESIZE = 5,
    KOVA_WIN_EV_CLOSE = 6,
    KOVA_WIN_EV_FOCUS = 7,
    KOVA_WIN_EV_MOUSE_DOWN = 8,
    KOVA_WIN_EV_MOUSE_MOVE = 9,
    KOVA_WIN_EV_MOUSE_UP = 10,
    KOVA_WIN_EV_DROP_FILES = 11, /* one per path, logical mouse_x/y */
};

enum {
    KOVA_WIN_BACKDROP_NONE = 0,
    KOVA_WIN_BACKDROP_MICA = 1,
    KOVA_WIN_BACKDROP_MICA_ALT = 2,
    KOVA_WIN_BACKDROP_ACRYLIC = 3,
};

enum {
    KOVA_WIN_POPUP_OWNED = 1u << 0,
    KOVA_WIN_POPUP_TOPMOST = 1u << 1,
    KOVA_WIN_POPUP_BORDERLESS = 1u << 2,
    KOVA_WIN_POPUP_TOOLWINDOW = 1u << 3,
    KOVA_WIN_POPUP_START_HIDDEN = 1u << 4,
    KOVA_WIN_POPUP_FLYOUT = KOVA_WIN_POPUP_BORDERLESS | KOVA_WIN_POPUP_TOOLWINDOW | KOVA_WIN_POPUP_TOPMOST,
};

enum {
    KOVA_WIN_MOD_SHIFT = 1u << 0,
    KOVA_WIN_MOD_CTRL  = 1u << 1,
    KOVA_WIN_MOD_ALT   = 1u << 2,
    KOVA_WIN_MOD_SUPER = 1u << 3,
};

enum {
    KOVA_WIN_VKEY_ENTER     = 0x110000u,
    KOVA_WIN_VKEY_TAB       = 0x110001u,
    KOVA_WIN_VKEY_ESC       = 0x110002u,
    KOVA_WIN_VKEY_BACKSPACE = 0x110003u,
    KOVA_WIN_VKEY_DELETE    = 0x110004u,
    KOVA_WIN_VKEY_HOME      = 0x110006u,
    KOVA_WIN_VKEY_END       = 0x110007u,
    KOVA_WIN_VKEY_PAGE_UP   = 0x110008u,
    KOVA_WIN_VKEY_PAGE_DOWN = 0x110009u,
    KOVA_WIN_VKEY_LEFT      = 0x11000au,
    KOVA_WIN_VKEY_RIGHT     = 0x11000bu,
    KOVA_WIN_VKEY_UP        = 0x11000cu,
    KOVA_WIN_VKEY_DOWN      = 0x11000du,
    KOVA_WIN_VKEY_F1        = 0x110010u,
    KOVA_WIN_VKEY_F2        = 0x110011u,
    KOVA_WIN_VKEY_F3        = 0x110012u,
    KOVA_WIN_VKEY_F4        = 0x110013u,
    KOVA_WIN_VKEY_F5        = 0x110014u,
    KOVA_WIN_VKEY_F6        = 0x110015u,
    KOVA_WIN_VKEY_F7        = 0x110016u,
    KOVA_WIN_VKEY_F8        = 0x110017u,
    KOVA_WIN_VKEY_F9        = 0x110018u,
    KOVA_WIN_VKEY_F10       = 0x110019u,
    KOVA_WIN_VKEY_F11       = 0x11001au,
    KOVA_WIN_VKEY_F12       = 0x11001bu,
    KOVA_WIN_VKEY_BROWSER_BACK = 0x110020u,
    KOVA_WIN_VKEY_BROWSER_FORWARD = 0x110021u,
    KOVA_WIN_VKEY_BROWSER_REFRESH = 0x110022u,
    KOVA_WIN_VKEY_BROWSER_SEARCH = 0x110023u,
    KOVA_WIN_VKEY_BROWSER_HOME = 0x110024u,
    KOVA_WIN_VKEY_MEDIA_PLAY_PAUSE = 0x110025u,
    KOVA_WIN_VKEY_MEDIA_NEXT_TRACK = 0x110026u,
    KOVA_WIN_VKEY_MEDIA_PREV_TRACK = 0x110027u,
};

typedef struct kova_win_event_c {
    uint32_t kind;
    uint32_t key_code;
    uint32_t mods;
    int32_t delta_x;
    int32_t delta_y;
    uint32_t width_px;
    uint32_t height_px;
    float scale;
    uint32_t utf8_len;
    uint32_t preedit_cursor;
    uint8_t utf8_bytes[96];
    float mouse_x;
    float mouse_y;
    uint32_t mouse_button;
    uint32_t click_count;
} kova_win_event_c_t;

bool kova_win_supported(void);
bool kova_win_system_dark_mode(void);
bool kova_win_system_reduced_motion(void);
uint32_t kova_win_system_accent_rgba(void); /* 0xRRGGBBFF */
uint32_t kova_win_refresh_rate_hz(kova_win_shell_t* win); /* fallback 60 */
/* Optional compositor wait. False means use the caller's timed fallback. */
bool kova_win_wait_vblank(kova_win_shell_t* win);
kova_win_shell_t* kova_win_create(const uint8_t* title_utf8, size_t title_len,
                                  uint32_t width_px, uint32_t height_px);
kova_win_shell_t* kova_win_create_owned(kova_win_shell_t* owner, const uint8_t* title_utf8,
                                        size_t title_len, uint32_t width_px, uint32_t height_px,
                                        uint32_t flags);
void kova_win_focus(kova_win_shell_t* win);
void kova_win_set_topmost(kova_win_shell_t* win, bool topmost);
void kova_win_set_visible(kova_win_shell_t* win, bool visible);
bool kova_win_is_visible(const kova_win_shell_t* win);
void kova_win_set_pos(kova_win_shell_t* win, int32_t x_px, int32_t y_px);
bool kova_win_get_work_area(kova_win_shell_t* win, int32_t* out_x, int32_t* out_y,
                            int32_t* out_w, int32_t* out_h);
bool kova_win_has_events(const kova_win_shell_t* win);
void kova_win_destroy(kova_win_shell_t* win);
/* System tray icon attached to owner's event queue (auto-destroyed with owner). */
bool kova_win_tray_create(kova_win_shell_t* owner, const uint8_t* tooltip_utf8, size_t tooltip_len,
                          const uint8_t* icon_rgba, uint32_t icon_w, uint32_t icon_h);
bool kova_win_tray_set_tooltip(kova_win_shell_t* owner, const uint8_t* tooltip_utf8, size_t tooltip_len);
bool kova_win_tray_set_icon_rgba(kova_win_shell_t* owner, const uint8_t* icon_rgba,
                                 uint32_t icon_w, uint32_t icon_h);
bool kova_win_tray_get_anchor_rect(kova_win_shell_t* owner, int32_t* out_x, int32_t* out_y,
                                   int32_t* out_w, int32_t* out_h);
void kova_win_tray_destroy(kova_win_shell_t* owner);
void kova_win_set_title(kova_win_shell_t* win, const uint8_t* title_utf8, size_t title_len);
/* Best effort on Windows. Backdrop alone preserves the current dark mode. */
void kova_win_set_appearance(kova_win_shell_t* win, bool dark_mode, uint32_t backdrop_kind);
void kova_win_set_backdrop(kova_win_shell_t* win, uint32_t backdrop_kind);
/* Full client canvas with accessible name and native caption. */
void kova_win_sync_generic_chrome(kova_win_shell_t* win, float logical_w, float logical_h,
                                  bool is_dark, const uint8_t* title_utf8, size_t title_len);
/* FIFO. Returns UTF-8 bytes without NUL, zero if empty. NULL or insufficient
 * capacity returns required size without writing or consuming the path. */
size_t kova_win_poll_dropped_file(kova_win_shell_t* win, uint8_t* out_utf8, size_t cap);
bool kova_win_wait_events(kova_win_shell_t* win, uint32_t timeout_ms);
/* May be called from a worker to interrupt the UI wait without injecting input.
 * Stop and join all callers before destroying the window. */
bool kova_win_wake(kova_win_shell_t* win);
bool kova_win_poll_event(kova_win_shell_t* win, kova_win_event_c_t* out_ev);
bool kova_win_poll_resize(kova_win_shell_t* win, uint32_t* out_w_px, uint32_t* out_h_px, float* out_scale);

/* Tightly packed RGBA8. Dirty rows [y0,y1) are in source framebuffer coordinates.
 * The selected source rect fills the canvas starting at its top left. */
bool kova_win_present_rgba(kova_win_shell_t* win, const uint8_t* rgba, uint32_t width_px, uint32_t height_px);
bool kova_win_present_rgba_dirty(kova_win_shell_t* win, const uint8_t* rgba, uint32_t width_px,
                                 uint32_t height_px, uint32_t dirty_y0_px, uint32_t dirty_y1_px);
bool kova_win_present_subrect_dirty(kova_win_shell_t* win, const uint8_t* fb_rgba, uint32_t fb_w_px,
                                    uint32_t fb_h_px, uint32_t src_x_px, uint32_t src_y_px,
                                    uint32_t rect_w_px, uint32_t rect_h_px,
                                    uint32_t dirty_y0_px, uint32_t dirty_y1_px);
void kova_win_rgba_to_bgra_rows(const uint8_t* src_rgba, size_t src_stride, uint8_t* dst_bgra,
                                size_t dst_stride, uint32_t width_px, uint32_t rows);
bool kova_win_uses_kova_ui_host(void);
uint32_t kova_win_host_scene_node_count(const kova_win_shell_t* win);
void kova_win_set_ime_caret_rect(kova_win_shell_t* win, float x, float y, float w, float h);

/* PNG snapshot helper for reports/visual tests. */
bool kova_win_save_png_rgba(const uint8_t* rgba, uint32_t width_px, uint32_t height_px,
                            const uint8_t* path_utf8, size_t path_len);

/* Minimal OS helpers */
uint64_t kova_win_monotonic_ms(void);
uint64_t kova_win_monotonic_ns(void);
void kova_win_sleep_ms(uint32_t ms);
void kova_win_set_cursor(kova_win_shell_t* win, uint32_t cursor_kind);
/* UTF-8 absolute paths separated by NUL. Final NUL optional on input.
 * get returns required size including one NUL per path, no partial writes.
 * Drag runs an OLE modal loop and returns true only on a completed drop. */
bool kova_win_begin_file_drag(kova_win_shell_t* win, const uint8_t* paths_nul_sep,
                              size_t total_len, bool allow_move);
bool kova_win_clipboard_set_files(const uint8_t* paths_nul_sep, size_t total_len, bool is_cut);
size_t kova_win_clipboard_get_files(uint8_t* out_buf, size_t cap, bool* out_is_cut);
// Returns 1 on success. Kinds 0/1/2 are plain text, HTML fragment and CSV.
// A null output queries the UTF-8 byte count (no terminator). Short buffers
// receive the required length but no partial data and return 0.
int32_t kova_win_clipboard_set_rich(const char* plain, size_t plain_len,
    const char* html, size_t html_len, const char* csv, size_t csv_len);
int32_t kova_win_clipboard_get_format(int32_t kind, char* out, size_t cap, size_t* out_len);
void kova_win_clipboard_copy(const uint8_t* utf8, size_t len);
size_t kova_win_clipboard_paste(uint8_t* out_buf, size_t cap);

#ifdef __cplusplus
}
#endif
