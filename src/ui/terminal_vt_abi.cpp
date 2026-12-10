#include "terminal_vt_internal.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#elif defined(__linux__)
#include <pty.h>
#endif
#endif

namespace {

using kova::terminal_internal::blank_cell;
using kova::terminal_internal::encode_utf8_cp;
using kova::terminal_internal::handle_v2_csi_query;
using kova::terminal_internal::handle_v2_osc;
using kova::terminal_internal::kAnsi16Palette;
using kova::terminal_internal::kDefaultBgRgb;
using kova::terminal_internal::kDefaultFgRgb;
using kova::terminal_internal::ParseState;
using kova::terminal_internal::push_primary_scrollback_row;
using kova::terminal_internal::reflow_primary_and_selection;
using kova::terminal_internal::ScreenPlane;

uint32_t ansi256_to_rgb(uint32_t idx) {
    if (idx < 16) return kAnsi16Palette[idx];
    if (idx >= 232 && idx <= 255) {
        const uint32_t v = 8u + (idx - 232u) * 10u;
        return (v << 16) | (v << 8) | v;
    }
    const uint32_t cube = idx - 16u;
    const auto comp = [](uint32_t c) -> uint32_t { return c == 0 ? 0u : (55u + c * 40u); };
    const uint32_t r = comp(cube / 36u);
    const uint32_t g = comp((cube / 6u) % 6u);
    const uint32_t b = comp(cube % 6u);
    return (r << 16) | (g << 8) | b;
}

uint8_t unicode_cell_width(uint32_t cp) {
    if (cp < 32 || (cp >= 0x7f && cp < 0xa0)) return 0;
    if ((cp >= 0x1100 && cp <= 0x115f) ||
        (cp >= 0x2e80 && cp <= 0xa4cf) ||
        (cp >= 0xac00 && cp <= 0xd7a3) ||
        (cp >= 0xf900 && cp <= 0xfaff) ||
        (cp >= 0xfe10 && cp <= 0xfe6f) ||
        (cp >= 0xff01 && cp <= 0xff60) ||
        (cp >= 0x1f300 && cp <= 0x1faff)) {
        return 2;
    }
    return 1;
}

void resize_alternate_plane(ScreenPlane& p, uint32_t new_c, uint32_t new_r, uint64_t& next_line_id) {
    std::vector<kova_vt_cell_c_t> next(static_cast<size_t>(new_c) * new_r, blank_cell());
    const uint32_t copy_r = std::min(p.rows, new_r);
    const uint32_t copy_c = std::min(p.cols, new_c);
    for (uint32_t y = 0; y < copy_r; ++y) {
        for (uint32_t x = 0; x < copy_c; ++x) {
            next[static_cast<size_t>(y) * new_c + x] = p.cells[static_cast<size_t>(y) * p.cols + x];
        }
    }
    p.cols = new_c;
    p.rows = new_r;
    p.cursor_col = std::min(p.cursor_col, new_c - 1);
    p.cursor_row = std::min(p.cursor_row, new_r - 1);
    p.scroll_top = 0;
    p.scroll_bottom = new_r - 1;
    p.pending_wrap = false;
    p.cells = std::move(next);
    p.row_line_ids.resize(new_r);
    for (uint32_t y = 0; y < new_r; ++y) p.row_line_ids[y] = next_line_id++;
    p.row_wrapped_prev.assign(new_r, 0);
}

void scroll_plane_up(kova_vt_session* s, ScreenPlane& p, uint32_t lines, uint32_t bg_rgb,
                     bool is_primary, bool bottom_is_wrapped_continuation) {
    if (p.scroll_top >= p.scroll_bottom || p.scroll_bottom >= p.rows) return;
    const uint32_t span = p.scroll_bottom - p.scroll_top + 1;
    const uint32_t n = std::min(lines, span);

    if (is_primary && p.scroll_top == 0 && p.scroll_bottom == p.rows - 1) {
        for (uint32_t y = 0; y < n; ++y) {
            push_primary_scrollback_row(s, y);
        }
    }

    for (uint32_t y = p.scroll_top; y + n <= p.scroll_bottom; ++y) {
        std::memcpy(&p.cells[static_cast<size_t>(y) * p.cols],
                    &p.cells[static_cast<size_t>(y + n) * p.cols],
                    p.cols * sizeof(kova_vt_cell_c_t));
        p.row_line_ids[y] = p.row_line_ids[y + n];
        p.row_wrapped_prev[y] = p.row_wrapped_prev[y + n];
    }
    for (uint32_t y = p.scroll_bottom + 1 - n; y <= p.scroll_bottom; ++y) {
        for (uint32_t x = 0; x < p.cols; ++x) {
            p.cells[static_cast<size_t>(y) * p.cols + x] = blank_cell(kDefaultFgRgb, bg_rgb);
        }
        if (bottom_is_wrapped_continuation && y > 0 && y == p.scroll_bottom + 1 - n) {
            p.row_line_ids[y] = p.row_line_ids[y - 1];
            p.row_wrapped_prev[y] = 1;
        } else {
            p.row_line_ids[y] = s->next_logical_line_id++;
            p.row_wrapped_prev[y] = 0;
        }
    }
}

void session_put_scalar(kova_vt_session* s, uint32_t cp) {
    const uint8_t w = unicode_cell_width(cp);
    if (w == 0) return;
    auto& p = s->plane();
    if (p.pending_wrap || p.cursor_col + w > s->cols) {
        p.pending_wrap = false;
        p.cursor_col = 0;
        if (p.cursor_row == p.scroll_bottom) {
            scroll_plane_up(s, p, 1, s->cur_bg, !s->use_alternate, true);
            s->mark_all_dirty();
        } else if (p.cursor_row + 1 < s->rows) {
            const uint64_t prev_id = p.row_line_ids[p.cursor_row];
            p.cursor_row += 1;
            p.row_line_ids[p.cursor_row] = prev_id;
            p.row_wrapped_prev[p.cursor_row] = 1;
        }
    }
    const size_t idx = static_cast<size_t>(p.cursor_row) * s->cols + p.cursor_col;
    if ((p.cells[idx].attrs & KOVA_VT_ATTR_WIDE_CONT) != 0 && p.cursor_col > 0) {
        p.cells[idx - 1] = blank_cell(s->cur_fg, s->cur_bg);
    }
    p.cells[idx] = kova_vt_cell_c_t{cp, s->cur_fg, s->cur_bg, w, s->cur_attrs, s->cur_hyperlink_slot};
    if (w == 2 && p.cursor_col + 1 < s->cols) {
        p.cells[idx + 1] = kova_vt_cell_c_t{
            0, s->cur_fg, s->cur_bg, 0,
            static_cast<uint8_t>(s->cur_attrs | KOVA_VT_ATTR_WIDE_CONT),
            s->cur_hyperlink_slot};
    }
    s->mark_row_dirty(p.cursor_row);
    if (p.cursor_col + w >= s->cols) {
        p.cursor_col = s->cols - 1;
        p.pending_wrap = true;
    } else {
        p.cursor_col += w;
    }
}

void session_apply_sgr(kova_vt_session* s, const std::vector<int>& params) {
    if (params.empty()) {
        s->cur_fg = kDefaultFgRgb;
        s->cur_bg = kDefaultBgRgb;
        s->cur_attrs = 0;
        return;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        const int code = params[i];
        if (code == 0) {
            s->cur_fg = kDefaultFgRgb;
            s->cur_bg = kDefaultBgRgb;
            s->cur_attrs = 0;
        } else if (code == 1) {
            s->cur_attrs |= KOVA_VT_ATTR_BOLD;
        } else if (code == 2) {
            s->cur_attrs |= KOVA_VT_ATTR_DIM;
        } else if (code == 3) {
            s->cur_attrs |= KOVA_VT_ATTR_ITALIC;
        } else if (code == 4) {
            s->cur_attrs |= KOVA_VT_ATTR_UNDERLINE;
        } else if (code == 7) {
            s->cur_attrs |= KOVA_VT_ATTR_REVERSE;
        } else if (code == 22) {
            s->cur_attrs &= static_cast<uint8_t>(~(KOVA_VT_ATTR_BOLD | KOVA_VT_ATTR_DIM));
        } else if (code == 23) {
            s->cur_attrs &= static_cast<uint8_t>(~KOVA_VT_ATTR_ITALIC);
        } else if (code == 24) {
            s->cur_attrs &= static_cast<uint8_t>(~KOVA_VT_ATTR_UNDERLINE);
        } else if (code == 27) {
            s->cur_attrs &= static_cast<uint8_t>(~KOVA_VT_ATTR_REVERSE);
        } else if (code >= 30 && code <= 37) {
            s->cur_fg = kAnsi16Palette[static_cast<size_t>(code - 30)];
        } else if (code == 39) {
            s->cur_fg = kDefaultFgRgb;
        } else if (code >= 40 && code <= 47) {
            s->cur_bg = kAnsi16Palette[static_cast<size_t>(code - 40)];
        } else if (code == 49) {
            s->cur_bg = kDefaultBgRgb;
        } else if (code >= 90 && code <= 97) {
            s->cur_fg = kAnsi16Palette[static_cast<size_t>(8 + code - 90)];
        } else if (code >= 100 && code <= 107) {
            s->cur_bg = kAnsi16Palette[static_cast<size_t>(8 + code - 100)];
        } else if ((code == 38 || code == 48) && i + 1 < params.size()) {
            const bool is_fg = (code == 38);
            if (params[i + 1] == 5 && i + 2 < params.size()) {
                const uint32_t rgb = ansi256_to_rgb(static_cast<uint32_t>(std::clamp(params[i + 2], 0, 255)));
                if (is_fg) s->cur_fg = rgb; else s->cur_bg = rgb;
                i += 2;
            } else if (params[i + 1] == 2 && i + 4 < params.size()) {
                const uint32_t r = static_cast<uint32_t>(std::clamp(params[i + 2], 0, 255));
                const uint32_t g = static_cast<uint32_t>(std::clamp(params[i + 3], 0, 255));
                const uint32_t b = static_cast<uint32_t>(std::clamp(params[i + 4], 0, 255));
                const uint32_t rgb = (r << 16) | (g << 8) | b;
                if (is_fg) s->cur_fg = rgb; else s->cur_bg = rgb;
                i += 4;
            }
        }
    }
}

void session_dispatch_csi(kova_vt_session* s, char final_byte) {
    std::vector<int> params;
    if (!s->csi_buf.empty()) {
        size_t pos = 0;
        while (pos <= s->csi_buf.size()) {
            const size_t sep = s->csi_buf.find(';', pos);
            const std::string_view tok = (sep == std::string::npos)
                ? std::string_view(s->csi_buf).substr(pos)
                : std::string_view(s->csi_buf).substr(pos, sep - pos);
            int val = 0;
            for (char ch : tok) {
                if (ch >= '0' && ch <= '9') val = val * 10 + (ch - '0');
            }
            params.push_back(val);
            if (sep == std::string::npos) break;
            pos = sep + 1;
        }
    }

    auto& p = s->plane();
    const auto arg_or = [&](size_t idx, int def_val) -> int {
        if (idx >= params.size() || params[idx] <= 0) return def_val;
        return params[idx];
    };

    if (s->csi_private_question) {
        const bool set_mode = (final_byte == 'h');
        if (final_byte == 'h' || final_byte == 'l') {
            for (int mode : params) {
                if (mode == 1) s->app_cursor_keys = set_mode;
                else if (mode == 25) s->cursor_visible = set_mode;
                else if (mode == 47 || mode == 1047 || mode == 1049) {
                    if (set_mode && !s->use_alternate) {
                        if (mode == 1049) {
                            s->primary.saved_col = s->primary.cursor_col;
                            s->primary.saved_row = s->primary.cursor_row;
                        }
                        s->use_alternate = true;
                        s->alternate.init(s->cols, s->rows, s->next_logical_line_id);
                        s->shell_phase = KOVA_SHELL_PHASE_RAW_FALLBACK;
                        s->mark_all_dirty();
                    } else if (!set_mode && s->use_alternate) {
                        s->use_alternate = false;
                        if (mode == 1049) {
                            s->primary.cursor_col = std::min(s->primary.saved_col, s->cols - 1);
                            s->primary.cursor_row = std::min(s->primary.saved_row, s->rows - 1);
                        }
                        s->mark_all_dirty();
                    }
                } else if (mode == 1000 || mode == 1002 || mode == 1003 || mode == 1006) {
                    s->mouse_sgr_1006 = set_mode;
                } else if (mode == 1004) s->focus_reporting = set_mode;
                else if (mode == 2004) s->bracketed_paste = set_mode;
                else if (mode == 2026) {
                    if (set_mode && !s->sync_output_2026) {
                        s->sync_2026_started_ms = s->clock_now_ms;
                    }
                    s->sync_output_2026 = set_mode;
                }
            }
        }
        return;
    }

    switch (final_byte) {
    case 'm':
        session_apply_sgr(s, params);
        break;
    case 'A': {
        const uint32_t d = static_cast<uint32_t>(arg_or(0, 1));
        p.cursor_row = (p.cursor_row > d) ? (p.cursor_row - d) : 0;
        p.pending_wrap = false;
        break;
    }
    case 'B': {
        const uint32_t d = static_cast<uint32_t>(arg_or(0, 1));
        p.cursor_row = std::min(s->rows - 1, p.cursor_row + d);
        p.pending_wrap = false;
        break;
    }
    case 'C': {
        const uint32_t d = static_cast<uint32_t>(arg_or(0, 1));
        p.cursor_col = std::min(s->cols - 1, p.cursor_col + d);
        p.pending_wrap = false;
        break;
    }
    case 'D': {
        const uint32_t d = static_cast<uint32_t>(arg_or(0, 1));
        p.cursor_col = (p.cursor_col > d) ? (p.cursor_col - d) : 0;
        p.pending_wrap = false;
        break;
    }
    case 'G': {
        const uint32_t col1 = static_cast<uint32_t>(arg_or(0, 1));
        p.cursor_col = std::min(s->cols - 1, col1 - 1);
        p.pending_wrap = false;
        break;
    }
    case 'H':
    case 'f': {
        const uint32_t r1 = static_cast<uint32_t>(arg_or(0, 1));
        const uint32_t c1 = static_cast<uint32_t>(arg_or(1, 1));
        p.cursor_row = std::min(s->rows - 1, r1 - 1);
        p.cursor_col = std::min(s->cols - 1, c1 - 1);
        p.pending_wrap = false;
        break;
    }
    case 'J': {
        const int mode = params.empty() ? 0 : params[0];
        const size_t cur = static_cast<size_t>(p.cursor_row) * s->cols + p.cursor_col;
        if (mode == 0) {
            for (size_t i = cur; i < p.cells.size(); ++i) p.cells[i] = blank_cell(s->cur_fg, s->cur_bg);
        } else if (mode == 1) {
            for (size_t i = 0; i <= cur && i < p.cells.size(); ++i) p.cells[i] = blank_cell(s->cur_fg, s->cur_bg);
        } else if (mode == 2 || mode == 3) {
            std::fill(p.cells.begin(), p.cells.end(), blank_cell(s->cur_fg, s->cur_bg));
            if (mode == 3 && !s->use_alternate) {
                s->scrollback.clear();
                s->scrollback_active_bytes = 0;
                s->scrollback_compressed_lines = 0;
            }
        }
        s->mark_all_dirty();
        break;
    }
    case 'K': {
        const int mode = params.empty() ? 0 : params[0];
        const size_t row_base = static_cast<size_t>(p.cursor_row) * s->cols;
        const uint32_t start = (mode == 0) ? p.cursor_col : 0u;
        const uint32_t end = (mode == 1) ? std::min(s->cols, p.cursor_col + 1) : s->cols;
        for (uint32_t x = start; x < end; ++x) {
            p.cells[row_base + x] = blank_cell(s->cur_fg, s->cur_bg);
        }
        s->mark_row_dirty(p.cursor_row);
        break;
    }
    case 'S': {
        scroll_plane_up(s, p, static_cast<uint32_t>(arg_or(0, 1)), s->cur_bg, !s->use_alternate, false);
        s->mark_all_dirty();
        break;
    }
    case 'r': {
        const uint32_t top1 = static_cast<uint32_t>(arg_or(0, 1));
        const uint32_t bot1 = static_cast<uint32_t>(arg_or(1, static_cast<int>(s->rows)));
        if (top1 < bot1 && bot1 <= s->rows) {
            p.scroll_top = top1 - 1;
            p.scroll_bottom = bot1 - 1;
            p.cursor_col = 0;
            p.cursor_row = 0;
        }
        break;
    }
    case 's':
        p.saved_col = p.cursor_col;
        p.saved_row = p.cursor_row;
        break;
    case 'u':
        p.cursor_col = std::min(s->cols - 1, p.saved_col);
        p.cursor_row = std::min(s->rows - 1, p.saved_row);
        break;
    case 'n':
    case 'c':
        handle_v2_csi_query(s, final_byte, params);
        break;
    default:
        break;
    }
}

void session_finish_apc(kova_vt_session* s) {
    if (s->apc_overflowed) {
        s->apc_overflowed = false;
        s->apc_buf.clear();
        return;
    }
    if (!s->apc_buf.empty()) {
        kova::terminal_internal::handle_v3_apc(s, s->apc_buf);
    }
    s->apc_buf.clear();
}

void session_finish_osc(kova_vt_session* s) {
    if (s->osc_overflowed) {
        s->osc_overflowed = false;
        s->osc_buf.clear();
        return;
    }
    const size_t sep = s->osc_buf.find(';');
    if (sep != std::string::npos) {
        const std::string_view code(s->osc_buf.data(), sep);
        const std::string_view payload(s->osc_buf.data() + sep + 1, s->osc_buf.size() - sep - 1);
        if (code == "0" || code == "2") {
            s->window_title.assign(payload.substr(0, std::min<size_t>(payload.size(), 256)));
        } else {
            handle_v2_osc(s, code, payload);
        }
    }
    s->osc_buf.clear();
}

void session_feed_byte(kova_vt_session* s, uint8_t b) {
    s->total_rx_bytes += 1;
    if (s->parse_state == ParseState::ApcString) {
        if (b == 0x07) {
            session_finish_apc(s);
            s->parse_state = ParseState::Ground;
        } else if (b == 0x1b) {
            s->parse_state = ParseState::ApcEsc;
        } else if (!s->apc_overflowed) {
            if (s->apc_buf.size() < 262144u) {
                s->apc_buf.push_back(static_cast<char>(b));
            } else {
                s->apc_overflowed = true;
                s->apc_buf.clear();
                s->blocked_effects_count += 1;
            }
        }
        return;
    }
    if (s->parse_state == ParseState::ApcEsc) {
        if (b == '\\') {
            session_finish_apc(s);
            s->parse_state = ParseState::Ground;
        } else {
            session_finish_apc(s);
            s->parse_state = ParseState::Escape;
            session_feed_byte(s, b);
        }
        return;
    }
    if (s->parse_state == ParseState::OscString) {
        if (b == 0x07) {
            session_finish_osc(s);
            s->parse_state = ParseState::Ground;
        } else if (b == 0x1b) {
            s->parse_state = ParseState::OscEsc;
        } else if (!s->osc_overflowed) {
            if (s->osc_buf.size() < 8192) {
                s->osc_buf.push_back(static_cast<char>(b));
            } else {
                // Fail-closed O(1) memory guard against oversized/malicious OSC escape streams!
                s->osc_overflowed = true;
                s->osc_buf.clear();
                s->blocked_effects_count += 1;
            }
        }
        return;
    }
    if (s->parse_state == ParseState::OscEsc) {
        if (b == '\\') {
            session_finish_osc(s);
            s->parse_state = ParseState::Ground;
        } else {
            session_finish_osc(s);
            s->parse_state = ParseState::Escape;
            session_feed_byte(s, b);
        }
        return;
    }
    if (s->parse_state == ParseState::Escape) {
        if (b == '[') {
            s->parse_state = ParseState::CsiParam;
            s->csi_private_question = false;
            s->csi_buf.clear();
        } else if (b == ']') {
            s->parse_state = ParseState::OscString;
            s->osc_overflowed = false;
            s->osc_buf.clear();
        } else if (b == '_') {
            s->parse_state = ParseState::ApcString;
            s->apc_overflowed = false;
            s->apc_buf.clear();
        } else if (b == '7') {
            s->plane().saved_col = s->plane().cursor_col;
            s->plane().saved_row = s->plane().cursor_row;
            s->parse_state = ParseState::Ground;
        } else if (b == '8') {
            s->plane().cursor_col = std::min(s->cols - 1, s->plane().saved_col);
            s->plane().cursor_row = std::min(s->rows - 1, s->plane().saved_row);
            s->parse_state = ParseState::Ground;
        } else if (b == 'c') {
            s->primary.init(s->cols, s->rows, s->next_logical_line_id);
            s->alternate.init(s->cols, s->rows, s->next_logical_line_id);
            s->use_alternate = false;
            s->cur_hyperlink_slot = 0;
            s->mark_all_dirty();
            s->parse_state = ParseState::Ground;
        } else {
            s->parse_state = ParseState::Ground;
        }
        return;
    }
    if (s->parse_state == ParseState::CsiParam) {
        if (b == '?' && s->csi_buf.empty() && !s->csi_private_question) {
            s->csi_private_question = true;
        } else if (b >= 0x40 && b <= 0x7e) {
            session_dispatch_csi(s, static_cast<char>(b));
            s->parse_state = ParseState::Ground;
        } else if (s->csi_buf.size() < 128) {
            s->csi_buf.push_back(static_cast<char>(b));
        }
        return;
    }

    if (b == 0x1b) {
        s->utf8_expected = 0;
        s->parse_state = ParseState::Escape;
        return;
    }
    if (b == '\r') {
        s->plane().cursor_col = 0;
        s->plane().pending_wrap = false;
        return;
    }
    if (b == '\n' || b == '\v' || b == '\f') {
        auto& p = s->plane();
        p.pending_wrap = false;
        if (p.cursor_row == p.scroll_bottom) {
            scroll_plane_up(s, p, 1, s->cur_bg, !s->use_alternate, false);
            s->mark_all_dirty();
        } else if (p.cursor_row + 1 < s->rows) {
            p.cursor_row += 1;
            p.row_wrapped_prev[p.cursor_row] = 0;
        }
        return;
    }
    if (b == '\b') {
        auto& p = s->plane();
        p.pending_wrap = false;
        if (p.cursor_col > 0) p.cursor_col -= 1;
        return;
    }
    if (b == '\t') {
        auto& p = s->plane();
        p.pending_wrap = false;
        p.cursor_col = std::min(s->cols - 1, (p.cursor_col / 8u + 1u) * 8u);
        return;
    }
    if (b == 0x07) {
        s->bell_count += 1;
        return;
    }
    if (b < 0x20) return;

    if (s->utf8_expected > 0) {
        if ((b & 0xc0) == 0x80) {
            s->utf8_acc = (s->utf8_acc << 6) | (b & 0x3f);
            s->utf8_seen += 1;
            if (s->utf8_seen == s->utf8_expected) {
                session_put_scalar(s, s->utf8_acc);
                s->utf8_expected = 0;
            }
            return;
        }
        session_put_scalar(s, 0xfffd);
        s->utf8_expected = 0;
    }

    if (b < 0x80) {
        session_put_scalar(s, b);
    } else if ((b & 0xe0) == 0xc0) {
        s->utf8_acc = b & 0x1f;
        s->utf8_expected = 1;
        s->utf8_seen = 0;
    } else if ((b & 0xf0) == 0xe0) {
        s->utf8_acc = b & 0x0f;
        s->utf8_expected = 2;
        s->utf8_seen = 0;
    } else if ((b & 0xf8) == 0xf0) {
        s->utf8_acc = b & 0x07;
        s->utf8_expected = 3;
        s->utf8_seen = 0;
    } else {
        session_put_scalar(s, 0xfffd);
    }
}

void flush_pty_tx(kova_pty_actor_t* actor) {
#if defined(__unix__) || defined(__APPLE__)
    if (!actor || actor->master_fd < 0) return;
    while (!actor->tx_pending.empty()) {
        std::array<uint8_t, 4096> chunk{};
        const size_t n = std::min(chunk.size(), actor->tx_pending.size());
        for (size_t i = 0; i < n; ++i) chunk[i] = actor->tx_pending[i];
        const ssize_t w = ::write(actor->master_fd, chunk.data(), n);
        if (w > 0) {
            actor->tx_pending.erase(actor->tx_pending.begin(), actor->tx_pending.begin() + w);
        } else {
            break;
        }
    }
#else
    (void)actor;
#endif
}

void reap_child_nonblocking(kova_pty_actor_t* actor) {
#if defined(__unix__) || defined(__APPLE__)
    if (!actor || actor->child_pid <= 0 || actor->child_exited) return;
    int status = 0;
    const pid_t r = ::waitpid(actor->child_pid, &status, WNOHANG);
    if (r == actor->child_pid) {
        actor->child_exited = true;
        if (WIFEXITED(status)) actor->exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) actor->exit_code = 128 + WTERMSIG(status);
    }
#else
    (void)actor;
#endif
}

} // namespace

