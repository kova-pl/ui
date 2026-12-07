#include "kova/ui_host/tui_host.hpp"
#include "kova/ui_host/host_scene_core.hpp"
#include "kova/ui/paint_color.hpp"

#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/utext.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <ranges>
#include <utility>

namespace kova::ui_host {
namespace {

using namespace ui;

bool contains(CellRect r, int x, int y) {
    return x >= r.x && y >= r.y && int64_t{x} < int64_t{r.x} + r.w &&
           int64_t{y} < int64_t{r.y} + r.h;
}

CellRect intersect(CellRect a, CellRect b) {
    const int x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    const auto right = std::min(int64_t{a.x} + a.w, int64_t{b.x} + b.w);
    const auto bottom = std::min(int64_t{a.y} + a.h, int64_t{b.y} + b.h);
    return {x, y, static_cast<int>(std::max<int64_t>(0, right - x)),
                  static_cast<int>(std::max<int64_t>(0, bottom - y))};
}

bool nonempty(CellRect r) { return r.w > 0 && r.h > 0; }

std::string safe_text(std::string_view bytes, bool multiline) {
    std::string result;
    size_t offset = 0;
    while (offset < bytes.size()) {
        const auto length = static_cast<int32_t>(std::min<size_t>(4, bytes.size() - offset));
        int32_t next = 0;
        UChar32 cp;
        U8_NEXT(bytes.data() + offset, next, length, cp);
        if (cp < 0) result += "�";
        else if (u_charType(cp) != U_CONTROL_CHAR && cp != 0x2028 && cp != 0x2029 &&
                 !u_hasBinaryProperty(cp, UCHAR_BIDI_CONTROL))
            result.append(bytes.substr(offset, next));
        else if (multiline && (cp == '\n' || (cp == '\r' && bytes.substr(offset, 2) != "\r\n")))
            result += '\n';
        else if (cp == '\t') result += ' ';
        offset += next;
    }
    return result;
}

int grapheme_width(std::string_view cluster) {
    const auto length = static_cast<int32_t>(cluster.size());
    int width = 0;
    bool emoji = false, text_variant = false, emoji_variant = false, keycap = false;
    for (int32_t i = 0; i < length;) {
        UChar32 cp;
        U8_NEXT(cluster.data(), i, length, cp);
        const auto type = u_charType(cp);
        if (cp == 0xfe0e) text_variant = true;
        if (cp == 0xfe0f) emoji_variant = true;
        if (cp == 0x20e3) keycap = true;
        if (type == U_NON_SPACING_MARK || type == U_ENCLOSING_MARK ||
            type == U_COMBINING_SPACING_MARK || type == U_FORMAT_CHAR) continue;
        const auto east = u_getIntPropertyValue(cp, UCHAR_EAST_ASIAN_WIDTH);
        width = std::max(width, east == U_EA_WIDE || east == U_EA_FULLWIDTH ? 2 : 1);
        emoji |= u_hasBinaryProperty(cp, UCHAR_EMOJI_PRESENTATION);
    }
    return width && !text_variant && (emoji || emoji_variant || keycap) ? 2 : width;
}

template <class Visitor>
void for_graphemes(std::string_view text, Visitor visit) {
    const auto clean = safe_text(text, true);
    if (clean.empty()) return;
    if (clean.size() > size_t{std::numeric_limits<int32_t>::max()})
        throw std::length_error("terminal text exceeds ICU break iterator limits");
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<UText, decltype(&utext_close)> input(
        utext_openUTF8(nullptr, clean.data(), static_cast<int64_t>(clean.size()), &status), utext_close);
    thread_local std::unique_ptr<UBreakIterator, decltype(&ubrk_close)> iterator(
        ubrk_open(UBRK_CHARACTER, "root", nullptr, 0, &status), ubrk_close);
    if (!iterator || U_FAILURE(status)) throw std::runtime_error("cannot initialize terminal grapheme iterator");
    ubrk_setUText(iterator.get(), input.get(), &status);
    if (U_FAILURE(status)) throw std::runtime_error("cannot segment terminal text");
    int32_t start = ubrk_first(iterator.get());
    for (int32_t end = ubrk_next(iterator.get()); end != UBRK_DONE; end = ubrk_next(iterator.get())) {
        const auto cluster = std::string_view(clean).substr(start, end - start);
        if (!visit(cluster, cluster == "\n" ? 0 : grapheme_width(cluster))) break;
        start = end;
    }
}

template <class Visitor>
void layout_text(std::string_view text, int width, Visitor visit) {
    int x = 0, y = 0;
    for_graphemes(text, [&](std::string_view glyph, int cells) {
        if (glyph == "\n") {
            x = 0;
            ++y;
            return visit(x, y, std::string_view{}, 0);
        }
        if (cells == 0) return true;
        if (x && cells > width - x) {
            x = 0;
            ++y;
        }
        const bool keep_going = visit(x, y, glyph, cells);
        x += cells;
        return keep_going;
    });
}

int ansi_index(uint32_t rgb) {
    constexpr std::array levels{0, 95, 135, 175, 215, 255};
    const std::array channels{int((rgb >> 16) & 255), int((rgb >> 8) & 255), int(rgb & 255)};
    const auto squared = [](int difference) { return difference * difference; };
    int index = 0, distance = 0;
    for (const int c : channels) {
        const auto closest = std::ranges::min_element(levels, {}, [&](int l) { return std::abs(l - c); });
        index = 6 * index + static_cast<int>(closest - levels.begin());
        distance += squared(*closest - c);
    }
    index += 16;
    const int gray = std::clamp((channels[0] + channels[1] + channels[2] - 9) / 30, 0, 23);
    const int level = 8 + gray * 10;
    const int gray_distance = squared(channels[0] - level) + squared(channels[1] - level) +
                              squared(channels[2] - level);
    // 0-15 follow the terminal theme. Author RGB maps to the fixed cube/gray bands.
    return gray_distance < distance ? 232 + gray : index;
}

void append_color(std::string& out, CellColor color, bool fg, TuiPalette palette) {
    if (color.kind == CellColor::Kind::Default) return;
    out += fg ? ";38;" : ";48;";
    const auto rgb = color.value;
    if (color.kind == CellColor::Kind::Rgb && palette == TuiPalette::TrueColor) {
        out += "2;" + std::to_string((rgb >> 16) & 255) + ";" + std::to_string((rgb >> 8) & 255) +
               ";" + std::to_string(rgb & 255);
    } else {
        const auto index = color.kind == CellColor::Kind::Indexed ? static_cast<int>(rgb) : ansi_index(rgb);
        out += "5;" + std::to_string(index);
    }
}

void modifiers(TuiEvent& event, int code) {
    if (code < 1) return;
    const int mask = code - 1;
    event.shift = mask & 1;
    event.alt = mask & 2;
    event.ctrl = mask & 4;
}

std::optional<TuiEvent> mouse_event(int bits, int x, int y, bool released) {
    if (x < 1 || y < 1 || bits < 0 || bits > 255) return {};
    TuiEvent event{.shift = bool(bits & 4), .alt = bool(bits & 8), .ctrl = bool(bits & 16),
                   .x = x - 1, .y = y - 1};
    if (bits & 64) {
        event.kind = TuiEventKind::Wheel;
        constexpr std::array<int, 4> dx{0, 0, -1, 1}, dy{-1, 1, 0, 0};
        event.scroll_x = dx[bits & 3];
        event.scroll_y = dy[bits & 3];
    } else {
        event.kind = (bits & 32) ? TuiEventKind::PointerMove :
                     (released || (bits & 3) == 3) ? TuiEventKind::PointerUp : TuiEventKind::PointerDown;
        event.button = (bits & 3) == 3 ? 0 : (bits & 3) + 1;
    }
    return event;
}

std::optional<TuiEvent> terminal_sequence(char end, std::string_view parameters) {
    const bool mouse = parameters.starts_with('<');
    if (mouse) parameters.remove_prefix(1);
    std::array<int, 3> args{};
    size_t count = 0;
    while (!parameters.empty()) {
        if (count == args.size()) return {};
        const auto semi = parameters.find(';');
        const auto part = parameters.substr(0, semi);
        if (!part.empty()) {
            const auto parsed = std::from_chars(part.data(), part.data() + part.size(), args[count]);
            if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size()) return {};
        }
        ++count;
        if (semi == parameters.npos) break;
        parameters.remove_prefix(semi + 1);
    }
    if (mouse) return count == 3 && (end == 'M' || end == 'm') ?
        mouse_event(args[0], args[1], args[2], end == 'm') : std::nullopt;
    TuiEvent event;
    modifiers(event, args[1]);
    switch (end) {
    case 'A': event.key = TuiKey::Up; break;
    case 'B': event.key = TuiKey::Down; break;
    case 'C': event.key = TuiKey::Right; break;
    case 'D': event.key = TuiKey::Left; break;
    case 'H': event.key = TuiKey::Home; break;
    case 'F': event.key = TuiKey::End; break;
    case 'Z': event.key = TuiKey::Tab; event.shift = true; break;
    case 'I': event.kind = TuiEventKind::FocusIn; break;
    case 'O': event.kind = TuiEventKind::FocusOut; break;
    case '~':
        switch (args[0]) {
        case 1: case 7: event.key = TuiKey::Home; break;
        case 2: event.key = TuiKey::Insert; break;
        case 3: event.key = TuiKey::Delete; break;
        case 4: case 8: event.key = TuiKey::End; break;
        case 5: event.key = TuiKey::PageUp; break;
        case 6: event.key = TuiKey::PageDown; break;
        default: return {};
        }
        break;
    default: return {};
    }
    return event;
}

bool is_scroll(PrimitiveKind kind) {
    return HostSceneCore::clips_children(kind);
}

bool default_focusable(const RetainedNode& node) {
    return node.primitive == PrimitiveKind::Input || node.role == Role::TextBox ||
           node.role == Role::Button || node.role == Role::Link ||
           node.role == Role::Option || node.role == Role::ListItem;
}

CellColor paint_color(uint32_t rgba, float opacity, CellColor under) {
    const auto color = rgba8_from_rrggbbaa(rgba);
    const float alpha = color.a * opacity / 255;
    if (alpha <= 0) return under;
    if (alpha >= 1 || under.kind != CellColor::Kind::Rgb) return CellColor::rgb(rgba >> 8);
    const auto mix = [alpha](uint32_t upper, uint32_t lower) {
        return static_cast<uint32_t>(std::lround(upper * alpha + lower * (1 - alpha)));
    };
    return CellColor::rgb((mix(color.r, (under.value >> 16) & 255) << 16) |
                         (mix(color.g, (under.value >> 8) & 255) << 8) | mix(color.b, under.value & 255));
}

struct Transform {
    float a = 1, b = 0, c = 0, d = 1, x = 0, y = 0;
    Transform child(float x, float y, Composite local) const {
        return {a * local.a + c * local.b, b * local.a + d * local.b,
                a * local.c + c * local.d, b * local.c + d * local.d,
                this->x + a * (x + local.tx) + c * (y + local.ty),
                this->y + b * (x + local.tx) + d * (y + local.ty)};
    }
    CellRect to_cells(float width, float height, Viewport units) const {
        const auto axis = [](float origin, float a, float b, float unit) {
            const auto edge = [unit](float v) {
                return static_cast<int>(std::round(std::clamp(v / unit, -1e8f, 1e8f)));
            };
            return std::pair{edge(origin + std::min(0.0f, a) + std::min(0.0f, b)),
                             edge(origin + std::max(0.0f, a) + std::max(0.0f, b))};
        };
        if (!std::isfinite(x + y + a * width + b * width + c * height + d * height)) return {};
        const auto [left, right] = axis(x, a * width, c * height, units.w);
        const auto [top, bottom] = axis(y, b * width, d * height, units.h);
        return {left, top, right - left, bottom - top};
    }
};

} // namespace

