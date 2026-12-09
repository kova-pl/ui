#pragma once

#include "kova/ui/workbench.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace kova::ui::workbench {

inline void validate_viewport(Viewport viewport) {
    if (!std::isfinite(viewport.w) || !std::isfinite(viewport.h) || viewport.w < 0 || viewport.h < 0)
        throw std::invalid_argument("invalid workbench viewport");
}

inline void validate_extent(float extent) {
    if (!std::isfinite(extent) || extent <= 0)
        throw std::invalid_argument("invalid workbench item extent");
}

inline double scroll_offset(double requested, double content, double viewport) {
    if (std::isnan(requested)) return 0;
    return std::clamp(requested, 0.0, std::max(0.0, content - viewport));
}

inline WorkbenchRange fixed_window(size_t count, float extent, double offset, float viewport) {
    const auto index = [count](double value) {
        return value >= static_cast<double>(count) ? count : static_cast<size_t>(value);
    };
    const auto first = index(std::floor(offset / extent));
    if (viewport == 0) return {first, first};
    return {first, index(std::ceil((offset + viewport) / extent))};
}

constexpr size_t inline_text_bytes = 4096;

// Match the deterministic monospace metrics used by the layout pipeline.
inline float mono_column_advance(float font_size) { return font_size * 0.6f; }

inline size_t glyph_columns(unsigned char byte) {
    if ((byte & 0xc0) == 0x80) return 0;
    return byte == '\t' ? 4 : 1;
}

inline size_t text_columns(std::string_view text) {
    size_t width = 0;
    for (const unsigned char byte : text) width += glyph_columns(byte);
    return width;
}

struct TextPosition {
    size_t byte, column;
};

inline TextPosition position_at_column(std::string_view text, size_t target) {
    size_t column = 0;
    for (size_t byte = 0; byte < text.size(); ++byte) {
        const auto width = glyph_columns(text[byte]);
        if (width > target - column) return {byte, column};
        column += width;
    }
    return {text.size(), column};
}

inline WorkbenchRange text_window(double scroll, float viewport, float advance) {
    // Align to small blocks so fractional scrolling reuses the mounted spans.
    constexpr double block = 64;
    const auto index = [](double value) {
        return value >= double(std::numeric_limits<size_t>::max())
            ? std::numeric_limits<size_t>::max() : static_cast<size_t>(value);
    };
    return {index(std::floor(scroll / advance / block) * block),
            index((std::ceil((scroll + viewport) / advance / block) + 1) * block)};
}

template<class Row>
bool align_rows(std::vector<Row>& mounted, WorkbenchRange old, WorkbenchRange next) {
    if (!old.size() || !next.size() || old.begin == next.begin ||
        old.end <= next.begin || next.end <= old.begin) return false;
    const auto middle = next.begin > old.begin
        ? mounted.begin() + (next.begin - old.begin)
        : mounted.end() - (old.begin - next.begin);
    std::rotate(mounted.begin(), middle, mounted.end());
    return true;
}

template<class Row>
void order_rows(SimWindow& window, NodeId parent, const std::vector<Row>& mounted) {
    std::vector<NodeId> order;
    order.reserve(mounted.size());
    for (const auto& row : mounted) order.push_back(row.node);
    window.reorder_children(parent, order);
}

inline Style box(float width, float height, Direction direction = Direction::Column) {
    Style s;
    s.width = width;
    s.height = height;
    s.direction = direction;
    return s;
}

inline Style positioned(Rect rect, Direction direction = Direction::Column) {
    auto style = box(rect.w, rect.h, direction);
    style.overlay_x = rect.x;
    style.overlay_y = rect.y;
    return style;
}

inline NodeId mount(SimWindow& window, NodeId parent, PrimitiveKind kind, Role role,
                    Style style, std::string text = {}, std::string name = {}) {
    return window.create_node(parent, {.primitive = kind, .style = style, .role = role,
                                       .name = std::move(name), .text = std::move(text)});
}

inline void unmount(SimWindow& window, NodeId node) {
    if (node != kNoNode && window.layout().contains(node)) window.remove_node(node);
}

inline void patch(SimWindow& window, NodeId node, Style style) {
    if (!window.layout().node_style_equals(node, style)) window.set_style(node, std::move(style));
}

} // namespace kova::ui::workbench