extern "C" {

uint32_t kova_terminal_abi_version(void) {
    return KOVA_TERMINAL_ABI_VERSION;
}

kova_vt_session_t* kova_vt_session_create(uint32_t cols, uint32_t rows) {
    if (cols == 0 || rows == 0 || cols > 1024 || rows > 512) return nullptr;
    auto* s = new kova_vt_session();
    s->cols = cols;
    s->rows = rows;
    s->primary.init(cols, rows, s->next_logical_line_id);
    s->alternate.init(cols, rows, s->next_logical_line_id);
    s->dirty_rows.assign(rows, 1);
    s->row_generations.assign(rows, 1);
    return s;
}

void kova_vt_session_destroy(kova_vt_session_t* session) {
    delete session;
}

bool kova_vt_session_feed(kova_vt_session_t* session, const uint8_t* bytes, size_t len) {
    if (!session || (!bytes && len > 0)) return false;
    for (size_t i = 0; i < len; ++i) {
        session_feed_byte(session, bytes[i]);
    }
    if (len > 0) session->frame_generation += 1;
    return true;
}

bool kova_vt_session_resize(kova_vt_session_t* session, uint32_t new_cols, uint32_t new_rows) {
    if (!session || new_cols == 0 || new_rows == 0 || new_cols > 1024 || new_rows > 512) return false;
    if (session->cols == new_cols && session->rows == new_rows) return true;
    reflow_primary_and_selection(session, new_cols, new_rows);
    resize_alternate_plane(session->alternate, new_cols, new_rows, session->next_logical_line_id);
    session->cols = new_cols;
    session->rows = new_rows;
    session->dirty_rows.assign(new_rows, 1);
    session->row_generations.resize(new_rows, 0);
    for (auto& g : session->row_generations) g += 1;
    session->frame_generation += 1;
    return true;
}

bool kova_vt_session_snapshot_state(const kova_vt_session_t* session,
                                    kova_vt_state_snapshot_c_t* out_state) {
    if (!session || !out_state) return false;
    const auto& p = session->plane();
    *out_state = {
        session->cols,
        session->rows,
        p.cursor_col,
        p.cursor_row,
        session->cursor_visible,
        session->use_alternate,
        session->app_cursor_keys,
        session->bracketed_paste,
        session->focus_reporting,
        session->mouse_sgr_1006,
        session->sync_output_2026,
        session->frame_generation,
    };
    return true;
}

bool kova_vt_session_read_row(const kova_vt_session_t* session, uint32_t row,
                              kova_vt_cell_c_t* out_cells, size_t max_cells) {
    if (!session || !out_cells || row >= session->rows || max_cells < session->cols) return false;
    const auto& p = session->plane();
    std::memcpy(out_cells, &p.cells[static_cast<size_t>(row) * session->cols],
                session->cols * sizeof(kova_vt_cell_c_t));
    return true;
}

bool kova_vt_session_is_row_dirty(const kova_vt_session_t* session, uint32_t row) {
    if (!session || row >= session->dirty_rows.size()) return false;
    return session->dirty_rows[row] != 0;
}

void kova_vt_session_clear_dirty(kova_vt_session_t* session) {
    if (!session) return;
    std::fill(session->dirty_rows.begin(), session->dirty_rows.end(), 0);
}

size_t kova_vt_session_window_title(const kova_vt_session_t* session, char* out_buf, size_t buf_cap) {
    if (!session) return 0;
    const size_t n = session->window_title.size();
    if (out_buf && buf_cap > 0) {
        const size_t copy_n = std::min(n, buf_cap - 1);
        std::memcpy(out_buf, session->window_title.data(), copy_n);
        out_buf[copy_n] = '\0';
    }
    return n;
}

uint32_t kova_vt_session_bell_count(const kova_vt_session_t* session) {
    return session ? session->bell_count : 0u;
}

size_t kova_vt_session_encode_key(const kova_vt_session_t* session, uint32_t key_code,
                                  uint8_t modifiers, uint8_t* out_bytes, size_t buf_cap) {
    if (!session) return 0;
    std::string seq;
    const bool shift = (modifiers & 0x01u) != 0;
    const bool ctrl = (modifiers & 0x02u) != 0;
    const bool alt = (modifiers & 0x04u) != 0;

    if (ctrl && ((key_code >= 'a' && key_code <= 'z') || (key_code >= 'A' && key_code <= 'Z'))) {
        const char ch = static_cast<char>((key_code & 0x1fu));
        if (alt) seq.push_back('\x1b');
        seq.push_back(ch);
    } else if (key_code == 0x110000u) {
        seq = alt ? "\x1b\r" : "\r";
    } else if (key_code == 0x110001u) {
        seq = shift ? "\x1b[Z" : "\t";
    } else if (key_code == 0x110002u) {
        seq = "\x1b";
    } else if (key_code == 0x110003u) {
        seq = alt ? "\x1b\x7f" : "\x7f";
    } else if (key_code >= 0x11000au && key_code <= 0x11000du) {
        char letter = 'A';
        if (key_code == 0x11000au) letter = 'D';
        else if (key_code == 0x11000bu) letter = 'C';
        else if (key_code == 0x11000cu) letter = 'A';
        else letter = 'B';
        const int mod_param = 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0);
        if (mod_param > 1) {
            seq = "\x1b[1;" + std::to_string(mod_param) + letter;
        } else {
            seq = session->app_cursor_keys ? std::string("\x1bO") + letter : std::string("\x1b[") + letter;
        }
    } else if (key_code < 0x110000u) {
        char utf8[5]{};
        size_t len = 0;
        encode_utf8_cp(key_code, utf8, len);
        if (alt) seq.push_back('\x1b');
        seq.append(utf8, len);
    }

    if (out_bytes && buf_cap >= seq.size() && !seq.empty()) {
        std::memcpy(out_bytes, seq.data(), seq.size());
    }
    return seq.size();
}