CellGrid::CellGrid(int columns, int rows) : columns_(columns), rows_(rows) {
    if (columns < 1 || rows < 1 || columns > max_extent || rows > max_extent)
        throw std::invalid_argument("invalid terminal grid size");
    cells_.resize(size_t(columns) * rows);
}

Cell& CellGrid::cell(int x, int y) { return cells_[size_t(y) * columns_ + x]; }

const Cell& CellGrid::at(int x, int y) const {
    if (!contains(bounds(), x, y)) throw std::out_of_range("terminal cell coordinate");
    return cells_[size_t(y) * columns_ + x];
}

void CellGrid::erase(int x, int y) {
    auto& current = cell(x, y);
    if (current.width == 0) {
        auto& lead = cell(x - 1, y);
        lead = {" ", lead.style, 1};
    }
    if (current.width == 2) {
        auto& tail = cell(x + 1, y);
        tail = {" ", tail.style, 1};
    }
    current = {" ", current.style, 1};
}

void CellGrid::put(int x, int y, std::string_view glyph, uint8_t width, CellStyle style, CellRect clip) {
    if (!contains(clip, x, y) || (width == 2 && !contains(clip, x + 1, y))) return;
    erase(x, y);
    if (width == 2) {
        erase(x + 1, y);
        cell(x + 1, y) = {"", style, 0};
    }
    cell(x, y) = {std::string(glyph), style, width};
}

