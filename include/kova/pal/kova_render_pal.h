#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Windows WIC, first frame, max 64 megapixels. WebP requires a WIC codec or
// application-local libwebp.dll. Keep the returned handle live through replay. Zero indicates failure.
uint64_t kova_pal_image_register_bytes(const uint8_t*, size_t, uint32_t* out_w, uint32_t* out_h);
uint64_t kova_pal_image_register_file(const char* utf8_path, uint32_t* out_w, uint32_t* out_h);
void kova_pal_image_release(uint64_t image_id);

// UTF-8 byte ranges, sizes in points, geometry in DIPs. Zero size/weight
// inherit defaults. Family is a borrowed NUL-terminated UTF-8 name or NULL.
// Color and flags are reserved for painting. Returns 1 on success, 0 on error.
typedef struct KovaTextRunC {
    uint32_t start_byte, byte_len;
    float font_size;
    uint16_t font_weight;
    uint8_t italic, underline, strikethrough, flags;
    uint32_t color_rgba;
    const char* font_family;
} KovaTextRunC;
int32_t kova_dwrite_rich_measure(const char*, size_t, const KovaTextRunC*, size_t,
    float max_width, float line_height_mult, float* width, float* height, uint32_t* lines);
// Returns the cluster start and whether the trailing half was hit.
int32_t kova_dwrite_rich_hittest_point(const char*, size_t, const KovaTextRunC*, size_t,
    float max_width, float x, float y, uint32_t* byte_offset, int32_t* trailing);
int32_t kova_dwrite_rich_caret_rect(const char*, size_t, const KovaTextRunC*, size_t,
    float max_width, uint32_t byte_offset, float* x, float* y, float* height);

typedef struct kova_ui_host kova_ui_host_t;
typedef struct { float x; float y; float w; float h; } kova_ui_rect_c_t;
typedef struct { uint8_t r; uint8_t g; uint8_t b; uint8_t a; } kova_ui_rgba_c_t;
typedef struct kova_gpu_device kova_gpu_device_t; typedef struct kova_pal_surface kova_pal_surface_t;
typedef struct kova_pal_mono_font kova_pal_mono_font_t;
typedef struct { uint16_t row, start_col, span_cols, layer; uint32_t rgba8; float radius_px; } kova_mono_bg_span_c_t;
typedef struct { uint32_t codepoint; uint16_t col, row; uint32_t fg_rgba8; uint8_t cell_span, style_flags; uint16_t ext_cluster_id; } kova_mono_glyph_inst_c_t;
typedef struct { uint32_t image_id; int32_t z_index; kova_ui_rect_c_t dst_px; const uint8_t* rgba_ptr; uint32_t width_px, height_px; uint64_t generation; } kova_mono_image_quad_c_t;
typedef struct { uint32_t cols, rows; float padding_px, cell_w_px, cell_h_px, baseline_px; uint32_t default_bg_rgba8; bool full_clear;
const uint64_t* dirty_row_bitset; uint32_t dirty_bitset_words; const kova_mono_bg_span_c_t* bg_spans; uint32_t bg_span_count;
const kova_mono_glyph_inst_c_t* glyphs; uint32_t glyph_count; const kova_mono_image_quad_c_t* images; uint32_t image_count;
const char* ext_utf8_pool; uint32_t ext_utf8_pool_len; } kova_mono_grid_batch_c_t;
kova_pal_mono_font_t* kova_pal_mono_font_create(const char* family_utf8, float font_px, float dpi_scale);
kova_pal_mono_font_t* kova_pal_mono_font_create_fallback(const char* primary_family_utf8, const char* const* fallback_families_utf8, uint32_t fallback_count, float font_px, float dpi_scale);
bool kova_pal_mono_font_set_fallback_chain(kova_pal_mono_font_t* font, const char* const* fallback_families_utf8, uint32_t fallback_count);
uint32_t kova_pal_mono_font_fallback_count(const kova_pal_mono_font_t* font);
bool kova_pal_mono_font_fallback_name(const kova_pal_mono_font_t* font, uint32_t index, char* out_utf8, size_t out_cap);
void kova_pal_mono_font_destroy(kova_pal_mono_font_t* font);
void kova_pal_mono_font_metrics(const kova_pal_mono_font_t* font, float* out_cell_w_px, float* out_cell_h_px, float* out_baseline_px);
kova_pal_surface_t* kova_pal_surface_wrap_rgba(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes);
void kova_pal_surface_destroy(kova_pal_surface_t* surface);
bool kova_pal_draw_mono_grid(kova_pal_surface_t* surface, kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch);
bool kova_pal_draw_mono_grid_rgba(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes, kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch);
typedef struct { int32_t scroll_delta_rows; uint32_t viewport_row_start, viewport_rows, flags; } kova_mono_grid_scroll_c_t;
bool kova_pal_draw_mono_grid_scroll(kova_pal_surface_t* surface, kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, const kova_mono_grid_scroll_c_t* scroll);
bool kova_pal_draw_mono_grid_rgba_scroll(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes, kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, const kova_mono_grid_scroll_c_t* scroll);
#define KOVA_MONO_GRID_PIPELINE_ABI_VERSION 1u
typedef enum { KOVA_MONO_ATLAS_R8 = 1, KOVA_MONO_ATLAS_RGBA8 = 2 } kova_mono_atlas_format_c_t;
typedef struct { uint16_t atlas_x, atlas_y, width_px, height_px; int16_t bearing_x, bearing_y; uint8_t atlas_format, reserved; } kova_mono_atlas_region_c_t;
typedef struct { uint32_t abi_version, viewport_width_px, viewport_height_px, cols, rows; float padding_px, cell_w_px, cell_h_px, baseline_px;
uint32_t default_bg_rgba8, ring_origin_y_px, ring_band_y0_px, ring_band_y1_px; const kova_mono_bg_span_c_t* bg_spans; uint32_t bg_span_count;
const kova_mono_glyph_inst_c_t* glyphs; uint32_t glyph_count, atlas_width_px, atlas_height_px, atlas_format; uint64_t atlas_upload_epoch; } kova_mono_grid_pipeline_desc_c_t;
typedef struct { uint32_t abi_version; bool supports_ring_scroll_blit, supports_gpu_instanced, supports_rgba8_color_emoji_atlas; uint32_t max_atlas_dim_px; } kova_mono_grid_pipeline_caps_c_t;
void kova_pal_mono_grid_query_pipeline_caps(kova_mono_grid_pipeline_caps_c_t* out_caps);

