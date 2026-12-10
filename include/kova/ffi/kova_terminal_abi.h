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
typedef struct kova_vt_search kova_vt_search_t;
typedef struct kova_terminal_renderer_v2 kova_terminal_renderer_v2_t;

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
    uint16_t reserved; /* hyperlink slot id (0 = none) */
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

/* ========================================================================== */
/* Stage 2B: Terminal V2 Daily-Driver & Warp Command Blocks (KOV-1004..1010)  */
/* ========================================================================== */

/* KOV-1004: Cross-platform PTY/ConPTY transport probe, SGR mouse/focus/paste & DSR/DA replies */
typedef enum {
    KOVA_PTY_BACKEND_LINUX_OPENPTY = 1,
    KOVA_PTY_BACKEND_MACOS_OPENPTY = 2,
    KOVA_PTY_BACKEND_WINDOWS_CONPTY = 3,
} kova_pty_backend_kind_c_t;

typedef enum {
    KOVA_MOUSE_ACT_PRESS = 0,
    KOVA_MOUSE_ACT_DRAG = 1,
    KOVA_MOUSE_ACT_RELEASE = 2,
    KOVA_MOUSE_ACT_WHEEL_UP = 3,
    KOVA_MOUSE_ACT_WHEEL_DOWN = 4,
} kova_terminal_mouse_action_c_t;

uint32_t kova_pty_platform_backend_kind(void);

size_t kova_vt_session_encode_mouse_sgr(const kova_vt_session_t* session,
                                        uint8_t button,
                                        uint8_t action,
                                        uint32_t col_zero_based,
                                        uint32_t row_zero_based,
                                        uint8_t modifiers,
                                        uint8_t* out_bytes,
                                        size_t buf_cap);

size_t kova_vt_session_encode_focus(const kova_vt_session_t* session,
                                    bool focused,
                                    uint8_t* out_bytes,
                                    size_t buf_cap);

size_t kova_vt_session_encode_paste(const kova_vt_session_t* session,
                                    const char* utf8_text,
                                    size_t utf8_len,
                                    uint8_t* out_bytes,
                                    size_t buf_cap);

size_t kova_vt_session_drain_pty_reply(kova_vt_session_t* session,
                                       uint8_t* out_bytes,
                                       size_t buf_cap);

/* KOV-1008: Dual-budget scrollback + idle compression, reflow selection, search & OSC policy */
typedef struct {
    uint32_t active_lines;
    uint32_t compressed_lines;
    uint64_t active_bytes;
    uint64_t evicted_lines;
    uint64_t saved_compressed_bytes;
} kova_scrollback_stats_c_t;

typedef struct {
    bool allow_osc52_write;
    bool allow_osc52_read;
    uint32_t max_osc52_bytes;
    uint32_t max_osc8_uri_bytes;
} kova_osc_security_policy_c_t;

typedef enum {
    KOVA_SEARCH_RUNNING = 0,
    KOVA_SEARCH_COMPLETED = 1,
    KOVA_SEARCH_CANCELED = 2,
} kova_vt_search_status_c_t;

typedef struct {
    int32_t row_index; /* negative = scrollback (-1 is newest scrollback row), >= 0 = primary row */
    uint32_t col_start;
    uint32_t col_end;
} kova_vt_search_match_c_t;

bool kova_vt_session_set_scrollback_budget(kova_vt_session_t* session,
                                           uint32_t max_lines,
                                           uint64_t max_bytes);
bool kova_vt_session_scrollback_stats(const kova_vt_session_t* session,
                                      kova_scrollback_stats_c_t* out_stats);
uint64_t kova_vt_session_idle_compress_scrollback(kova_vt_session_t* session);
bool kova_vt_session_read_scrollback_row(const kova_vt_session_t* session,
                                         uint32_t index_from_oldest,
                                         kova_vt_cell_c_t* out_cells,
                                         size_t max_cells);

bool kova_vt_session_set_tracked_selection(kova_vt_session_t* session,
                                           uint32_t start_row,
                                           uint32_t start_col,
                                           uint32_t end_row,
                                           uint32_t end_col);
bool kova_vt_session_get_tracked_selection(const kova_vt_session_t* session,
                                           uint32_t* out_start_row,
                                           uint32_t* out_start_col,
                                           uint32_t* out_end_row,
                                           uint32_t* out_end_col);

kova_vt_search_t* kova_vt_search_create(const kova_vt_session_t* session,
                                        const char* utf8_needle,
                                        size_t needle_len);
void kova_vt_search_destroy(kova_vt_search_t* search);
uint32_t kova_vt_search_tick(kova_vt_search_t* search, uint32_t max_rows_budget);
void kova_vt_search_cancel(kova_vt_search_t* search);
uint32_t kova_vt_search_status(const kova_vt_search_t* search);
size_t kova_vt_search_match_count(const kova_vt_search_t* search);
bool kova_vt_search_get_match(const kova_vt_search_t* search,
                              size_t index,
                              kova_vt_search_match_c_t* out_match);

void kova_vt_session_set_osc_policy(kova_vt_session_t* session,
                                    const kova_osc_security_policy_c_t* policy);