void CellGrid::fill(CellRect area, CellStyle style) {
    area = intersect(area, bounds());
    for (int y = area.y; y < area.y + area.h; ++y) {
        for (int x = area.x; x < area.x + area.w; ++x) {
            erase(x, y);
            cell(x, y) = {" ", style, 1};
        }
    }
}

void CellGrid::box(CellRect area, CellRect clip, CellStyle style) {
    const auto visible = intersect(intersect(area, clip), bounds());
    if (!nonempty(visible)) return;
    const int64_t right = int64_t{area.x} + area.w - 1, bottom = int64_t{area.y} + area.h - 1;
    for (int y = visible.y; y < visible.y + visible.h; ++y) {
        for (int x = visible.x; x < visible.x + visible.w; ++x) {
            const bool left = x == area.x, top = y == area.y;
            std::string_view glyph;
            if (area.w == 1) glyph = "│";
            else if (area.h == 1) glyph = "─";
            else if (top) glyph = left ? "┌" : x == right ? "┐" : "─";
            else if (y == bottom) glyph = left ? "└" : x == right ? "┘" : "─";
            else if (left || x == right) glyph = "│";
            if (!glyph.empty()) put(x, y, glyph, 1, style, visible);
        }
    }
}

void CellGrid::text(CellRect area, CellRect clip, std::string_view utf8, CellStyle style) {
    const auto visible = intersect(intersect(area, clip), bounds());
    if (!nonempty(visible)) return;
    layout_text(utf8, area.w, [&](int x, int y, std::string_view glyph, int width) {
        const auto row = int64_t{area.y} + y;
        if (row >= visible.y + visible.h) return false;
        const auto col = int64_t{area.x} + x;
        if (width && row >= visible.y && col >= visible.x && col < visible.x + visible.w)
            put(static_cast<int>(col), static_cast<int>(row), glyph, static_cast<uint8_t>(width), style, visible);
        return true;
    });
}

void CellGrid::scroll(CellRect area, int rows, CellStyle blank) {
    area = intersect(area, bounds());
    if (!rows || !nonempty(area)) return;
    rows = std::clamp(rows, -area.h, area.h);
    const int start = rows > 0 ? 0 : area.h - 1, end = rows > 0 ? area.h : -1;
    const int step = rows > 0 ? 1 : -1;
    for (int y = start; y != end; y += step) {
        const int dest = area.y + y, source = dest + rows;
        fill({area.x, dest, area.w, 1}, blank);
        if (y + rows < 0 || y + rows >= area.h) continue;
        for (int x = area.x; x < area.x + area.w; ++x) {
            const auto& from = cell(x, source);
            if (from.width != 0) put(x, dest, from.grapheme, from.width, from.style, area);
        }
    }
}

std::string CellGrid::plain_text() const {
    std::string text;
    for (int y = 0; y < rows_; ++y) {
        std::string line;
        for (int x = 0; x < columns_; ++x) line += at(x, y).grapheme;
        while (!line.empty() && line.back() == ' ') line.pop_back();
        text += line;
        text += '\n';
    }
    return text;
}

ShapedText CellGrid::measure(std::string_view text, uint32_t, float, float width) {
    if (text.empty()) return {};
    const int columns = static_cast<int>(std::clamp(std::floor(width), 1.0f, 1e8f));
    ShapedText result{0, 1, 1};
    layout_text(text, columns, [&](int x, int y, std::string_view, int cells) {
        result.w = std::max(result.w, static_cast<float>(x + cells));
        result.lines = static_cast<size_t>(y) + 1;
        return true;
    });
    result.h = static_cast<float>(result.lines);
    return result;
}

size_t previous_tui_grapheme(std::string_view text) {
    if (text.empty()) return 0;
    size_t last = 0, offset = 0;
    for_graphemes(text, [&](std::string_view glyph, int) {
        last = offset;
        offset += glyph.size();
        return true;
    });
    // CLI editor input contains only sanitized UTF-8. Fall back to dropping
    // the final scalar if a pre-baked label contained control bytes.
    if (offset == text.size()) return last;
    offset = text.size() - 1;
    while (offset > 0 && U8_IS_TRAIL(text[offset])) --offset;
    return offset;
}

std::string TuiAnsiEmitter::emit(const CellGrid& frame) {
    const bool full = !previous_ || previous_->bounds() != frame.bounds();
    std::string out = full ? "\x1b[0m\x1b[2J" : "";
    CellStyle style;
    for (int y = 0; y < frame.rows(); ++y) {
        int cursor = -1;
        for (int x = 0; x < frame.columns(); ++x) {
            const auto& cell = frame.at(x, y);
            if (cell.width == 0 || (full ? cell == Cell{} : cell == previous_->at(x, y))) continue;
            if (cursor != x) out += "\x1b[" + std::to_string(y + 1) + ";" + std::to_string(x + 1) + "H";
            if (style != cell.style) {
                style = cell.style;
                out += "\x1b[0";
                if (style.inverse) out += ";7";
                append_color(out, style.fg, true, palette_);
                append_color(out, style.bg, false, palette_);
                out += 'm';
            }
            out += cell.grapheme;
            cursor = x + cell.width;
        }
    }
    if (style != CellStyle{}) out += "\x1b[0m";
    previous_ = frame;
    return out;
}