kova_pty_actor_t* kova_pty_actor_spawn(const char* prog, const char* const* argv,
                                       uint16_t cols, uint16_t rows, size_t ring_capacity_bytes) {
#if defined(__unix__) || defined(__APPLE__)
    if (!prog || cols == 0 || rows == 0 || ring_capacity_bytes < 64) return nullptr;
    struct winsize ws{};
    ws.ws_col = cols;
    ws.ws_row = rows;

    int master_fd = -1;
    int slave_fd = -1;
    if (::openpty(&master_fd, &slave_fd, nullptr, nullptr, &ws) != 0) {
        return nullptr;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(master_fd);
        ::close(slave_fd);
        return nullptr;
    }
    if (pid == 0) {
        ::close(master_fd);
        ::setsid();
#if defined(TIOCSCTTY)
        (void)::ioctl(slave_fd, TIOCSCTTY, 0);
#endif
        ::dup2(slave_fd, STDIN_FILENO);
        ::dup2(slave_fd, STDOUT_FILENO);
        ::dup2(slave_fd, STDERR_FILENO);
        if (slave_fd > STDERR_FILENO) ::close(slave_fd);
        ::setenv("TERM", "xterm-256color", 1);

        std::vector<char*> exec_argv;
        if (argv && argv[0]) {
            for (size_t i = 0; argv[i] != nullptr; ++i) {
                exec_argv.push_back(const_cast<char*>(argv[i]));
            }
        } else {
            exec_argv.push_back(const_cast<char*>(prog));
        }
        exec_argv.push_back(nullptr);
        ::execvp(prog, exec_argv.data());
        ::_exit(127);
    }

    ::close(slave_fd);
    const int flags = ::fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    }

    auto* actor = new kova_pty_actor();
    actor->master_fd = master_fd;
    actor->child_pid = pid;
    actor->ring_capacity = ring_capacity_bytes;
    actor->vt = kova_vt_session_create(cols, rows);
    return actor;
