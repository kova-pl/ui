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
typedef struct kova_pty_transport kova_pty_transport_t;
typedef struct kova_vt_recorder kova_vt_recorder_t;
typedef struct kova_terminal_multipane kova_terminal_multipane_t;
typedef struct kova_terminal_workbench_v3 kova_terminal_workbench_v3_t;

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

/* ========================================================================== */
/* Stage 3: Terminal V3 Remote SSH, Snapshots, Kitty Graphics & 4-Pane WB     */
/* ========================================================================== */

/* KOV-1012: Pluggable PtyTransport (Local / System SSH Connector / Remote Session Broker) */
typedef enum {
    KOVA_TRANSPORT_KIND_LOCAL_PTY = 1,
    KOVA_TRANSPORT_KIND_SYSTEM_SSH = 2,
    KOVA_TRANSPORT_KIND_REMOTE_BROKER = 3,
} kova_transport_kind_c_t;

typedef enum {
    KOVA_TRANSPORT_STATE_DISCONNECTED = 0,
    KOVA_TRANSPORT_STATE_CONNECTED = 1,
    KOVA_TRANSPORT_STATE_BACKPRESSURED = 2,
    KOVA_TRANSPORT_STATE_AUTH_FAILED = 3,
    KOVA_TRANSPORT_STATE_HOST_KEY_FAILED = 4,
    KOVA_TRANSPORT_STATE_EOF_DISCONNECTED = 5,
    KOVA_TRANSPORT_STATE_CANCELED = 6,
} kova_transport_state_c_t;

typedef struct {
    const char* host;
    const char* user;
    uint16_t port;
    uint16_t connect_timeout_sec;
    bool strict_host_key;
} kova_ssh_transport_spec_c_t;

size_t kova_pty_transport_format_ssh_command(const kova_ssh_transport_spec_c_t* spec,
                                             char* out_buf,
                                             size_t buf_cap);
uint32_t kova_pty_transport_classify_ssh_error(const char* stderr_utf8);

kova_pty_transport_t* kova_pty_transport_create(uint32_t transport_kind,
                                                uint16_t cols,
                                                uint16_t rows,
                                                size_t max_tx_pending_bytes,
                                                uint64_t broker_session_token);
void kova_pty_transport_destroy(kova_pty_transport_t* tp);

uint32_t kova_pty_transport_state(const kova_pty_transport_t* tp);
bool kova_pty_transport_write(kova_pty_transport_t* tp, const uint8_t* bytes, size_t len);
size_t kova_pty_transport_drain_tx(kova_pty_transport_t* tp, uint8_t* out_bytes, size_t max_bytes);
bool kova_pty_transport_inject_rx(kova_pty_transport_t* tp, const uint8_t* bytes, size_t len);
size_t kova_pty_transport_pump_to_vt(kova_pty_transport_t* tp,
                                     kova_vt_session_t* vt,
                                     size_t max_bytes);
bool kova_pty_transport_resize(kova_pty_transport_t* tp,
                               kova_vt_session_t* vt,
                               uint16_t new_cols,
                               uint16_t new_rows);
void kova_pty_transport_simulate_eof(kova_pty_transport_t* tp, bool broker_keeps_process_alive);
void kova_pty_transport_cancel(kova_pty_transport_t* tp);
bool kova_pty_transport_reconnect(kova_pty_transport_t* tp,
                                  uint64_t requested_broker_token,
                                  bool* out_resumed_live_process);

/* KOV-1016: Opt-in redacted event recorder & versioned KVTS v3 active-first + incremental snapshot */
#define KOVA_KVTS_SNAPSHOT_MAGIC 0x4b565453u
#define KOVA_KVTS_SNAPSHOT_VERSION 3u

typedef enum {
    KOVA_REC_EVENT_PTY_OUTPUT = 1,
    KOVA_REC_EVENT_RESIZE = 2,
    KOVA_REC_EVENT_USER_INPUT = 3,
} kova_rec_event_kind_c_t;

typedef enum {
    KOVA_SNAPSHOT_OK = 0,
    KOVA_SNAPSHOT_ERR_INVALID_ARG = 1,
    KOVA_SNAPSHOT_ERR_PERMISSION_UID = 2,
    KOVA_SNAPSHOT_ERR_BAD_MAGIC = 3,
    KOVA_SNAPSHOT_ERR_INCOMPATIBLE_VERSION = 4,
    KOVA_SNAPSHOT_ERR_TRUNCATED = 5,
    KOVA_SNAPSHOT_ERR_CHECKSUM = 6,
} kova_snapshot_status_c_t;

