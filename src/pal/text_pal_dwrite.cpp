#include "kova/pal/kova_render_pal.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>
#include "kova/pal/detail/dwrite_outline.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cfloat>
#include <string>
#include "native_paragraph.hpp"

namespace {
inline uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline float rdf(const uint8_t* p) { return std::bit_cast<float>(rd32(p)); }
inline void wr32(std::vector<uint8_t>& b, uint32_t v) { const auto* p = reinterpret_cast<const uint8_t*>(&v); b.insert(b.end(), p, p + 4); }
std::atomic<int32_t> g_test_fail_copy_pod_after{-1};
std::atomic<bool> g_test_fail_font_create{false};

template <class T> bool copy_pod(T*& dst, const std::vector<T>& v) {
    if (v.empty()) { dst = nullptr; return true; }
    int32_t fail_after = g_test_fail_copy_pod_after.load(std::memory_order_relaxed);
    if (fail_after >= 0) {
        g_test_fail_copy_pod_after.store(fail_after == 0 ? -1 : fail_after - 1, std::memory_order_relaxed);
        if (fail_after == 0) return false;
    }
    auto* p = static_cast<T*>(std::calloc(v.size(), sizeof(T)));
    if (!p) return false;
    std::memcpy(p, v.data(), v.size() * sizeof(T)); dst = p; return true;
}

bool map_boxes_utf8_to_utf16(const uint8_t* utf8, size_t utf8_len, uint32_t u16_n,
                             const uint8_t* boxes_le, size_t box_cnt, std::vector<uint32_t>& out) {
    out.clear(); if (!box_cnt) return true; if (box_cnt > size_t(INT32_MAX)) return false;
    out.resize(box_cnt); uint32_t u16 = 0; size_t bi = 0;
    for (size_t i = 0; ; ++i) {
        if (i < utf8_len && (utf8[i] & 0xC0u) == 0x80u) continue;
        while (bi < box_cnt && size_t(rd32(boxes_le + bi * 16)) == i) out[bi++] = u16;
        if (i == utf8_len) break;
        u16 += (utf8[i] >= 0xF0u) ? 2u : 1u;
    }
    return u16 == u16_n && bi == box_cnt;
}

bool publish_shaped(kova_pal_shaped_paragraph_c_t* out, float bw, float bh,
                    const std::vector<kova_pal_line_metrics_c_t>& lines, const std::vector<kova_pal_cluster_cell_c_t>& cells,
                    const std::vector<kova_ui_rect_c_t>& boxes, const std::vector<uint8_t>& outlines) {
    if (lines.size() > UINT32_MAX || cells.size() > UINT32_MAX || boxes.size() > UINT32_MAX || outlines.size() > UINT32_MAX ||
        !copy_pod(out->lines, lines) || !copy_pod(out->cells, cells) || !copy_pod(out->boxes, boxes) || !copy_pod(out->outline_bytes, outlines)) {
        kova_pal_shaped_paragraph_free(out); return false;
    }
    out->bounds_w = bw; out->bounds_h = bh;
    out->line_count = static_cast<uint32_t>(lines.size()); out->cell_count = static_cast<uint32_t>(cells.size());
    out->box_count = static_cast<uint32_t>(boxes.size()); out->outline_byte_len = static_cast<uint32_t>(outlines.size());
    return true;
}

using Microsoft::WRL::ComPtr;
using Native = kova::pal::Paragraph<wchar_t>;

bool decode(const uint8_t* bytes, size_t n, std::wstring& dst) {
    if (!n) return true;
    if (!bytes || n > INT_MAX) return false;
    dst.resize(n);
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        reinterpret_cast<const char*>(bytes), int(n), dst.data(), int(n));
    dst.resize(length);
    return length > 0;
}

std::wstring current_locale_wide() {
    char buf[64]{};
    size_t n = kova_pal_text_get_locale(buf, sizeof(buf));
    if (!n || n >= sizeof(buf)) return {};
    std::wstring w(n, 0);
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, buf, int(n), w.data(), int(n));
    if (written <= 0) return {};
    w.resize(written);
    return w;
}

