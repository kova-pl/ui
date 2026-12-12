#pragma once
#include "kova/ffi/kova_ui_host_abi.h"
#include "kova/pal/kova_render_pal.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define KOVA_APP_INFRA_ABI_VERSION 1u
typedef enum { KOVA_PKG_OK = 0, KOVA_PKG_ERR_INVALID_ARG = 1, KOVA_PKG_ERR_UNKNOWN_TARGET = 2, KOVA_PKG_ERR_CRT_MISMATCH = 3,
KOVA_PKG_ERR_LAYOUT_MISMATCH = 4, KOVA_PKG_ERR_MISSING_ARTIFACT = 5, KOVA_PKG_ERR_SYMBOL_MISMATCH = 6,
KOVA_PKG_ERR_FOREIGN_BUILD_FORBIDDEN = 7, } kova_native_pkg_status_c_t; typedef enum { KOVA_CRT_APPLE_LIBSYSTEM = 1,
KOVA_CRT_LINUX_GLIBC = 2, KOVA_CRT_WINDOWS_MSVC_MD = 3, KOVA_CRT_WINDOWS_MSVC_MDD_DEBUG = 4, KOVA_CRT_WINDOWS_MINGW = 5,
} kova_crt_policy_c_t; typedef struct { uint32_t abi_version; uint32_t ptr_bytes; uint32_t rect_bytes; uint32_t rgba_bytes;
uint32_t harfbuzz_linked; uint32_t pangocairo_linked; uint32_t webp_linked; uint32_t platform_text_linked; char harfbuzz_version[32];
char pango_version[32]; char cairo_version[32]; } kova_native_runtime_probe_c_t;
kova_native_pkg_status_c_t kova_native_pkg_probe_runtime(kova_native_runtime_probe_c_t* out_probe);
kova_native_pkg_status_c_t kova_native_pkg_validate_target( const char* target_triple, uint32_t crt_policy, uint32_t expected_symbols,
uint32_t resolved_symbols, bool artifact_present, bool invokes_foreign_compiler); typedef struct kova_gpu_device kova_gpu_device_t;
typedef struct { uint32_t slot; uint32_t generation; uint32_t device_epoch; uint32_t width; uint32_t height; } kova_gpu_texture_handle_c_t;
typedef struct { float x; float y; kova_ui_rgba_c_t color; } kova_gpu_vertex2d_c_t;
kova_gpu_device_t* kova_gpu_device_create_for_host(kova_ui_host_t* host); void kova_gpu_device_destroy(kova_gpu_device_t* dev);
uint32_t kova_gpu_device_epoch(const kova_gpu_device_t* dev); uint32_t kova_gpu_device_active_textures(const kova_gpu_device_t* dev);
bool kova_gpu_device_is_lost(const kova_gpu_device_t* dev);
bool kova_gpu_texture_create(kova_gpu_device_t* dev, uint32_t width, uint32_t height, kova_gpu_texture_handle_c_t* out_tex);
bool kova_gpu_texture_resize(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t* inout_tex, uint32_t new_width, uint32_t new_height);
bool kova_gpu_texture_release(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex);
bool kova_gpu_clear_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex, kova_ui_rgba_c_t clear_color);
bool kova_gpu_render_triangle(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex, kova_gpu_vertex2d_c_t v0, kova_gpu_vertex2d_c_t v1,
kova_gpu_vertex2d_c_t v2); bool kova_gpu_texture_readback_rgba(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
uint8_t* out_rgba, size_t buf_len); size_t kova_gpu_texture_encode_png(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
uint8_t* out_png, size_t buf_cap); uint32_t kova_gpu_simulate_device_lost(kova_gpu_device_t* dev, const char* reason);
uint32_t kova_gpu_recover_device(kova_gpu_device_t* dev); typedef struct kova_glyph_atlas kova_glyph_atlas_t; typedef struct {
uint32_t glyph_id; uint32_t cluster_byte; float x_advance; float x_offset; float y_offset; uint32_t atlas_x; uint32_t atlas_y;
uint32_t atlas_w; uint32_t atlas_h; int32_t bearing_x; int32_t bearing_y; bool is_missing_glyph; } kova_shaped_glyph_c_t; typedef struct {
uint32_t atlas_width; uint32_t atlas_height; uint64_t cache_hits; uint64_t cache_misses; uint64_t missing_glyph_count;
uint64_t upload_epoch; } kova_glyph_atlas_stats_c_t; kova_glyph_atlas_t* kova_glyph_atlas_create(uint32_t width, uint32_t height);
void kova_glyph_atlas_destroy(kova_glyph_atlas_t* atlas); size_t kova_glyph_atlas_shape_run( kova_glyph_atlas_t* atlas,
const char* font_family, float font_size_px, float dpi_scale, const char* utf8_text, size_t utf8_len, kova_shaped_glyph_c_t* out_glyphs,
size_t max_glyphs); void kova_glyph_atlas_get_stats(const kova_glyph_atlas_t* atlas, kova_glyph_atlas_stats_c_t* out_stats);
uint8_t kova_glyph_atlas_sample_alpha(const kova_glyph_atlas_t* atlas, uint32_t x, uint32_t y); typedef enum { KOVA_HOST_MACOS_APPKIT = 1,
KOVA_HOST_MACOS_SDL3 = 2, KOVA_HOST_LINUX_GTK4_WAYLAND = 3, KOVA_HOST_LINUX_GTK4_X11 = 4, KOVA_HOST_WINDOWS_WIN32 = 5,
} kova_desktop_host_kind_c_t; typedef enum { KOVA_SURFACE_SHARED_TEXTURE = 1, KOVA_SURFACE_EMBEDDED_CHILD_VIEW = 2,
KOVA_SURFACE_RESTRICTED_SUBWINDOW = 3, KOVA_SURFACE_SDL3_TOPLEVEL = 4, } kova_surface_ownership_c_t; typedef struct {
bool arbitrary_z_order; bool rounded_clip; bool native_overlay_above; bool fractional_dpi; } kova_host_surface_caps_c_t; typedef struct {
uint32_t slot_id; uint32_t host_kind; uint32_t ownership_mode; kova_ui_rect_c_t logical_bounds; kova_ui_rect_c_t scissor_clip;
float dpi_scale; float opacity; uint32_t pixel_width; uint32_t pixel_height; kova_gpu_texture_handle_c_t texture; bool alive;
} kova_surface_slot_info_c_t; void kova_query_host_surface_caps(uint32_t host_kind, uint32_t ownership_mode,
kova_host_surface_caps_c_t* out_caps); uint32_t kova_surface_slot_mount(kova_gpu_device_t* dev, uint32_t host_kind, uint32_t ownership_mode,
kova_ui_rect_c_t logical_bounds, float dpi_scale, float opacity);
bool kova_surface_slot_set_clip_and_opacity(kova_gpu_device_t* dev, uint32_t slot_id, kova_ui_rect_c_t scissor_clip, float opacity);
bool kova_surface_slot_move_resize(kova_gpu_device_t* dev, uint32_t slot_id, kova_ui_rect_c_t logical_bounds, float dpi_scale);
bool kova_surface_slot_get_info(const kova_gpu_device_t* dev, uint32_t slot_id, kova_surface_slot_info_c_t* out_info);
bool kova_surface_slot_unmount(kova_gpu_device_t* dev, uint32_t slot_id);
bool kova_render_2d_fill_rounded_rect(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_ui_rect_c_t rect, float radius, kova_ui_rgba_c_t color);
bool kova_render_2d_stroke_border(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_ui_rect_c_t rect, float radius, float border_width, kova_ui_rgba_c_t color);
bool kova_render_2d_blit_rgba_image(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_ui_rect_c_t dst, const uint8_t* rgba_pixels, uint32_t img_w, uint32_t img_h);
bool kova_render_2d_draw_glyph_run(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_glyph_atlas_t* atlas, const char* font_family, float font_size_px, float x, float y, const char* utf8_text, size_t utf8_len,
kova_ui_rgba_c_t color); bool kova_composite_surface_slots_rgba(const kova_gpu_device_t* dev, uint32_t viewport_w,
uint32_t viewport_h, kova_ui_rgba_c_t backdrop, uint8_t* out_rgba, size_t buf_len);
size_t kova_composite_surface_slots_png(const kova_gpu_device_t* dev, uint32_t viewport_w, uint32_t viewport_h, kova_ui_rgba_c_t backdrop,
uint8_t* out_png, size_t buf_cap);
#ifdef __cplusplus
}
#endif
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint32_t total_families; uint32_t monospace_families; char primary_monospace[64]; char primary_sans[64];
} kova_font_discovery_report_c_t; typedef struct { uint32_t grapheme_clusters_uax29; uint32_t line_break_ops_uax14;
uint32_t bidi_visual_runs_uax9; bool has_rtl_runs; } kova_unicode_analysis_c_t;
bool kova_font_discover_system_families(kova_font_discovery_report_c_t* out_report);
bool kova_unicode_analyze_utf8(const char* utf8_text, size_t utf8_len, kova_unicode_analysis_c_t* out_analysis); typedef struct {
kova_ui_rect_c_t paragraph_bounds; kova_ui_rect_c_t caret_rect; kova_ui_rect_c_t ime_candidate_anchor; uint32_t line_count;
uint32_t selection_rect_count; uint64_t cache_hits; uint64_t cache_misses; } kova_text_ime_geometry_c_t;
typedef struct kova_text_layout_engine kova_text_layout_engine_t; kova_text_layout_engine_t* kova_text_layout_engine_create(void);
void kova_text_layout_engine_destroy(kova_text_layout_engine_t* eng); bool kova_text_layout_compute_ime_geometry(
kova_text_layout_engine_t* eng, const char* utf8_text, size_t utf8_len, float font_size_px, float dpi_scale, const char* locale_tag,
float max_width_px, uint32_t caret_utf16_offset, uint32_t sel_utf16_start, uint32_t sel_utf16_end, float scroll_x, float scroll_y,
kova_ui_rect_c_t node_world_bounds, kova_ui_rect_c_t viewport_bounds, kova_text_ime_geometry_c_t* out_geom); typedef struct { float m00;
float m01; float m10; float m11; float tx; float ty; } kova_transform2d_c_t; bool kova_hit_test_inverse_transformed(
kova_transform2d_c_t world_from_local, kova_ui_rect_c_t local_bounds, kova_ui_rect_c_t ancestor_world_clip, float world_x, float world_y,
float* out_local_x, float* out_local_y); bool kova_pal_draw_mono_grid_to_texture( kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch);
bool kova_pal_draw_mono_grid_to_texture_scroll(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, const kova_mono_grid_scroll_c_t* scroll);
bool kova_pal_scroll_blit_mono_grid_to_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, int32_t scroll_delta_rows);
bool kova_pal_texture_is_ring_active(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex);
bool kova_pal_render_tape_submit_to_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips);
#ifdef __cplusplus
}
#endif
