#include "terminal_vt_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <termios.h>
#include <unistd.h>
#endif

namespace kova::terminal_internal {

namespace {

bool cells_equal(const kova_vt_cell_c_t& a, const kova_vt_cell_c_t& b) {
    return a.codepoint == b.codepoint &&
           a.fg_rgb == b.fg_rgb &&
           a.bg_rgb == b.bg_rgb &&
           a.width == b.width &&
           a.attrs == b.attrs &&
           a.reserved == b.reserved;
}

bool is_default_blank_cell(const kova_vt_cell_c_t& c) {
    return c.codepoint == ' ' && c.fg_rgb == kDefaultFgRgb && c.bg_rgb == kDefaultBgRgb &&
           c.attrs == 0 && c.reserved == 0;
}

void enforce_scrollback_budget(kova_vt_session* s) {
    while (!s->scrollback.empty() &&
           (s->scrollback.size() > s->scrollback_max_lines ||
            s->scrollback_active_bytes > s->scrollback_max_bytes)) {
        const auto& front = s->scrollback.front();
        const size_t bytes = front.resident_bytes();
        s->scrollback_active_bytes =
            (s->scrollback_active_bytes >= bytes) ? (s->scrollback_active_bytes - bytes) : 0;
        if (front.compressed && s->scrollback_compressed_lines > 0) {
            s->scrollback_compressed_lines -= 1;
        }
        s->scrollback.pop_front();
        s->scrollback_evicted_lines += 1;
    }
}

bool is_allowed_osc8_uri(const kova_osc_security_policy_c_t& pol, std::string_view uri) {
    if (uri.empty()) return true;
    if (uri.size() > pol.max_osc8_uri_bytes) return false;
    for (unsigned char ch : uri) {
        if (ch <= 0x20 || ch == 0x7f) return false;
    }
    return uri.starts_with("https://") ||
           uri.starts_with("http://") ||
           uri.starts_with("mailto:");
}

std::string parse_osc7_file_uri_path(std::string_view uri) {
    if (!uri.starts_with("file://")) {
        return std::string(uri.substr(0, std::min<size_t>(uri.size(), 127)));
    }
    const size_t slash = uri.find('/', 7);
    if (slash == std::string_view::npos) return "/";
    std::string decoded;
    const std::string_view path = uri.substr(slash);
    for (size_t i = 0; i < path.size() && decoded.size() < 127; ++i) {
        if (path[i] == '%' && i + 2 < path.size()) {
            const auto hex_val = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            const int hi = hex_val(path[i + 1]);
            const int lo = hex_val(path[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(path[i]);
    }
    return decoded;
}

} // namespace

void push_primary_scrollback_row(kova_vt_session* s, uint32_t row_idx) {
    if (!s || row_idx >= s->primary.rows || s->scrollback_max_lines == 0 || s->scrollback_max_bytes == 0) {
        return;
    }
    ScrollbackRow rec;
    rec.logical_line_id = s->primary.row_line_ids[row_idx];
    rec.cols = s->primary.cols;
    rec.wrapped_continuation = (s->primary.row_wrapped_prev[row_idx] != 0);
    rec.compressed = false;
    const size_t base = static_cast<size_t>(row_idx) * s->primary.cols;
    rec.raw_cells.assign(s->primary.cells.begin() + static_cast<std::ptrdiff_t>(base),
                         s->primary.cells.begin() + static_cast<std::ptrdiff_t>(base + s->primary.cols));
    s->scrollback_active_bytes += rec.resident_bytes();
    s->scrollback.push_back(std::move(rec));
    enforce_scrollback_budget(s);
}

void reflow_primary_and_selection(kova_vt_session* s, uint32_t new_cols, uint32_t new_rows) {
    if (!s || new_cols == 0 || new_rows == 0) return;

    // Capture logical cursor anchor before reflow so cursor unwraps/wraps accurately too!
    TrackedSelectionAnchor cursor_anchor{};
    if (s->primary.cursor_row < s->primary.rows) {
        const uint64_t clid = s->primary.row_line_ids[s->primary.cursor_row];
        uint32_t cprefix = 0;
        for (int r = static_cast<int>(s->primary.cursor_row) - 1; r >= 0; --r) {
            if (s->primary.row_line_ids[static_cast<size_t>(r)] == clid) cprefix += s->primary.cols;
            else break;
        }
        for (int sb = static_cast<int>(s->scrollback.size()) - 1; sb >= 0; --sb) {
            if (s->scrollback[static_cast<size_t>(sb)].logical_line_id == clid) {
                cprefix += s->scrollback[static_cast<size_t>(sb)].cols;
            } else if (cprefix > 0) {
                break;
            }
        }
        cursor_anchor = {clid, cprefix + s->primary.cursor_col + (s->primary.pending_wrap ? 1u : 0u)};
    }

    struct LogicalLine {
        uint64_t line_id = 0;
        std::vector<kova_vt_cell_c_t> cells;
    };

    std::vector<LogicalLine> logicals;
    const auto append_visual_row = [&](uint64_t line_id, bool wrapped_prev,
                                       const std::vector<kova_vt_cell_c_t>& row_cells) {
        if (!logicals.empty() && (wrapped_prev || logicals.back().line_id == line_id)) {
            logicals.back().cells.insert(logicals.back().cells.end(), row_cells.begin(), row_cells.end());
        } else {
            logicals.push_back(LogicalLine{line_id, row_cells});
        }
    };

    std::vector<kova_vt_cell_c_t> tmp;
    for (const auto& sb_row : s->scrollback) {
        sb_row.materialize(tmp);
        append_visual_row(sb_row.logical_line_id, sb_row.wrapped_continuation, tmp);
    }

    // Find last non-blank row on primary screen so trailing empty viewport lines aren't turned into history
    int last_used_primary = static_cast<int>(s->primary.cursor_row);
    for (int r = static_cast<int>(s->primary.rows) - 1; r > last_used_primary; --r) {
        const size_t base = static_cast<size_t>(r) * s->primary.cols;
        bool non_blank = (s->primary.row_wrapped_prev[static_cast<size_t>(r)] != 0);
        for (uint32_t c = 0; c < s->primary.cols && !non_blank; ++c) {
            if (!is_default_blank_cell(s->primary.cells[base + c])) non_blank = true;
        }
        if (non_blank) {
            last_used_primary = r;
            break;
        }
    }

    for (int r = 0; r <= last_used_primary && r < static_cast<int>(s->primary.rows); ++r) {
        const size_t base = static_cast<size_t>(r) * s->primary.cols;
        tmp.assign(s->primary.cells.begin() + static_cast<std::ptrdiff_t>(base),
                   s->primary.cells.begin() + static_cast<std::ptrdiff_t>(base + s->primary.cols));
        append_visual_row(s->primary.row_line_ids[static_cast<size_t>(r)],
                          s->primary.row_wrapped_prev[static_cast<size_t>(r)] != 0, tmp);
    }

    // Trim trailing default blanks on each logical line while preserving content & tracked selection span
    for (auto& ll : logicals) {
        size_t keep = ll.cells.size();
        while (keep > 0 && is_default_blank_cell(ll.cells[keep - 1])) {
            --keep;
        }
        if (s->has_tracked_selection) {
            if (ll.line_id == s->sel_start_anchor.logical_line_id) {
                keep = std::max<size_t>(keep, s->sel_start_anchor.logical_col);
            }
            if (ll.line_id == s->sel_end_anchor.logical_line_id) {
                keep = std::max<size_t>(keep, s->sel_end_anchor.logical_col);
            }
        }
        ll.cells.resize(keep);
    }

    struct VisualWrappedRow {
        uint64_t line_id = 0;
        bool wrapped_prev = false;
        uint32_t logical_offset_start = 0;
        std::vector<kova_vt_cell_c_t> cells;
    };

    std::vector<VisualWrappedRow> visual_rows;
    for (const auto& ll : logicals) {
        if (ll.cells.empty()) {
            VisualWrappedRow vr;
            vr.line_id = ll.line_id;
            vr.wrapped_prev = false;
            vr.logical_offset_start = 0;
            vr.cells.assign(new_cols, blank_cell());
            visual_rows.push_back(std::move(vr));
            continue;
        }
        uint32_t idx = 0;
        bool first_seg = true;
        while (idx < ll.cells.size()) {
            VisualWrappedRow vr;
            vr.line_id = ll.line_id;
            vr.wrapped_prev = !first_seg;
            vr.logical_offset_start = idx;
            vr.cells.assign(new_cols, blank_cell());
            first_seg = false;

            uint32_t col = 0;
            while (col < new_cols && idx < ll.cells.size()) {
                const auto& cell = ll.cells[idx];
                if ((cell.attrs & KOVA_VT_ATTR_WIDE_CONT) != 0) {
                    ++idx;
                    continue;
                }
                if (cell.width == 2) {
                    if (col + 2 > new_cols) break;
                    vr.cells[col] = cell;
                    vr.cells[col + 1] = kova_vt_cell_c_t{
                        0, cell.fg_rgb, cell.bg_rgb, 0,
                        static_cast<uint8_t>(cell.attrs | KOVA_VT_ATTR_WIDE_CONT),
                        cell.reserved};
                    col += 2;
                    idx += (idx + 1 < ll.cells.size() &&
                            (ll.cells[idx + 1].attrs & KOVA_VT_ATTR_WIDE_CONT) != 0)
                               ? 2u
                               : 1u;
                } else {
                    vr.cells[col] = cell;
                    col += 1;
                    idx += 1;
                }
            }
            visual_rows.push_back(std::move(vr));
        }
    }

    const size_t total_vis = visual_rows.size();
    const size_t primary_count = std::min<size_t>(total_vis, new_rows);
    const size_t sb_count = total_vis - primary_count;

    s->scrollback.clear();
    s->scrollback_active_bytes = 0;
    s->scrollback_compressed_lines = 0;
    for (size_t i = 0; i < sb_count; ++i) {
        ScrollbackRow sr;
        sr.logical_line_id = visual_rows[i].line_id;
        sr.cols = new_cols;
        sr.wrapped_continuation = visual_rows[i].wrapped_prev;
        sr.raw_cells = std::move(visual_rows[i].cells);
        s->scrollback_active_bytes += sr.resident_bytes();
        s->scrollback.push_back(std::move(sr));
    }
    enforce_scrollback_budget(s);

    s->primary.cols = new_cols;
    s->primary.rows = new_rows;
    s->primary.scroll_top = 0;
    s->primary.scroll_bottom = new_rows - 1;
    s->primary.pending_wrap = false;
    s->primary.cells.assign(static_cast<size_t>(new_cols) * new_rows, blank_cell());
    s->primary.row_line_ids.resize(new_rows);
    s->primary.row_wrapped_prev.assign(new_rows, 0);

    for (size_t r = 0; r < primary_count; ++r) {
        const auto& vr = visual_rows[sb_count + r];
        std::memcpy(&s->primary.cells[r * new_cols], vr.cells.data(),
                    new_cols * sizeof(kova_vt_cell_c_t));
        s->primary.row_line_ids[r] = vr.line_id;
        s->primary.row_wrapped_prev[r] = vr.wrapped_prev ? 1 : 0;
    }
    for (size_t r = primary_count; r < new_rows; ++r) {
        s->primary.row_line_ids[r] = s->next_logical_line_id++;
        s->primary.row_wrapped_prev[r] = 0;
    }
    const auto resolve_anchor = [&](const TrackedSelectionAnchor& anc,
                                    uint32_t& out_r, uint32_t& out_c) -> bool {
        bool found = false;
        out_r = 0;
        out_c = 0;
        for (size_t r = 0; r < primary_count; ++r) {
            const auto& vr = visual_rows[sb_count + r];
            if (vr.line_id == anc.logical_line_id) {
                const uint32_t next_start = (sb_count + r + 1 < total_vis &&
                                             visual_rows[sb_count + r + 1].line_id == anc.logical_line_id)
                    ? visual_rows[sb_count + r + 1].logical_offset_start
                    : (vr.logical_offset_start + new_cols);
                if (anc.logical_col >= vr.logical_offset_start && anc.logical_col <= next_start) {
                    out_r = static_cast<uint32_t>(r);
                    out_c = std::min(new_cols, anc.logical_col - vr.logical_offset_start);
                    found = true;
                    if (anc.logical_col < next_start) return true;
                }
            }
        }
        return found;
    };

    uint32_t cr = 0, cc = 0;
    if (cursor_anchor.logical_line_id > 0 && resolve_anchor(cursor_anchor, cr, cc)) {
        if (cc >= new_cols) {
            s->primary.cursor_row = cr;
            s->primary.cursor_col = new_cols - 1;
            s->primary.pending_wrap = true;
        } else {
            s->primary.cursor_row = cr;
            s->primary.cursor_col = cc;
        }
    } else {
        s->primary.cursor_row = static_cast<uint32_t>(
            primary_count > 0 ? std::min<size_t>(primary_count - 1, new_rows - 1) : 0);
        s->primary.cursor_col = std::min(s->primary.cursor_col, new_cols - 1);
    }

    if (s->has_tracked_selection) {
        (void)resolve_anchor(s->sel_start_anchor, s->sel_view_start_row, s->sel_view_start_col);
        (void)resolve_anchor(s->sel_end_anchor, s->sel_view_end_row, s->sel_view_end_col);
    }
}

void handle_v2_csi_query(kova_vt_session* s, char final_byte, const std::vector<int>& params) {
    if (!s) return;
    if (final_byte == 'n') {
        const int code = params.empty() ? 0 : params[0];
        if ((code == 5 || code == 6) && s->total_rx_bytes > s->last_dsr_query_byte) {
            s->last_dsr_query_byte = s->total_rx_bytes;
            if (code == 5) {
                s->pty_reply_queue.append("\x1b[0n");
            } else {
                const auto& p = s->plane();
                s->pty_reply_queue.append(
                    "\x1b[" + std::to_string(p.cursor_row + 1) + ";" +
                    std::to_string(p.cursor_col + 1) + "R");
            }
        }
    } else if (final_byte == 'c') {
        const int code = params.empty() ? 0 : params[0];
        if (code == 0 && s->total_rx_bytes > s->last_dsr_query_byte) {
            s->last_dsr_query_byte = s->total_rx_bytes;
            s->pty_reply_queue.append("\x1b[?62;22c");
        }
    }
}

void handle_v2_osc(kova_vt_session* s, std::string_view code, std::string_view payload) {
    if (!s) return;

    // KOV-1008: OSC 52 clipboard policy (default fail-closed!)
    if (code == "52") {
        const size_t sep = payload.find(';');
        const std::string_view data = (sep == std::string_view::npos)
            ? payload
            : payload.substr(sep + 1);
        if (data == "?") {
            if (!s->osc_policy.allow_osc52_read) {
                s->blocked_effects_count += 1;
            }
            return;
        }
        if (!s->osc_policy.allow_osc52_write || data.size() > s->osc_policy.max_osc52_bytes) {
            s->blocked_effects_count += 1;
            return;
        }
        s->authorized_clipboard.assign(data);
        return;
    }

    // KOV-1008: OSC 8;params;URI hyperlink whitelist & length limit
    if (code == "8") {
        const size_t sep = payload.find(';');
        if (sep == std::string_view::npos) return;
        const std::string_view uri = payload.substr(sep + 1);
        if (uri.empty()) {
            s->cur_hyperlink_slot = 0;
            return;
        }
        if (!is_allowed_osc8_uri(s->osc_policy, uri)) {
            s->cur_hyperlink_slot = 0;
            s->blocked_effects_count += 1;
            return;
        }
        if (s->hyperlink_table.size() < 65000) {
            s->hyperlink_table.emplace_back(uri);
            s->cur_hyperlink_slot = static_cast<uint16_t>(s->hyperlink_table.size());
        }
        return;
    }

    // KOV-1006: Opt-in OSC 7 working directory & OSC 133 / OSC 633 shell integration blocks
    if (code == "7") {
        if (!s->shell_integration_opt_in) return;
        s->current_cwd = parse_osc7_file_uri_path(payload);
        return;
    }

    if (code == "133" || code == "633") {
        if (!s->shell_integration_opt_in || s->use_alternate) {
            s->shell_phase = KOVA_SHELL_PHASE_RAW_FALLBACK;
            return;
        }
        if (payload.empty()) return;
        const char kind = payload[0];
        const std::string_view rest = (payload.size() > 2 && payload[1] == ';')
            ? payload.substr(2)
            : std::string_view{};

        if (kind == 'A') {
            CommandBlockEntry b;
            b.block_id = s->next_block_id++;
            b.prompt_start_byte_seq = s->total_rx_bytes;
            b.cwd = s->current_cwd;
            s->blocks.push_back(std::move(b));
            s->shell_phase = KOVA_SHELL_PHASE_PROMPT_ACTIVE;
        } else if (kind == 'B') {
            if (s->blocks.empty() || s->blocks.back().finished) {
                s->shell_phase = KOVA_SHELL_PHASE_RAW_FALLBACK;
                return;
            }
            s->blocks.back().input_start_byte_seq = s->total_rx_bytes;
            s->shell_phase = KOVA_SHELL_PHASE_COMMAND_IDLE;
        } else if (kind == 'E' && code == "633") {
            if (!s->blocks.empty() && !s->blocks.back().finished) {
                s->blocks.back().command_line.assign(
                    rest.substr(0, std::min<size_t>(rest.size(), 255)));
            }
        } else if (kind == 'P' && code == "633") {
            if (rest.starts_with("Cwd=")) {
                s->current_cwd.assign(rest.substr(4, std::min<size_t>(rest.size() - 4, 127)));
            }
        } else if (kind == 'C') {
            if (s->blocks.empty()) {
                s->shell_phase = KOVA_SHELL_PHASE_RAW_FALLBACK;
                return;
            }
            auto& cur = s->blocks.back();
            cur.exec_start_byte_seq = s->total_rx_bytes;
            cur.exec_started_ms = s->clock_now_ms;
            s->shell_phase = KOVA_SHELL_PHASE_EXECUTING;
        } else if (kind == 'D') {
            if (s->blocks.empty()) return;
            auto& cur = s->blocks.back();
            if (!cur.finished && cur.exec_start_byte_seq > 0) {
                int ec = 0;
                bool neg = false;
                for (char ch : rest) {
                    if (ch == '-') neg = true;
                    else if (ch >= '0' && ch <= '9') ec = ec * 10 + (ch - '0');
                    else if (ch == ';') break;
                }
                cur.exit_code = neg ? -ec : ec;
                cur.finish_byte_seq = s->total_rx_bytes;
                cur.duration_ms = (s->clock_now_ms >= cur.exec_started_ms)
                    ? (s->clock_now_ms - cur.exec_started_ms)
                    : 0;
                cur.finished = true;
                s->shell_phase = KOVA_SHELL_PHASE_FINISHED;
            }
        }
    }
}

} // namespace kova::terminal_internal

struct kova_vt_search {
    struct RowText {
        int32_t row_index = 0;
        std::vector<uint32_t> codepoints;
    };
    std::vector<uint32_t> needle_cps;
    std::vector<RowText> snapshot_rows;
    size_t cursor = 0;
    uint32_t status = KOVA_SEARCH_RUNNING;
    std::vector<kova_vt_search_match_c_t> matches;
};

struct kova_terminal_renderer_v2 {
    bool initialized = false;
    uint32_t cached_cols = 0;
    uint32_t cached_rows = 0;
    uint32_t cached_tex_w = 0;
    uint32_t cached_tex_h = 0;
    std::vector<uint64_t> presented_row_gens;

    uint32_t prev_cursor_col = 0;
    uint32_t prev_cursor_row = 0;
    bool prev_cursor_visible = false;

    int32_t prev_sel_sr = -1;
    int32_t prev_sel_sc = -1;
    int32_t prev_sel_er = -1;
    int32_t prev_sel_ec = -1;

    std::array<uint64_t, 3> staging_fences{{0, 0, 0}};
    uint32_t staging_cursor = 0;
};

namespace {

std::vector<uint32_t> decode_utf8_scalars(std::string_view s) {
    std::vector<uint32_t> out;
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 < 0x80) {
            out.push_back(b0);
            i += 1;
        } else if ((b0 & 0xe0) == 0xc0 && i + 1 < s.size()) {
            out.push_back(((b0 & 0x1fu) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3fu));
            i += 2;
        } else if ((b0 & 0xf0) == 0xe0 && i + 2 < s.size()) {
            out.push_back(((b0 & 0x0fu) << 12) |
                          ((static_cast<uint8_t>(s[i + 1]) & 0x3fu) << 6) |
                          (static_cast<uint8_t>(s[i + 2]) & 0x3fu));
            i += 3;
        } else if ((b0 & 0xf8) == 0xf0 && i + 3 < s.size()) {
            out.push_back(((b0 & 0x07u) << 18) |
                          ((static_cast<uint8_t>(s[i + 1]) & 0x3fu) << 12) |
                          ((static_cast<uint8_t>(s[i + 2]) & 0x3fu) << 6) |
                          (static_cast<uint8_t>(s[i + 3]) & 0x3fu));
            i += 4;
        } else {
            i += 1;
        }
    }
    return out;
}

void copy_str_to_c_buf(std::string_view src, char* out_buf, size_t buf_cap) {
    if (!out_buf || buf_cap == 0) return;
    const size_t n = std::min(src.size(), buf_cap - 1);
    std::memcpy(out_buf, src.data(), n);
    out_buf[n] = '\0';
}

} // namespace

extern "C" {

/* KOV-1004 */
uint32_t kova_pty_platform_backend_kind(void) {
#if defined(_WIN32)
    return KOVA_PTY_BACKEND_WINDOWS_CONPTY;
#elif defined(__APPLE__)
    return KOVA_PTY_BACKEND_MACOS_OPENPTY;
#else
    return KOVA_PTY_BACKEND_LINUX_OPENPTY;
#endif
}

size_t kova_vt_session_encode_mouse_sgr(const kova_vt_session_t* session,
                                        uint8_t button,
                                        uint8_t action,
                                        uint32_t col_zero_based,
                                        uint32_t row_zero_based,
                                        uint8_t modifiers,
                                        uint8_t* out_bytes,
                                        size_t buf_cap) {
    if (!session || !session->mouse_sgr_1006) return 0;
    int code = static_cast<int>(button & 0x03u);
    char final_ch = 'M';
    if (action == KOVA_MOUSE_ACT_DRAG) code += 32;
    else if (action == KOVA_MOUSE_ACT_RELEASE) final_ch = 'm';
    else if (action == KOVA_MOUSE_ACT_WHEEL_UP) code = 64;
    else if (action == KOVA_MOUSE_ACT_WHEEL_DOWN) code = 65;

    if ((modifiers & 0x01u) != 0) code += 4;  /* Shift */
    if ((modifiers & 0x04u) != 0) code += 8;  /* Alt */
    if ((modifiers & 0x02u) != 0) code += 16; /* Ctrl */

    const std::string seq = "\x1b[<" + std::to_string(code) + ";" +
                            std::to_string(col_zero_based + 1) + ";" +
                            std::to_string(row_zero_based + 1) + final_ch;
    if (out_bytes && buf_cap >= seq.size()) {
        std::memcpy(out_bytes, seq.data(), seq.size());
    }
    return seq.size();
}

size_t kova_vt_session_encode_focus(const kova_vt_session_t* session,
                                    bool focused,
                                    uint8_t* out_bytes,
                                    size_t buf_cap) {
    if (!session || !session->focus_reporting) return 0;
    const char* seq = focused ? "\x1b[I" : "\x1b[O";
    if (out_bytes && buf_cap >= 3) {
        std::memcpy(out_bytes, seq, 3);
    }
    return 3;
}

size_t kova_vt_session_encode_paste(const kova_vt_session_t* session,
                                    const char* utf8_text,
                                    size_t utf8_len,
                                    uint8_t* out_bytes,
                                    size_t buf_cap) {
    if (!session || (!utf8_text && utf8_len > 0)) return 0;
    std::string clean;
    clean.reserve(utf8_len + 16);
    if (session->bracketed_paste) clean.append("\x1b[200~");
    for (size_t i = 0; i < utf8_len; ++i) {
        const unsigned char b = static_cast<unsigned char>(utf8_text[i]);
        if (b != 0x00 && b != 0x1b) {
            clean.push_back(static_cast<char>(b));
        }
    }
    if (session->bracketed_paste) clean.append("\x1b[201~");
    if (out_bytes && buf_cap >= clean.size() && !clean.empty()) {
        std::memcpy(out_bytes, clean.data(), clean.size());
    }
    return clean.size();
}

size_t kova_vt_session_drain_pty_reply(kova_vt_session_t* session,
                                       uint8_t* out_bytes,
                                       size_t buf_cap) {
    if (!session || session->pty_reply_queue.empty()) return 0;
    const size_t n = session->pty_reply_queue.size();
    if (out_bytes && buf_cap >= n) {
        std::memcpy(out_bytes, session->pty_reply_queue.data(), n);
        session->pty_reply_queue.clear();
    }
    return n;
}

/* KOV-1008 */
bool kova_vt_session_set_scrollback_budget(kova_vt_session_t* session,
                                           uint32_t max_lines,
                                           uint64_t max_bytes) {
    if (!session) return false;
    session->scrollback_max_lines = max_lines;
    session->scrollback_max_bytes = max_bytes;
    while (!session->scrollback.empty() &&
           (session->scrollback.size() > max_lines ||
            session->scrollback_active_bytes > max_bytes)) {
        const auto& front = session->scrollback.front();
        const size_t b = front.resident_bytes();
        session->scrollback_active_bytes =
            (session->scrollback_active_bytes >= b) ? (session->scrollback_active_bytes - b) : 0;
        if (front.compressed && session->scrollback_compressed_lines > 0) {
            session->scrollback_compressed_lines -= 1;
        }
        session->scrollback.pop_front();
        session->scrollback_evicted_lines += 1;
    }
    return true;
}

bool kova_vt_session_scrollback_stats(const kova_vt_session_t* session,
                                      kova_scrollback_stats_c_t* out_stats) {
    if (!session || !out_stats) return false;
    *out_stats = {
        static_cast<uint32_t>(session->scrollback.size()),
        session->scrollback_compressed_lines,
        session->scrollback_active_bytes,
        session->scrollback_evicted_lines,
        session->scrollback_saved_compressed_bytes,
    };
    return true;
}

uint64_t kova_vt_session_idle_compress_scrollback(kova_vt_session_t* session) {
    if (!session) return 0;
    uint64_t saved_now = 0;
    for (auto& row : session->scrollback) {
        if (row.compressed || row.raw_cells.empty()) continue;
        const size_t before = row.resident_bytes();
        std::vector<kova::terminal_internal::RleCellRun> runs;
        for (const auto& cell : row.raw_cells) {
            if (!runs.empty() && runs.back().repeat < 65535u &&
                kova::terminal_internal::cells_equal(runs.back().cell, cell)) {
                runs.back().repeat += 1;
            } else {
                runs.push_back({cell, 1});
            }
        }
        const size_t after = runs.size() * sizeof(kova::terminal_internal::RleCellRun);
        if (after < before) {
            row.rle_runs = std::move(runs);
            row.rle_runs.shrink_to_fit();
            std::vector<kova_vt_cell_c_t>().swap(row.raw_cells);
            row.compressed = true;
            const uint64_t delta = before - after;
            session->scrollback_active_bytes =
                (session->scrollback_active_bytes >= delta) ? (session->scrollback_active_bytes - delta) : 0;
            session->scrollback_saved_compressed_bytes += delta;
            session->scrollback_compressed_lines += 1;
            saved_now += delta;
        }
    }
    return saved_now;
}

bool kova_vt_session_read_scrollback_row(const kova_vt_session_t* session,
                                         uint32_t index_from_oldest,
                                         kova_vt_cell_c_t* out_cells,
                                         size_t max_cells) {
    if (!session || !out_cells || index_from_oldest >= session->scrollback.size()) return false;
    std::vector<kova_vt_cell_c_t> tmp;
    session->scrollback[index_from_oldest].materialize(tmp);
    if (max_cells < tmp.size()) return false;
    std::memcpy(out_cells, tmp.data(), tmp.size() * sizeof(kova_vt_cell_c_t));
    return true;
}

bool kova_vt_session_set_tracked_selection(kova_vt_session_t* session,
                                           uint32_t start_row,
                                           uint32_t start_col,
                                           uint32_t end_row,
                                           uint32_t end_col) {
    if (!session || start_row >= session->rows || end_row >= session->rows) return false;
    const auto compute_logical_anchor = [&](uint32_t vr, uint32_t vc) {
        const uint64_t lid = session->primary.row_line_ids[vr];
        uint32_t prefix_cols = 0;
        int r = static_cast<int>(vr) - 1;
        while (r >= 0 && session->primary.row_line_ids[static_cast<size_t>(r)] == lid) {
            prefix_cols += session->primary.cols;
            --r;
        }
        for (int sb = static_cast<int>(session->scrollback.size()) - 1; sb >= 0; --sb) {
            if (session->scrollback[static_cast<size_t>(sb)].logical_line_id == lid) {
                prefix_cols += session->scrollback[static_cast<size_t>(sb)].cols;
            } else if (prefix_cols > 0) {
                break;
            }
        }
        return kova::terminal_internal::TrackedSelectionAnchor{lid, prefix_cols + vc};
    };

    session->has_tracked_selection = true;
    session->sel_start_anchor = compute_logical_anchor(start_row, start_col);
    session->sel_end_anchor = compute_logical_anchor(end_row, end_col);
    session->sel_view_start_row = start_row;
    session->sel_view_start_col = start_col;
    session->sel_view_end_row = end_row;
    session->sel_view_end_col = end_col;
    return true;
}

bool kova_vt_session_get_tracked_selection(const kova_vt_session_t* session,
                                           uint32_t* out_start_row,
                                           uint32_t* out_start_col,
                                           uint32_t* out_end_row,
                                           uint32_t* out_end_col) {
    if (!session || !session->has_tracked_selection) return false;
    if (out_start_row) *out_start_row = session->sel_view_start_row;
    if (out_start_col) *out_start_col = session->sel_view_start_col;
    if (out_end_row) *out_end_row = session->sel_view_end_row;
    if (out_end_col) *out_end_col = session->sel_view_end_col;
    return true;
}

kova_vt_search_t* kova_vt_search_create(const kova_vt_session_t* session,
                                        const char* utf8_needle,
                                        size_t needle_len) {
    if (!session || !utf8_needle || needle_len == 0) return nullptr;
    auto* q = new kova_vt_search();
    q->needle_cps = decode_utf8_scalars(std::string_view(utf8_needle, needle_len));
    if (q->needle_cps.empty()) {
        delete q;
        return nullptr;
    }

    const int32_t sb_n = static_cast<int32_t>(session->scrollback.size());
    q->snapshot_rows.reserve(session->scrollback.size() + session->rows);
    std::vector<kova_vt_cell_c_t> tmp;
    for (int32_t i = 0; i < sb_n; ++i) {
        session->scrollback[static_cast<size_t>(i)].materialize(tmp);
        kova_vt_search::RowText rt;
        rt.row_index = i - sb_n;
        rt.codepoints.reserve(tmp.size());
        for (const auto& c : tmp) {
            if ((c.attrs & KOVA_VT_ATTR_WIDE_CONT) == 0) rt.codepoints.push_back(c.codepoint);
        }
        q->snapshot_rows.push_back(std::move(rt));
    }
    const auto& p = session->plane();
    for (uint32_t r = 0; r < session->rows; ++r) {
        kova_vt_search::RowText rt;
        rt.row_index = static_cast<int32_t>(r);
        rt.codepoints.reserve(session->cols);
        for (uint32_t c = 0; c < session->cols; ++c) {
            const auto& cell = p.cells[static_cast<size_t>(r) * session->cols + c];
            if ((cell.attrs & KOVA_VT_ATTR_WIDE_CONT) == 0) rt.codepoints.push_back(cell.codepoint);
        }
        q->snapshot_rows.push_back(std::move(rt));
    }
    if (q->snapshot_rows.empty()) q->status = KOVA_SEARCH_COMPLETED;
    return q;
}

void kova_vt_search_destroy(kova_vt_search_t* search) {
    delete search;
}

uint32_t kova_vt_search_tick(kova_vt_search_t* search, uint32_t max_rows_budget) {
    if (!search) return KOVA_SEARCH_CANCELED;
    if (search->status != KOVA_SEARCH_RUNNING) return search->status;

    const size_t step = std::max<size_t>(1, max_rows_budget);
    const size_t limit = std::min(search->snapshot_rows.size(), search->cursor + step);
    const size_t m = search->needle_cps.size();

    for (; search->cursor < limit; ++search->cursor) {
        const auto& rt = search->snapshot_rows[search->cursor];
        if (rt.codepoints.size() < m) continue;
        for (size_t pos = 0; pos + m <= rt.codepoints.size(); ++pos) {
            bool eq = true;
            for (size_t k = 0; k < m; ++k) {
                if (rt.codepoints[pos + k] != search->needle_cps[k]) {
                    eq = false;
                    break;
                }
            }
            if (eq) {
                search->matches.push_back({
                    rt.row_index,
                    static_cast<uint32_t>(pos),
                    static_cast<uint32_t>(pos + m),
                });
            }
        }
    }
    if (search->cursor >= search->snapshot_rows.size()) {
        search->status = KOVA_SEARCH_COMPLETED;
    }
    return search->status;
}

void kova_vt_search_cancel(kova_vt_search_t* search) {
    if (search && search->status == KOVA_SEARCH_RUNNING) {
        search->status = KOVA_SEARCH_CANCELED;
    }
}

uint32_t kova_vt_search_status(const kova_vt_search_t* search) {
    return search ? search->status : KOVA_SEARCH_CANCELED;
}

size_t kova_vt_search_match_count(const kova_vt_search_t* search) {
    return search ? search->matches.size() : 0u;
}

bool kova_vt_search_get_match(const kova_vt_search_t* search,
                              size_t index,
                              kova_vt_search_match_c_t* out_match) {
    if (!search || !out_match || index >= search->matches.size()) return false;
    *out_match = search->matches[index];
    return true;
}

void kova_vt_session_set_osc_policy(kova_vt_session_t* session,
                                    const kova_osc_security_policy_c_t* policy) {
    if (session && policy) session->osc_policy = *policy;
}

size_t kova_vt_session_last_authorized_clipboard(const kova_vt_session_t* session,
                                                 char* out_buf,
                                                 size_t buf_cap) {
    if (!session) return 0;
    copy_str_to_c_buf(session->authorized_clipboard, out_buf, buf_cap);
    return session->authorized_clipboard.size();
}

size_t kova_vt_session_cell_hyperlink(const kova_vt_session_t* session,
                                      uint32_t col,
                                      uint32_t row,
                                      char* out_buf,
                                      size_t buf_cap) {
    if (!session || row >= session->rows || col >= session->cols) return 0;
    const auto& cell = session->plane().cells[static_cast<size_t>(row) * session->cols + col];
    if (cell.reserved == 0 || cell.reserved > session->hyperlink_table.size()) return 0;
    const auto& uri = session->hyperlink_table[cell.reserved - 1];
    copy_str_to_c_buf(uri, out_buf, buf_cap);
    return uri.size();
}

uint32_t kova_vt_session_blocked_effects_count(const kova_vt_session_t* session) {
    return session ? session->blocked_effects_count : 0u;
}

/* KOV-1005 */
uint64_t kova_vt_session_row_generation(const kova_vt_session_t* session, uint32_t row) {
    if (!session || row >= session->row_generations.size()) return 0;
    return session->row_generations[row];
}

void kova_vt_session_set_clock_ms(kova_vt_session_t* session, uint64_t now_ms) {
    if (session) session->clock_now_ms = now_ms;
}

kova_terminal_renderer_v2_t* kova_terminal_renderer_v2_create(void) {
    return new kova_terminal_renderer_v2();
}

void kova_terminal_renderer_v2_destroy(kova_terminal_renderer_v2_t* renderer) {
    delete renderer;
}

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
    kova_terminal_render_v2_stats_c_t* out_stats) {
    if (!renderer || !dev || !shared_atlas || !session) return false;

    session->clock_now_ms = now_ms;
    if (session->sync_output_2026) {
        const uint64_t elapsed = (now_ms >= session->sync_2026_started_ms)
            ? (now_ms - session->sync_2026_started_ms)
            : 0u;
        if (elapsed < sync_timeout_ms) {
            if (out_stats) *out_stats = {0, 0, 0, 0, false, true};
            return true;
        }
        // DEC 2026 safety timeout expired -> release hold and render atomically!
        session->sync_output_2026 = false;
    }

    // Acquire non-blocking triple-buffered staging slot
    uint32_t chosen_slot = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t idx = (renderer->staging_cursor + i) % 3;
        if (completed_gpu_fence >= renderer->staging_fences[idx]) {
            chosen_slot = idx;
            break;
        }
    }
    if (chosen_slot == 0xFFFFFFFFu) {
        return false; // All 3 GPU staging buffers in flight; do not block UI thread!
    }

