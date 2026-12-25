#pragma once
#include "kova/pal/kova_render_pal.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace kova::pal {
struct Style {
    uint32_t start, end, token;
    float size;
    uint32_t weight, flags;
};
struct Box {
    uint32_t offset;
    float width, ascent, descent;
};
static_assert(sizeof(Style) == 24 && sizeof(Box) == 16);

// The platform decoder has already validated UTF-8. Project byte ranges onto
// the UTF-16 layout string, inserting one object replacement per inline box.
// Map both sides of each object back to the same original UTF-16 boundary.
template<class Unit> struct Paragraph {
    std::vector<Unit> text;
    std::vector<Style> styles;
    std::vector<Box> objects;
    std::vector<uint32_t> original, span, box;
    std::vector<kova_pal_line_metrics_c_t> lines;
    std::vector<kova_pal_cluster_cell_c_t> cells;
    std::vector<kova_ui_rect_c_t> rects;
    std::vector<uint8_t> outlines;

    bool project(const uint8_t* bytes, size_t n, const Unit* decoded,
                 const uint8_t* spans, size_t count, const uint8_t* boxes, size_t box_count) {
        if (count > INT32_MAX || box_count > INT32_MAX - n) return false;
        styles.resize(count);
        objects.resize(box_count);
        rects.resize(box_count);
        if (count) std::memcpy(styles.data(), spans, count * sizeof(Style));
        if (box_count) std::memcpy(objects.data(), boxes, box_count * sizeof(Box));
        uint32_t prev = 0;
        auto boundary = [&](uint32_t i) { return i == n || (i < n && (bytes[i] & 192) != 128); };
        for (const auto& s : styles) {
            if (s.start < prev || s.end < s.start || !boundary(s.start) || !boundary(s.end) || !std::isfinite(s.size) || s.size <= 0) return false;
            prev = s.end;
        }
        for (const auto& b : objects) if (!std::isfinite(b.width) || !std::isfinite(b.ascent) || !std::isfinite(b.descent) || b.width < 0.f || b.ascent < 0.f || b.descent < 0.f) return false;
        uint32_t u = 0, si = 0, bi = 0;
        for (size_t i = 0; ; ++i) {
            if (i < n && !boundary(i)) continue;
            while (si < count && styles[si].end <= i) ++si;
            while (bi < box_count && objects[bi].offset == i) {
                original.push_back(u);
                span.push_back(UINT32_MAX);
                box.push_back(bi++);
                text.push_back(0xfffc);
            }
            if (i == n) break;
            for (int units = bytes[i] >= 0xf0 ? 2 : 1; units; --units) {
                original.push_back(u);
                span.push_back(si < count && styles[si].start <= i ? si : UINT32_MAX);
                box.push_back(UINT32_MAX);
                text.push_back(decoded[u++]);
            }
        }
        original.push_back(u);
        return bi == box_count;
    }

    // Canvas consumes the entire buffer after one header for single-span
    // paragraphs, even when fallback fonts or wraps produce multiple runs.
    size_t begin_path(uint32_t index) {
        if (styles.size() == 1 && !outlines.empty()) return 0;
        size_t header = outlines.size();
        outlines.resize(header + 8);
        std::memcpy(outlines.data()+header, &index, 4);
        return header;
    }

    void end_path(size_t header, uint32_t added) {
        if (outlines.size() == header + 8) {
            outlines.resize(header);
            return;
        }
        auto dst = outlines.data()+header+4;
        uint32_t count;
        std::memcpy(&count, dst, 4);
        count += added;
        std::memcpy(dst, &count, 4);
    }

    // Coordinates are in paragraph space (positive y down), like glyph paths.
    void rectangle(uint32_t span_index, float left, float top, float right, float bottom) {
        size_t header = begin_path(span_index);
        auto point = [&](uint8_t op, float x, float y) {
            outlines.push_back(op);
            float xy[]{x, y};
            auto bytes = reinterpret_cast<const uint8_t*>(xy);
            outlines.insert(outlines.end(), bytes, bytes + sizeof(xy));
        };
        point(0, left, top);
        point(1, right, top);
        point(1, right, bottom);
        point(1, left, bottom);
        outlines.push_back(3);
        end_path(header, 5);
    }

    template<class T> static bool copy(T*& dst, const std::vector<T>& src) {
        if (src.empty()) return true;
        dst = static_cast<T*>(std::calloc(src.size(), sizeof(T)));
        if (!dst) return false;
        std::memcpy(dst, src.data(), src.size() * sizeof(T));
        return true;
    }

    bool finish(kova_pal_shaped_paragraph_c_t* out) const {
        if (outlines.size() > UINT32_MAX || !copy(out->lines, lines) || !copy(out->cells, cells) ||
            !copy(out->boxes, rects) || !copy(out->outline_bytes, outlines)) {
            kova_pal_shaped_paragraph_free(out);
            return false;
        }
        for (const auto& line : lines) out->bounds_w = std::max(out->bounds_w, line.width);
        out->bounds_h = lines.back().baseline + lines.back().descent;
        out->line_count = uint32_t(lines.size());
        out->cell_count = uint32_t(cells.size());
        out->box_count = uint32_t(rects.size());
        out->outline_byte_len = uint32_t(outlines.size());
        return true;
    }
};
}
