#include "kova/ffi/kova_terminal_abi.h"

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

constexpr uint32_t kDefaultFgRgb = 0xe6edf3u;
constexpr uint32_t kDefaultBgRgb = 0x0d1117u;

constexpr std::array<uint32_t, 16> kAnsi16Palette{{
    0x161b22u, 0xff5555u, 0x50fa7bu, 0xf1fa8cu,
    0x58a6ffu, 0xbd93f9u, 0x8be9fdu, 0xc9d1d9u,
    0x484f58u, 0xff7b72u, 0x7ee787u, 0xf8e3a1u,
    0x79c0ffu, 0xd2a8ffu, 0xa5d6ffu, 0xffffffu,
}};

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

kova_vt_cell_c_t blank_cell(uint32_t fg = kDefaultFgRgb, uint32_t bg = kDefaultBgRgb) {
    return kova_vt_cell_c_t{' ', fg, bg, 1, 0, 0};
}

void encode_utf8_cp(uint32_t cp, char out[5], size_t& len) {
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

    void init(uint32_t c, uint32_t r) {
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
    }

    void resize(uint32_t new_c, uint32_t new_r) {
        std::vector<kova_vt_cell_c_t> next(static_cast<size_t>(new_c) * new_r, blank_cell());
        const uint32_t copy_r = std::min(rows, new_r);
        const uint32_t copy_c = std::min(cols, new_c);
        for (uint32_t y = 0; y < copy_r; ++y) {
            for (uint32_t x = 0; x < copy_c; ++x) {
                next[static_cast<size_t>(y) * new_c + x] = cells[static_cast<size_t>(y) * cols + x];
            }
        }
        cols = new_c;
        rows = new_r;
        cursor_col = std::min(cursor_col, new_c - 1);
        cursor_row = std::min(cursor_row, new_r - 1);
        scroll_top = 0;
        scroll_bottom = new_r - 1;
        pending_wrap = false;
        cells = std::move(next);
    }

    void scroll_up(uint32_t lines, uint32_t bg_rgb) {
        if (scroll_top >= scroll_bottom || scroll_bottom >= rows) return;
        const uint32_t span = scroll_bottom - scroll_top + 1;
        const uint32_t n = std::min(lines, span);
        for (uint32_t y = scroll_top; y + n <= scroll_bottom; ++y) {
            std::memcpy(&cells[static_cast<size_t>(y) * cols],
                        &cells[static_cast<size_t>(y + n) * cols],
                        cols * sizeof(kova_vt_cell_c_t));
        }
        for (uint32_t y = scroll_bottom + 1 - n; y <= scroll_bottom; ++y) {
            for (uint32_t x = 0; x < cols; ++x) {
                cells[static_cast<size_t>(y) * cols + x] = blank_cell(kDefaultFgRgb, bg_rgb);
            }
        }
    }
};

} // namespace

struct kova_vt_session {
    uint32_t cols = 80;
    uint32_t rows = 24;
    ScreenPlane primary;
    ScreenPlane alternate;
    bool use_alternate = false;

    bool cursor_visible = true;
    bool app_cursor_keys = false;
    bool bracketed_paste = false;
    bool focus_reporting = false;
    bool mouse_sgr_1006 = false;
    bool sync_output_2026 = false;

    uint32_t cur_fg = kDefaultFgRgb;
    uint32_t cur_bg = kDefaultBgRgb;
    uint8_t cur_attrs = 0;

    ParseState parse_state = ParseState::Ground;
    bool csi_private_question = false;
    std::string csi_buf;
    std::string osc_buf;

    // Streaming UTF-8 decoder state across arbitrary chunk splits
    uint32_t utf8_acc = 0;
    uint8_t utf8_expected = 0;
    uint8_t utf8_seen = 0;

    std::vector<uint8_t> dirty_rows;
    uint64_t frame_generation = 1;
    std::string window_title;
    uint32_t bell_count = 0;

    ScreenPlane& plane() { return use_alternate ? alternate : primary; }
    const ScreenPlane& plane() const { return use_alternate ? alternate : primary; }

    void mark_row_dirty(uint32_t r) {
        if (r < dirty_rows.size()) dirty_rows[r] = 1;
    }

    void mark_all_dirty() {
        std::fill(dirty_rows.begin(), dirty_rows.end(), 1);
    }