    const float cw = (opts && opts->cell_width_px > 1.0f) ? opts->cell_width_px : 8.0f;
    const float ch = (opts && opts->cell_height_px > 1.0f) ? opts->cell_height_px : 17.0f;
    const float font_px = (opts && opts->font_size_px > 1.0f) ? opts->font_size_px : 13.0f;
    const float pad = (opts && opts->padding_px >= 0.0f) ? opts->padding_px : 6.0f;

    const int32_t sel_sr = opts ? opts->sel_start_row : -1;
    const int32_t sel_sc = opts ? opts->sel_start_col : -1;
    const int32_t sel_er = opts ? opts->sel_end_row : -1;
    const int32_t sel_ec = opts ? opts->sel_end_col : -1;

    kova_vt_state_snapshot_c_t st{};
    (void)kova_vt_session_snapshot_state(session, &st);

    const bool full_invalidate = !renderer->initialized ||
                                 renderer->cached_cols != session->cols ||
                                 renderer->cached_rows != session->rows ||
                                 renderer->cached_tex_w != target_tex.width ||
                                 renderer->cached_tex_h != target_tex.height;

    if (full_invalidate) {
        if (!kova_gpu_clear_texture(dev, target_tex, {13, 17, 23, 255})) return false;
        renderer->initialized = true;
        renderer->cached_cols = session->cols;
        renderer->cached_rows = session->rows;
        renderer->cached_tex_w = target_tex.width;
        renderer->cached_tex_h = target_tex.height;
        renderer->presented_row_gens.assign(session->rows, 0);
    }