std::vector<TuiEvent> TuiInputParser::feed(std::string_view bytes) {
    constexpr std::string_view paste_end = "\x1b[201~";
    constexpr size_t paste_limit = 1024 * 1024;
    pending_.append(bytes);
    std::vector<TuiEvent> events;
    size_t offset = 0;
    while (offset < pending_.size()) {
        auto input = std::string_view(pending_).substr(offset);
        if (in_paste_) {
            const auto end = input.find(paste_end);
            // Keep a possible partial terminator until the next read.
            size_t take = end == input.npos ? input.size() : end;
            if (end == input.npos) {
                for (size_t n = std::min(input.size(), paste_end.size() - 1); n > 0; --n) {
                    if (input.ends_with(paste_end.substr(0, n))) {
                        take -= n;
                        break;
                    }
                }
            }
            paste_overflow_ |= take > paste_limit - paste_.size();
            if (!paste_overflow_) paste_.append(input.substr(0, take));
            offset += take;
            if (end == input.npos) break;
            if (!paste_overflow_)
                events.push_back({.kind = TuiEventKind::Paste, .text = safe_text(paste_, true)});
            paste_.clear();
            in_paste_ = paste_overflow_ = false;
            offset += paste_end.size();
            continue;
        }

        TuiEvent event;
        if (input.front() == '\x1b') {
            if (input.size() == 1) break;
            const char kind = input[1];
            if (kind == '[' || kind == 'O') {
                if (kind == '[' && input.starts_with("\x1b[M")) {
                    if (input.size() < 6) break;
                    const auto byte = [input](size_t i) { return static_cast<unsigned char>(input[i]) - 32; };
                    if (auto mouse = mouse_event(byte(3), byte(4), byte(5), false)) events.push_back(*mouse);
                    offset += 6;
                    continue;
                }
                size_t end = 2;
                while (end < input.size() && end < 64 && input[end] >= 0x20 && input[end] <= 0x3f) ++end;
                if (end == input.size() && end < 64) break;
                if (end < input.size() && end < 64 && input[end] >= '@' && input[end] <= '~') {
                    const auto seq = input.substr(2, end - 1);
                    if (kind == '[' && seq == "200~") in_paste_ = true;
                    else if (auto decoded = terminal_sequence(input[end], seq.substr(0, seq.size() - 1)))
                        events.push_back(*decoded);
                    ++end;
                }
                offset += end;
                continue;
            }
            if (kind == ']' || kind == 'P' || kind == '_' || kind == '^' || kind == 'X') {
                const auto st = input.find("\x1b\\", 2);
                const auto bel = kind == ']' ? input.find('\a', 2) : input.npos;
                if (bel < st) offset += bel + 1;
                else if (st != input.npos) offset += st + 2;
                else if (input.size() <= paste_limit) break;
                else offset += input.size();
                continue;
            }
            if (kind == '\x1b') {
                events.push_back({.key = TuiKey::Escape});
                ++offset;
                continue;
            }
            event.alt = true;
            input.remove_prefix(1);
        }

        const auto first = static_cast<uint8_t>(input.front());
        size_t length = 1;
        switch (first) {
        case '\t': event.key = TuiKey::Tab; break;
        case '\r': case '\n': event.key = TuiKey::Enter; break;
        case ' ': event.key = TuiKey::Space; event.text = " "; break;
        case 8: case 127: event.key = TuiKey::Backspace; break;
        default:
            if (first >= 1 && first <= 26) {
                event.key = TuiKey::Text;
                event.ctrl = true;
                event.text = static_cast<char>('a' + first - 1);
            } else if (first >= 32) {
                const auto expected = U8_IS_LEAD(first) ? U8_COUNT_TRAIL_BYTES(first) + 1 : 1;
                while (length < static_cast<size_t>(expected) && length < input.size() &&
                       U8_IS_TRAIL(input[length])) ++length;
                if (length == input.size() && length < static_cast<size_t>(expected)) {
                    pending_.erase(0, offset);
                    return events;
                }
                event.text = safe_text(input.substr(0, length), false);
                if (!event.text.empty()) event.key = TuiKey::Text;
            }
            break;
        }
        offset += length + event.alt;
        if (event.key != TuiKey::None) events.push_back(std::move(event));
    }
    pending_.erase(0, offset);
    return events;
}

std::vector<TuiEvent> TuiInputParser::flush() {
    const bool escape = escape_pending();
    pending_.clear();
    paste_.clear();
    in_paste_ = paste_overflow_ = false;
    if (escape) return {{.key = TuiKey::Escape}};
    return {};
}

struct TuiNativeHost::Impl {
    struct Node {
        NodeId id;
        RetainedNode retained;
        size_t parent;
        std::vector<TextSpanRun> text_spans;
        Transform world;
        CellRect bounds, clip, visible;
        CellStyle style;
        float opacity = 1;
        float content_w = 0, content_h = 0;
        bool disabled = false, read_only = false;
    };
    struct Popup {
        NodeId id, saved_focus;
    };
    struct Approval {
        std::string prompt;
        AgentHost::Time deadline;
        std::optional<AgentDecision> decision;
        bool complete = false;
        bool acknowledged = false;
    };

    static constexpr size_t no_parent = std::numeric_limits<size_t>::max();
    HostSceneCore scene_core;
    CellGrid grid;
    Viewport units;
    std::vector<Node> nodes;
    std::unordered_map<NodeId, size_t> indices;
    std::unordered_map<NodeId, TuiNodeBehavior> behaviors;
    std::unordered_map<NodeId, Viewport> offsets;
    std::unordered_map<NodeId, AgentHandle> agent_nodes;
    std::vector<NodeId> focus_order;
    std::vector<Popup> popups;
    NodeId focused = kNoNode, pressed = kNoNode, trap = kNoNode;
    bool composing = false, window_focused = true, interactive = false;
    TuiDispatch dispatch;
    mutable std::mutex approval_mutex;
    std::condition_variable_any approval_changed;
    std::optional<Approval> approval;
    std::function<AgentHost::Time()> monotonic_now = std::chrono::steady_clock::now;
    std::unique_ptr<TuiAgentBridge> agent;

    Impl(int columns, int rows, Viewport cell_size) : grid(columns, rows), units(cell_size) {
        if (!(std::isfinite(units.w) && std::isfinite(units.h) && units.w > 0 && units.h > 0))
            throw std::invalid_argument("invalid terminal cell size");
    }

