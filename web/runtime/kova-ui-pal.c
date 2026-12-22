/* Compile with:
 *   clang --target=wasm32-unknown-unknown -ffreestanding -O2 -c web/runtime/kova-ui-pal.c -o kova-ui-pal.o
 * Pass the resulting object to kova with --link-lib.
 *
 * Supplies freestanding WebAssembly import trampolines strictly for:
 *   - "kova:web_pal" : Frozen v1 self-drawn Web PAL (contracts/web-drawn/web-pal-v1.json)
 *   - "kova:web_gpu_offscreen" : WebGPU offscreen ticket bridge
 *
 * Zero "env", "wasi_snapshot_preview1", "wasi_unstable", or "emscripten" imports.
 */
#include <stddef.h>
#include <stdint.h>

#define WEB_PAL_IMPORT(symbol) __attribute__((import_module("kova:web_pal"), import_name(#symbol)))
#define WEB_GPU_OFFSCREEN_IMPORT(symbol) \
    __attribute__((import_module("kova:web_gpu_offscreen"), import_name(#symbol)))

/* ---- "kova:web_pal" v1 namespace (35 frozen imports) ---- */

/* Family A: Surface & WebGPU / Canvas2D */
WEB_PAL_IMPORT(web_pal_query_capabilities)
extern int32_t wp_query_capabilities(void);
int32_t web_pal_query_capabilities(void) { return wp_query_capabilities(); }

WEB_PAL_IMPORT(web_pal_surface_create)
extern int64_t wp_surface_create(int32_t slot, float w, float h, float dpr, int32_t backend);
int64_t web_pal_surface_create(int32_t slot, float w, float h, float dpr, int32_t backend) {
    return wp_surface_create(slot, w, h, dpr, backend);
}

WEB_PAL_IMPORT(web_pal_surface_resize)
extern int32_t wp_surface_resize(int64_t handle, float w, float h, float dpr);
int32_t web_pal_surface_resize(int64_t handle, float w, float h, float dpr) {
    return wp_surface_resize(handle, w, h, dpr);
}

WEB_PAL_IMPORT(web_pal_surface_submit_tape)
extern int32_t wp_surface_submit_tape(
    int64_t handle, int64_t frame_id,
    int32_t tape_ptr, int32_t tape_len,
    int32_t slots_ptr, int32_t slot_count,
    int32_t damage_ptr, int32_t damage_count,
    int32_t scroll_blit_ptr, int32_t scroll_blit_count);
int32_t web_pal_surface_submit_tape(
    int64_t handle, int64_t frame_id,
    int32_t tape_ptr, int32_t tape_len,
    int32_t slots_ptr, int32_t slot_count,
    int32_t damage_ptr, int32_t damage_count,
    int32_t scroll_blit_ptr, int32_t scroll_blit_count) {
    return wp_surface_submit_tape(
        handle, frame_id, tape_ptr, tape_len, slots_ptr, slot_count,
        damage_ptr, damage_count, scroll_blit_ptr, scroll_blit_count);
}

WEB_PAL_IMPORT(web_pal_surface_present)
extern int32_t wp_surface_present(int64_t handle, int64_t frame_id);
int32_t web_pal_surface_present(int64_t handle, int64_t frame_id) {
    return wp_surface_present(handle, frame_id);
}

WEB_PAL_IMPORT(web_pal_surface_recover_device)
extern int64_t wp_surface_recover_device(int64_t handle);
int64_t web_pal_surface_recover_device(int64_t handle) {
    return wp_surface_recover_device(handle);
}

WEB_PAL_IMPORT(web_pal_surface_destroy)
extern int32_t wp_surface_destroy(int64_t handle);
int32_t web_pal_surface_destroy(int64_t handle) {
    return wp_surface_destroy(handle);
}

WEB_PAL_IMPORT(web_pal_image_decode_async)
extern int32_t wp_image_decode_async(int32_t src_ptr, int32_t src_len, int32_t is_url);
int32_t web_pal_image_decode_async(int32_t src_ptr, int32_t src_len, int32_t is_url) {
    return wp_image_decode_async(src_ptr, src_len, is_url);
}

WEB_PAL_IMPORT(web_pal_image_poll)
extern int32_t wp_image_poll(int32_t ticket, int32_t out_meta_ptr, int32_t out_meta_cap);
int32_t web_pal_image_poll(int32_t ticket, int32_t out_meta_ptr, int32_t out_meta_cap) {
    return wp_image_poll(ticket, out_meta_ptr, out_meta_cap);
}

WEB_PAL_IMPORT(web_pal_image_destroy)
extern int32_t wp_image_destroy(int32_t texture_id);
int32_t web_pal_image_destroy(int32_t texture_id) {
    return wp_image_destroy(texture_id);
}

/* Family B: Clock & VSync */
WEB_PAL_IMPORT(web_pal_monotonic_ns)
extern int64_t wp_monotonic_ns(void);
int64_t web_pal_monotonic_ns(void) { return wp_monotonic_ns(); }

WEB_PAL_IMPORT(web_pal_request_animation_frame)
extern int32_t wp_request_animation_frame(int64_t handle, int64_t target_epoch);
int32_t web_pal_request_animation_frame(int64_t handle, int64_t target_epoch) {
    return wp_request_animation_frame(handle, target_epoch);
}

WEB_PAL_IMPORT(web_pal_cancel_animation_frame)
extern int32_t wp_cancel_animation_frame(int32_t frame_req_id);
int32_t web_pal_cancel_animation_frame(int32_t frame_req_id) {
    return wp_cancel_animation_frame(frame_req_id);
}

WEB_PAL_IMPORT(web_pal_schedule_timeout_ms)
extern int32_t wp_schedule_timeout_ms(int64_t callback_token, int32_t delay_ms);
int32_t web_pal_schedule_timeout_ms(int64_t callback_token, int32_t delay_ms) {
    return wp_schedule_timeout_ms(callback_token, delay_ms);
}

WEB_PAL_IMPORT(web_pal_cancel_timeout)
extern int32_t wp_cancel_timeout(int32_t timer_id);
int32_t web_pal_cancel_timeout(int32_t timer_id) {
    return wp_cancel_timeout(timer_id);
}

/* Family C: Input, IME & Transfer */
WEB_PAL_IMPORT(web_pal_pointer_set_capture)
extern int32_t wp_pointer_set_capture(int64_t handle, int32_t pointer_id, int32_t capture);
int32_t web_pal_pointer_set_capture(int64_t handle, int32_t pointer_id, int32_t capture) {
    return wp_pointer_set_capture(handle, pointer_id, capture);
}

WEB_PAL_IMPORT(web_pal_set_cursor_icon)
extern int32_t wp_set_cursor_icon(int64_t handle, int32_t cursor_kind);
int32_t web_pal_set_cursor_icon(int64_t handle, int32_t cursor_kind) {
    return wp_set_cursor_icon(handle, cursor_kind);
}

WEB_PAL_IMPORT(web_pal_ime_sync_proxy)
extern int32_t wp_ime_sync_proxy(
    int64_t handle, int64_t focus_gen, int32_t active,
    float anchor_x, float anchor_y, float anchor_w, float anchor_h, float line_height);
int32_t web_pal_ime_sync_proxy(
    int64_t handle, int64_t focus_gen, int32_t active,
    float anchor_x, float anchor_y, float anchor_w, float anchor_h, float line_height) {
    return wp_ime_sync_proxy(
        handle, focus_gen, active, anchor_x, anchor_y, anchor_w, anchor_h, line_height);
}

WEB_PAL_IMPORT(web_pal_ime_clear_preedit)
extern int32_t wp_ime_clear_preedit(int64_t handle, int64_t focus_gen);
int32_t web_pal_ime_clear_preedit(int64_t handle, int64_t focus_gen) {
    return wp_ime_clear_preedit(handle, focus_gen);
}

WEB_PAL_IMPORT(web_pal_transfer_write)
extern int32_t wp_transfer_write(int32_t endpoint, int32_t kvt1_ptr, int32_t kvt1_len);
int32_t web_pal_transfer_write(int32_t endpoint, int32_t kvt1_ptr, int32_t kvt1_len) {
    return wp_transfer_write(endpoint, kvt1_ptr, kvt1_len);
}

WEB_PAL_IMPORT(web_pal_transfer_read)
extern int32_t wp_transfer_read(int32_t endpoint, int32_t max_bytes);
int32_t web_pal_transfer_read(int32_t endpoint, int32_t max_bytes) {
    return wp_transfer_read(endpoint, max_bytes);
}

WEB_PAL_IMPORT(web_pal_transfer_poll)
extern int64_t wp_transfer_poll(int32_t transfer_ticket);
int64_t web_pal_transfer_poll(int32_t transfer_ticket) {
    return wp_transfer_poll(transfer_ticket);
}

WEB_PAL_IMPORT(web_pal_transfer_copy)
extern int32_t wp_transfer_copy(int32_t transfer_ticket, int32_t dst_ptr, int32_t dst_len);
int32_t web_pal_transfer_copy(int32_t transfer_ticket, int32_t dst_ptr, int32_t dst_len) {
    return wp_transfer_copy(transfer_ticket, dst_ptr, dst_len);
}

WEB_PAL_IMPORT(web_pal_transfer_destroy)
extern void wp_transfer_destroy(int32_t transfer_ticket);
void web_pal_transfer_destroy(int32_t transfer_ticket) {
    wp_transfer_destroy(transfer_ticket);
}

WEB_PAL_IMPORT(web_pal_drag_start)
extern int32_t wp_drag_start(int64_t handle, int32_t kvt1_ptr, int32_t kvt1_len, int32_t effect_mask);
int32_t web_pal_drag_start(int64_t handle, int32_t kvt1_ptr, int32_t kvt1_len, int32_t effect_mask) {
    return wp_drag_start(handle, kvt1_ptr, kvt1_len, effect_mask);
}

/* Family D: Font & Shaping Bridge */
WEB_PAL_IMPORT(web_pal_font_query_grid_metrics)
extern int32_t wp_font_query_grid_metrics(
    int64_t font_cache_key, int32_t family_ptr, int32_t family_len,
    float size_px, float dpr, int32_t weight_and_flags,
    int32_t out_metrics_ptr, int32_t out_metrics_cap);
int32_t web_pal_font_query_grid_metrics(
    int64_t font_cache_key, int32_t family_ptr, int32_t family_len,
    float size_px, float dpr, int32_t weight_and_flags,
    int32_t out_metrics_ptr, int32_t out_metrics_cap) {
    return wp_font_query_grid_metrics(
        font_cache_key, family_ptr, family_len, size_px, dpr, weight_and_flags,
        out_metrics_ptr, out_metrics_cap);
}

WEB_PAL_IMPORT(web_pal_font_measure_clusters)
extern int32_t wp_font_measure_clusters(
    int64_t font_cache_key, int32_t utf8_ptr, int32_t utf8_len,
    int32_t cluster_ends_ptr, int32_t cluster_count,
    int32_t out_advances_ptr, int32_t out_advances_count);
int32_t web_pal_font_measure_clusters(
    int64_t font_cache_key, int32_t utf8_ptr, int32_t utf8_len,
    int32_t cluster_ends_ptr, int32_t cluster_count,
    int32_t out_advances_ptr, int32_t out_advances_count) {
    return wp_font_measure_clusters(
        font_cache_key, utf8_ptr, utf8_len, cluster_ends_ptr, cluster_count,
        out_advances_ptr, out_advances_count);
}

WEB_PAL_IMPORT(web_pal_font_shape_complex_span)
extern int32_t wp_font_shape_complex_span(
    int64_t font_cache_key, int32_t utf8_ptr, int32_t utf8_len,
    int32_t direction, int32_t out_cells_ptr, int32_t out_cells_cap);
int32_t web_pal_font_shape_complex_span(
    int64_t font_cache_key, int32_t utf8_ptr, int32_t utf8_len,
    int32_t direction, int32_t out_cells_ptr, int32_t out_cells_cap) {
    return wp_font_shape_complex_span(
        font_cache_key, utf8_ptr, utf8_len, direction, out_cells_ptr, out_cells_cap);
}

WEB_PAL_IMPORT(web_pal_font_raster_glyph_atlas)
extern int32_t wp_font_raster_glyph_atlas(
    int64_t handle, int64_t font_cache_key, int32_t utf8_ptr, int32_t utf8_len,
    float size_px, float dpr, int32_t out_uv_ptr, int32_t out_uv_cap);
int32_t web_pal_font_raster_glyph_atlas(
    int64_t handle, int64_t font_cache_key, int32_t utf8_ptr, int32_t utf8_len,
    float size_px, float dpr, int32_t out_uv_ptr, int32_t out_uv_cap) {
    return wp_font_raster_glyph_atlas(
        handle, font_cache_key, utf8_ptr, utf8_len, size_px, dpr, out_uv_ptr, out_uv_cap);
}

WEB_PAL_IMPORT(web_pal_font_stream_subset)
extern int32_t wp_font_stream_subset(
    int32_t family_ptr, int32_t family_len, int32_t url_ptr, int32_t url_len, int32_t shard_tag_id);
int32_t web_pal_font_stream_subset(
    int32_t family_ptr, int32_t family_len, int32_t url_ptr, int32_t url_len, int32_t shard_tag_id) {
    return wp_font_stream_subset(family_ptr, family_len, url_ptr, url_len, shard_tag_id);
}

WEB_PAL_IMPORT(web_pal_font_stream_poll)
extern int32_t wp_font_stream_poll(int32_t font_ticket);
int32_t web_pal_font_stream_poll(int32_t font_ticket) {
    return wp_font_stream_poll(font_ticket);
}

/* Family E: VirtualAX */
WEB_PAL_IMPORT(web_pal_vax_is_active)
extern int32_t wp_vax_is_active(int64_t handle);
int32_t web_pal_vax_is_active(int64_t handle) {
    return wp_vax_is_active(handle);
}

WEB_PAL_IMPORT(web_pal_vax_sync_tree)
extern int32_t wp_vax_sync_tree(
    int64_t handle, int64_t tree_epoch, int32_t vax_batch_ptr, int32_t vax_batch_len, int32_t node_count);
int32_t web_pal_vax_sync_tree(
    int64_t handle, int64_t tree_epoch, int32_t vax_batch_ptr, int32_t vax_batch_len, int32_t node_count) {
    return wp_vax_sync_tree(handle, tree_epoch, vax_batch_ptr, vax_batch_len, node_count);
}

WEB_PAL_IMPORT(web_pal_vax_announce_live)
extern int32_t wp_vax_announce_live(
    int64_t handle, int32_t politeness, int32_t utf8_ptr, int32_t utf8_len);
int32_t web_pal_vax_announce_live(
    int64_t handle, int32_t politeness, int32_t utf8_ptr, int32_t utf8_len) {
    return wp_vax_announce_live(handle, politeness, utf8_ptr, utf8_len);
}

WEB_PAL_IMPORT(web_pal_vax_clear)
extern int32_t wp_vax_clear(int64_t handle);
int32_t web_pal_vax_clear(int64_t handle) {
    return wp_vax_clear(handle);
}

/* ---- Dedicated WebGPU offscreen ticket namespace ---- */
WEB_GPU_OFFSCREEN_IMPORT(web_gpu_offscreen_replay_rgba_ticket)
extern int32_t wgo_replay_rgba_ticket(
    int32_t rgba, int32_t width, int32_t height, int32_t stride,
    int32_t tape_bytes, int32_t tape_len,
    int32_t anim_slots, int32_t slot_count,
    int32_t clip_rects, int32_t clip_count, int32_t clear_clips);
int32_t web_gpu_offscreen_replay_rgba_ticket(
    int32_t rgba, int32_t width, int32_t height, int32_t stride,
    int32_t tape_bytes, int32_t tape_len,
    int32_t anim_slots, int32_t slot_count,
    int32_t clip_rects, int32_t clip_count, int32_t clear_clips) {
    return wgo_replay_rgba_ticket(
        rgba, width, height, stride, tape_bytes, tape_len,
        anim_slots, slot_count, clip_rects, clip_count, clear_clips);
}

WEB_GPU_OFFSCREEN_IMPORT(web_gpu_offscreen_poll)
extern int32_t wgo_poll(int32_t ticket);
int32_t web_gpu_offscreen_poll(int32_t ticket) {
    return wgo_poll(ticket);
}

WEB_GPU_OFFSCREEN_IMPORT(web_gpu_offscreen_release)
extern void wgo_release(int32_t ticket);
void web_gpu_offscreen_release(int32_t ticket) {
    wgo_release(ticket);
}

/* ---- Freestanding Wasm linear-heap allocator forwarding (zero OS imports) ---- */
extern void *calloc(size_t nmemb, size_t size);
extern void free(void *ptr);

uintptr_t kova_web_heap_calloc(uintptr_t nmemb, uintptr_t size) {
    return (uintptr_t)calloc((size_t)nmemb, (size_t)size);
}

void kova_web_heap_free(uintptr_t ptr) {
    free((void *)ptr);
}
