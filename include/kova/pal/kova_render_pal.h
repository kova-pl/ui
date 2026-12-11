#pragma once
#include "kova/ffi/kova_ui_host_abi.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct kova_gpu_device kova_gpu_device_t; typedef struct kova_pal_surface kova_pal_surface_t;
typedef struct kova_pal_mono_font kova_pal_mono_font_t; typedef struct { uint16_t row; uint16_t start_col; uint16_t span_cols;
uint16_t layer; uint32_t rgba8; float    radius_px; } kova_mono_bg_span_c_t; typedef struct { uint32_t codepoint; uint16_t col;
uint16_t row; uint32_t fg_rgba8; uint8_t  cell_span; uint8_t  style_flags; uint16_t ext_cluster_id; } kova_mono_glyph_inst_c_t;
typedef struct { uint32_t image_id; int32_t  z_index; kova_ui_rect_c_t dst_px; const uint8_t* rgba_ptr; uint32_t width_px;
uint32_t height_px; uint64_t generation; } kova_mono_image_quad_c_t; typedef struct { uint32_t cols; uint32_t rows; float    padding_px;
float    cell_w_px; float    cell_h_px; float    baseline_px; uint32_t default_bg_rgba8; bool     full_clear;
const uint64_t* dirty_row_bitset; uint32_t dirty_bitset_words; const kova_mono_bg_span_c_t*    bg_spans;
uint32_t                        bg_span_count; const kova_mono_glyph_inst_c_t* glyphs; uint32_t                        glyph_count;
const kova_mono_image_quad_c_t* images; uint32_t                        image_count; const char* ext_utf8_pool;
uint32_t    ext_utf8_pool_len; } kova_mono_grid_batch_c_t;
kova_pal_mono_font_t* kova_pal_mono_font_create(const char* family_utf8, float font_px, float dpi_scale);
/* TERMINA-12: Ordered multi-font fallback stack (Primary -> Nerd Font -> CJK -> Color Emoji) */
kova_pal_mono_font_t* kova_pal_mono_font_create_fallback(
    const char* primary_family_utf8,
    const char* const* fallback_families_utf8,
    uint32_t fallback_count,
    float font_px,
    float dpi_scale);
bool kova_pal_mono_font_set_fallback_chain(
    kova_pal_mono_font_t* font,
    const char* const* fallback_families_utf8,
    uint32_t fallback_count);
uint32_t kova_pal_mono_font_fallback_count(const kova_pal_mono_font_t* font);
bool kova_pal_mono_font_fallback_name(
    const kova_pal_mono_font_t* font,
    uint32_t index,
    char* out_utf8,
    size_t out_cap);
void kova_pal_mono_font_destroy(kova_pal_mono_font_t* font); void kova_pal_mono_font_metrics(const kova_pal_mono_font_t* font,
float* out_cell_w_px, float* out_cell_h_px, float* out_baseline_px); kova_pal_surface_t* kova_pal_surface_wrap_rgba(uint8_t* rgba_pixels,
uint32_t width_px, uint32_t height_px, uint32_t stride_bytes); void kova_pal_surface_destroy(kova_pal_surface_t* surface);
bool kova_pal_draw_mono_grid( kova_pal_surface_t* surface, kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch);
bool kova_pal_draw_mono_grid_rgba( uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch);
typedef struct {
    int32_t  scroll_delta_rows;  /* >0: shift content UP (expose bottom); <0: shift DOWN (expose top); 0: none */
    uint32_t viewport_row_start; /* first logical row of scroll band (default 0) */
    uint32_t viewport_rows;      /* number of logical rows in scroll band (0 => batch->rows) */
    uint32_t flags;              /* reserved (0) */
} kova_mono_grid_scroll_c_t;
bool kova_pal_draw_mono_grid_scroll(kova_pal_surface_t* surface, kova_pal_mono_font_t* font,
    const kova_mono_grid_batch_c_t* batch, const kova_mono_grid_scroll_c_t* scroll);
bool kova_pal_draw_mono_grid_rgba_scroll(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes,
    kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, const kova_mono_grid_scroll_c_t* scroll);

/* Reserved GPU Instanced MonoGridPipeline Contract (ABI v1): MonoBgSpanC[] + MonoGlyphInstC[] + shared R8/RGBA8 Glyph Atlas. */
#define KOVA_MONO_GRID_PIPELINE_ABI_VERSION 1u
typedef enum {
    KOVA_MONO_ATLAS_R8    = 1,
    KOVA_MONO_ATLAS_RGBA8 = 2,
} kova_mono_atlas_format_c_t;
typedef struct {
    uint16_t atlas_x;
    uint16_t atlas_y;
    uint16_t width_px;
    uint16_t height_px;
    int16_t  bearing_x;
    int16_t  bearing_y;
    uint8_t  atlas_format; /* kova_mono_atlas_format_c_t */
    uint8_t  reserved;
} kova_mono_atlas_region_c_t;
typedef struct {
    uint32_t abi_version;
    uint32_t viewport_width_px;
    uint32_t viewport_height_px;
    uint32_t cols;
    uint32_t rows;
    float    padding_px;
    float    cell_w_px;
    float    cell_h_px;
    float    baseline_px;
    uint32_t default_bg_rgba8;
    uint32_t ring_origin_y_px;
    uint32_t ring_band_y0_px;
    uint32_t ring_band_y1_px;
    const kova_mono_bg_span_c_t*    bg_spans;
    uint32_t                        bg_span_count;
    const kova_mono_glyph_inst_c_t* glyphs;
    uint32_t                        glyph_count;
    uint32_t atlas_width_px;
    uint32_t atlas_height_px;
    uint32_t atlas_format; /* kova_mono_atlas_format_c_t */
    uint64_t atlas_upload_epoch;
} kova_mono_grid_pipeline_desc_c_t;
typedef struct {
    uint32_t abi_version;
    bool     supports_ring_scroll_blit;
    bool     supports_gpu_instanced;
    bool     supports_rgba8_color_emoji_atlas;
    uint32_t max_atlas_dim_px;
} kova_mono_grid_pipeline_caps_c_t;
void kova_pal_mono_grid_query_pipeline_caps(kova_mono_grid_pipeline_caps_c_t* out_caps);
#ifdef __cplusplus
}
#endif