    const TuiNodeBehavior& behavior(NodeId id) const {
        static const TuiNodeBehavior defaults;
        const auto found = behaviors.find(id);
        return found == behaviors.end() ? defaults : found->second;
    }

    bool within(NodeId id, NodeId ancestor) const {
        if (ancestor == kNoNode) return true;
        const auto found = indices.find(id);
        if (found == indices.end()) return false;
        for (auto index = found->second; index != no_parent; index = nodes[index].parent)
            if (nodes[index].id == ancestor) return true;
        return false;
    }

    void copy_tree(const LayoutPipeline& layout, NodeId id, size_t parent) {
        const auto& retained = layout.node(id);
        const auto index = nodes.size();
        indices.emplace(id, index);
        const auto spans = layout.node_text_spans(id);
        nodes.push_back({id, retained, parent, {spans.begin(), spans.end()}});
        std::vector<NodeId> overlays;
        for (auto child = retained.first_child; child != kNoNode; child = layout.node(child).next_sibling) {
            const auto& n = layout.node(child);
            if (n.primitive == PrimitiveKind::Overlay) overlays.push_back(child);
            else {
                nodes[index].content_w = std::max(nodes[index].content_w, n.bounds.x + n.bounds.w);
                nodes[index].content_h = std::max(nodes[index].content_h, n.bounds.y + n.bounds.h);
                copy_tree(layout, child, index);
            }
        }
        for (const auto child : overlays) copy_tree(layout, child, index);
    }

    void copy_scene_core(NodeId id, size_t parent) {
        const auto& src = scene_core.get(id);
        RetainedNode retained{};
        retained.primitive = src.primitive;
        retained.role = src.role;
        retained.name = src.name;
        retained.text = src.text;
        retained.parent = src.parent;
        retained.bounds = src.bounds;
        retained.style.composite = src.composite;
        retained.style.paint = src.paint;
        retained.style.border_width = src.border_width;
        retained.style.font_size = src.font_size;
        retained.style.font_token = src.font_token;
        const auto index = nodes.size();
        indices.emplace(id, index);
        nodes.push_back({id, std::move(retained), parent, src.text_spans});
        std::vector<NodeId> overlays;
        for (const auto child : src.children) {
            const auto& cn = scene_core.get(child);
            if (cn.primitive == PrimitiveKind::Overlay) overlays.push_back(child);
            else {
                nodes[index].content_w = std::max(nodes[index].content_w, cn.bounds.x + cn.bounds.w);
                nodes[index].content_h = std::max(nodes[index].content_h, cn.bounds.y + cn.bounds.h);
                copy_scene_core(child, index);
            }
        }
        for (const auto child : overlays) copy_scene_core(child, index);
    }

    Viewport scroll_position(const Node& n) {
        const auto& c = n.retained.style.composite;
        const Viewport initial{c.scroll_x, c.scroll_y};
        auto it = offsets.find(n.id);
        if (it == offsets.end()) return initial;
        auto& extra = it->second;
        const auto& r = n.retained.bounds;
        const auto x = std::clamp(initial.w + extra.w, 0.0f, std::max(0.0f, n.content_w - r.w));
        const auto y = std::clamp(initial.h + extra.h, 0.0f, std::max(0.0f, n.content_h - r.h));
        extra = {x - initial.w, y - initial.h};
        return {x, y};
    }

    void geometry() {
        for (auto& n : nodes) {
            const auto& style = n.retained.style;
            const auto& r = n.retained.bounds;
            Transform origin;
            n.clip = grid.bounds();
            CellStyle inherited;
            n.opacity = style.composite.opacity;
            const auto& controls = behavior(n.id);
            n.disabled = controls.disabled;
            n.read_only = controls.read_only;
            if (n.parent != no_parent) {
                const auto& p = nodes[n.parent];
                const auto scroll = scroll_position(p);
                origin = p.world.child(-scroll.w, -scroll.h, {1, 0, 0, 1, 0, 0, 1, 0, 0});
                n.clip = is_scroll(p.retained.primitive) ? p.visible : p.clip;
                inherited = p.style;
                n.opacity *= p.opacity;
                n.disabled |= p.disabled;
                n.read_only |= p.read_only;
            }
            n.world = origin.child(r.x, r.y, style.composite);
            n.bounds = n.world.to_cells(r.w, r.h, units);
            n.visible = intersect(n.bounds, n.clip);
            n.style.bg = paint_color(style.paint.bg, n.opacity, inherited.bg);
            n.style.fg = style.paint.color ? paint_color(style.paint.color, n.opacity, n.style.bg) : inherited.fg;
        }
    }

    void paint() {
        grid.fill(grid.bounds());
        for (const auto& n : nodes) {
            if (n.opacity <= 0 || !nonempty(n.visible)) continue;
            const auto& spec = n.retained;
            const auto& paint = spec.style.paint;
            const bool border = spec.style.border_width > 0;
            auto style = n.style;
            style.inverse = window_focused && focused && within(n.id, focused);
            if (rgba8_from_rrggbbaa(paint.bg).a || (style.inverse && n.id == focused)) grid.fill(n.visible, style);
            if (border) {
                auto edge = style;
                edge.fg = paint.border_color ? paint_color(paint.border_color, n.opacity, style.bg) : style.fg;
                grid.box(n.bounds, n.clip, edge);
            }
            const auto& text = spec.text.empty() ? spec.name : spec.text;
            if (text.empty()) continue;
            const auto& padding = spec.style.padding;
            const auto inset = [border](float value, float unit) {
                return static_cast<int>(std::ceil(std::min(1e8f, value / unit))) + int(border);
            };
            const CellRect inner{n.bounds.x + inset(padding.left, units.w),
                                 n.bounds.y + inset(padding.top, units.h),
                                 n.bounds.w - inset(padding.left, units.w) - inset(padding.right, units.w),
                                 n.bounds.h - inset(padding.top, units.h) - inset(padding.bottom, units.h)};
            if (spec.text.empty() || n.text_spans.empty()) {
                grid.text(inner, n.visible, text, style);
            } else {
                const auto visible = intersect(intersect(inner, n.visible), grid.bounds());
                if (nonempty(visible)) {
                    int cursor_x = inner.x;
                    size_t pos = 0;
                    const auto draw_segment = [&](std::string_view seg, CellStyle seg_style) {
                        if (seg.empty()) return;
                        const int remaining_w = std::max(0, inner.x + inner.w - cursor_x);
                        if (remaining_w > 0) {
                            grid.text(CellRect{cursor_x, inner.y, remaining_w, inner.h}, visible, seg, seg_style);
                        }
                        for_graphemes(seg, [&](std::string_view glyph, int cells) {
                            if (glyph != "\n") cursor_x += cells;
                            return true;
                        });
                    };
                    for (const auto& run : n.text_spans) {
                        const size_t rb = std::min<size_t>(run.byte_begin, text.size());
                        const size_t re = std::min<size_t>(run.byte_end, text.size());
                        if (rb > pos) draw_segment(std::string_view(text).substr(pos, rb - pos), style);
                        if (re > rb) {
                            CellStyle run_style = style;
                            if (run.bg) run_style.bg = paint_color(run.bg, n.opacity, style.bg);
                            if (run.color) run_style.fg = paint_color(run.color, n.opacity, run_style.bg);
                            draw_segment(std::string_view(text).substr(rb, re - rb), run_style);
                            pos = re;
                        }
                    }
                    if (pos < text.size()) draw_segment(std::string_view(text).substr(pos), style);
                }
            }
        }
    }