    const bool cursor_changed = full_invalidate ||
                                (st.cursor_col != renderer->prev_cursor_col) ||
                                (st.cursor_row != renderer->prev_cursor_row) ||
                                (st.cursor_visible != renderer->prev_cursor_visible);
    const bool sel_changed = full_invalidate ||
                             (sel_sr != renderer->prev_sel_sr) ||
                             (sel_sc != renderer->prev_sel_sc) ||
                             (sel_er != renderer->prev_sel_er) ||
                             (sel_ec != renderer->prev_sel_ec);

    std::vector<uint8_t> repaint_row(session->rows, 0);
    uint32_t dirty_count = 0;
    for (uint32_t r = 0; r < session->rows; ++r) {
        bool need = full_invalidate || (session->row_generations[r] != renderer->presented_row_gens[r]);
        if (cursor_changed &&
            ((renderer->prev_cursor_visible && r == renderer->prev_cursor_row) ||
             (st.cursor_visible && r == st.cursor_row))) {
            need = true;
        }
        if (sel_changed) {
            const int ir = static_cast<int>(r);
            const bool in_old = (renderer->prev_sel_sr >= 0 &&
                                 ir >= renderer->prev_sel_sr && ir <= renderer->prev_sel_er);
            const bool in_new = (sel_sr >= 0 && ir >= sel_sr && ir <= sel_er);
            if (in_old || in_new) need = true;
        }
        if (need) {
            repaint_row[r] = 1;
            ++dirty_count;
        }
    }

