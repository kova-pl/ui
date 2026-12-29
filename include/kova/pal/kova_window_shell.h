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

typedef struct kova_win_chrome_state_c {
    float logical_w;
    float logical_h;
    float titlebar_h;
    float drawer_w;
    bool is_dark;
    bool drawer_open;
    bool palette_open;
    int32_t palette_idx;
    uint32_t mode_tone; /* 0 = ok/idle, 1 = warn/live/tui, 2 = err/secret */
    const uint8_t* tab_utf8;
    size_t tab_len;
    const uint8_t* badge_utf8;
    size_t badge_len;
    const uint8_t* palette_query_utf8;
    size_t palette_query_len;
    const uint8_t* drawer_body_utf8;
    size_t drawer_body_len;
} kova_win_chrome_state_c_t;

bool kova_win_supported(void);
kova_win_shell_t* kova_win_create(const uint8_t* title_utf8, size_t title_len,
                                  uint32_t width_px, uint32_t height_px);
void kova_win_destroy(kova_win_shell_t* win);
void kova_win_set_title(kova_win_shell_t* win, const uint8_t* title_utf8, size_t title_len);
/* Best effort on Windows. Backdrop alone preserves the current dark mode. */
void kova_win_set_appearance(kova_win_shell_t* win, bool dark_mode, uint32_t backdrop_kind);
void kova_win_set_backdrop(kova_win_shell_t* win, uint32_t backdrop_kind);
/* Full client canvas with accessible name and native caption. Replaces terminal chrome. */
void kova_win_sync_generic_chrome(kova_win_shell_t* win, float logical_w, float logical_h,
                                  bool is_dark, const uint8_t* title_utf8, size_t title_len);
/* FIFO. Returns UTF-8 bytes without NUL, zero if empty. NULL or insufficient
 * capacity returns required size without writing or consuming the path. */
size_t kova_win_poll_dropped_file(kova_win_shell_t* win, uint8_t* out_utf8, size_t cap);
void kova_win_sync_ui_tree(kova_win_shell_t* win, const kova_win_chrome_state_c_t* state);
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
void kova_win_clipboard_copy(const uint8_t* utf8, size_t len);
size_t kova_win_clipboard_paste(uint8_t* out_buf, size_t cap);

#ifdef __cplusplus
}
#endif
