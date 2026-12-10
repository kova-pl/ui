#pragma once

#include "kova/ffi/kova_terminal_abi.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/types.h>
#endif

namespace kova::terminal_internal {

inline constexpr uint32_t kDefaultFgRgb = 0xe6edf3u;
inline constexpr uint32_t kDefaultBgRgb = 0x0d1117u;

inline constexpr std::array<uint32_t, 16> kAnsi16Palette{{
    0x161b22u, 0xff5555u, 0x50fa7bu, 0xf1fa8cu,
    0x58a6ffu, 0xbd93f9u, 0x8be9fdu, 0xc9d1d9u,
    0x484f58u, 0xff7b72u, 0x7ee787u, 0xf8e3a1u,
    0x79c0ffu, 0xd2a8ffu, 0xa5d6ffu, 0xffffffu,
}};

inline kova_vt_cell_c_t blank_cell(uint32_t fg = kDefaultFgRgb, uint32_t bg = kDefaultBgRgb) {
    return kova_vt_cell_c_t{' ', fg, bg, 1, 0, 0};
}

inline void encode_utf8_cp(uint32_t cp, char out[5], size_t& len) {
    if (cp < 0x80) {
        out[0] = static_cast<char>(cp);
        len = 1;
    } else if (cp < 0x800) {
        out[0] = static_cast<char>(0xc0 | (cp >> 6));
        out[1] = static_cast<char>(0x80 | (cp & 0x3f));
        len = 2;
    } else if (cp < 0x10000) {
        out[0] = static_cast<char>(0xe0 | (cp >> 12));
        out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
        out[2] = static_cast<char>(0x80 | (cp & 0x3f));
        len = 3;
    } else {
        out[0] = static_cast<char>(0xf0 | (cp >> 18));
        out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
        out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
        out[3] = static_cast<char>(0x80 | (cp & 0x3f));
        len = 4;
    }
    out[len] = '\0';
}

enum class ParseState : uint8_t {
    Ground,
    Escape,
    CsiParam,
    OscString,
    OscEsc,
    ApcString,
    ApcEsc,
};

struct RleCellRun {
    kova_vt_cell_c_t cell;
    uint16_t repeat = 1;
};

struct ScrollbackRow {
    uint64_t logical_line_id = 0;
    uint32_t cols = 0;
    bool wrapped_continuation = false;
    bool compressed = false;
    std::vector<kova_vt_cell_c_t> raw_cells;
    std::vector<RleCellRun> rle_runs;

    size_t resident_bytes() const {
        return compressed ? (rle_runs.size() * sizeof(RleCellRun))
                          : (raw_cells.size() * sizeof(kova_vt_cell_c_t));
    }

    void materialize(std::vector<kova_vt_cell_c_t>& out) const {
        out.clear();
        if (!compressed) {
            out = raw_cells;
            return;
        }
        out.reserve(cols);
        for (const auto& run : rle_runs) {
            for (uint16_t k = 0; k < run.repeat; ++k) {
                out.push_back(run.cell);
            }
        }
    }
};

struct TrackedSelectionAnchor {
    uint64_t logical_line_id = 0;
    uint32_t logical_col = 0;
};

struct CommandBlockEntry {
    uint64_t block_id = 0;
    uint64_t prompt_start_byte_seq = 0;
    uint64_t input_start_byte_seq = 0;
    uint64_t exec_start_byte_seq = 0;
    uint64_t finish_byte_seq = 0;
    uint64_t exec_started_ms = 0;
    uint64_t duration_ms = 0;
    int32_t exit_code = 0;
    bool finished = false;
    bool collapsed = false;
    std::string cwd;
    std::string command_line;
    std::string annotation_note;
};

struct KittyImageEntry {
    uint32_t image_id = 0;
    uint32_t width_px = 0;
    uint32_t height_px = 0;
    uint32_t anchor_col = 0;
    uint32_t anchor_row = 0;
    uint32_t cols_span = 1;
    uint32_t rows_span = 1;
    int32_t z_index = 0;
    uint64_t generation = 1;
    bool placed = false;
    std::vector<uint8_t> rgba;
};

struct KittyChunkAssembly {
    bool active = false;
    uint32_t image_id = 0;
    uint32_t format = 32;
    uint32_t width_px = 0;
    uint32_t height_px = 0;
    uint32_t cols_span = 0;
    uint32_t rows_span = 0;
    int32_t z_index = 0;
    char action = 'T';
    std::string base64_accum;
};

struct ScreenPlane {
    uint32_t cols = 80;
    uint32_t rows = 24;
    uint32_t cursor_col = 0;
    uint32_t cursor_row = 0;
    uint32_t saved_col = 0;
    uint32_t saved_row = 0;
    uint32_t scroll_top = 0;
    uint32_t scroll_bottom = 23;
    bool pending_wrap = false;
    std::vector<kova_vt_cell_c_t> cells;
    std::vector<uint64_t> row_line_ids;
    std::vector<uint8_t> row_wrapped_prev;

    void init(uint32_t c, uint32_t r, uint64_t& next_line_id) {
        cols = c;
        rows = r;
        cursor_col = 0;
        cursor_row = 0;
        saved_col = 0;
        saved_row = 0;
        scroll_top = 0;
        scroll_bottom = r > 0 ? r - 1 : 0;
        pending_wrap = false;
        cells.assign(static_cast<size_t>(c) * r, blank_cell());
        row_line_ids.resize(r);
        for (uint32_t y = 0; y < r; ++y) {
            row_line_ids[y] = next_line_id++;
        }
        row_wrapped_prev.assign(r, 0);
    }
};

void handle_v2_osc(kova_vt_session* s, std::string_view code, std::string_view payload);
void handle_v2_csi_query(kova_vt_session* s, char final_byte, const std::vector<int>& params);
void handle_v3_apc(kova_vt_session* s, std::string_view apc_payload);
void push_primary_scrollback_row(kova_vt_session* s, uint32_t row_idx);
void reflow_primary_and_selection(kova_vt_session* s, uint32_t new_cols, uint32_t new_rows);

} // namespace kova::terminal_internal