    if (dirty_count == 0) {
        if (out_stats) *out_stats = {0, 0, 0, chosen_slot, true, false};
        return true;
    }

    renderer->staging_fences[chosen_slot] = submit_gpu_fence;
    renderer->staging_cursor = (chosen_slot + 1) % 3;

    uint32_t bg_draws = 0;
    uint32_t glyph_draws = 0;
    std::vector<kova_vt_cell_c_t> row_cells(session->cols);

    for (uint32_t r = 0; r < session->rows; ++r) {
        if (!repaint_row[r]) continue;
        const float y0 = pad + static_cast<float>(r) * ch;
        if (!full_invalidate) {
            // Clear strictly this dirty row's horizontal strip to terminal background
            (void)kova_render_2d_fill_rounded_rect(
                dev, target_tex,
                {0.0f, y0, static_cast<float>(target_tex.width), ch},
                0.0f, {13, 17, 23, 255});
        }
        if (!kova_vt_session_read_row(session, r, row_cells.data(), row_cells.size())) continue;

        uint32_t span_start = 0;
        uint32_t span_len = 0;
        uint32_t span_rgb = kova::terminal_internal::kDefaultBgRgb;
        const auto flush_bg_span = [&]() {
            if (span_len == 0) return;
            const kova_ui_rgba_c_t col{
                static_cast<uint8_t>((span_rgb >> 16) & 0xffu),
                static_cast<uint8_t>((span_rgb >> 8) & 0xffu),
                static_cast<uint8_t>(span_rgb & 0xffu),
                255,
            };
            (void)kova_render_2d_fill_rounded_rect(
                dev, target_tex,
                {pad + static_cast<float>(span_start) * cw, y0, static_cast<float>(span_len) * cw, ch},
                0.0f, col);
            ++bg_draws;
            span_len = 0;
        };

        for (uint32_t c = 0; c < session->cols; ++c) {
            const auto& cell = row_cells[c];
            const bool rev = (cell.attrs & KOVA_VT_ATTR_REVERSE) != 0;
            const uint32_t eff_bg = rev ? cell.fg_rgb : cell.bg_rgb;
            if (eff_bg != kova::terminal_internal::kDefaultBgRgb) {
                if (span_len > 0 && eff_bg == span_rgb) {
                    ++span_len;
                } else {
                    flush_bg_span();
                    span_start = c;
                    span_len = 1;
                    span_rgb = eff_bg;
                }
            } else {
                flush_bg_span();
            }
        }
        flush_bg_span();

        if (sel_sr >= 0 && sel_er >= sel_sr) {
            const int ir = static_cast<int>(r);
            if (ir >= sel_sr && ir <= sel_er) {
                const int sc = (ir == sel_sr) ? std::max(0, sel_sc) : 0;
                const int ec = (ir == sel_er)
                    ? std::min(static_cast<int>(session->cols), sel_ec)
                    : static_cast<int>(session->cols);
                if (ec > sc) {
                    (void)kova_render_2d_fill_rounded_rect(
                        dev, target_tex,
                        {pad + static_cast<float>(sc) * cw, y0, static_cast<float>(ec - sc) * cw, ch},
                        0.0f, {56, 139, 253, 96});
                }
            }
        }

        for (uint32_t c = 0; c < session->cols; ++c) {
            const auto& cell = row_cells[c];
            if ((cell.attrs & KOVA_VT_ATTR_WIDE_CONT) != 0 || cell.codepoint <= 32) continue;
            const bool rev = (cell.attrs & KOVA_VT_ATTR_REVERSE) != 0;
            const uint32_t eff_fg = rev ? cell.bg_rgb : cell.fg_rgb;
            char utf8[5]{};
            size_t ulen = 0;
            kova::terminal_internal::encode_utf8_cp(cell.codepoint, utf8, ulen);
            const kova_ui_rgba_c_t fg_col{
                static_cast<uint8_t>((eff_fg >> 16) & 0xffu),
                static_cast<uint8_t>((eff_fg >> 8) & 0xffu),
                static_cast<uint8_t>(eff_fg & 0xffu),
                255,
            };
            (void)kova_render_2d_draw_glyph_run(
                dev, target_tex, shared_atlas, "monospace", font_px,
                pad + static_cast<float>(c) * cw, y0 + ch * 0.78f,
                utf8, ulen, fg_col);
            ++glyph_draws;
        }

        if (st.cursor_visible && r == st.cursor_row) {
            (void)kova_render_2d_fill_rounded_rect(
                dev, target_tex,
                {pad + static_cast<float>(st.cursor_col) * cw, y0, cw, ch},
                1.0f, {241, 250, 140, 180});
        }

        renderer->presented_row_gens[r] = session->row_generations[r];
    }