#else
    (void)prog;
    (void)argv;
    (void)cols;
    (void)rows;
    (void)ring_capacity_bytes;
    return nullptr;
#endif
}

void kova_pty_actor_destroy(kova_pty_actor_t* actor) {
    if (!actor) return;
#if defined(__unix__) || defined(__APPLE__)
    if (actor->master_fd >= 0) {
        ::close(actor->master_fd);
        actor->master_fd = -1;
    }
    if (actor->child_pid > 0 && !actor->child_exited) {
        ::kill(actor->child_pid, SIGTERM);
        int status = 0;
        for (int attempt = 0; attempt < 20; ++attempt) {
            const pid_t r = ::waitpid(actor->child_pid, &status, WNOHANG);
            if (r == actor->child_pid || r < 0) {
                actor->child_exited = true;
                break;
            }
            ::usleep(5000);
        }
        if (!actor->child_exited) {
            ::kill(actor->child_pid, SIGKILL);
            (void)::waitpid(actor->child_pid, &status, 0);
            actor->child_exited = true;
        }
    }
#endif
    kova_vt_session_destroy(actor->vt);
    delete actor;
}

bool kova_pty_actor_write(kova_pty_actor_t* actor, const uint8_t* bytes, size_t len) {
    if (!actor || actor->master_fd < 0 || (!bytes && len > 0)) return false;
    actor->tx_pending.insert(actor->tx_pending.end(), bytes, bytes + len);
    flush_pty_tx(actor);
    return true;
}

