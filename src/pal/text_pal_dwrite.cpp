#include "kova/pal/kova_render_pal.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>
#include "kova/pal/detail/dwrite_outline.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {
inline uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline float rdf(const uint8_t* p) { return std::bit_cast<float>(rd32(p)); }
inline void wr32(std::vector<uint8_t>& b, uint32_t v) { const auto* p = reinterpret_cast<const uint8_t*>(&v); b.insert(b.end(), p, p + 4); }
template <class T> T* copy_pod(const std::vector<T>& v) {
    if (v.empty()) return nullptr;
    auto* p = static_cast<T*>(std::calloc(v.size(), sizeof(T)));
    if (p) std::memcpy(p, v.data(), v.size() * sizeof(T));
    return p;
}
} // namespace

extern "C" {

void kova_pal_shaped_paragraph_free(kova_pal_shaped_paragraph_c_t* s) {
    if (!s) return;
    std::free(s->lines); std::free(s->cells); std::free(s->boxes); std::free(s->outline_bytes);
    std::memset(s, 0, sizeof(*s));
}

bool kova_pal_shape_paragraph(const uint8_t* utf8, size_t utf8_len, const uint8_t* spans_le, size_t span_cnt,
    const uint8_t* boxes_le, size_t box_cnt, float max_w, uint32_t, kova_pal_shaped_paragraph_c_t* out) {
    if (!out || (utf8_len && !utf8) || (span_cnt && !spans_le) || (box_cnt && !boxes_le) || utf8_len > INT_MAX || std::isnan(max_w) || max_w < 0.f) return false;
    std::memset(out, 0, sizeof(*out));
    const float sz = span_cnt > 0 ? rdf(spans_le + 12) : 14.f;
    const uint32_t tok = span_cnt > 0 ? rd32(spans_le + 8) : 0u;
    const float asc = sz * 0.9f, desc = sz * 0.3f, unit = tok == 4 ? sz * 0.6f : sz * 0.5f;
    int wlen = utf8_len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(utf8), int(utf8_len), nullptr, 0) : 0;
    if (utf8_len && wlen <= 0) return false;
    std::vector<wchar_t> wbuf(size_t(wlen) + 1, 0);
    if (wlen > 0) MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(utf8), int(utf8_len), wbuf.data(), wlen);
    std::vector<kova_pal_line_metrics_c_t> lines; std::vector<kova_pal_cluster_cell_c_t> cells;
    std::vector<kova_ui_rect_c_t> boxes(box_cnt); std::vector<uint8_t> outlines;
    float x = 0.f, y = 0.f, bw = 0.f; uint32_t ls = 0, li = 0, bi = 0, u16_n = uint32_t(wlen);
    for (uint32_t i = 0; i <= u16_n; ++i) {
        while (bi < box_cnt && rd32(boxes_le + bi * 16) <= i) {
            float bxw = rdf(boxes_le + bi * 16 + 4), bxa = rdf(boxes_le + bi * 16 + 8), bxd = rdf(boxes_le + bi * 16 + 12);
            boxes[bi] = {x, y, bxw, bxa + bxd}; cells.push_back({i, i, li, x, x + bxw, bxa, bxd}); x += bxw; ++bi;
        }
        if (i == u16_n) break;
        wchar_t ch = wbuf[i];
        if (ch == L'\n') { lines.push_back({ls, i, y + asc, asc, desc, x}); bw = std::max(bw, x); y += asc + desc; x = 0.f; ls = i + 1; ++li; continue; }
        uint32_t step = (ch >= 0xD800 && ch <= 0xDBFF && i + 1 < u16_n) ? 2u : 1u;
        float adv = unit * (step == 2 || ch >= 0x2E80 ? 2.f : 1.f);
        if (std::isfinite(max_w) && x > 0.f && x + adv > max_w) { lines.push_back({ls, i, y + asc, asc, desc, x}); bw = std::max(bw, x); y += asc + desc; x = 0.f; ls = i; ++li; }
        cells.push_back({i, i + step, li, x, x + adv, asc, desc}); x += adv; i += step - 1;
    }
    lines.push_back({ls, u16_n, y + asc, asc, desc, x}); bw = std::max(bw, x); y += asc + desc;
    if (span_cnt > 0 && u16_n > 0) {
        using Microsoft::WRL::ComPtr;
        ComPtr<IDWriteFactory> dw;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return false;
        kova::pal::OutlineSink sink(outlines);
        size_t ci = 0;
        uint32_t previous = 0, stop = 0;
        for (size_t si = 0; si < span_cnt; ++si) {
            auto span = spans_le + si * 24;
            uint32_t end = rd32(span+4);
            if (end < previous || end > utf8_len) return false;
            if (end == previous) continue;
            int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(utf8+previous),
                                            int(end-previous), nullptr, 0);
            if (units <= 0) return false;
            stop += units; previous = end;
            ComPtr<IDWriteTextFormat> font;
            auto weight = DWRITE_FONT_WEIGHT(std::clamp(rd32(span+16),1u,999u));
            auto style = (rd32(span+20)&1) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
            if (FAILED(dw->CreateTextFormat(rd32(span+8)==4 ? L"Consolas" : L"Segoe UI", nullptr, weight,
                style, DWRITE_FONT_STRETCH_NORMAL, rdf(span+12), L"", &font)) ||
                FAILED(font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP))) return false;
            size_t header = outlines.size();
            wr32(outlines, uint32_t(si)); wr32(outlines, 0); sink.count = 0;
            while (ci < cells.size() && cells[ci].utf16_start < stop) {
                const auto& first = cells[ci++];
                if (first.utf16_start == first.utf16_end) continue;
                // Break runs only at a style boundary, a line break or an inline box.
                while (ci < cells.size() && cells[ci].line_index == first.line_index &&
                       cells[ci].utf16_start < stop && cells[ci].utf16_end > cells[ci].utf16_start) ++ci;
                const auto& last = cells[ci-1];
                ComPtr<IDWriteTextLayout> layout; DWRITE_TEXT_METRICS metrics{};
                if (FAILED(dw->CreateTextLayout(wbuf.data()+first.utf16_start, last.utf16_end-first.utf16_start,
                    font.Get(), 1e6f, 1e6f, &layout)) || FAILED(layout->GetMetrics(&metrics))) return false;
                if (metrics.widthIncludingTrailingWhitespace <= 0) continue;
                sink.origin = first.leading_x; sink.baseline = lines[first.line_index].baseline;
                sink.scale = (last.trailing_x-first.leading_x) / metrics.widthIncludingTrailingWhitespace;
                if (FAILED(layout->Draw(nullptr, &sink, 0, 0))) return false;
            }
            std::memcpy(outlines.data()+header+4, &sink.count, 4);
        }
    }
    out->bounds_w = bw; out->bounds_h = y; out->line_count = uint32_t(lines.size()); out->cell_count = uint32_t(cells.size());
    out->box_count = uint32_t(boxes.size()); out->outline_byte_len = uint32_t(outlines.size());
    out->lines = copy_pod(lines); out->cells = copy_pod(cells); out->boxes = copy_pod(boxes); out->outline_bytes = copy_pod(outlines);
    return true;
}

bool kova_pal_measure_canvas_text(const uint8_t*, size_t utf8_len, const uint8_t*, size_t,
    float font_size, uint32_t tabular_nums, float* out_w, float* out_asc, float* out_desc) {
    if (!out_w || !out_asc || !out_desc || !std::isfinite(font_size) || font_size <= 0.f) return false;
    *out_w = float(utf8_len) * font_size * (tabular_nums ? 0.6f : 0.5f);
    *out_asc = font_size * 0.9f; *out_desc = font_size * 0.3f;
    return true;
}

} // extern "C"
#endif
