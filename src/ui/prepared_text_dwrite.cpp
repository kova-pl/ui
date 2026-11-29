#include "prepared_text_platform.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d2d1.h>

#include "prepared_text_dwrite.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <limits>

namespace kovar::ui {
namespace {

template<class T>
std::shared_ptr<T> own(T* pointer) {
    return {pointer, [](T* value) { if (value) value->Release(); }};
}

class SpanEffect final : public IUnknown {
public:
    explicit SpanEffect(uint32_t span) : index(span) {}
    const uint32_t index;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *result = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto refs = --refs_;
        if (!refs) delete this;
        return refs;
    }
private:
    ULONG refs_ = 1;
};

class InlineStrut final : public IDWriteInlineObject {
public:
    explicit InlineStrut(const InlineBoxSpec& box) : box_(box) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IDWriteInlineObject)) return E_NOINTERFACE;
        *result = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto refs = --refs_;
        if (!refs) delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE Draw(void*, IDWriteTextRenderer*, FLOAT, FLOAT, BOOL, BOOL, IUnknown*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override {
        *metrics = {box_.width, box_.ascent + box_.descent, box_.ascent, FALSE};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* metrics) override {
        *metrics = {};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before,
                                                 DWRITE_BREAK_CONDITION* after) override {
        *before = *after = DWRITE_BREAK_CONDITION_NEUTRAL;
        return S_OK;
    }
private:
    InlineBoxSpec box_;
    ULONG refs_ = 1;
};

class OutlineSink final : public IDWriteGeometrySink {
public:
    OutlineSink(TextOutline& outline, float x, float y) : outline_(outline), x_(x), y_(y) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ID2D1SimplifiedGeometrySink)) return E_NOINTERFACE;
        *result = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }
    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) override {}
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) override {}
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F point, D2D1_FIGURE_BEGIN) override {
        add({TextOutlineVerb::Move, {point.x + x_, point.y + y_}});
    }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* points, UINT32 count) override {
        for (UINT32 i = 0; i < count; ++i)
            add({TextOutlineVerb::Line, {points[i].x + x_, points[i].y + y_}});
    }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* curves, UINT32 count) override {
        for (UINT32 i = 0; i < count; ++i) {
            const auto& c = curves[i];
            add({TextOutlineVerb::Cubic, {c.point1.x + x_, c.point1.y + y_, c.point2.x + x_,
                                         c.point2.y + y_, c.point3.x + x_, c.point3.y + y_}});
        }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END end) override {
        if (end == D2D1_FIGURE_END_CLOSED) add({TextOutlineVerb::Close});
    }
    HRESULT STDMETHODCALLTYPE Close() override { return status_; }
private:
    void add(TextOutlineElement element) noexcept {
        if (FAILED(status_)) return;
        try { outline_.elements.push_back(element); }
        catch (...) { status_ = E_OUTOFMEMORY; }
    }
    TextOutline& outline_;
    float x_, y_;
    ULONG refs_ = 1;
    HRESULT status_ = S_OK;
};

const auto& directwrite_factory() {
    static const auto factory = [] {
        IDWriteFactory* value = nullptr;
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(&value));
        return own(value);
    }();
    return factory;
}