bool create_layout(const wchar_t* text, UINT32 n, const wchar_t* family, float size, float width,
                   ComPtr<IDWriteFactory>& factory, ComPtr<IDWriteTextLayout>& layout) {
    if (g_test_fail_font_create.load(std::memory_order_relaxed)) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.GetAddressOf())))) return false;
    std::wstring locale_w = current_locale_wide();
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(factory->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, locale_w.c_str(), &format))) return false;
    if (!std::isfinite(width)) {
        width = FLT_MAX;
        if (FAILED(format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP))) return false;
    }
    if (FAILED(factory->CreateTextLayout(n ? text : L"", n, format.Get(), width, FLT_MAX, &layout))) return false;
    if (!locale_w.empty() && n > 0) (void)layout->SetLocaleName(locale_w.c_str(), {0, n});
    return true;
}

bool tabular(IDWriteFactory* factory, IDWriteTextLayout* layout, DWRITE_TEXT_RANGE range) {
    ComPtr<IDWriteTypography> typography;
    return SUCCEEDED(factory->CreateTypography(&typography)) &&
           SUCCEEDED(typography->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1})) &&
           SUCCEEDED(layout->SetTypography(typography.Get(), range));
}

// Layout and Draw are synchronous. The owner keeps these objects alive until
// the layout is released. Distinct drawing effects separate same-font spans.
struct Inline final : IDWriteInlineObject {
    kova::pal::Box box{};
    uint32_t span = UINT32_MAX;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** dst) override {
        if (!dst) return E_POINTER;
        *dst = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IDWriteInlineObject)) return E_NOINTERFACE;
        *dst = static_cast<IDWriteInlineObject*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE Draw(void*, IDWriteTextRenderer*, FLOAT, FLOAT, BOOL, BOOL, IUnknown*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* m) override {
        *m = {box.width, box.ascent + box.descent, box.ascent, FALSE};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* m) override { *m = {}; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before, DWRITE_BREAK_CONDITION* after) override {
        *before = *after = DWRITE_BREAK_CONDITION_NEUTRAL;
        return S_OK;
    }
};

struct Renderer final : IDWriteTextRenderer {
    Native& p;
    kova::pal::OutlineSink sink;
    explicit Renderer(Native& paragraph) : p(paragraph), sink(p.outlines) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** dst) override {
        if (!dst) return E_POINTER;
        *dst = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IDWriteTextRenderer) &&
            id != __uuidof(IDWritePixelSnapping)) return E_NOINTERFACE;
        *dst = static_cast<IDWriteTextRenderer*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* v) override { *v = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override { *m = {1,0,0,1,0,0}; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* v) override { *v = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT x, FLOAT y,
        const DWRITE_STRIKETHROUGH* line, IUnknown* effect) override {
        // SetDrawingEffect supplies the owning span even across font fallback.
        if (!effect || !line) return E_INVALIDARG;
        auto span = static_cast<Inline*>(effect)->span;
        if (span >= p.styles.size()) return E_INVALIDARG;
        if (line->readingDirection == DWRITE_READING_DIRECTION_RIGHT_TO_LEFT) x -= line->width;
        float top = y + line->offset;
        try {
            p.rectangle(span, x, top, x + line->width, top + line->thickness);
            return S_OK;
        } catch (...) { return E_OUTOFMEMORY; }
    }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode,
        const DWRITE_GLYPH_RUN* run, const DWRITE_GLYPH_RUN_DESCRIPTION* desc, IUnknown* effect) override {
        if (!desc || desc->textPosition >= p.span.size() ||
            desc->stringLength > p.span.size() - desc->textPosition) return E_FAIL;
        const auto pos = desc->textPosition;
        const auto index = p.span[pos];
        DWRITE_FONT_METRICS metrics{};
        run->fontFace->GetMetrics(&metrics);
        float unit = run->fontEmSize / metrics.designUnitsPerEm;
        auto it = std::lower_bound(p.cells.begin(), p.cells.end(), p.original[pos],
            [](const auto& cell, UINT32 start) { return cell.utf16_start < start; });
        for (; it != p.cells.end() && it->utf16_start < p.original[pos+desc->stringLength]; ++it) {
            if (it->utf16_start == it->utf16_end) continue;
            it->ascent = unit * metrics.ascent;
            it->descent = unit * metrics.descent;
        }
        if (index == UINT32_MAX) return S_OK;
        try {
            size_t header = p.begin_path(index);
            sink.count = 0;
            sink.baseline = y;
            HRESULT hr = sink.DrawGlyphRun(nullptr, x, y, mode, run, desc, effect);
            p.end_path(header, sink.count);
            return hr;
        } catch (...) { return E_OUTOFMEMORY; }
    }
};