    void rebuild() {
        geometry();
        std::vector<NodeId> popup_order;
        trap = kNoNode;
        for (const auto& n : nodes) {
            const auto& controls = behavior(n.id);
            if (n.opacity <= 0 || !nonempty(n.visible) || n.disabled) continue;
            if (controls.trap_focus || n.retained.role == Role::Dialog) trap = n.id;
            if (trap == n.id || controls.popup) popup_order.push_back(n.id);
        }
        auto previous = popups;
        popups.clear();
        std::optional<NodeId> restore;
        for (auto it = previous.rbegin(); it != previous.rend(); ++it) {
            if (std::ranges::find(popup_order, it->id) == popup_order.end() &&
                (focused == kNoNode || !indices.contains(focused) || within(focused, it->id)))
                restore = it->saved_focus;
        }
        for (const auto id : popup_order) {
            const auto old = std::ranges::find(previous, id, &Popup::id);
            const auto anchor = behavior(id).return_focus;
            popups.push_back(old != previous.end() ? *old : Popup{id, anchor ? anchor : focused});
        }

        auto order = std::move(focus_order);
        focus_order.clear();
        for (const auto& n : nodes) {
            if (n.opacity <= 0 || n.disabled || !within(n.id, trap) ||
                !behavior(n.id).focusable.value_or(default_focusable(n.retained))) continue;
            if (nonempty(n.visible) || (nonempty(n.bounds) && scrolling_ancestor(n.id)))
                focus_order.push_back(n.id);
        }
        const auto candidate = restore.value_or(focused);
        const auto eligible = [&](NodeId id) { return std::ranges::find(focus_order, id) != focus_order.end(); };
        if (eligible(candidate)) focused = candidate;
        else if ((candidate != kNoNode || trap != kNoNode) && !focus_order.empty()) {
            const auto old = std::ranges::find(order, candidate);
            focused = focus_order[std::min(static_cast<size_t>(old == order.end() ? 0 : old - order.begin()),
                                           focus_order.size() - 1)];
        } else focused = kNoNode;
        paint();
    }

    NodeId scrolling_ancestor(NodeId id) const {
        for (size_t i = indices.at(id); i != no_parent; i = nodes[i].parent)
            if (is_scroll(nodes[i].retained.primitive)) return nodes[i].id;
        return kNoNode;
    }

    bool scroll(NodeId id, float dx, float dy) {
        const auto& n = nodes[indices.at(id)];
        const auto before = scroll_position(n);
        auto& extra = offsets[id];
        extra.w += dx * units.w;
        extra.h += dy * units.h;
        if (scroll_position(n) == before) return false;
        geometry();
        return true;
    }

    void show_focus() {
        const auto index = indices.at(focused);
        for (auto i = nodes[index].parent; i != no_parent; i = nodes[i].parent) {
            const auto& parent = nodes[i];
            const auto& bounds = nodes[index].bounds;
            if (!is_scroll(parent.retained.primitive)) continue;
            const auto delta = [](int start, int end, int low, int high) {
                if (start < low) return start - low;
                if (end > high) return std::min(start - low, end - high);
                return 0;
            };
            const auto& view = parent.bounds;
            scroll(parent.id, delta(bounds.x, bounds.x + bounds.w, view.x, view.x + view.w),
                              delta(bounds.y, bounds.y + bounds.h, view.y, view.y + view.h));
        }
    }

    bool set_focus(NodeId id) {
        if (id && std::ranges::find(focus_order, id) == focus_order.end()) return false;
        focused = id;
        if (id) show_focus();
        paint();
        return true;
    }

    bool move_focus(const TuiEvent& event, bool tab) {
        if (focus_order.empty()) return false;
        const bool reverse = (tab && event.shift) || event.key == TuiKey::Left || event.key == TuiKey::Up;
        NodeId scope = kNoNode;
        if (!tab && focused) {
            for (auto i = indices.at(focused); i != no_parent; i = nodes[i].parent) {
                const auto& n = nodes[i];
                if (is_scroll(n.retained.primitive) || n.retained.role == Role::List) {
                    scope = n.id;
                    break;
                }
            }
        }
        auto order = focus_order | std::views::filter([&](NodeId id) { return within(id, scope); });
        std::vector<NodeId> candidates(order.begin(), order.end());
        if (candidates.empty()) return false;
        const auto current = std::ranges::find(candidates, focused);
        if (current == candidates.end()) return set_focus(reverse ? candidates.back() : candidates.front());
        const size_t index = current - candidates.begin();
        return set_focus(candidates[(index + (reverse ? candidates.size() - 1 : 1)) % candidates.size()]);
    }

    NodeId hit(int x, int y) const {
        for (const auto& n : nodes | std::views::reverse)
            if (n.opacity > 0 && contains(n.visible, x, y)) return n.id;
        return kNoNode;
    }

    bool send(NodeId id, TuiAction action, const TuiEvent& event, ChangeSource source, ChangeReason reason) {
        const auto callback = dispatch;
        return id && callback && callback(id, action, event, {source, reason});
    }