    renderer->prev_cursor_col = st.cursor_col;
    renderer->prev_cursor_row = st.cursor_row;
    renderer->prev_cursor_visible = st.cursor_visible;
    renderer->prev_sel_sr = sel_sr;
    renderer->prev_sel_sc = sel_sc;
    renderer->prev_sel_er = sel_er;
    renderer->prev_sel_ec = sel_ec;
    kova_vt_session_clear_dirty(session);

    if (out_stats) {
        *out_stats = {bg_draws, glyph_draws, dirty_count, chosen_slot, false, false};
    }
    return true;
}

/* KOV-1009 */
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
                                 bool* out_right_half) {
    if (cols == 0 || rows == 0) return false;
    const bool in_clip = world_x >= ancestor_clip.x &&
                         world_x < (ancestor_clip.x + ancestor_clip.w) &&
                         world_y >= ancestor_clip.y &&
                         world_y < (ancestor_clip.y + ancestor_clip.h);
    const bool in_node = world_x >= node_bounds.x &&
                         world_x < (node_bounds.x + node_bounds.w) &&
                         world_y >= node_bounds.y &&
                         world_y < (node_bounds.y + node_bounds.h);
    if (!in_clip || !in_node) return false;

    const float pad = std::max(0.0f, padding_px);
    const float cw = (cell_width_px > 1.0f) ? cell_width_px : 8.0f;
    const float ch = (cell_height_px > 1.0f) ? cell_height_px : 17.0f;
    const float rx = std::max(0.0f, world_x - (node_bounds.x + pad));
    const float ry = std::max(0.0f, world_y - (node_bounds.y + pad));

    const uint32_t c = std::min(cols - 1, static_cast<uint32_t>(rx / cw));
    const uint32_t r = std::min(rows - 1, static_cast<uint32_t>(ry / ch));
    if (out_col) *out_col = c;
    if (out_row) *out_row = r;
    if (out_right_half) *out_right_half = ((rx - static_cast<float>(c) * cw) >= (cw * 0.5f));
    return true;
}