bool shape_native(Native& p, float width, kova_pal_shaped_paragraph_c_t* out) {
    std::vector<Inline> objects(p.objects.size()), effects(p.styles.size());
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteTextLayout> layout;
    const UINT32 n = UINT32(p.text.size());
    if (!create_layout(p.text.data(), n, L"Segoe UI", n || p.styles.empty() ? 14.f : p.styles[0].size,
                       width, factory, layout)) return false;
    for (UINT32 i = 0; i < n;) {
        auto index = p.span[i];
        if (p.box[i] != UINT32_MAX) {
            auto& object = objects[p.box[i]];
            object.box = p.objects[p.box[i]];
            if (FAILED(layout->SetInlineObject(&object, {i,1}))) return false;
            ++i;
            continue;
        }
        UINT32 end = i + 1;
        while (end < n && p.span[end] == index && p.box[end] == UINT32_MAX) ++end;
        DWRITE_TEXT_RANGE range{i, end-i};
        i = end;
        if (index == UINT32_MAX) continue;
        auto& s = p.styles[index];
        effects[index].span = index;
        if (FAILED(layout->SetDrawingEffect(&effects[index], range)) ||
            FAILED(layout->SetFontFamilyName(s.token == 4 ? L"Consolas" : L"Segoe UI", range)) ||
            FAILED(layout->SetFontSize(s.size, range)) ||
            FAILED(layout->SetFontWeight(DWRITE_FONT_WEIGHT(std::clamp(s.weight,1u,999u)), range)) ||
            FAILED(layout->SetFontStyle(s.flags & 1 ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, range)) ||
            ((s.flags & 2) && FAILED(layout->SetStrikethrough(TRUE, range))) ||
            ((s.flags & 4) && !tabular(factory.Get(), layout.Get(), range))) return false;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics)) || !metrics.lineCount) return false;
    std::vector<DWRITE_LINE_METRICS> lines(metrics.lineCount);
    std::vector<DWRITE_CLUSTER_METRICS> clusters(n);
    UINT32 line_count = 0, cluster_count = 0;
    if (FAILED(layout->GetLineMetrics(lines.data(), metrics.lineCount, &line_count)) || !line_count ||
        (n && FAILED(layout->GetClusterMetrics(clusters.data(), n, &cluster_count)))) return false;
    float y = 0;
    UINT32 pos = 0, ci = 0;
    for (UINT32 li = 0; li < line_count; ++li) {
        const auto& line = lines[li];
        const UINT32 end = pos + line.length;
        float w = 0;
        const auto start = p.original[pos];
        while (pos < end) {
            if (ci == cluster_count) return false;
            const auto& cluster = clusters[ci++];
            UINT32 from = pos;
            pos += cluster.length;
            if (cluster.isNewline) continue;
            FLOAT x, top;
            DWRITE_HIT_TEST_METRICS hit{};
            if (FAILED(layout->HitTestTextPosition(from, FALSE, &x, &top, &hit))) return false;
            float ascent = line.baseline, descent = line.height - ascent;
            if (p.box[from] != UINT32_MAX) {
                const auto& b = p.objects[p.box[from]];
                ascent = b.ascent;
                descent = b.descent;
                p.rects[p.box[from]] = {hit.left, y+line.baseline-ascent, b.width, ascent+descent};
            }
            p.cells.push_back({p.original[from], p.original[pos], li, x,
                x + (cluster.isRightToLeft ? -cluster.width : cluster.width), ascent, descent});
            w += cluster.width;
        }
        p.lines.push_back({start, p.original[end-line.newlineLength], y+line.baseline, line.baseline,
                           line.height-line.baseline, w});
        y += line.height;
    }
    Renderer renderer(p);
    if (FAILED(layout->Draw(nullptr, &renderer, 0, 0))) return false;
    float bw = 0.f;
    for (const auto& line : p.lines) bw = std::max(bw, line.width);
    const float bh = p.lines.empty() ? 0.f : (p.lines.back().baseline + p.lines.back().descent);
    return publish_shaped(out, bw, bh, p.lines, p.cells, p.rects, p.outlines);
}
} // namespace

