#include "kova/ui/canvas.hpp"
#include "prepared_text_platform.hpp"

#include "../view_backend/utf8.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <numbers>

namespace kova::ui {
namespace {

template<class Bytes>
void append_word(Bytes& bytes, uint32_t value) {
    for (unsigned i = 0; i < 32; i += 8)
        bytes.push_back(static_cast<std::byte>((value >> i) & 255u));
}

void append_string(std::pmr::vector<std::byte>& bytes, std::string_view value) {
    append_word(bytes, static_cast<uint32_t>(value.size()));
    const auto data = std::as_bytes(std::span(value));
    bytes.insert(bytes.end(), data.begin(), data.end());
}

class SvgCursor {
public:
    explicit SvgCursor(std::string_view input) : input_(input) {}

    static bool letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
    static char upper(char c) { return c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : c; }

    char peek() {
        whitespace();
        return input_.empty() ? '\0' : input_.front();
    }

    bool done() {
        whitespace();
        return input_.empty();
    }

    char command() {
        const char c = peek();
        input_.remove_prefix(1);
        comma_allowed_ = false;
        return c;
    }

    float number() {
        separator();
        if (!input_.empty() && input_.front() == '+') {
            input_.remove_prefix(1);
            if (input_.empty() || (input_.front() != '.' &&
                (input_.front() < '0' || input_.front() > '9'))) fail();
        }
        if (input_.empty()) fail();
        float value = 0;
        const char* end = input_.data() + input_.size();
        const auto result = std::from_chars(input_.data(), end, value);
        if (result.ec != std::errc{} || !std::isfinite(value)) fail();
        input_.remove_prefix(static_cast<size_t>(result.ptr - input_.data()));
        return value;
    }

    bool flag() {
        separator();
        if (input_.empty() || (input_.front() != '0' && input_.front() != '1')) fail();
        const bool value = input_.front() == '1';
        input_.remove_prefix(1);
        return value;
    }

    [[noreturn]] static void fail() { throw std::invalid_argument("invalid SVG path data"); }

private:
    void whitespace() {
        while (!input_.empty() && std::string_view(" \r\n\t\f").find(input_.front()) != std::string_view::npos)
            input_.remove_prefix(1);
    }

    void separator() {
        whitespace();
        if (comma_allowed_ && !input_.empty() && input_.front() == ',') {
            input_.remove_prefix(1);
            whitespace();
        }
        comma_allowed_ = true;
    }

