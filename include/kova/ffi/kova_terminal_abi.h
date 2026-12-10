#pragma once

#include "kova/ffi/kova_app_infra_abi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_TERMINAL_ABI_VERSION 1u

typedef struct kova_vt_session kova_vt_session_t;
typedef struct kova_pty_actor kova_pty_actor_t;

typedef enum {
    KOVA_VT_ATTR_BOLD = 1u << 0,
    KOVA_VT_ATTR_DIM = 1u << 1,
    KOVA_VT_ATTR_ITALIC = 1u << 2,
    KOVA_VT_ATTR_UNDERLINE = 1u << 3,
    KOVA_VT_ATTR_REVERSE = 1u << 4,
    KOVA_VT_ATTR_WIDE_CONT = 1u << 5,
} kova_vt_attr_flags_c_t;

typedef struct {
    uint32_t codepoint;
    uint32_t fg_rgb; /* 0xRRGGBB */
    uint32_t bg_rgb; /* 0xRRGGBB */
    uint8_t width;   /* 1 = narrow, 2 = wide primary, 0 = wide continuation */
    uint8_t attrs;   /* kova_vt_attr_flags_c_t */
    uint16_t reserved;
} kova_vt_cell_c_t;

typedef struct {
    uint32_t cols;
    uint32_t rows;
    uint32_t cursor_col;
    uint32_t cursor_row;
    bool cursor_visible;
    bool alternate_screen;
    bool app_cursor_keys;
    bool bracketed_paste;
    bool focus_reporting;
    bool mouse_sgr_1006;
    bool sync_output_2026;
    uint64_t frame_generation;
} kova_vt_state_snapshot_c_t;

/* KOV-996: libghostty-vt compatible C11 opaque session API */
uint32_t kova_terminal_abi_version(void);

kova_vt_session_t* kova_vt_session_create(uint32_t cols, uint32_t rows);
void kova_vt_session_destroy(kova_vt_session_t* session);

bool kova_vt_session_feed(kova_vt_session_t* session, const uint8_t* bytes, size_t len);
bool kova_vt_session_resize(kova_vt_session_t* session, uint32_t new_cols, uint32_t new_rows);

bool kova_vt_session_snapshot_state(const kova_vt_session_t* session,
                                    kova_vt_state_snapshot_c_t* out_state);
bool kova_vt_session_read_row(const kova_vt_session_t* session, uint32_t row,
                              kova_vt_cell_c_t* out_cells, size_t max_cells);
bool kova_vt_session_is_row_dirty(const kova_vt_session_t* session, uint32_t row);
void kova_vt_session_clear_dirty(kova_vt_session_t* session);

size_t kova_vt_session_window_title(const kova_vt_session_t* session, char* out_buf, size_t buf_cap);
uint32_t kova_vt_session_bell_count(const kova_vt_session_t* session);

/* Encode terminal keys honoring current session DECCKM / mode snapshot */
size_t kova_vt_session_encode_key(const kova_vt_session_t* session, uint32_t key_code,
                                  uint8_t modifiers, uint8_t* out_bytes, size_t buf_cap);

/* KOV-1000: Real POSIX PTY + single-owner bounded session actor */
kova_pty_actor_t* kova_pty_actor_spawn(const char* prog, const char* const* argv,
                                       uint16_t cols, uint16_t rows, size_t ring_capacity_bytes);
void kova_pty_actor_destroy(kova_pty_actor_t* actor);

bool kova_pty_actor_write(kova_pty_actor_t* actor, const uint8_t* bytes, size_t len);
bool kova_pty_actor_send_sigint(kova_pty_actor_t* actor);
bool kova_pty_actor_resize(kova_pty_actor_t* actor, uint16_t cols, uint16_t rows);

/* Polls non-blocking PTY master FD into bounded ring and feeds up to max_batch_bytes into VT session */
size_t kova_pty_actor_pump(kova_pty_actor_t* actor, size_t max_batch_bytes);

kova_vt_session_t* kova_pty_actor_vt_session(kova_pty_actor_t* actor);
bool kova_pty_actor_has_exited(kova_pty_actor_t* actor, int* out_exit_code);
uint64_t kova_pty_actor_total_bytes_fed(const kova_pty_actor_t* actor);
uint64_t kova_pty_actor_dropped_bytes(const kova_pty_actor_t* actor);

/* KOV-1001: Batched GPU/Texture character grid renderer sharing host device & glyph atlas */
typedef struct {
    float cell_width_px;
    float cell_height_px;
    float font_size_px;
    float padding_px;
    int32_t sel_start_col;
    int32_t sel_start_row;
    int32_t sel_end_col;
    int32_t sel_end_row;
} kova_terminal_render_opts_c_t;

typedef struct {
    uint32_t bg_span_draws;
    uint32_t glyph_draws;
    uint32_t dirty_rows_painted;
} kova_terminal_render_stats_c_t;

bool kova_terminal_render_to_texture(
    kova_gpu_device_t* dev,
    kova_gpu_texture_handle_c_t target_tex,
    kova_glyph_atlas_t* shared_atlas,
    kova_vt_session_t* session,
    const kova_terminal_render_opts_c_t* opts,
    kova_terminal_render_stats_c_t* out_stats);

#ifdef __cplusplus
}
#endif