    bool approve_key(const TuiEvent& event) {
        if (!interactive || !window_focused || composing || event.kind != TuiEventKind::Key || event.alt || event.shift ||
            !event.ctrl || event.key != TuiKey::Text || (event.text != "y" && event.text != "n")) return false;
        std::lock_guard lock(approval_mutex);
        if (!approval) return false;
        const auto now = monotonic_now();
        if (now >= approval->deadline) {
            approval_changed.notify_all();
        } else if (!approval->decision &&
                   (event.text == "n" || approval->acknowledged)) {
            approval->decision = event.text == "y" ? AgentDecision::Allow : AgentDecision::Deny;
            approval_changed.notify_all();
        }
        return true;
    }
};

TuiNativeHost::TuiNativeHost(int columns, int rows, Viewport cell_size)
    : impl_(std::make_unique<Impl>(columns, rows, cell_size)) {}

TuiNativeHost::~TuiNativeHost() = default;

void TuiNativeHost::present(const LayoutPipeline& layout) {
    auto& s = *impl_;
    s.indices.clear();
    s.nodes.clear();
    if (layout.root()) s.copy_tree(layout, layout.root(), Impl::no_parent);
    std::erase_if(s.offsets, [&](const auto& pair) { return !s.indices.contains(pair.first); });
    std::erase_if(s.agent_nodes, [&](const auto& pair) {
        if (s.indices.contains(pair.first)) return false;
        s.agent->unmount(pair.second);
        return true;
    });
    if (s.agent) {
        std::erase_if(s.agent_nodes, [&](const auto& pair) {
            return !s.agent->is_live(pair.second);
        });
    }
    if (!s.indices.contains(s.pressed)) s.pressed = kNoNode;
    s.rebuild();
}

void TuiNativeHost::apply(MountBatch batch) {
    auto& s = *impl_;
    (void)s.scene_core.apply(batch);
    s.indices.clear();
    s.nodes.clear();
    if (s.scene_core.root()) s.copy_scene_core(s.scene_core.root(), Impl::no_parent);
    std::erase_if(s.offsets, [&](const auto& pair) { return !s.indices.contains(pair.first); });
    std::erase_if(s.agent_nodes, [&](const auto& pair) {
        if (s.indices.contains(pair.first)) return false;
        s.agent->unmount(pair.second);
        return true;
    });
    if (s.agent) {
        std::erase_if(s.agent_nodes, [&](const auto& pair) {
            return !s.agent->is_live(pair.second);
        });
    }
    if (!s.indices.contains(s.pressed)) s.pressed = kNoNode;
    s.rebuild();
}

void TuiNativeHost::resize(int columns, int rows) {
    {
        std::lock_guard lock(impl_->approval_mutex);
        if (impl_->approval) impl_->approval->complete = impl_->approval->acknowledged = false;
    }
    impl_->grid = CellGrid(columns, rows);
    impl_->rebuild();
}

void TuiNativeHost::set_behavior(NodeId node, TuiNodeBehavior behavior) {
    impl_->behaviors.insert_or_assign(node, behavior);
    if (impl_->indices.contains(node)) impl_->rebuild();
}

void TuiNativeHost::set_dispatch(TuiDispatch dispatch) { impl_->dispatch = std::move(dispatch); }
void TuiNativeHost::set_ime_composing(bool active) noexcept { impl_->composing = active; }
NodeId TuiNativeHost::focused_node() const noexcept { return impl_->focused; }
bool TuiNativeHost::focus(NodeId id) { return impl_->set_focus(id); }

bool TuiNativeHost::handle(const TuiEvent& event) {
    auto& s = *impl_;
    using enum TuiEventKind;
    if (s.approve_key(event)) return true;
    const auto popup = s.popups.empty() ? kNoNode : s.popups.back().id;
    if (event.kind == FocusIn || event.kind == FocusOut) {
        s.window_focused = event.kind == FocusIn;
        if (!s.window_focused) s.pressed = kNoNode;
        s.paint();
        return true;
    }
    if (event.kind == TuiEventKind::Key || event.kind == Paste) {
        const auto id = s.focused;
        const auto* node = id ? &s.nodes[s.indices.at(id)] : nullptr;
        const bool editing = node && (node->retained.primitive == PrimitiveKind::Input ||
                                      node->retained.role == Role::TextBox);
        if (event.kind == Paste)
            return editing && !node->read_only &&
                   s.send(id, TuiAction::Text, event, ChangeSource::Keyboard, ChangeReason::InputChange);
        if (s.composing) return s.send(id, TuiAction::Key, event, ChangeSource::Keyboard, ChangeReason::InputChange);
        if (event.ctrl || event.alt)
            return s.send(id, TuiAction::Key, event, ChangeSource::Shortcut, ChangeReason::Shortcut);
        if (event.key == TuiKey::Escape && popup)
            return s.behavior(popup).dismissible &&
                   s.send(popup, TuiAction::Dismiss, event, ChangeSource::Keyboard, ChangeReason::EscapeKey);
        if (event.key == TuiKey::Tab) return s.move_focus(event, true);
        if (editing && (event.key == TuiKey::Text || event.key == TuiKey::Space))
            return !node->read_only && s.send(id, TuiAction::Text, event, ChangeSource::Keyboard, ChangeReason::InputChange);
        if (!editing && (event.key == TuiKey::Enter || event.key == TuiKey::Space))
            return s.send(id, TuiAction::Activate, event, ChangeSource::Keyboard, ChangeReason::Press);
        if (!editing && (event.key == TuiKey::Up || event.key == TuiKey::Down ||
                         event.key == TuiKey::Left || event.key == TuiKey::Right))
            return s.move_focus(event, false);
        if (editing && node->read_only && (event.key == TuiKey::Backspace || event.key == TuiKey::Delete))
            return true;
        return s.send(id, TuiAction::Key, event, ChangeSource::Keyboard, ChangeReason::ListNavigation);
    }

    auto target = s.hit(event.x, event.y);
    if (event.kind == PointerDown && popup && !s.within(target, popup)) {
        s.pressed = kNoNode;
        const bool modal = s.trap == popup;
        const bool handled = s.behavior(popup).dismissible &&
            s.send(popup, TuiAction::Dismiss, event, ChangeSource::Mouse, ChangeReason::OutsidePress);
        if (modal || !s.within(target, s.trap) || (target && !s.indices.contains(target))) return handled;
    }
    if (!target || !s.within(target, s.trap) || s.nodes[s.indices.at(target)].disabled) {
        if (event.kind == PointerUp || event.kind == PointerDown) s.pressed = kNoNode;
        return false;
    }
    if (event.kind == Wheel) {
        const auto scroll = s.scrolling_ancestor(target);
        if (!scroll) return false;
        if (s.send(scroll, TuiAction::Scroll, event, ChangeSource::Mouse, ChangeReason::ListNavigation)) return true;
        if (!s.indices.contains(scroll) || !s.scroll(scroll, float(event.scroll_x), float(event.scroll_y)))
            return false;
        s.paint();
        return true;
    }

    auto control = target;
    while (control && std::ranges::find(s.focus_order, control) == s.focus_order.end())
        control = s.nodes[s.indices.at(control)].retained.parent;
    if (event.kind == PointerDown && event.button == 1) {
        s.pressed = control;
        if (control) s.set_focus(control);
    }
    if (event.kind == PointerUp) {
        const auto press = std::exchange(s.pressed, kNoNode);
        if (press && press == control && (event.button == 0 || event.button == 1)) {
            const auto& n = s.nodes[s.indices.at(control)].retained;
            if (n.primitive != PrimitiveKind::Input && n.role != Role::TextBox)
                return s.send(control, TuiAction::Activate, event, ChangeSource::Mouse, ChangeReason::Press);
        }
    }
    return s.send(control ? control : target, TuiAction::Pointer, event, ChangeSource::Mouse, ChangeReason::TriggerPress);
}