size_t kova_terminal_detect_url_at(const kova_vt_session_t* session,
                                   uint32_t col,
                                   uint32_t row,
                                   char* out_buf,
                                   size_t buf_cap) {
    if (!session || row >= session->rows || col >= session->cols) return 0;
    const size_t osc8_len = kova_vt_session_cell_hyperlink(session, col, row, out_buf, buf_cap);
    if (osc8_len > 0) return osc8_len;

    const auto& p = session->plane();
    std::string ascii_row(session->cols, ' ');
    for (uint32_t c = 0; c < session->cols; ++c) {
        const uint32_t cp = p.cells[static_cast<size_t>(row) * session->cols + c].codepoint;
        ascii_row[c] = (cp >= 33 && cp < 127) ? static_cast<char>(cp) : ' ';
    }
    int start = static_cast<int>(col);
    while (start > 0 && ascii_row[static_cast<size_t>(start - 1)] != ' ' &&
           ascii_row[static_cast<size_t>(start - 1)] != '"' &&
           ascii_row[static_cast<size_t>(start - 1)] != '\'' &&
           ascii_row[static_cast<size_t>(start - 1)] != '<' &&
           ascii_row[static_cast<size_t>(start - 1)] != '(') {
        --start;
    }
    size_t end = col;
    while (end < ascii_row.size() && ascii_row[end] != ' ' &&
           ascii_row[end] != '"' && ascii_row[end] != '\'' &&
           ascii_row[end] != '>' && ascii_row[end] != ')') {
        ++end;
    }
    if (end <= static_cast<size_t>(start)) return 0;
    std::string_view candidate(ascii_row.data() + start, end - static_cast<size_t>(start));
    while (!candidate.empty() &&
           (candidate.back() == '.' || candidate.back() == ',' || candidate.back() == ';')) {
        candidate.remove_suffix(1);
    }
    if (!candidate.starts_with("https://") && !candidate.starts_with("http://")) {
        return 0;
    }
    copy_str_to_c_buf(candidate, out_buf, buf_cap);
    return candidate.size();
}