    void put_scalar(uint32_t cp) {
        const uint8_t w = unicode_cell_width(cp);
        if (w == 0) return;
        auto& p = plane();
        if (p.pending_wrap || p.cursor_col + w > cols) {
            p.pending_wrap = false;
            p.cursor_col = 0;
            if (p.cursor_row == p.scroll_bottom) {
                p.scroll_up(1, cur_bg);
                mark_all_dirty();
            } else if (p.cursor_row + 1 < rows) {
                p.cursor_row += 1;
            }
        }
        const size_t idx = static_cast<size_t>(p.cursor_row) * cols + p.cursor_col;
        // If overwriting the right half of a wide glyph, clear its left half
        if ((p.cells[idx].attrs & KOVA_VT_ATTR_WIDE_CONT) != 0 && p.cursor_col > 0) {
            p.cells[idx - 1] = blank_cell(cur_fg, cur_bg);
        }
        p.cells[idx] = kova_vt_cell_c_t{cp, cur_fg, cur_bg, w, cur_attrs, 0};
        if (w == 2 && p.cursor_col + 1 < cols) {
            p.cells[idx + 1] = kova_vt_cell_c_t{
                0, cur_fg, cur_bg, 0, static_cast<uint8_t>(cur_attrs | KOVA_VT_ATTR_WIDE_CONT), 0};
        }
        mark_row_dirty(p.cursor_row);
        if (p.cursor_col + w >= cols) {
            p.cursor_col = cols - 1;
            p.pending_wrap = true;
        } else {
            p.cursor_col += w;
        }
    }

    void apply_sgr(const std::vector<int>& params) {
        if (params.empty()) {
            cur_fg = kDefaultFgRgb;
            cur_bg = kDefaultBgRgb;
            cur_attrs = 0;
            return;
        }
        for (size_t i = 0; i < params.size(); ++i) {
            const int code = params[i];
            if (code == 0) {
                cur_fg = kDefaultFgRgb;
                cur_bg = kDefaultBgRgb;
                cur_attrs = 0;
            } else if (code == 1) {
                cur_attrs |= KOVA_VT_ATTR_BOLD;
            } else if (code == 2) {
                cur_attrs |= KOVA_VT_ATTR_DIM;
            } else if (code == 3) {
                cur_attrs |= KOVA_VT_ATTR_ITALIC;
            } else if (code == 4) {
                cur_attrs |= KOVA_VT_ATTR_UNDERLINE;
            } else if (code == 7) {
                cur_attrs |= KOVA_VT_ATTR_REVERSE;
            } else if (code == 22) {
                cur_attrs &= static_cast<uint8_t>(~(KOVA_VT_ATTR_BOLD | KOVA_VT_ATTR_DIM));
            } else if (code == 23) {
                cur_attrs &= static_cast<uint8_t>(~KOVA_VT_ATTR_ITALIC);
            } else if (code == 24) {
                cur_attrs &= static_cast<uint8_t>(~KOVA_VT_ATTR_UNDERLINE);
            } else if (code == 27) {
                cur_attrs &= static_cast<uint8_t>(~KOVA_VT_ATTR_REVERSE);
            } else if (code >= 30 && code <= 37) {
                cur_fg = kAnsi16Palette[static_cast<size_t>(code - 30)];
            } else if (code == 39) {
                cur_fg = kDefaultFgRgb;
            } else if (code >= 40 && code <= 47) {
                cur_bg = kAnsi16Palette[static_cast<size_t>(code - 40)];
            } else if (code == 49) {
                cur_bg = kDefaultBgRgb;
            } else if (code >= 90 && code <= 97) {
                cur_fg = kAnsi16Palette[static_cast<size_t>(8 + code - 90)];
            } else if (code >= 100 && code <= 107) {
                cur_bg = kAnsi16Palette[static_cast<size_t>(8 + code - 100)];
            } else if ((code == 38 || code == 48) && i + 1 < params.size()) {
                const bool is_fg = (code == 38);
                if (params[i + 1] == 5 && i + 2 < params.size()) {
                    const uint32_t rgb = ansi256_to_rgb(static_cast<uint32_t>(std::clamp(params[i + 2], 0, 255)));
                    if (is_fg) cur_fg = rgb; else cur_bg = rgb;
                    i += 2;
                } else if (params[i + 1] == 2 && i + 4 < params.size()) {
                    const uint32_t r = static_cast<uint32_t>(std::clamp(params[i + 2], 0, 255));
                    const uint32_t g = static_cast<uint32_t>(std::clamp(params[i + 3], 0, 255));
                    const uint32_t b = static_cast<uint32_t>(std::clamp(params[i + 4], 0, 255));
                    const uint32_t rgb = (r << 16) | (g << 8) | b;
                    if (is_fg) cur_fg = rgb; else cur_bg = rgb;
                    i += 4;
                }
            }
        }
    }