struct kova_vt_session {
    uint32_t cols = 80;
    uint32_t rows = 24;
    uint64_t next_logical_line_id = 1;
    kova::terminal_internal::ScreenPlane primary;
    kova::terminal_internal::ScreenPlane alternate;
    bool use_alternate = false;

    bool cursor_visible = true;
    bool app_cursor_keys = false;
    bool bracketed_paste = false;
    bool focus_reporting = false;
    bool mouse_sgr_1006 = false;
    bool sync_output_2026 = false;
    uint64_t clock_now_ms = 0;
    uint64_t sync_2026_started_ms = 0;

    uint32_t cur_fg = kova::terminal_internal::kDefaultFgRgb;
    uint32_t cur_bg = kova::terminal_internal::kDefaultBgRgb;
    uint8_t cur_attrs = 0;
    uint16_t cur_hyperlink_slot = 0;

    kova::terminal_internal::ParseState parse_state = kova::terminal_internal::ParseState::Ground;
    bool csi_private_question = false;
    bool osc_overflowed = false;
    bool apc_overflowed = false;
    std::string csi_buf;
    std::string osc_buf;
    std::string apc_buf;

    uint32_t utf8_acc = 0;
    uint8_t utf8_expected = 0;
    uint8_t utf8_seen = 0;

    std::vector<uint8_t> dirty_rows;
    std::vector<uint64_t> row_generations;
    uint64_t frame_generation = 1;
    uint64_t total_rx_bytes = 0;

    std::string window_title;
    uint32_t bell_count = 0;

    // KOV-1004: Device status / DA PTY reply queue with epoch dedup
    std::string pty_reply_queue;
    uint64_t last_dsr_query_byte = 0;

    // KOV-1008: Dual-budget scrollback, reflow-tracked selection & OSC security policy
    uint32_t scrollback_max_lines = 10000;
    uint64_t scrollback_max_bytes = 16ull * 1024ull * 1024ull;
    uint64_t scrollback_active_bytes = 0;
    uint64_t scrollback_evicted_lines = 0;
    uint64_t scrollback_saved_compressed_bytes = 0;
    uint32_t scrollback_compressed_lines = 0;
    std::deque<kova::terminal_internal::ScrollbackRow> scrollback;

    bool has_tracked_selection = false;
    kova::terminal_internal::TrackedSelectionAnchor sel_start_anchor;
    kova::terminal_internal::TrackedSelectionAnchor sel_end_anchor;
    uint32_t sel_view_start_row = 0;
    uint32_t sel_view_start_col = 0;
    uint32_t sel_view_end_row = 0;
    uint32_t sel_view_end_col = 0;

    kova_osc_security_policy_c_t osc_policy{false, false, 65536u, 2048u};
    std::string authorized_clipboard;
    std::vector<std::string> hyperlink_table; /* slot 1..N -> URI */
    uint32_t blocked_effects_count = 0;

    // KOV-1009: IME preedit buffer
    std::string ime_preedit;

    // KOV-1006, KOV-1010 & KOV-1018: Opt-in shell integration & out-of-band CommandBlock index
    bool shell_integration_opt_in = false;
    uint32_t shell_phase = KOVA_SHELL_PHASE_RAW_FALLBACK;
    std::string current_cwd = "~";
    uint64_t next_block_id = 1;
    std::vector<kova::terminal_internal::CommandBlockEntry> blocks;

    // KOV-1013: Kitty graphics protocol image store, budget & streaming chunk assembly
    kova_kitty_budget_c_t kitty_budget{2048u, 8ull * 1024ull * 1024ull, 32ull * 1024ull * 1024ull};
    uint64_t kitty_resident_bytes = 0;
    uint64_t kitty_reclaimed_bytes = 0;
    uint32_t next_kitty_auto_id = 1;
    kova::terminal_internal::KittyChunkAssembly kitty_chunk;
    std::vector<kova::terminal_internal::KittyImageEntry> kitty_images;

    kova::terminal_internal::ScreenPlane& plane() { return use_alternate ? alternate : primary; }
    const kova::terminal_internal::ScreenPlane& plane() const { return use_alternate ? alternate : primary; }

    void mark_row_dirty(uint32_t r) {
        if (r < dirty_rows.size()) dirty_rows[r] = 1;
        if (r < row_generations.size()) row_generations[r] += 1;
    }

    void mark_all_dirty() {
        std::fill(dirty_rows.begin(), dirty_rows.end(), 1);
        for (auto& g : row_generations) g += 1;
    }
};

struct kova_pty_actor {
    int master_fd = -1;
#if defined(__unix__) || defined(__APPLE__)
    pid_t child_pid = -1;
#else
    int child_pid = -1;
#endif
    bool child_exited = false;
    int exit_code = 0;
    size_t ring_capacity = 262144;
    std::deque<uint8_t> rx_ring;
    std::deque<uint8_t> tx_pending;
    uint64_t total_fed = 0;
    uint64_t dropped_bytes = 0;
    kova_vt_session_t* vt = nullptr;
};