bool kova_pty_actor_send_sigint(kova_pty_actor_t* actor) {
    const uint8_t ctrl_c = 0x03;
    return kova_pty_actor_write(actor, &ctrl_c, 1);
}

bool kova_pty_actor_resize(kova_pty_actor_t* actor, uint16_t cols, uint16_t rows) {
    if (!actor || actor->master_fd < 0 || cols == 0 || rows == 0) return false;
#if defined(__unix__) || defined(__APPLE__)
    struct winsize ws{};
    ws.ws_col = cols;
    ws.ws_row = rows;
    if (::ioctl(actor->master_fd, TIOCSWINSZ, &ws) != 0) return false;
#endif
    return kova_vt_session_resize(actor->vt, cols, rows);
}

size_t kova_pty_actor_pump(kova_pty_actor_t* actor, size_t max_batch_bytes) {
    if (!actor || !actor->vt) return 0;
    flush_pty_tx(actor);
#if defined(__unix__) || defined(__APPLE__)
    if (actor->master_fd >= 0 && actor->rx_ring.size() < actor->ring_capacity) {
        std::array<uint8_t, 4096> buf{};
        while (actor->rx_ring.size() < actor->ring_capacity) {
            const size_t space = actor->ring_capacity - actor->rx_ring.size();
            const size_t want = std::min(space, buf.size());
            const ssize_t n = ::read(actor->master_fd, buf.data(), want);
            if (n > 0) {
                actor->rx_ring.insert(actor->rx_ring.end(), buf.data(), buf.data() + n);
            } else {
                break;
            }
        }
    }
#endif
    const size_t feed_n = std::min(max_batch_bytes, actor->rx_ring.size());
    if (feed_n > 0) {
        std::vector<uint8_t> batch(actor->rx_ring.begin(),
                                   actor->rx_ring.begin() + static_cast<std::ptrdiff_t>(feed_n));
        actor->rx_ring.erase(actor->rx_ring.begin(),
                             actor->rx_ring.begin() + static_cast<std::ptrdiff_t>(feed_n));
        (void)kova_vt_session_feed(actor->vt, batch.data(), batch.size());
        actor->total_fed += feed_n;

        // KOV-1004: Flush any DSR/DA terminal replies back into PTY master within the same owner pump!
        if (!actor->vt->pty_reply_queue.empty()) {
            const auto& reply = actor->vt->pty_reply_queue;
            actor->tx_pending.insert(actor->tx_pending.end(),
                                     reinterpret_cast<const uint8_t*>(reply.data()),
                                     reinterpret_cast<const uint8_t*>(reply.data()) + reply.size());
            actor->vt->pty_reply_queue.clear();
            flush_pty_tx(actor);
        }
    }
    reap_child_nonblocking(actor);
    return feed_n;
}