size_t kova_vt_session_last_authorized_clipboard(const kova_vt_session_t* session,
                                                 char* out_buf,
                                                 size_t buf_cap);
size_t kova_vt_session_cell_hyperlink(const kova_vt_session_t* session,
                                      uint32_t col,
                                      uint32_t row,
                                      char* out_buf,
                                      size_t buf_cap);
uint32_t kova_vt_session_blocked_effects_count(const kova_vt_session_t* session);

/* KOV-1005: Incremental dirty-row renderer, GPU staging ring & DEC 2026 hold + timeout */
typedef struct {
    uint32_t bg_span_draws;
    uint32_t glyph_draws;
    uint32_t dirty_rows_painted;
    uint32_t staging_slot_used;
    bool skipped_idle;
    bool held_by_sync_2026;
} kova_terminal_render_v2_stats_c_t;

uint64_t kova_vt_session_row_generation(const kova_vt_session_t* session, uint32_t row);
void kova_vt_session_set_clock_ms(kova_vt_session_t* session, uint64_t now_ms);

kova_terminal_renderer_v2_t* kova_terminal_renderer_v2_create(void);
void kova_terminal_renderer_v2_destroy(kova_terminal_renderer_v2_t* renderer);

bool kova_terminal_renderer_v2_render_incremental(
    kova_terminal_renderer_v2_t* renderer,
    kova_gpu_device_t* dev,
    kova_gpu_texture_handle_c_t target_tex,
    kova_glyph_atlas_t* shared_atlas,
    kova_vt_session_t* session,
    const kova_terminal_render_opts_c_t* opts,
    uint64_t now_ms,
    uint64_t sync_timeout_ms,
    uint64_t completed_gpu_fence,
    uint64_t submit_gpu_fence,
    kova_terminal_render_v2_stats_c_t* out_stats);

/* KOV-1009: Layout cell hit-testing, URL detection, IME preedit & on-demand virtual a11y */
bool kova_terminal_hit_test_cell(kova_ui_rect_c_t node_bounds,
                                 kova_ui_rect_c_t ancestor_clip,
                                 float padding_px,
                                 float cell_width_px,
                                 float cell_height_px,
                                 uint32_t cols,
                                 uint32_t rows,
                                 float world_x,
                                 float world_y,
                                 uint32_t* out_col,
                                 uint32_t* out_row,
                                 bool* out_right_half);

size_t kova_terminal_detect_url_at(const kova_vt_session_t* session,
                                   uint32_t col,
                                   uint32_t row,
                                   char* out_buf,
                                   size_t buf_cap);

size_t kova_terminal_project_a11y_row(const kova_vt_session_t* session,
                                      uint32_t row,
                                      char* out_utf8,
                                      size_t buf_cap);

bool kova_terminal_set_ime_preedit(kova_vt_session_t* session,
                                   const char* utf8_preedit,
                                   size_t len);
size_t kova_terminal_get_ime_preedit(const kova_vt_session_t* session,
                                     char* out_utf8,
                                     size_t buf_cap);
bool kova_terminal_ime_anchor_rect(const kova_vt_session_t* session,
                                   kova_ui_rect_c_t node_bounds,
                                   float padding_px,
                                   float cell_width_px,
                                   float cell_height_px,
                                   kova_ui_rect_c_t* out_rect);

/* KOV-1006 & KOV-1010: Opt-in OSC 133/633 + OSC 7 block index & idle-gated native command editor */
typedef enum {
    KOVA_SHELL_PHASE_RAW_FALLBACK = 0,
    KOVA_SHELL_PHASE_PROMPT_ACTIVE = 1,
    KOVA_SHELL_PHASE_COMMAND_IDLE = 2,
    KOVA_SHELL_PHASE_EXECUTING = 3,
    KOVA_SHELL_PHASE_FINISHED = 4,
} kova_shell_integration_phase_c_t;

typedef struct {
    uint64_t block_id;
    uint64_t prompt_start_byte_seq;
    uint64_t input_start_byte_seq;
    uint64_t exec_start_byte_seq;
    uint64_t finish_byte_seq;
    int32_t exit_code;
    bool finished;
    bool collapsed;
    uint64_t duration_ms;
    char cwd[128];
    char command_line[256];
} kova_command_block_c_t;

void kova_vt_session_set_shell_integration(kova_vt_session_t* session, bool opt_in_enabled);
uint32_t kova_vt_session_shell_phase(const kova_vt_session_t* session);
size_t kova_vt_session_current_cwd(const kova_vt_session_t* session, char* out_buf, size_t buf_cap);
size_t kova_vt_session_block_count(const kova_vt_session_t* session);
bool kova_vt_session_get_block(const kova_vt_session_t* session,
                               size_t index,
                               kova_command_block_c_t* out_block);
bool kova_vt_session_set_block_collapsed(kova_vt_session_t* session,
                                         uint64_t block_id,
                                         bool collapsed);

bool kova_pty_actor_is_echo_enabled(const kova_pty_actor_t* actor);
bool kova_vt_session_can_use_native_editor(const kova_vt_session_t* session,
                                           bool pty_termios_echo_enabled);

#ifdef __cplusplus
}
#endif