CellGrid TuiNativeHost::frame() const {
    auto& s = *impl_;
    auto grid = s.grid;
    std::lock_guard lock(s.approval_mutex);
    if (s.approval) {
        const bool room = s.interactive && grid.rows() >= 2;
        const int y = std::max(0, grid.rows() - 3);
        const CellRect banner{0, y, grid.columns(), grid.rows() - y};
        const CellStyle style{CellColor::indexed(0), CellColor::indexed(11), false};
        grid.fill(banner, style);
        const auto message = "Approve: " + safe_text(s.approval->prompt, false);
        const int prompt_rows = banner.h - int(room);
        const auto metrics = CellGrid::measure(message, 0, 0, banner.w);
        grid.text({0, y, banner.w, prompt_rows}, banner, message, style);
        if (room)
            grid.text({0, grid.rows() - 1, banner.w, 1}, banner, "Ctrl-Y allow  Ctrl-N deny", style);
        s.approval->complete = prompt_rows > 0 && metrics.lines <= static_cast<size_t>(prompt_rows) &&
                               metrics.w <= static_cast<float>(banner.w);
        if (!s.approval->complete) s.approval->acknowledged = false;
    }
    return grid;
}

void TuiNativeHost::acknowledge_frame() {
    auto& s = *impl_;
    std::lock_guard lock(s.approval_mutex);
    if (s.approval && s.approval->complete) s.approval->acknowledged = true;
}

TuiAgentBridge& TuiNativeHost::install_agent_bridge(std::string_view hir, std::string_view sidecar,
                                                   AgentHost host, bool interactive) {
    auto& s = *impl_;
    if (s.agent) throw std::logic_error("terminal already has an agent bridge");
    const auto allow = std::move(host.allow);
    if (!host.monotonic_now) host.monotonic_now = std::chrono::steady_clock::now;
    s.monotonic_now = host.monotonic_now;
    const auto monotonic_now = host.monotonic_now;
    s.interactive = interactive && !allow;
    if (allow || s.interactive) {
        host.allow = [&s, allow, monotonic_now](const AgentInvocation& invocation, std::string_view prompt,
                                               AgentHost::Time deadline, std::stop_token cancel) {
            {
                std::lock_guard lock(s.approval_mutex);
                const auto message = !prompt.empty() ? prompt :
                    (invocation.reveal ? "Open this section?" : "Run this action?");
                s.approval = Impl::Approval{std::string(message), deadline, {}};
            }
            const auto decide = [&]() {
                if (allow) return allow(invocation, prompt, deadline, cancel);
                std::unique_lock lock(s.approval_mutex);
                constexpr auto poll_interval = std::chrono::milliseconds(10);
                while (!cancel.stop_requested() && !s.approval->decision) {
                    const auto remaining = deadline - monotonic_now();
                    if (remaining <= AgentHost::Time::duration::zero()) break;
                    s.approval_changed.wait_for(
                        lock, cancel,
                        std::min(remaining, std::chrono::duration_cast<AgentHost::Time::duration>(poll_interval)),
                        [&] {
                            return s.approval->decision.has_value() || cancel.stop_requested() ||
                                   monotonic_now() >= deadline;
                        });
                }
                if (cancel.stop_requested()) return AgentDecision::Cancel;
                return s.approval->decision.value_or(AgentDecision::Deny);
            };
            struct DismissBanner {
                Impl& state;
                ~DismissBanner() {
                    std::lock_guard lock(state.approval_mutex);
                    state.approval.reset();
                }
            } dismiss{s};
            return decide();
        };
    }
    s.agent = std::make_unique<TuiAgentBridge>(hir, sidecar, std::move(host));
    return *s.agent;
}

TuiAgentBridge* TuiNativeHost::agent_bridge() noexcept { return impl_->agent.get(); }

AgentHandle TuiNativeHost::mount_agent_node(NodeId node, AgentMount mount) {
    auto& s = *impl_;
    if (!s.agent || !s.indices.contains(node) || s.agent_nodes.contains(node))
        throw std::invalid_argument("agent mount requires a presented terminal node with no existing binding");
    auto [it, inserted] = s.agent_nodes.try_emplace(node);
    try {
        it->second = s.agent->mount(std::move(mount));
    } catch (...) {
        s.agent_nodes.erase(it);
        throw;
    }
    return it->second;
}

std::optional<std::string> TuiNativeHost::confirmation() const {
    std::lock_guard lock(impl_->approval_mutex);
    if (impl_->approval) return impl_->approval->prompt;
    return {};
}

} // namespace kova::ui_host