typedef struct {
    bool active_frame_restored;
    bool has_live_broker_process;
    uint32_t total_scrollback_rows;
    uint32_t restored_scrollback_rows;
} kova_snapshot_restore_info_c_t;

kova_vt_recorder_t* kova_vt_recorder_create(size_t max_quota_bytes);
void kova_vt_recorder_destroy(kova_vt_recorder_t* rec);
void kova_vt_recorder_set_enabled(kova_vt_recorder_t* rec, bool opt_in_enabled);
bool kova_vt_recorder_is_enabled(const kova_vt_recorder_t* rec);
void kova_vt_recorder_set_echo_enabled(kova_vt_recorder_t* rec, bool pty_echo_enabled);
bool kova_vt_recorder_record(kova_vt_recorder_t* rec,
                             uint64_t timestamp_ms,
                             uint32_t event_kind,
                             const uint8_t* payload,
                             size_t len);
size_t kova_vt_recorder_event_count(const kova_vt_recorder_t* rec);
size_t kova_vt_recorder_used_bytes(const kova_vt_recorder_t* rec);
size_t kova_vt_recorder_export_jsonl(const kova_vt_recorder_t* rec, char* out_buf, size_t buf_cap);
void kova_vt_recorder_purge(kova_vt_recorder_t* rec);

size_t kova_vt_snapshot_serialize(const kova_vt_session_t* session,
                                  uint32_t owner_uid,
                                  uint8_t* out_blob,
                                  size_t buf_cap);
uint32_t kova_vt_snapshot_restore_active_first(const uint8_t* blob,
                                               size_t blob_len,
                                               uint32_t caller_uid,
                                               bool attach_live_broker_process,
                                               kova_vt_session_t* target_session,
                                               kova_snapshot_restore_info_c_t* out_info);
uint32_t kova_vt_snapshot_restore_history_chunk(const uint8_t* blob,
                                                size_t blob_len,
                                                uint32_t caller_uid,
                                                uint32_t start_history_row,
                                                uint32_t max_rows,
                                                kova_vt_session_t* target_session,
                                                uint32_t* out_rows_loaded);

/* KOV-1013: Kitty graphics protocol (\x1b_G...;\x1b\\), image budget, partial update & 6-layer Z-order */
typedef struct {
    uint32_t max_dim_px;
    uint64_t max_single_image_bytes;
    uint64_t max_total_cache_bytes;
} kova_kitty_budget_c_t;

typedef struct {
    uint32_t image_id;
    uint32_t width_px;
    uint32_t height_px;
    uint32_t anchor_col;
    uint32_t anchor_row;
    uint32_t cols_span;
    uint32_t rows_span;
    int32_t z_index;
    uint64_t generation;
} kova_kitty_image_info_c_t;

typedef struct {
    uint32_t bg_draws;
    uint32_t under_text_image_draws;
    uint32_t glyph_draws;
    uint32_t above_text_image_draws;
    uint32_t selection_draws;
    uint32_t cursor_draws;
} kova_terminal_v3_layer_stats_c_t;

void kova_vt_session_set_kitty_budget(kova_vt_session_t* session,
                                      const kova_kitty_budget_c_t* budget);
size_t kova_vt_session_kitty_image_count(const kova_vt_session_t* session);
uint64_t kova_vt_session_kitty_resident_bytes(const kova_vt_session_t* session);
uint64_t kova_vt_session_kitty_reclaimed_bytes(const kova_vt_session_t* session);
bool kova_vt_session_kitty_get_image(const kova_vt_session_t* session,
                                     uint32_t image_id,
                                     kova_kitty_image_info_c_t* out_info);
bool kova_vt_session_kitty_update_subrect(kova_vt_session_t* session,
                                          uint32_t image_id,
                                          uint32_t x,
                                          uint32_t y,
                                          uint32_t w,
                                          uint32_t h,
                                          const uint8_t* rgba_patch,
                                          size_t rgba_len);

bool kova_terminal_render_v3_layers_to_texture(
    kova_gpu_device_t* dev,
    kova_gpu_texture_handle_c_t target_tex,
    kova_glyph_atlas_t* shared_atlas,
    kova_vt_session_t* session,
    const kova_terminal_render_opts_c_t* opts,
    bool opt_in_ligatures,
    kova_terminal_v3_layer_stats_c_t* out_stats);