extern "C" {

void kova_pal_shaped_paragraph_free(kova_pal_shaped_paragraph_c_t* s) {
    if (!s) return;
    std::free(s->lines); std::free(s->cells); std::free(s->boxes); std::free(s->outline_bytes); std::memset(s, 0, sizeof(*s));
}
void kova_pal_text_test_fail_alloc_after(int32_t countdown) { g_test_fail_copy_pod_after.store(countdown, std::memory_order_relaxed); }
void kova_pal_text_test_fail_font_create(uint32_t enable) { g_test_fail_font_create.store(enable != 0, std::memory_order_relaxed); }

bool kova_pal_shape_paragraph(const uint8_t* utf8, size_t utf8_len, const uint8_t* spans_le, size_t span_cnt,
    const uint8_t* boxes_le, size_t box_cnt, float max_w, uint32_t deterministic, kova_pal_shaped_paragraph_c_t* out) {
    if (!out) return false;
    std::memset(out, 0, sizeof(*out));
    if ((utf8_len && !utf8) || (span_cnt && !spans_le) || (box_cnt && !boxes_le) || utf8_len > INT_MAX || std::isnan(max_w) || max_w < 0.f) return false;
    for (size_t i = 0; i < span_cnt; ++i) {
        const float span_sz = rdf(spans_le + i * 24 + 12);
        if (!std::isfinite(span_sz) || span_sz <= 0.f) return false;
    }
    for (size_t i = 0; i < box_cnt; ++i) { const float bw = rdf(boxes_le + i * 16 + 4), ba = rdf(boxes_le + i * 16 + 8), bd = rdf(boxes_le + i * 16 + 12);
        if (!std::isfinite(bw) || !std::isfinite(ba) || !std::isfinite(bd) || bw < 0.f || ba < 0.f || bd < 0.f) return false; }
    if (!deterministic) {
        try {
            std::wstring text;
            Native p;
            if (!decode(utf8, utf8_len, text) ||
                !p.project(utf8, utf8_len, text.data(), spans_le, span_cnt, boxes_le, box_cnt) ||
                !shape_native(p, max_w, out)) {
                kova_pal_shaped_paragraph_free(out);
                return false;
            }
            return true;
        } catch (...) {
            kova_pal_shaped_paragraph_free(out);
            return false;
        }
    }
    try {
    if (g_test_fail_font_create.load(std::memory_order_relaxed)) return false;
    const float sz = span_cnt > 0 ? rdf(spans_le + 12) : 14.f;
    const uint32_t tok = span_cnt > 0 ? rd32(spans_le + 8) : 0u;
    const float asc = sz * 0.9f, desc = sz * 0.3f, unit = tok == 4 ? sz * 0.6f : sz * 0.5f;
    int wlen = utf8_len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(utf8), int(utf8_len), nullptr, 0) : 0;
    if (utf8_len && wlen <= 0) return false;
    std::vector<wchar_t> wbuf(size_t(wlen) + 1, 0);
    if (wlen > 0) MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(utf8), int(utf8_len), wbuf.data(), wlen);
    const uint32_t u16_n = uint32_t(wlen);
    std::vector<uint32_t> box_u16_offsets;
    if (!map_boxes_utf8_to_utf16(utf8, utf8_len, u16_n, boxes_le, box_cnt, box_u16_offsets)) return false;
    std::vector<kova_pal_line_metrics_c_t> lines; std::vector<kova_pal_cluster_cell_c_t> cells;
    std::vector<kova_ui_rect_c_t> boxes(box_cnt); std::vector<uint8_t> outlines;
    float x = 0.f, y = 0.f, bw = 0.f; uint32_t ls = 0, li = 0, bi = 0;
    for (uint32_t i = 0; i <= u16_n; ++i) {
        while (bi < box_cnt && box_u16_offsets[bi] == i) {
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
    if (bi != box_cnt) return false;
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
            std::wstring locale_w = current_locale_wide();
            ComPtr<IDWriteTextFormat> font;
            auto weight = DWRITE_FONT_WEIGHT(std::clamp(rd32(span+16),1u,999u));
            auto style = (rd32(span+20)&1) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
            if (FAILED(dw->CreateTextFormat(rd32(span+8)==4 ? L"Consolas" : L"Segoe UI", nullptr, weight,
                style, DWRITE_FONT_STRETCH_NORMAL, rdf(span+12), locale_w.c_str(), &font)) ||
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
                UINT32 seg_len = last.utf16_end-first.utf16_start;
                ComPtr<IDWriteTextLayout> layout; DWRITE_TEXT_METRICS metrics{};
                if (FAILED(dw->CreateTextLayout(wbuf.data()+first.utf16_start, seg_len,
                    font.Get(), 1e6f, 1e6f, &layout)) || FAILED(layout->GetMetrics(&metrics))) return false;
                if (!locale_w.empty() && seg_len > 0) (void)layout->SetLocaleName(locale_w.c_str(), {0, seg_len});
                if (metrics.widthIncludingTrailingWhitespace <= 0) continue;
                sink.origin = first.leading_x; sink.baseline = lines[first.line_index].baseline;
                sink.scale = (last.trailing_x-first.leading_x) / metrics.widthIncludingTrailingWhitespace;
                if (FAILED(layout->Draw(nullptr, &sink, 0, 0))) return false;
            }
            std::memcpy(outlines.data()+header+4, &sink.count, 4);
        }
    }
    return publish_shaped(out, bw, y, lines, cells, boxes, outlines);
    } catch (...) { kova_pal_shaped_paragraph_free(out); return false; }
}

