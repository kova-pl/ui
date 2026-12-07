#pragma once

#include "kova/ui/mount_batch.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <future>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace kova::ui {

enum class CanvasOpcode : uint8_t {
    BeginPath, MoveTo, LineTo, QuadTo, CubicTo, ArcTo, EllipseTo,
    Rect, RoundedRect, ClosePath,
    Save, Restore, Translate, Rotate, Scale, Transform,
    FillColor, StrokeColor, StrokeWidth, LinearGradient, RadialGradient, ColorStop,
    Shadow, Clip, Fill, Stroke, DrawText,
    DrawParagraphColors, PushLinearGradientMask, PopMask, DrawBitmap, ParagraphGeometry,
};

// Wire order is opcode:u8, operand_count:u8, animated_operands:u16, then
// operand_count u32 words. All multibyte values are little-endian. A set bit
// in animated_operands selects a slot instead of f32 bits. DrawText appends
// two UTF-8 strings (text and font family), each prefixed by its u32 length.
// DrawParagraphColors appends {length:u32, outline:u8[length]}. Each outline
// verb is followed by the corresponding f32 points. The third operand
// selects paint-time RGBA (1) or the current fill (0).
// DrawBitmap appends {width:u32, height:u32, rgba:u8[width * height * 4]}
// in top-down straight RGBA order. A mask takes consecutive ColorStop ops.
// ParagraphGeometry takes the draw origin and appends a length-prefixed
// paragraph-local geometry record for browser queries.
struct CanvasOp {
    CanvasOpcode opcode;
    uint8_t operand_count;
    uint16_t animated_operands;
};
static_assert(sizeof(CanvasOp) == 4);

struct AnimSlot {
    // Zero is reserved for literals. Slot handles belong to their canvas.
    uint32_t id = 0;
    bool operator==(const AnimSlot&) const = default;
};

struct CanvasValue {
    float value = 0;
    AnimSlot slot{};
    constexpr CanvasValue(float literal = 0) : value(literal) {}
    constexpr CanvasValue(AnimSlot binding) : slot(binding) {}
};

struct CanvasColor {
    CanvasValue r, g, b, a = 1;
};

struct ColorStop {
    CanvasValue offset;
    CanvasColor color;
};

enum class FillRule : uint8_t { NonZero, EvenOdd };
enum class CanvasPaint : uint8_t { Fill, Stroke };

struct CanvasFont {
    std::string_view family = "sans-serif";
    CanvasValue size = 14;
    bool tabular_nums = false;
};

struct CanvasTextMetrics {
    float width, ascent, descent;
};

using CanvasFrame = std::span<const std::byte>;
using AnimSnapshot = std::span<const float>;

// A borrowed, self-contained CanvasFrame with animation slots resolved.
struct CanvasTape {
    static constexpr size_t max_bytes = 4 * 1024 * 1024;
    static constexpr size_t max_save_depth = 256;
    static constexpr size_t max_mask_depth = 8;
    // Four bytes per pixel, plus the DrawBitmap command and dimensions.
    static constexpr uint32_t max_bitmap_pixels = (max_bytes - 28) / 4;
    static constexpr uint32_t max_bitmap_dimension = 16384;
    CanvasFrame bytes;
};

namespace canvas_detail {

inline constexpr std::array<uint8_t, static_cast<size_t>(CanvasOpcode::ParagraphGeometry) + 1> operand_counts{
    0, 2, 2, 4, 6, 5, 7, 4, 5, 0, 0, 0, 2, 1, 2, 6, 4, 4, 1, 5, 7, 5, 7, 1, 1, 0, 4, 7, 4, 0, 4, 2,
};

struct CanvasCommand {
    CanvasOp op;
    std::array<uint32_t, 7> words;
    std::string_view text, family;
    CanvasFrame payload;
    uint32_t bitmap_width = 0, bitmap_height = 0;
};

inline bool valid_bitmap_size(uint32_t width, uint32_t height) {
    return width > 0 && height > 0 && width <= CanvasTape::max_bitmap_dimension &&
           height <= CanvasTape::max_bitmap_dimension && width <= CanvasTape::max_bitmap_pixels / height;
}

inline uint32_t canvas_word(CanvasFrame bytes) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        uint32_t value = 0;
        std::memcpy(&value, bytes.data(), sizeof(value));
        return value;
    }
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<uint32_t>(bytes[i]) << (8 * i);
    return value;
}

inline constexpr std::array<uint8_t, 4> outline_operand_counts{2, 2, 6, 0};