/* KOV-1017: Multi-pane shared GPU/Atlas scheduler (hidden frame pause) & Web/mobile embed profiles */
typedef enum {
    KOVA_EMBED_DESKTOP_NATIVE_GPU = 1,
    KOVA_EMBED_BROWSER_WASM_WEBGPU = 2,
    KOVA_EMBED_BROWSER_WASM_CANVAS2D = 3,
    KOVA_EMBED_MOBILE_IOS_TOUCH_IME = 4,
    KOVA_EMBED_MOBILE_ANDROID_TOUCH_IME = 5,
} kova_terminal_embed_target_c_t;

typedef struct {
    uint32_t target_kind;
    bool links_desktop_native_binary;
    bool supports_local_os_pty;
    bool supports_remote_broker;
    bool supports_gpu_atlas;
    bool supports_mobile_touch_ime;
} kova_terminal_embed_profile_c_t;

bool kova_terminal_query_embed_profile(uint32_t target_kind,
                                       kova_terminal_embed_profile_c_t* out_profile);

kova_terminal_multipane_t* kova_terminal_multipane_create(kova_gpu_device_t* shared_dev,
                                                          kova_glyph_atlas_t* shared_atlas);
void kova_terminal_multipane_destroy(kova_terminal_multipane_t* mp);
bool kova_terminal_multipane_add_pane(kova_terminal_multipane_t* mp,
                                      uint32_t pane_id,
                                      kova_vt_session_t* session,
                                      kova_gpu_texture_handle_c_t pane_tex,
                                      bool visible);
bool kova_terminal_multipane_set_visible(kova_terminal_multipane_t* mp,
                                         uint32_t pane_id,
                                         bool visible);
bool kova_terminal_multipane_feed_pane(kova_terminal_multipane_t* mp,
                                       uint32_t pane_id,
                                       const uint8_t* bytes,
                                       size_t len);
uint32_t kova_terminal_multipane_render_visible(kova_terminal_multipane_t* mp,
                                                const kova_terminal_render_opts_c_t* opts);
uint64_t kova_terminal_multipane_pane_frames(const kova_terminal_multipane_t* mp,
                                             uint32_t pane_id);

/* KOV-1014 & KOV-1018: 4-pane split/tab workbench, theme config & remote block annotation/export/rerun */
kova_terminal_workbench_v3_t* kova_terminal_workbench_v3_create(void);
void kova_terminal_workbench_v3_destroy(kova_terminal_workbench_v3_t* wb);
bool kova_terminal_workbench_v3_open_pane(kova_terminal_workbench_v3_t* wb,
                                          uint32_t pane_id,
                                          uint32_t tab_id,
                                          kova_vt_session_t* session,
                                          uint32_t mirror_of_pane_id);
bool kova_terminal_workbench_v3_focus_pane(kova_terminal_workbench_v3_t* wb, uint32_t pane_id);
bool kova_terminal_workbench_v3_switch_tab(kova_terminal_workbench_v3_t* wb, uint32_t tab_id);
uint32_t kova_terminal_workbench_v3_input_owner_pane(const kova_terminal_workbench_v3_t* wb);
uint32_t kova_terminal_workbench_v3_pane_count_in_tab(const kova_terminal_workbench_v3_t* wb,
                                                      uint32_t tab_id);
bool kova_terminal_workbench_v3_send_input_to_owner(kova_terminal_workbench_v3_t* wb,
                                                    const uint8_t* bytes,
                                                    size_t len);
size_t kova_terminal_workbench_v3_save_settings(const kova_terminal_workbench_v3_t* wb,
                                                const char* theme_name,
                                                uint32_t font_px,
                                                bool ligatures_opt_in,
                                                char* out_buf,
                                                size_t buf_cap);
bool kova_terminal_workbench_v3_load_settings(kova_terminal_workbench_v3_t* wb,
                                              const char* serialized,
                                              char* out_theme_buf,
                                              size_t theme_cap,
                                              uint32_t* out_font_px,
                                              bool* out_ligatures,
                                              bool* out_local_only);

bool kova_vt_session_annotate_block(kova_vt_session_t* session,
                                    uint64_t block_id,
                                    const char* utf8_note);
size_t kova_vt_session_export_block_markdown(const kova_vt_session_t* session,
                                             uint64_t block_id,
                                             const char* host_label,
                                             char* out_buf,
                                             size_t buf_cap);
size_t kova_vt_session_build_explicit_block_rerun(const kova_vt_session_t* session,
                                                  uint64_t block_id,
                                                  bool user_explicitly_confirmed,
                                                  bool pty_echo_enabled,
                                                  char* out_buf,
                                                  size_t buf_cap);

#ifdef __cplusplus
}
#endif