    std::string_view input_;
    bool comma_allowed_ = false;
};

} // namespace

CanvasRecorder::CanvasRecorder(size_t byte_capacity, std::pmr::memory_resource* memory)
    : bytes_(memory) {
    bytes_.reserve(byte_capacity);
}

void CanvasRecorder::reset() noexcept {
    bytes_.clear();
    ++revision_;
}

void CanvasRecorder::reserve_append(size_t size) {
    if (size > bytes_.max_size() - bytes_.size()) throw std::length_error("canvas frame is too large");
    const size_t end = bytes_.size() + size;
    if (end > bytes_.capacity()) {
        const size_t growth = std::min(bytes_.capacity(), bytes_.max_size() - bytes_.capacity());
        bytes_.reserve(std::max(end, bytes_.capacity() + growth));
    }
}

void CanvasRecorder::emit(CanvasOpcode opcode, std::initializer_list<CanvasValue> operands) {
    CanvasOp op{opcode, static_cast<uint8_t>(operands.size()), 0};
    unsigned index = 0;
    for (const auto& operand : operands) {
        if (operand.slot.id != 0) op.animated_operands |= uint16_t{1} << index;
        else if (!std::isfinite(operand.value)) throw std::invalid_argument("non-finite canvas operand");
        ++index;
    }
    const size_t total_bytes = sizeof(op) + operands.size() * sizeof(uint32_t);
    reserve_append(total_bytes);
    if constexpr (std::endian::native == std::endian::little) {
        const size_t pos = bytes_.size();
        bytes_.resize(pos + total_bytes);
        auto* dst = bytes_.data() + pos;
        const uint32_t header = static_cast<uint32_t>(op.opcode) |
                                (uint32_t{op.operand_count} << 8) |
                                (uint32_t{op.animated_operands} << 16);
        std::memcpy(dst, &header, sizeof(header));
        dst += sizeof(header);
        for (const auto& operand : operands) {
            const uint32_t w = operand.slot.id ? operand.slot.id : std::bit_cast<uint32_t>(operand.value);
            std::memcpy(dst, &w, sizeof(w));
            dst += sizeof(w);
        }
    } else {
        append_word(bytes_, static_cast<uint32_t>(op.opcode) | (uint32_t{op.operand_count} << 8) |
                            (uint32_t{op.animated_operands} << 16));
        for (const auto& operand : operands)
            append_word(bytes_, operand.slot.id ? operand.slot.id : std::bit_cast<uint32_t>(operand.value));
    }
    ++revision_;
}

void validate_canvas_tape(CanvasTape tape) {
    canvas_detail::validate_tape(tape, view_backend::detail::valid_utf8);
}

std::vector<std::byte> CanvasRecorder::snapshot_tape(AnimSnapshot slots) const {
    if (bytes_.size() > CanvasTape::max_bytes) throw std::length_error("canvas tape too large");
    std::vector<std::byte> tape(bytes_.begin(), bytes_.end());
    canvas_detail::CanvasCommandReader reader(frame());
    while (!reader.done()) {
        // The reader advances over variable-length strings as well as words.
        const auto offset = bytes_.size() - reader.remaining();
        const auto cmd = reader.next();
        if (!cmd.op.animated_operands) continue;
        tape[offset + 2] = tape[offset + 3] = std::byte{0};
        for (unsigned i = 0; i < cmd.op.operand_count; ++i) {
            if (!(cmd.op.animated_operands & (1u << i))) continue;
            const auto id = cmd.words[i];
            if (!id || id > slots.size()) throw std::out_of_range("canvas animation slot");
            const auto value = std::bit_cast<uint32_t>(slots[id - 1]);
            for (unsigned byte = 0; byte < 4; ++byte)
                tape[offset + 4 * (i + 1) + byte] = static_cast<std::byte>((value >> (8 * byte)) & 255u);
        }
    }
    validate_canvas_tape({tape});
    return tape;
}

void CanvasRecorder::begin_path() { emit(CanvasOpcode::BeginPath, {}); }
void CanvasRecorder::move_to(CanvasValue x, CanvasValue y) { emit(CanvasOpcode::MoveTo, {x, y}); }
void CanvasRecorder::line_to(CanvasValue x, CanvasValue y) { emit(CanvasOpcode::LineTo, {x, y}); }
void CanvasRecorder::quad_to(CanvasValue cx, CanvasValue cy, CanvasValue x, CanvasValue y) {
    emit(CanvasOpcode::QuadTo, {cx, cy, x, y});
}
void CanvasRecorder::cubic_to(CanvasValue c1x, CanvasValue c1y, CanvasValue c2x, CanvasValue c2y,
                              CanvasValue x, CanvasValue y) {
    emit(CanvasOpcode::CubicTo, {c1x, c1y, c2x, c2y, x, y});
}
void CanvasRecorder::arc_to(CanvasValue x1, CanvasValue y1, CanvasValue x2, CanvasValue y2,
                            CanvasValue radius) {
    emit(CanvasOpcode::ArcTo, {x1, y1, x2, y2, radius});
}
void CanvasRecorder::ellipse_to(float rx, float ry, float rotation, bool large, bool sweep,
                                float x, float y) {
    emit(CanvasOpcode::EllipseTo, {rx, ry, rotation, float(large), float(sweep), x, y});
}
void CanvasRecorder::rect(CanvasValue x, CanvasValue y, CanvasValue w, CanvasValue h) {
    emit(CanvasOpcode::Rect, {x, y, w, h});
}
void CanvasRecorder::rounded_rect(CanvasValue x, CanvasValue y, CanvasValue w, CanvasValue h,
                                  CanvasValue radius) {
    emit(CanvasOpcode::RoundedRect, {x, y, w, h, radius});
}
void CanvasRecorder::close_path() { emit(CanvasOpcode::ClosePath, {}); }
void CanvasRecorder::append_path(const Path2D& path) {
    bytes_.insert(bytes_.end(), path.commands_.begin(), path.commands_.end());
    ++revision_;
}

void CanvasRecorder::save() { emit(CanvasOpcode::Save, {}); }
void CanvasRecorder::restore() { emit(CanvasOpcode::Restore, {}); }
void CanvasRecorder::translate(CanvasValue x, CanvasValue y) { emit(CanvasOpcode::Translate, {x, y}); }
void CanvasRecorder::rotate(CanvasValue radians) { emit(CanvasOpcode::Rotate, {radians}); }
void CanvasRecorder::scale(CanvasValue x, CanvasValue y) { emit(CanvasOpcode::Scale, {x, y}); }
void CanvasRecorder::transform(CanvasValue a, CanvasValue b, CanvasValue c, CanvasValue d,
                               CanvasValue tx, CanvasValue ty) {
    emit(CanvasOpcode::Transform, {a, b, c, d, tx, ty});
}

void CanvasRecorder::set_fill_color(CanvasColor c) { emit(CanvasOpcode::FillColor, {c.r, c.g, c.b, c.a}); }
void CanvasRecorder::set_stroke_color(CanvasColor c) { emit(CanvasOpcode::StrokeColor, {c.r, c.g, c.b, c.a}); }
void CanvasRecorder::set_stroke_width(CanvasValue width) { emit(CanvasOpcode::StrokeWidth, {width}); }

void CanvasRecorder::add_stops(std::span<const ColorStop> stops) {
    for (const auto& [offset, c] : stops) emit(CanvasOpcode::ColorStop, {offset, c.r, c.g, c.b, c.a});
}

void CanvasRecorder::set_linear_gradient(CanvasPaint paint, CanvasValue x0, CanvasValue y0,
                                         CanvasValue x1, CanvasValue y1, std::span<const ColorStop> stops) {
    const size_t start = bytes_.size();
    try {
        emit(CanvasOpcode::LinearGradient, {float(paint == CanvasPaint::Stroke), x0, y0, x1, y1});
        add_stops(stops);
    } catch (...) {
        bytes_.resize(start);
        throw;
    }
}

void CanvasRecorder::set_radial_gradient(CanvasPaint paint, CanvasValue x0, CanvasValue y0,
                                         CanvasValue r0, CanvasValue x1, CanvasValue y1,
                                         CanvasValue r1, std::span<const ColorStop> stops) {
    const size_t start = bytes_.size();
    try {
        emit(CanvasOpcode::RadialGradient, {float(paint == CanvasPaint::Stroke), x0, y0, r0, x1, y1, r1});
        add_stops(stops);
    } catch (...) {
        bytes_.resize(start);
        throw;
    }
}

void CanvasRecorder::set_shadow(CanvasColor c, CanvasValue x, CanvasValue y, CanvasValue blur) {
    emit(CanvasOpcode::Shadow, {c.r, c.g, c.b, c.a, x, y, blur});
}
void CanvasRecorder::clip(FillRule rule) { emit(CanvasOpcode::Clip, {float(rule == FillRule::EvenOdd)}); }
void CanvasRecorder::fill(FillRule rule) { emit(CanvasOpcode::Fill, {float(rule == FillRule::EvenOdd)}); }
void CanvasRecorder::stroke() { emit(CanvasOpcode::Stroke, {}); }

void CanvasRecorder::draw_text(std::string_view text, CanvasValue x, CanvasValue y, CanvasFont font) {
    if (text.size() > std::numeric_limits<int>::max() || font.family.size() > std::numeric_limits<int>::max())
        throw std::length_error("canvas text exceeds backend limits");
    reserve_append(sizeof(CanvasOp) + 6 * sizeof(uint32_t) + text.size() + font.family.size());
    emit(CanvasOpcode::DrawText, {x, y, font.size, float(font.tabular_nums)});
    append_string(bytes_, text);
    append_string(bytes_, font.family);
}

void CanvasRecorder::draw_text_spans(std::string_view text, float x, float y, CanvasFont font,
                                     std::span<const TextSpanRun> spans, uint32_t base_rgba,
                                     float opacity) {
    const auto to_color = [opacity](uint32_t rgba) -> CanvasColor {
        const float r = float((rgba >> 24) & 0xff) / 255.0f;
        const float g = float((rgba >> 16) & 0xff) / 255.0f;
        const float b = float((rgba >> 8) & 0xff) / 255.0f;
        const float a = (float(rgba & 0xff) / 255.0f) * std::clamp(opacity, 0.0f, 1.0f);
        return {r, g, b, a};
    };
    if (text.empty()) return;
    if (spans.empty()) {
        set_fill_color(to_color(base_rgba));
        draw_text(text, x, y, font);
        return;
    }
    const auto metrics = measure_text(text, font);
    const float box_top = y - metrics.ascent;
    const float box_h = std::max(1.0f, metrics.ascent + metrics.descent);

    // Pass 1: Background highlights & preedit underlines
    for (const auto& run : spans) {
        const size_t begin = std::min<size_t>(run.byte_begin, text.size());
        const size_t end = std::min<size_t>(run.byte_end, text.size());
        if (end <= begin) continue;
        if (run.bg == 0 && (run.flags & 1u) == 0) continue;
        const float x0 = begin == 0 ? x : x + measure_text(text.substr(0, begin), font).width;
        const float x1 = x + measure_text(text.substr(0, end), font).width;
        if (x1 <= x0) continue;
        if (run.bg != 0) {
            begin_path();
            rect(x0, box_top, x1 - x0, box_h);
            set_fill_color(to_color(run.bg));
            fill();
        }
        if ((run.flags & 1u) != 0) {
            const uint32_t ul_rgba = run.color ? run.color : base_rgba;
            begin_path();
            rect(x0, y + 1.0f, x1 - x0, 1.25f);
            set_fill_color(to_color(ul_rgba));
            fill();
        }
    }

    // Pass 2: Segmented foreground glyph runs
    size_t pos = 0;
    const auto draw_seg = [&](size_t begin, size_t end, uint32_t rgba) {
        if (end <= begin) return;
        const float seg_x = begin == 0 ? x : x + measure_text(text.substr(0, begin), font).width;
        set_fill_color(to_color(rgba));
        draw_text(text.substr(begin, end - begin), seg_x, y, font);
    };
    for (const auto& run : spans) {
        const size_t begin = std::min<size_t>(run.byte_begin, text.size());
        const size_t end = std::min<size_t>(run.byte_end, text.size());
        if (begin > pos) draw_seg(pos, begin, base_rgba);
        if (end > begin) {
            const size_t actual_begin = std::max(pos, begin);
            if (end > actual_begin) {
                draw_seg(actual_begin, end, run.color ? run.color : base_rgba);
                pos = end;
            }
        }
    }
    if (pos < text.size()) draw_seg(pos, text.size(), base_rgba);
}

void CanvasRecorder::draw_paragraph_colors(const ShapedParagraph& paragraph, CanvasValue x, CanvasValue y,
                                           std::span<const CanvasColor> colors) {
    if (colors.size() != paragraph.span_count()) throw std::invalid_argument("wrong paragraph color count");
    const auto start = bytes_.size();
    const auto revision = revision_;
    try {
        using namespace canvas_detail;
        const auto& geometry = *paragraph.data_;
        const auto words = 4 + uint64_t{geometry.lines.size()} * line_record_words +
                           uint64_t{geometry.cells.size()} * cell_record_words +
                           uint64_t{geometry.boxes.size()} * box_record_words;
        if (words > CanvasTape::max_bytes / 4) throw std::length_error("canvas paragraph geometry is too large");
        reserve_append(16 + 4 * size_t(words));
        emit(CanvasOpcode::ParagraphGeometry, {x, y});
        append_word(bytes_, static_cast<uint32_t>(4 * words));
        append_word(bytes_, static_cast<uint32_t>(geometry.lines.size()));
        append_word(bytes_, static_cast<uint32_t>(geometry.cells.size()));
        append_word(bytes_, static_cast<uint32_t>(geometry.boxes.size()));
        append_word(bytes_, geometry.length);
        const auto append_float = [&](float value) { append_word(bytes_, std::bit_cast<uint32_t>(value)); };
        for (const auto& line : geometry.lines) {
            append_word(bytes_, line.utf16_start);
            append_word(bytes_, line.utf16_end);
            for (float value : {line.baseline, line.ascent, line.descent, line.width}) append_float(value);
        }
        for (const auto& cell : geometry.cells) {
            append_word(bytes_, cell.start);
            append_word(bytes_, cell.end);
            append_word(bytes_, cell.line);
            for (float value : {cell.leading, cell.trailing, cell.ascent, cell.descent}) append_float(value);
        }
        for (const auto& box : geometry.boxes)
            for (float value : {box.x, box.y, box.w, box.h}) append_float(value);

        for (const auto& outline : paragraph.outlines()) {
            const bool explicit_color = outline.span_index != UINT32_MAX;
            const auto ink = explicit_color ? colors[outline.span_index] : CanvasColor{};
            size_t length = 0;
            for (const auto& element : outline.elements) {
                const auto verb = static_cast<size_t>(element.verb);
                length += 1 + 4 * canvas_detail::outline_operand_counts[verb];
            }
            if (length > CanvasTape::max_bytes) throw std::length_error("canvas paragraph outline is too large");
            reserve_append(36 + length);
            emit(CanvasOpcode::DrawParagraphColors, {x, y, float(explicit_color), ink.r, ink.g, ink.b, ink.a});
            append_word(bytes_, static_cast<uint32_t>(length));
            for (const auto& element : outline.elements) {
                const auto verb = static_cast<size_t>(element.verb);
                bytes_.push_back(static_cast<std::byte>(verb));
                for (unsigned j = 0; j < canvas_detail::outline_operand_counts[verb]; ++j)
                    append_word(bytes_, std::bit_cast<uint32_t>(element.points[j]));
            }
        }
    } catch (...) {
        bytes_.resize(start);
        revision_ = revision;
        throw;
    }
}

void CanvasRecorder::push_linear_gradient_mask(CanvasValue x0, CanvasValue y0, CanvasValue x1, CanvasValue y1,
                                               std::span<const ColorStop> stops) {
    const auto start = bytes_.size();
    const auto revision = revision_;
    try {
        emit(CanvasOpcode::PushLinearGradientMask, {x0, y0, x1, y1});
        add_stops(stops);
    } catch (...) {
        bytes_.resize(start);
        revision_ = revision;
        throw;
    }
}

void CanvasRecorder::pop_mask() { emit(CanvasOpcode::PopMask, {}); }

bool CanvasRecorder::draw_bitmap(const BitmapHandle& handle, CanvasValue x, CanvasValue y,
                                 CanvasValue w, CanvasValue h) {
    if (!handle.valid()) throw std::invalid_argument("invalid canvas bitmap handle");
    if (handle.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    const auto& bitmap = handle.get();
    if (!canvas_detail::valid_bitmap_size(bitmap.width, bitmap.height) ||
        bitmap.rgba.size() != size_t{bitmap.width} * bitmap.height * 4)
        throw std::invalid_argument("invalid canvas bitmap pixels");
    reserve_append(28 + bitmap.rgba.size());
    emit(CanvasOpcode::DrawBitmap, {x, y, w, h});
    append_word(bytes_, bitmap.width);
    append_word(bytes_, bitmap.height);
    const auto data = std::as_bytes(std::span(bitmap.rgba));
    bytes_.insert(bytes_.end(), data.begin(), data.end());
    return true;
}

Path2D Path2D::from_svg(std::string_view svg) {
    SvgCursor input(svg);
    CanvasRecorder output(0);
    float x = 0, y = 0, start_x = 0, start_y = 0, cx = 0, cy = 0;
    char command = 0, previous = 0;
    while (!input.done()) {
        if (SvgCursor::letter(input.peek())) command = input.command();
        const char verb = SvgCursor::upper(command);
        if (previous == 0 && verb != 'M') SvgCursor::fail();
        const bool relative = verb != command;
        const auto read_x = [&] { return input.number() + (relative ? x : 0); };
        const auto read_y = [&] { return input.number() + (relative ? y : 0); };
        switch (verb) {
        case 'M':
            x = read_x();
            y = read_y();
            output.move_to(x, y);
            start_x = x;
            start_y = y;
            command = relative ? 'l' : 'L';
            break;
        case 'L':
        case 'H':
        case 'V':
            if (verb != 'V') x = read_x();
            if (verb != 'H') y = read_y();
            output.line_to(x, y);
            break;
        case 'Q':
        case 'T':
            if (verb == 'Q') {
                cx = read_x();
                cy = read_y();
            } else if (previous == 'Q' || previous == 'T') {
                cx = 2 * x - cx;
                cy = 2 * y - cy;
            } else {
                cx = x;
                cy = y;
            }
            x = read_x();
            y = read_y();
            output.quad_to(cx, cy, x, y);
            break;
        case 'C':
        case 'S': {
            float first_x = x, first_y = y;
            if (verb == 'C') {
                first_x = read_x();
                first_y = read_y();
            } else if (previous == 'C' || previous == 'S') {
                first_x = 2 * x - cx;
                first_y = 2 * y - cy;
            }
            cx = read_x();
            cy = read_y();
            x = read_x();
            y = read_y();
            output.cubic_to(first_x, first_y, cx, cy, x, y);
            break;
        }
        case 'A': {
            const float rx = input.number();
            const float ry = input.number();
            const float angle = std::remainder(input.number(), 360.f) * (std::numbers::pi_v<float> / 180);
            const bool large = input.flag();
            const bool sweep = input.flag();
            const float old_x = x, old_y = y;
            x = read_x();
            y = read_y();
            if (x != old_x || y != old_y)
                output.ellipse_to(rx, ry, angle, large, sweep, x, y);
            break;
        }
        case 'Z':
            output.close_path();
            x = start_x;
            y = start_y;
            command = 0;
            break;
        default:
            SvgCursor::fail();
        }
        previous = verb;
    }
    Path2D path;
    path.commands_.assign(output.frame().begin(), output.frame().end());
    return path;
}

} // namespace kova::ui

#if defined(_WIN32)
#define TEXT_ABI extern "C" __declspec(dllexport)
#else
#define TEXT_ABI extern "C" __attribute__((visibility("default")))
#endif

namespace {
using namespace kova::ui;

struct NativeSpan {
    uint32_t start, end, font_token;
    float font_size;
    uint32_t weight, flags;
};

struct NativeCaretHit {
    uint32_t utf16_offset, trailing_affinity, line_index;
};

struct NativeCaretHitWithCell {
    NativeCaretHit hit;
    uint32_t cell_index;
};

struct SelectionRects {
    std::vector<TextRect> rects;
};

static_assert(sizeof(NativeSpan) == 24 && sizeof(InlineBoxSpec) == 16 && sizeof(NativeCaretHit) == 12);
static_assert(sizeof(NativeCaretHitWithCell) == 16);
static_assert(sizeof(LineMetrics) == 24 && sizeof(CaretMetrics) == 28 && sizeof(TextRect) == 16);

NativeCaretHit native_caret_hit(const CaretHit& hit) {
    return {hit.utf16_offset, hit.trailing_affinity ? 1u : 0u, hit.line_index};
}

template<class F, class R>
R text_call(F operation, R failure) noexcept {
    try { return operation(); }
    catch (...) { return failure; }
}
} // namespace

TEXT_ABI void kova_paragraph_write_span(NativeSpan* out, size_t i, uint32_t start, uint32_t end,
                                         uint32_t font, float size, uint32_t weight, uint32_t flags) noexcept {
    out[i] = {start, end, font, size, weight, flags};
}

TEXT_ABI void kova_paragraph_write_box(InlineBoxSpec* out, size_t i, uint32_t offset,
                                        float width, float ascent, float descent) noexcept {
    out[i] = {offset, width, ascent, descent};
}

TEXT_ABI ShapedParagraphHandle* kova_paragraph_shape(
    const char* text, size_t length, const NativeSpan* spans, size_t count,
    const InlineBoxSpec* boxes, size_t box_count, float width, uint32_t deterministic) noexcept {
    return text_call([&] {
        if ((!text && length) || (!spans && count) || (!boxes && box_count) ||
            length > INT32_MAX || count > INT32_MAX || box_count > INT32_MAX)
            throw std::invalid_argument("invalid paragraph inputs");
        std::vector<TextSpan> styles;
        styles.reserve(count);
        for (const auto& span : std::span(spans, count)) {
            styles.push_back({{span.start, span.end}, span.font_token, span.font_size, span.weight,
                              (span.flags & 1) != 0, (span.flags & 2) != 0, (span.flags & 4) != 0});
        }
        static std::mutex mutex;
        static ShapedParagraphCache native(512, TextBackend::Native), sim;
        const std::lock_guard lock(mutex);
        auto& cache = deterministic ? sim : native;
        return new ShapedParagraphHandle(cache.shape({text ? text : "", length}, styles,
                                                       {boxes, box_count}, width));
    }, static_cast<ShapedParagraphHandle*>(nullptr));
}

TEXT_ABI void kova_paragraph_destroy(ShapedParagraphHandle* handle) noexcept { delete handle; }

TEXT_ABI int32_t kova_paragraph_hit(const ShapedParagraphHandle* handle, float x, float y,
                                    NativeCaretHit* out) noexcept {
    return text_call([&] {
        *out = native_caret_hit((*handle)->hit_test(x, y));
        return int32_t{1};
    }, int32_t{0});
}

TEXT_ABI int32_t kova_paragraph_hit_with_cell(const ShapedParagraphHandle* handle, float x, float y,
                                              NativeCaretHitWithCell* out) noexcept {
    return text_call([&] {
        const auto hit = (*handle)->hit_test(x, y);
        *out = {native_caret_hit(hit), hit.cell_index};
        return int32_t{1};
    }, int32_t{0});
}

TEXT_ABI void kova_paragraph_caret(const ShapedParagraphHandle* handle, uint32_t offset,
                                   uint32_t trailing, CaretMetrics* out) noexcept {
    *out = (*handle)->caret_metrics(offset, trailing != 0);
}

TEXT_ABI void kova_paragraph_caret_on_line(const ShapedParagraphHandle* handle, uint32_t offset,
                                           uint32_t trailing, uint32_t line, CaretMetrics* out) noexcept {
    *out = (*handle)->caret_metrics_on_line(offset, trailing != 0, line);
}

TEXT_ABI void kova_paragraph_caret_for_hit(const ShapedParagraphHandle* handle, uint32_t offset,
                                           uint32_t trailing, uint32_t line, uint32_t cell,
                                           CaretMetrics* out) noexcept {
    *out = (*handle)->caret_metrics_for_hit({offset, trailing != 0, line, cell});
}

TEXT_ABI int32_t kova_paragraph_box(const ShapedParagraphHandle* handle, size_t i, TextRect* out) noexcept {
    return text_call([&] {
        *out = (*handle)->inline_box_rect(i);
        return int32_t{1};
    }, int32_t{0});
}

TEXT_ABI size_t kova_paragraph_line_count(const ShapedParagraphHandle* handle) noexcept {
    return (*handle)->lines().size();
}

TEXT_ABI void kova_paragraph_line(const ShapedParagraphHandle* handle, size_t i, LineMetrics* out) noexcept {
    *out = (*handle)->lines()[i];
}

TEXT_ABI SelectionRects* kova_paragraph_select(const ShapedParagraphHandle* handle,
                                               uint32_t start, uint32_t end) noexcept {
    return text_call([&] { return new SelectionRects{(*handle)->selection_rects(start, end)}; },
                     static_cast<SelectionRects*>(nullptr));
}

TEXT_ABI size_t kova_paragraph_selection_count(const SelectionRects* selection) noexcept {
    return selection->rects.size();
}

TEXT_ABI void kova_paragraph_selection_rect(const SelectionRects* selection, size_t i, TextRect* out) noexcept {
    *out = selection->rects[i];
}

TEXT_ABI void kova_paragraph_selection_destroy(SelectionRects* selection) noexcept { delete selection; }