// Outline verbs follow TextOutlineVerb and carry little-endian f32 points.
template<class Visitor>
void visit_outline(CanvasFrame bytes, Visitor visitor) {
    bool contour = false;
    while (!bytes.empty()) {
        const auto verb = std::to_integer<uint8_t>(bytes.front());
        bytes = bytes.subspan(1);
        if (verb >= outline_operand_counts.size() || (!contour && verb != 0))
            throw std::invalid_argument("invalid canvas glyph contour");
        const auto count = outline_operand_counts[verb];
        if (bytes.size() < 4u * count) throw std::invalid_argument("truncated canvas glyph contour");
        std::array<float, 6> points{};
        for (unsigned i = 0; i < count; ++i) {
            points[i] = std::bit_cast<float>(canvas_word(bytes.subspan(4 * i, 4)));
            if (!std::isfinite(points[i])) throw std::invalid_argument("non-finite canvas glyph point");
        }
        bytes = bytes.subspan(4u * count);
        visitor(verb, points);
        contour = verb != 3;
    }
}

// Geometry records hold {lines, cells, boxes, text_length} as u32 counts,
// then line/baseline ranges, logical cluster edges and inline box rectangles.
inline constexpr uint32_t line_record_words = 6, cell_record_words = 7, box_record_words = 4;

inline void validate_paragraph_geometry(CanvasFrame bytes) {
    if (bytes.size() < 16 || bytes.size() % 4) throw std::invalid_argument("invalid canvas paragraph geometry");
    const auto word = [&](size_t index) { return canvas_word(bytes.subspan(4 * index, 4)); };
    const auto lines = word(0), cells = word(1), boxes = word(2), length = word(3);
    const uint64_t cell_start = 4 + uint64_t{lines} * line_record_words;
    const uint64_t box_start = cell_start + uint64_t{cells} * cell_record_words;
    if (!lines || box_start + uint64_t{boxes} * box_record_words != bytes.size() / 4)
        throw std::invalid_argument("invalid canvas paragraph geometry counts");
    const auto point = [&](size_t index) {
        const auto value = std::bit_cast<float>(word(index));
        if (!std::isfinite(value)) throw std::invalid_argument("non-finite canvas paragraph geometry");
        return value;
    };
    uint32_t previous_end = 0;
    float previous_bottom = 0;
    for (size_t i = 4; i < cell_start; i += line_record_words) {
        const auto start = word(i), end = word(i + 1);
        const float baseline = point(i + 2), ascent = point(i + 3), descent = point(i + 4), width = point(i + 5);
        const float bottom = baseline + descent;
        if (start < previous_end || start > end || end > length || bottom < previous_bottom ||
            !std::isfinite(bottom) || ascent < 0 || descent < 0 || width < 0)
            throw std::invalid_argument("invalid canvas paragraph line metrics");
        previous_end = end;
        previous_bottom = bottom;
    }
    previous_end = 0;
    uint32_t previous_line = 0;
    for (size_t i = cell_start; i < box_start; i += cell_record_words) {
        const auto start = word(i), end = word(i + 1), line = word(i + 2);
        if (start < previous_end || start > end || end > length || line >= lines || line < previous_line)
            throw std::invalid_argument("invalid canvas paragraph cell metrics");
        (void)point(i + 3);
        (void)point(i + 4);
        const float ascent = point(i + 5), descent = point(i + 6);
        if (ascent < 0 || descent < 0) throw std::invalid_argument("invalid canvas paragraph cell size");
        previous_end = end;
        previous_line = line;
    }
    for (size_t i = box_start; i < bytes.size() / 4; i += box_record_words) {
        (void)point(i);
        (void)point(i + 1);
        const float width = point(i + 2), height = point(i + 3);
        if (width < 0 || height < 0) throw std::invalid_argument("invalid canvas inline box size");
    }
}

// Shared by the native and wire readers. Strings and commands may be unaligned.
class CanvasCommandReader {
public:
    explicit CanvasCommandReader(CanvasFrame frame) : remaining_(frame) {}
    [[nodiscard]] bool done() const noexcept { return remaining_.empty(); }
    [[nodiscard]] size_t remaining() const noexcept { return remaining_.size(); }