size_t kova_terminal_project_a11y_row(const kova_vt_session_t* session,
                                      uint32_t row,
                                      char* out_utf8,
                                      size_t buf_cap) {
    if (!session || row >= session->rows) return 0;
    const auto& p = session->plane();
    int last_non_space = -1;
    for (int c = static_cast<int>(session->cols) - 1; c >= 0; --c) {
        const auto& cell = p.cells[static_cast<size_t>(row) * session->cols + static_cast<size_t>(c)];
        if ((cell.attrs & KOVA_VT_ATTR_WIDE_CONT) != 0) continue;
        if (cell.codepoint > 32) {
            last_non_space = c;
            break;
        }
    }
    std::string line;
    for (int c = 0; c <= last_non_space; ++c) {
        const auto& cell = p.cells[static_cast<size_t>(row) * session->cols + static_cast<size_t>(c)];
        if ((cell.attrs & KOVA_VT_ATTR_WIDE_CONT) != 0) continue;
        char u8[5]{};
        size_t len = 0;
        kova::terminal_internal::encode_utf8_cp(cell.codepoint >= 32 ? cell.codepoint : 32u, u8, len);
        line.append(u8, len);
    }
    copy_str_to_c_buf(line, out_utf8, buf_cap);
    return line.size();
}

bool kova_terminal_set_ime_preedit(kova_vt_session_t* session,
                                   const char* utf8_preedit,
                                   size_t len) {
    if (!session || (!utf8_preedit && len > 0)) return false;
    session->ime_preedit.assign(utf8_preedit ? utf8_preedit : "", len);
    return true;
}