// DirectWrite resolves shaping, fallback fonts, wrapping, and bidi positions
// when the text engine records these runs.
class RunRecorder final : public IDWriteTextRenderer {
public:
    explicit RunRecorder(text_detail::ParagraphData* paragraph = nullptr) : paragraph_(paragraph) {}
    DirectWriteRuns runs;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IDWritePixelSnapping) &&
            iid != __uuidof(IDWriteTextRenderer)) return E_NOINTERFACE;
        *result = static_cast<IDWriteTextRenderer*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* value) override {
        *value = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* value) override {
        *value = {1, 0, 0, 1, 0, 0};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* value) override {
        *value = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode,
                                           const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown* effect) override {
        try {
            if (run->glyphCount == 0) return S_OK;
            if (paragraph_) {
                TextOutline outline{effect ? static_cast<SpanEffect*>(effect)->index : text_detail::no_index, {}};
                OutlineSink sink(outline, x, y);
                const auto status = run->fontFace->GetGlyphRunOutline(run->fontEmSize, run->glyphIndices,
                    run->glyphAdvances, run->glyphOffsets, run->glyphCount, run->isSideways,
                    (run->bidiLevel & 1) != 0, &sink);
                if (FAILED(status)) return status;
                if (FAILED(sink.Close())) return sink.Close();
                if (!outline.elements.empty()) paragraph_->outlines.push_back(std::move(outline));
                return S_OK;
            }
            run->fontFace->AddRef();
            DirectWriteRun copy{.face = own(run->fontFace), .x = x, .y = y, .size = run->fontEmSize,
                                .sideways = run->isSideways, .bidi_level = run->bidiLevel,
                                .measuring_mode = mode};
            copy.indices.assign(run->glyphIndices, run->glyphIndices + run->glyphCount);
            if (run->glyphAdvances)
                copy.advances.assign(run->glyphAdvances, run->glyphAdvances + run->glyphCount);
            if (run->glyphOffsets)
                copy.offsets.assign(run->glyphOffsets, run->glyphOffsets + run->glyphCount);
            runs.push_back(std::move(copy));
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT x, FLOAT y, const DWRITE_STRIKETHROUGH* strike,
                                               IUnknown* effect) override {
        if (!paragraph_) return S_OK;
        try {
            const FLOAT right = x + strike->width;
            const FLOAT top = y + strike->offset, bottom = top + strike->thickness;
            using enum TextOutlineVerb;
            paragraph_->outlines.push_back({effect ? static_cast<SpanEffect*>(effect)->index : text_detail::no_index,
                {{Move, {x, top}}, {Line, {right, top}}, {Line, {right, bottom}},
                 {Line, {x, bottom}}, {Close}}});
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL,
                                               IUnknown*) override {
        return S_OK;
    }

private:
    text_detail::ParagraphData* paragraph_;
    ULONG refs_ = 1; // The recorder lives for the synchronous Draw call.
};

} // namespace

PreparedTextHandle shape_platform_text(std::string_view text, uint32_t font, float size, float width,
                                       FontVariantNumeric numeric) {
    auto prepared = std::make_shared<PreparedText>();
    prepared->format = PreparedTextFormat::DirectWrite;
    if (text.empty()) return prepared;
    if (text.size() > INT_MAX) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (length == 0) return {};
    std::wstring utf16(length, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                             utf16.data(), length)) return {};

    const auto& factory = directwrite_factory();
    if (!factory) return {};
    IDWriteTextFormat* raw_format = nullptr;
    const auto weight = font == 2 || font == 3 ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    if (FAILED(factory->CreateTextFormat(font == 4 ? L"Consolas" : L"Segoe UI", nullptr, weight,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        size, L"", &raw_format))) return {};
    const auto format = own(raw_format);
    format->SetWordWrapping(std::isfinite(width) ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    IDWriteTextLayout* raw_layout = nullptr;
    constexpr float unbounded = std::numeric_limits<float>::max();
    if (FAILED(factory->CreateTextLayout(utf16.data(), length, format.get(),
                                         std::isfinite(width) ? width : unbounded,
                                         unbounded, &raw_layout))) return {};
    const auto layout = own(raw_layout);
    if (numeric == FontVariantNumeric::TabularNums) {
        IDWriteTypography* raw_typography = nullptr;
        if (FAILED(factory->CreateTypography(&raw_typography))) return {};
        const auto typography = own(raw_typography);
        typography->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
        typography->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 0});
        layout->SetTypography(typography.get(), {0, static_cast<UINT32>(length)});
    }
    DWRITE_TEXT_METRICS metrics{};
    RunRecorder recorder;
    if (FAILED(layout->GetMetrics(&metrics)) || FAILED(layout->Draw(nullptr, &recorder, 0, 0))) return {};
    std::vector<DWRITE_LINE_METRICS> lines(metrics.lineCount);
    UINT32 line_count = 0;
    if (!lines.empty() && SUCCEEDED(layout->GetLineMetrics(lines.data(), metrics.lineCount, &line_count)))
        prepared->first_baseline = lines.front().baseline;
    prepared->bounds = {metrics.widthIncludingTrailingWhitespace, metrics.height, metrics.lineCount};
    prepared->platform_runs = std::make_shared<const DirectWriteRuns>(std::move(recorder.runs));
    return prepared;
}