bool kova_pal_measure_canvas_text(const uint8_t* utf8, size_t utf8_len, const uint8_t* family, size_t family_len,
    float font_size, uint32_t tabular_nums, float* out_w, float* out_asc, float* out_desc) {
    if (!out_w || !out_asc || !out_desc || (utf8_len && !utf8) || (family_len && !family) ||
        utf8_len > INT_MAX || family_len > INT_MAX || !std::isfinite(font_size) || font_size <= 0.f) return false;
    try {
        std::wstring text, name;
        if (!decode(utf8, utf8_len, text) || !decode(family, family_len, name)) return false;
        ComPtr<IDWriteFactory> factory;
        ComPtr<IDWriteTextLayout> layout;
        UINT32 n = UINT32(text.size());
        if (!create_layout(text.data(), n, name.empty() ? L"Segoe UI" : name.c_str(),
                           font_size, INFINITY, factory, layout)) return false;
        if (tabular_nums && n && !tabular(factory.Get(), layout.Get(), {0,n})) return false;
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics)) || !metrics.lineCount) return false;
        std::vector<DWRITE_LINE_METRICS> lines(metrics.lineCount);
        UINT32 count = 0;
        if (FAILED(layout->GetLineMetrics(lines.data(), metrics.lineCount, &count)) || !count) return false;
        *out_w = metrics.widthIncludingTrailingWhitespace;
        *out_asc = lines[0].baseline;
        *out_desc = lines[0].height - lines[0].baseline;
        return true;
    } catch (...) { return false; }
}

} // extern "C"
#endif