size_t kova_terminal_get_ime_preedit(const kova_vt_session_t* session,
                                     char* out_utf8,
                                     size_t buf_cap) {
    if (!session) return 0;
    copy_str_to_c_buf(session->ime_preedit, out_utf8, buf_cap);
    return session->ime_preedit.size();
}

bool kova_terminal_ime_anchor_rect(const kova_vt_session_t* session,
                                   kova_ui_rect_c_t node_bounds,
                                   float padding_px,
                                   float cell_width_px,
                                   float cell_height_px,
                                   kova_ui_rect_c_t* out_rect) {
    if (!session || !out_rect) return false;
    const auto& p = session->plane();
    const float cw = (cell_width_px > 1.0f) ? cell_width_px : 8.0f;
    const float ch = (cell_height_px > 1.0f) ? cell_height_px : 17.0f;
    *out_rect = {
        node_bounds.x + padding_px + static_cast<float>(p.cursor_col) * cw,
        node_bounds.y + padding_px + static_cast<float>(p.cursor_row) * ch,
        cw,
        ch,
    };
    return true;
}

/* KOV-1006 & KOV-1010 */
void kova_vt_session_set_shell_integration(kova_vt_session_t* session, bool opt_in_enabled) {
    if (!session) return;
    session->shell_integration_opt_in = opt_in_enabled;
    if (!opt_in_enabled) {
        session->shell_phase = KOVA_SHELL_PHASE_RAW_FALLBACK;
    }
}

uint32_t kova_vt_session_shell_phase(const kova_vt_session_t* session) {
    if (!session || !session->shell_integration_opt_in || session->use_alternate) {
        return KOVA_SHELL_PHASE_RAW_FALLBACK;
    }
    return session->shell_phase;
}

size_t kova_vt_session_current_cwd(const kova_vt_session_t* session, char* out_buf, size_t buf_cap) {
    if (!session) return 0;
    copy_str_to_c_buf(session->current_cwd, out_buf, buf_cap);
    return session->current_cwd.size();
}

size_t kova_vt_session_block_count(const kova_vt_session_t* session) {
    return session ? session->blocks.size() : 0u;
}

bool kova_vt_session_get_block(const kova_vt_session_t* session,
                               size_t index,
                               kova_command_block_c_t* out_block) {
    if (!session || !out_block || index >= session->blocks.size()) return false;
    const auto& b = session->blocks[index];
    std::memset(out_block, 0, sizeof(*out_block));
    out_block->block_id = b.block_id;
    out_block->prompt_start_byte_seq = b.prompt_start_byte_seq;
    out_block->input_start_byte_seq = b.input_start_byte_seq;
    out_block->exec_start_byte_seq = b.exec_start_byte_seq;
    out_block->finish_byte_seq = b.finish_byte_seq;
    out_block->exit_code = b.exit_code;
    out_block->finished = b.finished;
    out_block->collapsed = b.collapsed;
    out_block->duration_ms = b.duration_ms;
    copy_str_to_c_buf(b.cwd, out_block->cwd, sizeof(out_block->cwd));
    copy_str_to_c_buf(b.command_line, out_block->command_line, sizeof(out_block->command_line));
    return true;
}

bool kova_vt_session_set_block_collapsed(kova_vt_session_t* session,
                                         uint64_t block_id,
                                         bool collapsed) {
    if (!session) return false;
    for (auto& b : session->blocks) {
        if (b.block_id == block_id) {
            b.collapsed = collapsed;
            return true;
        }
    }
    return false;
}

bool kova_pty_actor_is_echo_enabled(const kova_pty_actor_t* actor) {
    if (!actor || actor->master_fd < 0) return false;
#if defined(__unix__) || defined(__APPLE__)
    struct termios tio{};
    if (::tcgetattr(actor->master_fd, &tio) != 0) return false;
    return (tio.c_lflag & ECHO) != 0;
#else
    return true;
#endif
}

bool kova_vt_session_can_use_native_editor(const kova_vt_session_t* session,
                                           bool pty_termios_echo_enabled) {
    if (!session || !pty_termios_echo_enabled) return false;
    if (!session->shell_integration_opt_in || session->use_alternate) return false;
    return session->shell_phase == KOVA_SHELL_PHASE_COMMAND_IDLE;
}

} // extern "C"