/* Active BCP-47 locale for text shaping & glyph variant selection ("zh-CN", "zh-TW", "ja-JP").
 * Empty string resets to OS default. Thread-safe; 0 external DLLs. */
void kova_pal_text_set_locale(const char* bcp47_utf8, size_t len);
size_t kova_pal_text_get_locale(char* out_utf8, size_t cap);

/* M1-A (KOV-1504): Thin OS Text Shaping PAL consumed by Pure-Kova x/ui/paragraph_shaper.kova */
typedef struct { uint32_t utf16_start, utf16_end; float baseline, ascent, descent, width; } kova_pal_line_metrics_c_t;
typedef struct { uint32_t utf16_start, utf16_end, line_index; float leading_x, trailing_x, ascent, descent; } kova_pal_cluster_cell_c_t;
typedef struct {
    float bounds_w, bounds_h;
    uint32_t line_count, cell_count, box_count, outline_byte_len;
    kova_pal_line_metrics_c_t* lines;
    kova_pal_cluster_cell_c_t* cells;
    kova_ui_rect_c_t* boxes;
    uint8_t* outline_bytes;
} kova_pal_shaped_paragraph_c_t;
bool kova_pal_shape_paragraph(const uint8_t* utf8, size_t utf8_len, const uint8_t* spans_le, size_t span_count,
    const uint8_t* boxes_le, size_t box_count, float max_width, uint32_t deterministic, kova_pal_shaped_paragraph_c_t* out_shaped);
void kova_pal_shaped_paragraph_free(kova_pal_shaped_paragraph_c_t* shaped);
bool kova_pal_measure_canvas_text(const uint8_t* utf8, size_t utf8_len, const uint8_t* family_utf8, size_t family_len,
    float font_size, uint32_t tabular_nums, float* out_w, float* out_ascent, float* out_descent);

/* M1-B (KOV-1505): Stateless Binary RenderTape Rasterizer, 3-Band Ring Clip & Image Codec PAL */
bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips);
/* Real GPU offscreen capture. A false probe means the caller must not label a
 * GPU request as a GPU capture. The replay function reads back RGBA8 pixels
 * only after the GPU replay has completed. */
bool kova_pal_gpu_offscreen_probe(void);
bool kova_pal_gpu_offscreen_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips);
uint8_t* kova_pal_decode_image_rgba(const uint8_t* encoded, size_t encoded_len, uint32_t* out_w, uint32_t* out_h);
uint8_t* kova_pal_encode_webp_rgba(const uint8_t* rgba, uint32_t width, uint32_t height, size_t* out_len);
#ifdef __cplusplus
}
#endif
