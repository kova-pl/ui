#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    KOVA_DESK_EV_NONE = 0,
    KOVA_DESK_EV_FOCUS = 1,
    KOVA_DESK_EV_BLUR = 2,
    KOVA_DESK_EV_KEY = 3,
    KOVA_DESK_EV_TEXT = 4,
    KOVA_DESK_EV_RESIZE = 5,
    KOVA_DESK_EV_SCALE = 6,
    KOVA_DESK_EV_MENU_ACTION = 7,
    KOVA_DESK_EV_CLOSE_REQUESTED = 8,
    KOVA_DESK_EV_POINTER = 9,
    KOVA_DESK_EV_WHEEL = 10,
};

enum {
    KOVA_DESK_PTR_MOVE = 0,
    KOVA_DESK_PTR_LEFT_DOWN = 1,
    KOVA_DESK_PTR_LEFT_UP = 2,
    KOVA_DESK_PTR_RIGHT_DOWN = 3,
    KOVA_DESK_PTR_RIGHT_UP = 4,
};

typedef struct kova_desktop_event_c {
    uint32_t kind;
    uint32_t key_vk;
    uint32_t mods;
    uint32_t repeat_flag;
    uint32_t width_px;
    uint32_t height_px;
    float scale;
    uint32_t action_id;
    int32_t pointer_x;
    int32_t pointer_y;
    int32_t pointer_btn;
    int32_t wheel_delta;
    uint32_t utf8_len;
    uint8_t utf8_bytes[32];
} kova_desktop_event_c_t;

uintptr_t kova_desktop_host_create(const char* title_utf8, uint32_t width_px, uint32_t height_px);
void kova_desktop_host_destroy(uintptr_t handle);
void kova_desktop_host_set_title(uintptr_t handle, const char* title_utf8);
bool kova_desktop_host_get_metrics(uintptr_t handle, uint32_t* out_w_px, uint32_t* out_h_px, float* out_scale);
bool kova_desktop_host_pump_and_poll(uintptr_t handle, kova_desktop_event_c_t* out_ev);
bool kova_desktop_host_present_rgba8(uintptr_t handle, const uint32_t* pixels, uint32_t width_px, uint32_t height_px, bool is_bgra);

bool kova_desktop_host_measure_mono_font(
    uintptr_t handle,
    const char* font_family_utf8,
    float font_size_pt,
    float line_height,
    float* out_cell_w_px,
    float* out_cell_h_px,
    float* out_baseline_px
);

bool kova_desktop_host_present_mono_grid(
    uintptr_t handle,
    const char* font_family_utf8,
    float font_size_pt,
    float line_height,
    float padding_px,
    uint32_t cols,
    uint32_t rows,
    uint32_t default_bg_rgb,
    uint32_t default_fg_rgb,
    uint32_t cursor_col,
    uint32_t cursor_row,
    bool cursor_visible,
    uint32_t cursor_rgb,
    const uint8_t* vt_cells_ptr,
    uint32_t vt_cell_stride,
    bool has_sel,
    uint32_t sel_start_row,
    uint32_t sel_start_col,
    uint32_t sel_end_row,
    uint32_t sel_end_col,
    uint32_t sel_rgb
);

size_t kova_desktop_host_copy_last_frame_rgba8(uintptr_t handle, uint8_t* out_rgba, size_t cap_bytes);
size_t kova_desktop_host_clipboard_read_utf8(uintptr_t handle, uint8_t* out_buf, size_t cap);
bool kova_desktop_host_clipboard_write_utf8(uintptr_t handle, const uint8_t* utf8, size_t len);
uintptr_t kova_desktop_host_alloc(size_t bytes);
void kova_desktop_host_free(uintptr_t ptr);

#ifdef __cplusplus
}
#endif
