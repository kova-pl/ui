#pragma once

#include "kovar/ui/prepared_text.hpp"

namespace kovar::ui {

PreparedTextHandle shape_platform_text(std::string_view text, uint32_t font, float size, float width,
                                       FontVariantNumeric numeric);

namespace text_detail {

inline constexpr uint32_t no_index = UINT32_MAX;

struct Cluster {
    uint32_t byte_start, byte_end;   // Offsets after inserting inline boxes.
    uint32_t utf16_start, utf16_end;
    uint32_t span_index, box_index;
    bool newline, space, break_before;
};

struct Segment {
    uint32_t byte_start, byte_end;
    uint32_t utf16_start, utf16_end;
    uint32_t span_index, box_index;
};

struct ParagraphInput {
    ParagraphInput(std::string_view text, std::span<const TextSpan> spans,
                   std::span<const InlineBoxSpec> boxes, float width);
    [[nodiscard]] const TextSpan& style(uint32_t span) const noexcept;

    std::string utf8;
    std::u16string utf16;
    std::vector<Cluster> clusters;
    std::vector<Segment> segments;
    std::vector<uint32_t> original_offsets; // Indexed by augmented UTF-16 offset.
    std::span<const TextSpan> spans;
    std::span<const InlineBoxSpec> boxes;
    float width;
};

struct ParagraphCell {
    uint32_t start, end, line;
    float leading, trailing;
    float ascent, descent;
};

struct ParagraphData {
    explicit ParagraphData(const ParagraphInput& input);
    void add_cell(const ParagraphInput& input, const Cluster& cluster, float leading,
                  float trailing, float ascent, float descent);

    ShapedText bounds;
    std::vector<LineMetrics> lines;
    std::vector<ParagraphCell> cells;
    std::vector<TextRect> boxes;
    std::vector<TextOutline> outlines;
    uint32_t length;
    size_t span_count;
};

// The shapers record unhinted paragraph-local contours and discard their
// mutable layout objects before handing the paragraph to paint consumers.
std::shared_ptr<ParagraphData> shape_platform_paragraph(const ParagraphInput& input);
std::shared_ptr<ParagraphData> shape_pango_paragraph(const ParagraphInput& input);
void append_grapheme_outline(TextOutline& outline, std::string_view text, const TextSpan& style, bool rtl,
                             float x, float baseline, float advance);

} // namespace text_detail

} // namespace kovar::ui
