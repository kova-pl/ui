#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kova::ui {

enum class FontVariantNumeric : uint8_t { Normal, TabularNums };
enum class TextBackend : uint8_t { Deterministic, Native };
enum class PreparedTextFormat : uint8_t { Deterministic, CoreText, DirectWrite, Pango };

struct ShapedText {
    float w = 0, h = 0;
    size_t lines = 0;
    bool operator==(const ShapedText&) const = default;
};

using TextMeasure = ShapedText (*)(std::string_view text, uint32_t font_token,
                                   float font_size, float width);

struct ShapedGlyph {
    uint32_t scalar; // Unicode scalar ID used by the deterministic fallback.
    size_t byte_offset;
    uint8_t byte_length;
    float x, y, advance;
    bool operator==(const ShapedGlyph&) const = default;
};

// Immutable render data. The platform payload owns already positioned glyph runs.
struct PreparedText {
    ShapedText bounds;
    float first_baseline = 0;
    PreparedTextFormat format = PreparedTextFormat::Deterministic;
    std::shared_ptr<const void> platform_runs;
    std::vector<ShapedGlyph> glyphs;
};
using PreparedTextHandle = std::shared_ptr<const PreparedText>;

// Runs the platform shaper on the text engine thread. The deterministic
// backend is also available for simulation and hosts without a native shaper.
[[nodiscard]] PreparedTextHandle prepare_native_text(
    std::string_view text, uint32_t font_token, float font_size, float width,
    FontVariantNumeric numeric = FontVariantNumeric::Normal);

struct TextByteRange {
    uint32_t start, end;
    bool operator==(const TextByteRange&) const = default;
};

struct TextSpan {
    TextByteRange byte_range; // Half-open, sorted, non-overlapping UTF-8 ranges.
    uint32_t font_token = 0;
    float font_size = 14;
    uint32_t weight = 400;
    bool italic = false, strikethrough = false, tabular_nums = false;
    bool operator==(const TextSpan&) const = default;
};

struct InlineBoxSpec {
    uint32_t byte_offset; // Insert before the scalar at this offset, in input order.
    float width, ascent, descent;
    bool operator==(const InlineBoxSpec&) const = default;
};

struct CaretHit {
    uint32_t utf16_offset;
    bool trailing_affinity; // Prefer the end of the preceding cluster at a shared offset.
    uint32_t line_index;
    uint32_t cell_index = UINT32_MAX; // Paragraph-local cell selected by hit_test, if any.
};

struct TextRect {
    float x, y, w, h;
};

struct CaretMetrics {
    TextRect rect;
    float baseline, ascent, descent;
};

struct LineMetrics {
    uint32_t utf16_start, utf16_end;
    float baseline, ascent, descent, width;
};

enum class TextOutlineVerb : uint8_t { Move, Line, Cubic, Close };

struct TextOutlineElement {
    TextOutlineVerb verb;
    std::array<float, 6> points{};
};

struct TextOutline {
    uint32_t span_index; // UINT32_MAX uses the canvas fill style.
    std::vector<TextOutlineElement> elements;
};

namespace text_detail { struct ParagraphData; }

// Coordinates are paragraph-local DIPs. Offsets refer to the original text,
// so inserted inline boxes do not consume a UTF-16 unit.
class ShapedParagraph {
public:
    [[nodiscard]] CaretHit hit_test(float x, float y) const;
    // Preserve the visual edge selected by hit_test on this paragraph.
    [[nodiscard]] CaretMetrics caret_metrics_for_hit(const CaretHit& hit) const;
    [[nodiscard]] CaretMetrics caret_metrics(uint32_t utf16_offset, bool trailing_affinity) const;
    // Resolve an offset on the requested line first when it is shared across a wrap.
    // At the start of the wrapped line, an inline box takes precedence over text at the same offset.
    [[nodiscard]] CaretMetrics caret_metrics_on_line(uint32_t utf16_offset, bool trailing_affinity,
                                                     uint32_t line_index) const;
    [[nodiscard]] std::vector<TextRect> selection_rects(uint32_t utf16_start, uint32_t utf16_end) const;
    [[nodiscard]] TextRect inline_box_rect(size_t box_index) const;
    [[nodiscard]] std::span<const LineMetrics> lines() const noexcept;
    [[nodiscard]] ShapedText bounds() const noexcept;
    [[nodiscard]] std::span<const TextOutline> outlines() const noexcept;
    [[nodiscard]] size_t span_count() const noexcept;

private:
    friend class ShapedParagraphCache;
    friend class CanvasRecorder;
    explicit ShapedParagraph(std::shared_ptr<const text_detail::ParagraphData> data);
    std::shared_ptr<const text_detail::ParagraphData> data_;
};

using ShapedParagraphHandle = std::shared_ptr<const ShapedParagraph>;