    void dispatch_csi(char final_byte) {
        std::vector<int> params;
        if (!csi_buf.empty()) {
            size_t pos = 0;
            while (pos <= csi_buf.size()) {
                const size_t sep = csi_buf.find(';', pos);
                const std::string_view tok = (sep == std::string::npos)
                    ? std::string_view(csi_buf).substr(pos)
                    : std::string_view(csi_buf).substr(pos, sep - pos);
                int val = 0;
                for (char ch : tok) {
                    if (ch >= '0' && ch <= '9') val = val * 10 + (ch - '0');
                }
                params.push_back(val);
                if (sep == std::string::npos) break;
                pos = sep + 1;
            }
        }

        auto& p = plane();
        const auto arg_or = [&](size_t idx, int def_val) -> int {
            if (idx >= params.size() || params[idx] <= 0) return def_val;
            return params[idx];
        };

        if (csi_private_question) {
            const bool set_mode = (final_byte == 'h');
            if (final_byte == 'h' || final_byte == 'l') {
                for (int mode : params) {
                    if (mode == 1) app_cursor_keys = set_mode;
                    else if (mode == 25) cursor_visible = set_mode;
                    else if (mode == 47 || mode == 1047 || mode == 1049) {
                        if (set_mode && !use_alternate) {
                            if (mode == 1049) {
                                primary.saved_col = primary.cursor_col;
                                primary.saved_row = primary.cursor_row;
                            }
                            use_alternate = true;
                            alternate.init(cols, rows);
                            mark_all_dirty();
                        } else if (!set_mode && use_alternate) {
                            use_alternate = false;
                            if (mode == 1049) {
                                primary.cursor_col = std::min(primary.saved_col, cols - 1);
                                primary.cursor_row = std::min(primary.saved_row, rows - 1);
                            }
                            mark_all_dirty();
                        }
                    } else if (mode == 1004) focus_reporting = set_mode;
                    else if (mode == 1006) mouse_sgr_1006 = set_mode;
                    else if (mode == 2004) bracketed_paste = set_mode;
                    else if (mode == 2026) sync_output_2026 = set_mode;
                }
            }
            return;
        }

        switch (final_byte) {
        case 'm':
            apply_sgr(params);
            break;
        case 'A': {
            const uint32_t d = static_cast<uint32_t>(arg_or(0, 1));
            p.cursor_row = (p.cursor_row > d) ? (p.cursor_row - d) : 0;
            p.pending_wrap = false;
            break;
        }
        case 'B': {
            const uint32_t d = static_cast<uint32_t>(arg_or(0, 1));
            p.cursor_row = std::min(rows - 1, p.cursor_row + d);
            p.pending_wrap = false;
            break;
        }
        case 'C': {
            const uint32_t d = static_cast<uint32_t>(arg_or(0, 1));
            p.cursor_col = std::min(cols - 1, p.cursor_col + d);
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
            p.cursor_col = std::min(cols - 1, col1 - 1);
            p.pending_wrap = false;
            break;
        }
        case 'H':
        case 'f': {
            const uint32_t r1 = static_cast<uint32_t>(arg_or(0, 1));
            const uint32_t c1 = static_cast<uint32_t>(arg_or(1, 1));
            p.cursor_row = std::min(rows - 1, r1 - 1);
            p.cursor_col = std::min(cols - 1, c1 - 1);
            p.pending_wrap = false;
            break;
        }
        case 'J': {
            const int mode = params.empty() ? 0 : params[0];
            const size_t cur = static_cast<size_t>(p.cursor_row) * cols + p.cursor_col;
            if (mode == 0) {
                for (size_t i = cur; i < p.cells.size(); ++i) p.cells[i] = blank_cell(cur_fg, cur_bg);
            } else if (mode == 1) {
                for (size_t i = 0; i <= cur && i < p.cells.size(); ++i) p.cells[i] = blank_cell(cur_fg, cur_bg);
            } else if (mode == 2 || mode == 3) {
                std::fill(p.cells.begin(), p.cells.end(), blank_cell(cur_fg, cur_bg));
            }
            mark_all_dirty();
            break;
        }
        case 'K': {
            const int mode = params.empty() ? 0 : params[0];
            const size_t row_base = static_cast<size_t>(p.cursor_row) * cols;
            const uint32_t start = (mode == 0) ? p.cursor_col : 0u;
            const uint32_t end = (mode == 1) ? std::min(cols, p.cursor_col + 1) : cols;
            for (uint32_t x = start; x < end; ++x) {
                p.cells[row_base + x] = blank_cell(cur_fg, cur_bg);
            }
            mark_row_dirty(p.cursor_row);
            break;
        }
        case 'S': {
            p.scroll_up(static_cast<uint32_t>(arg_or(0, 1)), cur_bg);
            mark_all_dirty();
            break;
        }
        case 'r': {
            const uint32_t top1 = static_cast<uint32_t>(arg_or(0, 1));
            const uint32_t bot1 = static_cast<uint32_t>(arg_or(1, static_cast<int>(rows)));
            if (top1 < bot1 && bot1 <= rows) {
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
            p.cursor_col = std::min(cols - 1, p.saved_col);
            p.cursor_row = std::min(rows - 1, p.saved_row);
            break;
        default:
            break;
        }
    }

    void finish_osc() {
        const size_t sep = osc_buf.find(';');
        if (sep != std::string::npos) {
            const std::string_view code(osc_buf.data(), sep);
            const std::string_view payload(osc_buf.data() + sep + 1, osc_buf.size() - sep - 1);
            if (code == "0" || code == "2") {
                window_title.assign(payload.substr(0, std::min<size_t>(payload.size(), 256)));
            }
        }
        osc_buf.clear();
    }

    void feed_byte(uint8_t b) {
        if (parse_state == ParseState::OscString) {
            if (b == 0x07) {
                finish_osc();
                parse_state = ParseState::Ground;
            } else if (b == 0x1b) {
                parse_state = ParseState::OscEsc;
            } else if (osc_buf.size() < 4096) {
                osc_buf.push_back(static_cast<char>(b));
            }
            return;
        }
        if (parse_state == ParseState::OscEsc) {
            if (b == '\\') {
                finish_osc();
                parse_state = ParseState::Ground;
            } else {
                finish_osc();
                parse_state = ParseState::Escape;
                feed_byte(b);
            }
            return;
        }
        if (parse_state == ParseState::Escape) {
            if (b == '[') {
                parse_state = ParseState::CsiParam;
                csi_private_question = false;
                csi_buf.clear();
            } else if (b == ']') {
                parse_state = ParseState::OscString;
                osc_buf.clear();
            } else if (b == '7') {
                plane().saved_col = plane().cursor_col;
                plane().saved_row = plane().cursor_row;
                parse_state = ParseState::Ground;
            } else if (b == '8') {
                plane().cursor_col = std::min(cols - 1, plane().saved_col);
                plane().cursor_row = std::min(rows - 1, plane().saved_row);
                parse_state = ParseState::Ground;
            } else if (b == 'c') {
                primary.init(cols, rows);
                alternate.init(cols, rows);
                use_alternate = false;
                mark_all_dirty();
                parse_state = ParseState::Ground;
            } else {
                parse_state = ParseState::Ground;
            }
            return;
        }
        if (parse_state == ParseState::CsiParam) {
            if (b == '?' && csi_buf.empty() && !csi_private_question) {
                csi_private_question = true;
            } else if (b >= 0x40 && b <= 0x7e) {
                dispatch_csi(static_cast<char>(b));
                parse_state = ParseState::Ground;
            } else if (csi_buf.size() < 128) {
                csi_buf.push_back(static_cast<char>(b));
            }
            return;
        }

        // Ground state
        if (b == 0x1b) {
            utf8_expected = 0;
            parse_state = ParseState::Escape;
            return;
        }
        if (b == '\r') {
            plane().cursor_col = 0;
            plane().pending_wrap = false;
            return;
        }
        if (b == '\n' || b == '\v' || b == '\f') {
            auto& p = plane();
            p.pending_wrap = false;
            if (p.cursor_row == p.scroll_bottom) {
                p.scroll_up(1, cur_bg);
                mark_all_dirty();
            } else if (p.cursor_row + 1 < rows) {
                p.cursor_row += 1;
            }
            return;
        }
        if (b == '\b') {
            auto& p = plane();
            p.pending_wrap = false;
            if (p.cursor_col > 0) p.cursor_col -= 1;
            return;
        }
        if (b == '\t') {
            auto& p = plane();
            p.pending_wrap = false;
            p.cursor_col = std::min(cols - 1, (p.cursor_col / 8u + 1u) * 8u);
            return;
        }
        if (b == 0x07) {
            bell_count += 1;
            return;
        }
        if (b < 0x20) return;

        if (utf8_expected > 0) {
            if ((b & 0xc0) == 0x80) {
                utf8_acc = (utf8_acc << 6) | (b & 0x3f);
                utf8_seen += 1;
                if (utf8_seen == utf8_expected) {
                    put_scalar(utf8_acc);
                    utf8_expected = 0;
                }
                return;
            }
            // Malformed continuation: emit replacement & re-process current byte
            put_scalar(0xfffd);
            utf8_expected = 0;
        }

        if (b < 0x80) {
            put_scalar(b);
        } else if ((b & 0xe0) == 0xc0) {
            utf8_acc = b & 0x1f;
            utf8_expected = 1;
            utf8_seen = 0;
        } else if ((b & 0xf0) == 0xe0) {
            utf8_acc = b & 0x0f;
            utf8_expected = 2;
            utf8_seen = 0;
        } else if ((b & 0xf8) == 0xf0) {
            utf8_acc = b & 0x07;
            utf8_expected = 3;
            utf8_seen = 0;
        } else {
            put_scalar(0xfffd);
        }
    }
};

struct kova_pty_actor {
    int master_fd = -1;
    pid_t child_pid = -1;
    bool child_exited = false;
    int exit_code = 0;
    size_t ring_capacity = 262144;
    std::deque<uint8_t> rx_ring;
    std::deque<uint8_t> tx_pending;
    uint64_t total_fed = 0;
    uint64_t dropped_bytes = 0;
    kova_vt_session_t* vt = nullptr;
};

namespace {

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
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            break;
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
    s->primary.init(cols, rows);
    s->alternate.init(cols, rows);
    s->dirty_rows.assign(rows, 1);
    return s;
}

void kova_vt_session_destroy(kova_vt_session_t* session) {
    delete session;
}

bool kova_vt_session_feed(kova_vt_session_t* session, const uint8_t* bytes, size_t len) {
    if (!session || (!bytes && len > 0)) return false;
    for (size_t i = 0; i < len; ++i) {
        session->feed_byte(bytes[i]);
    }
    if (len > 0) session->frame_generation += 1;
    return true;
}

bool kova_vt_session_resize(kova_vt_session_t* session, uint32_t new_cols, uint32_t new_rows) {
    if (!session || new_cols == 0 || new_rows == 0 || new_cols > 1024 || new_rows > 512) return false;
    if (session->cols == new_cols && session->rows == new_rows) return true;
    session->cols = new_cols;
    session->rows = new_rows;
    session->primary.resize(new_cols, new_rows);
    session->alternate.resize(new_cols, new_rows);
    session->dirty_rows.assign(new_rows, 1);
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
    const bool ctrl = (modifiers & 0x02u) != 0;
    const bool alt = (modifiers & 0x04u) != 0;

    if (ctrl && ((key_code >= 'a' && key_code <= 'z') || (key_code >= 'A' && key_code <= 'Z'))) {
        const char ch = static_cast<char>((key_code & 0x1fu));
        if (alt) seq.push_back('\x1b');
        seq.push_back(ch);
    } else if (key_code == 0x110000u) { // Enter
        seq = "\r";
    } else if (key_code == 0x110001u) { // Tab
        seq = "\t";
    } else if (key_code == 0x110002u) { // Escape
        seq = "\x1b";
    } else if (key_code == 0x110003u) { // Backspace
        seq = "\x7f";
    } else if (key_code >= 0x11000au && key_code <= 0x11000du) { // ArrowLeft, Right, Up, Down
        char letter = 'A';
        if (key_code == 0x11000au) letter = 'D';
        else if (key_code == 0x11000bu) letter = 'C';
        else if (key_code == 0x11000cu) letter = 'A';
        else letter = 'B';
        seq = session->app_cursor_keys ? std::string("\x1bO") + letter : std::string("\x1b[") + letter;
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

/* KOV-1000: POSIX PTY Actor */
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
                break; // Backpressure pause or EAGAIN/EOF — 0 bytes dropped!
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

/* KOV-1001: Batched GPU/Texture Terminal Grid Renderer */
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

        // 1. Coalesced horizontal background spans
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

        // 2. Selection highlight overlay if requested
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

        // 3. Non-blank foreground glyphs via shared GlyphAtlas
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

    // 4. Cursor block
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