kova_vt_session_t* kova_pty_actor_vt_session(kova_pty_actor_t* actor) {
    return actor ? actor->vt : nullptr;
}

bool kova_pty_actor_has_exited(kova_pty_actor_t* actor, int* out_exit_code) {
    if (!actor) return true;
    reap_child_nonblocking(actor);
    if (actor->child_exited && out_exit_code) {
        *out_exit_code = actor->exit_code;
    }
    return actor->child_exited;
}

uint64_t kova_pty_actor_total_bytes_fed(const kova_pty_actor_t* actor) {
    return actor ? actor->total_fed : 0u;
}

uint64_t kova_pty_actor_dropped_bytes(const kova_pty_actor_t* actor) {
    return actor ? actor->dropped_bytes : 0u;
}

bool kova_terminal_render_to_texture(
    kova_gpu_device_t* dev,
    kova_gpu_texture_handle_c_t target_tex,
    kova_glyph_atlas_t* shared_atlas,
    kova_vt_session_t* session,
    const kova_terminal_render_opts_c_t* opts,
    kova_terminal_render_stats_c_t* out_stats) {
    if (!dev || !shared_atlas || !session) return false;

    const float cw = (opts && opts->cell_width_px > 1.0f) ? opts->cell_width_px : 8.0f;
    const float ch = (opts && opts->cell_height_px > 1.0f) ? opts->cell_height_px : 17.0f;
    const float font_px = (opts && opts->font_size_px > 1.0f) ? opts->font_size_px : 13.0f;
    const float pad = (opts && opts->padding_px >= 0.0f) ? opts->padding_px : 6.0f;

    if (!kova_gpu_clear_texture(dev, target_tex, {13, 17, 23, 255})) return false;

    uint32_t bg_draws = 0;
    uint32_t glyph_draws = 0;
    uint32_t dirty_painted = 0;

    std::vector<kova_vt_cell_c_t> row_cells(session->cols);
    for (uint32_t r = 0; r < session->rows; ++r) {
        if (kova_vt_session_is_row_dirty(session, r)) ++dirty_painted;
        if (!kova_vt_session_read_row(session, r, row_cells.data(), row_cells.size())) continue;

        const float y0 = pad + static_cast<float>(r) * ch;
        uint32_t span_start = 0;
        uint32_t span_len = 0;
        uint32_t span_rgb = kDefaultBgRgb;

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
            if (eff_bg != kDefaultBgRgb) {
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

        if (opts && opts->sel_start_row >= 0 && opts->sel_end_row >= opts->sel_start_row) {
            const int ir = static_cast<int>(r);
            if (ir >= opts->sel_start_row && ir <= opts->sel_end_row) {
                const int sc = (ir == opts->sel_start_row) ? std::max(0, opts->sel_start_col) : 0;
                const int ec = (ir == opts->sel_end_row)
                    ? std::min(static_cast<int>(session->cols), opts->sel_end_col)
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
            encode_utf8_cp(cell.codepoint, utf8, ulen);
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
    }

    kova_vt_state_snapshot_c_t st{};
    if (kova_vt_session_snapshot_state(session, &st) && st.cursor_visible) {
        (void)kova_render_2d_fill_rounded_rect(
            dev, target_tex,
            {pad + static_cast<float>(st.cursor_col) * cw,
             pad + static_cast<float>(st.cursor_row) * ch,
             cw, ch},
            1.0f, {241, 250, 140, 180});
    }

    kova_vt_session_clear_dirty(session);
    if (out_stats) {
        *out_stats = {bg_draws, glyph_draws, dirty_painted};
    }
    return true;
}

} // extern "C"