// Use a cache on the engine thread. Handles are immutable and survive eviction.
// Gaps in the span list use the default style.
class ShapedParagraphCache {
public:
    explicit ShapedParagraphCache(size_t capacity = 512,
                                  TextBackend backend = TextBackend::Deterministic);
    ~ShapedParagraphCache();
    [[nodiscard]] ShapedParagraphHandle shape(
        std::string_view text, std::span<const TextSpan> spans, std::span<const InlineBoxSpec> boxes,
        float max_width = std::numeric_limits<float>::infinity());
    [[nodiscard]] uint64_t cache_hits() const noexcept;
    [[nodiscard]] uint64_t cache_misses() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A cursor over a shaped run. It borrows the supplied UTF-8 bytes and stays
// valid across cache evictions. Reads use scratch storage supplied by the caller.
class ShapedTextRun {
public:
    [[nodiscard]] ShapedText bounds() const noexcept { return bounds_; }
    [[nodiscard]] bool done() const noexcept { return offset_ == text_.size(); }
    size_t read(std::span<ShapedGlyph> output) noexcept;

private:
    friend class PreparedTextCache;
    ShapedTextRun(std::string_view text, float advance, float line_height, float width) noexcept
        : text_(text), advance_(advance), line_height_(line_height), width_(width) {}
    bool next(ShapedGlyph& glyph) noexcept;

    std::string_view text_;
    ShapedText bounds_{};
    float advance_, line_height_, width_;
    size_t offset_ = 0, line_ = 0;
    float x_ = 0;
};

// Hash the UTF-8 content of a GermanString24 after decoding it, independent of
// inline vs. heap representation. Retained nodes compute this once per write.
struct TextFingerprint {
    uint64_t hash;
    size_t length;
    static TextFingerprint of(std::string_view text) noexcept;
    bool operator==(const TextFingerprint&) const = default;
};

class PreparedTextCache {
public:
    // The callback supplies layout metrics on cache misses. shape() continues
    // to use the deterministic glyph cursor and its own cached metrics.
    explicit PreparedTextCache(size_t capacity = 256, TextMeasure measure = nullptr,
                               TextBackend backend = TextBackend::Deterministic);
    [[nodiscard]] ShapedText measure(std::string_view text, uint32_t font_token,
                                     float font_size, float width);
    [[nodiscard]] ShapedText measure(std::string_view text, TextFingerprint content,
                                     uint32_t font_token, float font_size, float width);
    [[nodiscard]] ShapedTextRun shape(std::string_view text, TextFingerprint content,
                                     uint32_t font_token, float font_size, float width);
    [[nodiscard]] PreparedTextHandle prepare(std::string_view text, uint32_t font_token,
                                             float font_size, float width,
                                             FontVariantNumeric numeric = FontVariantNumeric::Normal);
    [[nodiscard]] PreparedTextHandle prepare(std::string_view text, TextFingerprint content,
                                             uint32_t font_token, float font_size, float width,
                                             FontVariantNumeric numeric);
    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] size_t capacity() const noexcept { return entries_.size(); }
    [[nodiscard]] uint64_t cache_hits() const noexcept { return hits_; }
    [[nodiscard]] uint64_t cache_misses() const noexcept { return misses_; }

private:
    static constexpr size_t none = std::numeric_limits<size_t>::max();
    struct Key {
        TextFingerprint content;
        uint32_t font_token;
        float font_size;
        uint32_t width_bucket;
        enum class Kind : uint8_t { Metrics, Callback, Prepared };
        Kind kind;
        FontVariantNumeric numeric;
        bool operator==(const Key&) const = default;
    };
    struct Entry {
        Key key{};
        ShapedText shape;
        PreparedTextHandle prepared;
        std::string text;
        size_t newer = none, older = none, bucket_next = none;
    };

    [[nodiscard]] size_t bucket(const Key& key) const noexcept;
    [[nodiscard]] ShapedText measure_impl(std::string_view text, TextFingerprint content,
                                          uint32_t font_token, float font_size, float width,
                                          TextMeasure measure);
    Entry* find(const Key& key, std::string_view text);
    void store(const Key& key, ShapedText shape, PreparedTextHandle prepared, std::string_view text);
    static PreparedTextHandle prepare_fallback(std::string_view text, uint32_t font, float size, float width,
                                               std::shared_ptr<PreparedText> recycled = {});
    friend PreparedTextHandle prepare_native_text(std::string_view, uint32_t, float, float, FontVariantNumeric);
    void promote(size_t index) noexcept;

    std::vector<Entry> entries_;
    std::vector<size_t> buckets_;
    std::vector<std::shared_ptr<PreparedText>> free_prepared_;
    TextMeasure measure_;
    TextBackend backend_;
    size_t size_ = 0, newest_ = none, oldest_ = none;
    uint64_t hits_ = 0, misses_ = 0;
};

using ShapedTextCache = PreparedTextCache;

} // namespace kova::ui