    [[nodiscard]] CanvasCommand next() {
        const auto header = word();
        CanvasCommand cmd{{static_cast<CanvasOpcode>(header & 255),
                           static_cast<uint8_t>(header >> 8), static_cast<uint16_t>(header >> 16)},
                          {}, {}, {}, {}};
        const auto index = static_cast<size_t>(cmd.op.opcode);
        if (index >= operand_counts.size() || cmd.op.operand_count != operand_counts[index] ||
            (cmd.op.animated_operands >> cmd.op.operand_count) != 0)
            throw std::invalid_argument("invalid canvas operation");
        for (unsigned i = 0; i < cmd.op.operand_count; ++i) {
            const auto value = word();
            if (!(cmd.op.animated_operands & (1u << i)) && !std::isfinite(std::bit_cast<float>(value)))
                throw std::invalid_argument("non-finite canvas operand");
            cmd.words[i] = value;
        }
        if (cmd.op.opcode == CanvasOpcode::DrawText) {
            cmd.text = string();
            cmd.family = string();
        } else if (cmd.op.opcode == CanvasOpcode::DrawParagraphColors) {
            cmd.payload = take(word());
            if ((cmd.op.animated_operands & 4) || (cmd.words[2] != 0 && cmd.words[2] != 0x3f800000))
                throw std::invalid_argument("invalid canvas paragraph color mode");
        } else if (cmd.op.opcode == CanvasOpcode::DrawBitmap) {
            cmd.bitmap_width = word();
            cmd.bitmap_height = word();
            if (!valid_bitmap_size(cmd.bitmap_width, cmd.bitmap_height))
                throw std::invalid_argument("invalid canvas bitmap dimensions");
            cmd.payload = take(size_t{cmd.bitmap_width} * cmd.bitmap_height * 4);
        } else if (cmd.op.opcode == CanvasOpcode::ParagraphGeometry) {
            cmd.payload = take(word());
        }
        return cmd;
    }

private:
    CanvasFrame remaining_;

    [[nodiscard]] CanvasFrame take(size_t length) {
        if (length > remaining_.size()) throw std::invalid_argument("truncated canvas command");
        const auto bytes = remaining_.first(length);
        remaining_ = remaining_.subspan(length);
        return bytes;
    }

    [[nodiscard]] uint32_t word() {
        return canvas_word(take(4));
    }

    [[nodiscard]] std::string_view string() {
        const auto bytes = take(word());
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }
};

template<class Utf8Validator>
bool validate_tape(CanvasTape tape, Utf8Validator valid_utf8) {
    if (tape.bytes.size() > CanvasTape::max_bytes) throw std::invalid_argument("canvas tape too large");
    CanvasCommandReader reader(tape.bytes);
    size_t saved = 0, masks = 0;
    std::array<size_t, CanvasTape::max_mask_depth> mask_saves{};
    bool gradient = false, prose = false;
    while (!reader.done()) {
        const auto cmd = reader.next();
        if (cmd.op.animated_operands) throw std::invalid_argument("canvas tape contains animation slots");
        using enum CanvasOpcode;
        prose |= cmd.op.opcode >= DrawParagraphColors;
        switch (cmd.op.opcode) {
        case Save:
            if (++saved > CanvasTape::max_save_depth)
                throw std::invalid_argument("canvas tape save stack too deep");
            break;
        case Restore:
            if (masks && saved == mask_saves[masks - 1])
                throw std::invalid_argument("canvas restore crosses a mask");
            if (saved) --saved;
            break;
        case PushLinearGradientMask:
            if (masks == mask_saves.size()) throw std::invalid_argument("canvas mask stack too deep");
            mask_saves[masks++] = saved;
            break;
        case PopMask:
            if (!masks || mask_saves[--masks] != saved)
                throw std::invalid_argument("unbalanced canvas mask");
            break;
        case DrawParagraphColors:
            visit_outline(cmd.payload, [](auto, const auto&) {});
            break;
        case ParagraphGeometry:
            validate_paragraph_geometry(cmd.payload);
            break;
        case ColorStop:
            if (!gradient) throw std::invalid_argument("canvas color stop without a gradient");
            continue;
        case DrawText:
            if (!valid_utf8(cmd.text) || !valid_utf8(cmd.family))
                throw std::invalid_argument("invalid canvas text UTF-8");
            break;
        default:
            break;
        }
        gradient = cmd.op.opcode == LinearGradient || cmd.op.opcode == RadialGradient ||
                   cmd.op.opcode == PushLinearGradientMask;
    }
    if (masks) throw std::invalid_argument("unclosed canvas mask");
    return prose;
}

} // namespace canvas_detail

// Throws std::invalid_argument for malformed or unresolved tape.
void validate_canvas_tape(CanvasTape tape);


