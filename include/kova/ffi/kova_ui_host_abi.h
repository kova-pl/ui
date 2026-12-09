#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_UI_ABI_VERSION 1u
#define KOVA_UI_NO_NODE 0u

typedef struct kova_ui_host kova_ui_host_t;

typedef enum {
    KOVA_UI_PRIM_VIEW = 0,
    KOVA_UI_PRIM_TEXT = 1,
    KOVA_UI_PRIM_IMAGE = 2,
    KOVA_UI_PRIM_SCROLL = 3,
    KOVA_UI_PRIM_VIRTUAL_LIST = 4,
    KOVA_UI_PRIM_INPUT = 5,
    KOVA_UI_PRIM_CANVAS = 6,
    KOVA_UI_PRIM_OVERLAY = 7,
} kova_ui_primitive_c_t;

typedef enum {
    KOVA_UI_DIR_ROW = 0,
    KOVA_UI_DIR_COLUMN = 1,
} kova_ui_direction_c_t;

typedef struct {
    float x;
    float y;
    float w;
    float h;
} kova_ui_rect_c_t;

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} kova_ui_rgba_c_t;

typedef struct {
    uint32_t primitive;
    uint32_t direction;
    uint32_t role;
    float width;       /* <= 0 for auto */
    float height;      /* <= 0 for auto */
    float flex_grow;
    float gap;
    float padding;
    bool focusable;
    const char* name;
    const char* text;
} kova_ui_node_desc_c_t;

typedef struct {
    kova_ui_rect_c_t rect;
    kova_ui_rgba_c_t color;
    float radius;
    const char* a11y_label;
} kova_ui_draw_bar_c_t;

uint32_t kova_ui_host_abi_version(void);

kova_ui_host_t* kova_ui_host_create(float viewport_w, float viewport_h);
void kova_ui_host_destroy(kova_ui_host_t* host);

uint32_t kova_ui_host_mount_node(kova_ui_host_t* host, uint32_t parent_id,
                                 const kova_ui_node_desc_c_t* desc);
bool kova_ui_host_set_text(kova_ui_host_t* host, uint32_t node_id,
                           const char* utf8_text, size_t len);
size_t kova_ui_host_get_text(const kova_ui_host_t* host, uint32_t node_id,
                             char* out_buf, size_t buf_cap);
uint64_t kova_ui_host_commit(kova_ui_host_t* host);

bool kova_ui_host_node_bounds(const kova_ui_host_t* host, uint32_t node_id,
                              kova_ui_rect_c_t* out_bounds);
uint32_t kova_ui_host_hit_test(const kova_ui_host_t* host, float x, float y);

/* Deterministic keyboard Tab focus ring across focusable native + drawn siblings */
bool kova_ui_host_focus_node(kova_ui_host_t* host, uint32_t node_id);
uint32_t kova_ui_host_focused_node(const kova_ui_host_t* host);
uint32_t kova_ui_host_tab_step(kova_ui_host_t* host, bool backward);

/* Route user/agent input and pointer/wheel actions through SimWindow */
bool kova_ui_host_input_text(kova_ui_host_t* host, uint32_t node_id,
                             const char* utf8_text, size_t len);
bool kova_ui_host_click_at(kova_ui_host_t* host, float x, float y, uint32_t* out_hit_node);
uint32_t kova_ui_host_click_count(const kova_ui_host_t* host, uint32_t node_id);

/* Paint a self-drawn component surface (DisplayList bars -> CanvasTape + Offscreen RGBA + Virtual A11y) */
bool kova_ui_host_paint_drawn_bars(kova_ui_host_t* host, uint32_t canvas_node_id,
                                   kova_ui_rgba_c_t background,
                                   const kova_ui_draw_bar_c_t* bars, size_t bar_count);
bool kova_ui_host_sample_drawn_pixel(const kova_ui_host_t* host, uint32_t canvas_node_id,
                                     int px_x, int px_y, kova_ui_rgba_c_t* out_pixel);

/* Export accessibility / CDP semantic tree JSON snapshot */
size_t kova_ui_host_accessibility_json(kova_ui_host_t* host, char* out_buf, size_t buf_cap);

#ifdef __cplusplus
}
#endif