namespace text_detail {

std::shared_ptr<ParagraphData> shape_platform_paragraph(const ParagraphInput& input) {
    const auto& factory = directwrite_factory();
    if (!factory) return {};
    auto output = std::make_shared<ParagraphData>(input);
    IDWriteTextFormat* raw_format = nullptr;
    if (FAILED(factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14, L"", &raw_format))) return {};
    const auto format = own(raw_format);
    const bool wraps = std::isfinite(input.width);
    format->SetWordWrapping(wraps ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    constexpr float unbounded = std::numeric_limits<float>::max();
    IDWriteTextLayout* raw_layout = nullptr;
    if (FAILED(factory->CreateTextLayout(reinterpret_cast<const WCHAR*>(input.utf16.data()),
        static_cast<UINT32>(input.utf16.size()), format.get(), wraps ? input.width : unbounded,
        unbounded, &raw_layout))) return {};
    const auto layout = own(raw_layout);
    IDWriteTypography* raw_typography = nullptr;
    if (FAILED(factory->CreateTypography(&raw_typography))) return {};
    const auto typography = own(raw_typography);
    typography->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
    typography->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 0});
    for (const auto& segment : input.segments) {
        const DWRITE_TEXT_RANGE range{segment.utf16_start, segment.utf16_end - segment.utf16_start};
        if (segment.box_index != no_index) {
            const auto strut = own(new InlineStrut(input.boxes[segment.box_index]));
            if (FAILED(layout->SetInlineObject(strut.get(), range))) return {};
            continue;
        }
        const auto& style = input.style(segment.span_index);
        const auto effect = own(new SpanEffect(segment.span_index));
        if (FAILED(layout->SetFontFamilyName(style.font_token == 4 ? L"Consolas" : L"Segoe UI", range)) ||
            FAILED(layout->SetFontSize(style.font_size, range)) ||
            FAILED(layout->SetFontWeight(static_cast<DWRITE_FONT_WEIGHT>(style.weight), range)) ||
            FAILED(layout->SetFontStyle(style.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, range)) ||
            FAILED(layout->SetStrikethrough(style.strikethrough, range)) ||
            FAILED(layout->SetDrawingEffect(effect.get(), range)) ||
            (style.tabular_nums && FAILED(layout->SetTypography(typography.get(), range))))
            return {};
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return {};
    std::vector<DWRITE_LINE_METRICS> lines(metrics.lineCount);
    UINT32 count = 0;
    if (FAILED(layout->GetLineMetrics(lines.data(), metrics.lineCount, &count)) || count == 0) return {};
    float top = 0;
    uint32_t start = 0;
    auto cluster = input.clusters.begin();
    for (UINT32 index = 0; index < count; ++index) {
        const auto& line = lines[index];
        const auto end = start + line.length;
        const auto visible_end = end - line.newlineLength;
        output->lines.push_back({input.original_offsets[start], input.original_offsets[visible_end],
            top + line.baseline, line.baseline, line.height - line.baseline, 0});
        while (cluster != input.clusters.end() && cluster->utf16_start < end) {
            if (!cluster->newline) {
                DWRITE_HIT_TEST_METRICS hit{};
                float leading, trailing, y;
                if (FAILED(layout->HitTestTextPosition(cluster->utf16_start, FALSE, &leading, &y, &hit)) ||
                    FAILED(layout->HitTestTextPosition(cluster->utf16_end - 1, TRUE, &trailing, &y, &hit)))
                    return {};
                const auto& style = input.style(cluster->span_index);
                const float ascent = std::min(line.baseline, style.font_size * 0.9f);
                const float descent = std::min(line.height - line.baseline, style.font_size * 0.3f);
                output->add_cell(input, *cluster, leading, trailing, ascent, descent);
                output->lines.back().width = std::max({output->lines.back().width, leading, trailing});
            }
            ++cluster;
        }
        top += line.height;
        start = end;
    }
    RunRecorder recorder(output.get());
    if (FAILED(layout->Draw(nullptr, &recorder, 0, 0))) return {};
    output->bounds = {metrics.widthIncludingTrailingWhitespace, metrics.height, count};
    return output;
}

} // namespace text_detail

} // namespace kovar::ui