// The engine allocates slots while recording. A frame driver supplies sampled
// values with set() and takes one coherent snapshot for each replay.
class AnimSlots {
public:
    AnimSlot create(float value);
    void set(AnimSlot slot, float value);
    [[nodiscard]] std::vector<float> snapshot() const;

private:
    mutable std::mutex mutex_;
    std::vector<float> values_;
};

class Path2D {
public:
    // Full SVG path command syntax, including relative, smooth and arc commands.
    // Throws std::invalid_argument on malformed data.
    [[nodiscard]] static Path2D from_svg(std::string_view svg);

private:
    friend class CanvasRecorder;
    std::vector<std::byte> commands_;
};

class ShapedParagraph;

struct CanvasBitmap {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

using BitmapHandle = std::shared_future<CanvasBitmap>;

// Copies the encoded PNG or WebP for background decoding. The handle becomes
// ready with the bitmap or a decoding exception.
[[nodiscard]] BitmapHandle decode_canvas_bitmap(std::span<const uint8_t> encoded);

// One linear allocation for headers, operands and strings. Reserve once or
// supply a frame memory resource. Reset retains capacity for subsequent frames.
// Views from frame() are invalidated by recording, reset or destruction.
class CanvasRecorder {
public:
    explicit CanvasRecorder(size_t byte_capacity = 4096,
                            std::pmr::memory_resource* memory = std::pmr::get_default_resource());
    CanvasRecorder(const CanvasRecorder&) = delete;
    CanvasRecorder& operator=(const CanvasRecorder&) = delete;

    void reset() noexcept;
    [[nodiscard]] CanvasFrame frame() const noexcept { return bytes_; }
    [[nodiscard]] uint64_t revision() const noexcept { return revision_; }
    // Owns the frame bytes independently of the recorder. Use one animation
    // snapshot to resolve every slot. The result is ready for KVW1 or replay.
    [[nodiscard]] std::vector<std::byte> snapshot_tape(AnimSnapshot slots = {}) const;

    void begin_path();
    void move_to(CanvasValue x, CanvasValue y);
    void line_to(CanvasValue x, CanvasValue y);
    void quad_to(CanvasValue cx, CanvasValue cy, CanvasValue x, CanvasValue y);
    void cubic_to(CanvasValue c1x, CanvasValue c1y, CanvasValue c2x, CanvasValue c2y,
                  CanvasValue x, CanvasValue y);
    // Add a circular arc tangent to the two segments through (x1, y1).
    void arc_to(CanvasValue x1, CanvasValue y1, CanvasValue x2, CanvasValue y2, CanvasValue radius);
    void rect(CanvasValue x, CanvasValue y, CanvasValue w, CanvasValue h);
    void rounded_rect(CanvasValue x, CanvasValue y, CanvasValue w, CanvasValue h, CanvasValue radius);
    void close_path();
    void append_path(const Path2D& path);

    void save();
    void restore();
    void translate(CanvasValue x, CanvasValue y);
    void rotate(CanvasValue radians);
    void scale(CanvasValue x, CanvasValue y);
    void transform(CanvasValue a, CanvasValue b, CanvasValue c, CanvasValue d,
                   CanvasValue tx, CanvasValue ty);

    void set_fill_color(CanvasColor color);
    void set_stroke_color(CanvasColor color);
    void set_stroke_width(CanvasValue width);
    void set_linear_gradient(CanvasPaint paint, CanvasValue x0, CanvasValue y0,
                             CanvasValue x1, CanvasValue y1, std::span<const ColorStop> stops);
    void set_radial_gradient(CanvasPaint paint, CanvasValue x0, CanvasValue y0, CanvasValue r0,
                             CanvasValue x1, CanvasValue y1, CanvasValue r1,
                             std::span<const ColorStop> stops);
    void set_shadow(CanvasColor color, CanvasValue x, CanvasValue y, CanvasValue blur);
    void clip(FillRule rule = FillRule::NonZero);
    void fill(FillRule rule = FillRule::NonZero);
    void stroke();
    // Coordinates locate the start of the text baseline. Uses the fill style.
    void draw_text(std::string_view text, CanvasValue x, CanvasValue y, CanvasFont font = {});
    // Renders single-line rich text with inline foreground, background, and underline spans.
    void draw_text_spans(std::string_view text, float x, float y, CanvasFont font,
                         std::span<const TextSpanRun> spans, uint32_t base_rgba = 0x172033ff,
                         float opacity = 1.0f);
    // The origin is the paragraph's top-left corner. Supply one ink per span.
    void draw_paragraph_colors(const ShapedParagraph& paragraph, CanvasValue x, CanvasValue y,
                               std::span<const CanvasColor> colors);
    // Masks apply stop alpha to one composited group. Push/pop scope clip,
    // transform and paint state, while the current path follows Canvas rules.
    void push_linear_gradient_mask(CanvasValue x0, CanvasValue y0, CanvasValue x1, CanvasValue y1,
                                   std::span<const ColorStop> stops);
    void pop_mask();
    // Returns false while decode is pending. A settled handle never blocks.
    bool draw_bitmap(const BitmapHandle& bitmap, CanvasValue x, CanvasValue y, CanvasValue w, CanvasValue h);

private:
    friend class Path2D;
    void reserve_append(size_t size);
    void emit(CanvasOpcode opcode, std::initializer_list<CanvasValue> operands);
    void ellipse_to(float rx, float ry, float rotation, bool large, bool sweep, float x, float y);
    void add_stops(std::span<const ColorStop> stops);
    std::pmr::vector<std::byte> bytes_;
    uint64_t revision_ = 0;
};

// These synchronous queries run on the caller's thread. The point is in canvas
// coordinates. As in Canvas 2D, the current path survives fill, stroke and clip.
[[nodiscard]] CanvasTextMetrics measure_text(std::string_view text, CanvasFont font = {},
                                             AnimSnapshot slots = {});
[[nodiscard]] bool is_point_in_path(CanvasFrame frame, float x, float y,
                                    FillRule rule = FillRule::NonZero, AnimSnapshot slots = {});
[[nodiscard]] bool is_point_in_stroke(CanvasFrame frame, float x, float y, AnimSnapshot slots = {});

// DamageScan returns pixel-aligned damage for a retained stream, including the
// old footprints of moving draws, clip changes, antialiasing and shadows.
[[nodiscard]] std::vector<Rect> compute_damage_rects(CanvasFrame frame, AnimSnapshot before,
                                                     AnimSnapshot after, Rect viewport);

struct RgbaPixel {
    uint8_t r, g, b, a;
    bool operator==(const RgbaPixel&) const = default;
};

enum class CanvasImageFormat : uint8_t { PNG, WebP };

// Software backing store for canvas hosts and offscreen capture. Coordinates
// use a top-left origin. Pixel reads return straight (unpremultiplied) RGBA.
class CanvasRaster {
public:
    CanvasRaster(int width, int height);
    ~CanvasRaster();

    void render(CanvasFrame frame, AnimSnapshot slots = {});
    void render_tape(CanvasTape tape);
    void redraw(CanvasFrame frame, AnimSnapshot slots, std::span<const Rect> damage);
    [[nodiscard]] RgbaPixel pixel_at(int x, int y) const;
    [[nodiscard]] bool probe_far_corner(RgbaPixel expected) const;
    [[nodiscard]] std::vector<uint8_t> encode(CanvasImageFormat format) const;

private:
    struct Image;
    std::unique_ptr<Image> image_;
};

struct CanvasExport {
    uint64_t id;
    std::vector<uint8_t> bytes;
};

struct CanvasExportRequest {
    uint64_t id = 0;
    std::future<CanvasExport> result;
};

// A retained canvas has one engine-owned recording and a persistent backing
// store. A frame driver can call repaint() after supplying animation samples.
class Canvas {
public:
    Canvas(int width, int height);
    virtual ~Canvas() = default;
    [[nodiscard]] CanvasRecorder& context() noexcept { return recorder_; }
    [[nodiscard]] const CanvasRecorder& context() const noexcept { return recorder_; }
    [[nodiscard]] AnimSlots& animations() noexcept { return animations_; }
    [[nodiscard]] const AnimSlots& animations() const noexcept { return animations_; }

    void resize(int width, int height);
    [[nodiscard]] std::vector<Rect> repaint();
    [[nodiscard]] const CanvasRaster& raster() const;

protected:
    [[nodiscard]] int width() const noexcept { return width_; }
    [[nodiscard]] int height() const noexcept { return height_; }

private:
    int width_, height_;
    CanvasRecorder recorder_;
    AnimSlots animations_;
    std::unique_ptr<CanvasRaster> raster_;
    uint64_t painted_revision_ = 0;
    std::vector<float> painted_slots_;
};

// Record on the engine thread. Each export snapshots its own frame and slots
// so it can finish after the recorder has been reset or destroyed.
class OffscreenCanvas final : public Canvas {
public:
    using Canvas::Canvas;
    [[nodiscard]] CanvasExportRequest export_image(CanvasImageFormat format) const;
    [[nodiscard]] bool probe_far_corner(RgbaPixel expected) const;
};

} // namespace kova::ui
