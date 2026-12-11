#include "prepared_text_platform.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d2d1.h>

#include "prepared_text_dwrite.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace kova::ui {
namespace {

template<class T>
std::shared_ptr<T> own(T* pointer) {
    return {pointer, [](T* value) { if (value) value->Release(); }};
}

class SpanEffect final : public IUnknown {
public:
    explicit SpanEffect(uint32_t span) : index(span) {}
    const uint32_t index;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) noexcept override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *result = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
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
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) noexcept override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IDWriteInlineObject)) return E_NOINTERFACE;
        *result = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto refs = --refs_;
        if (!refs) delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE Draw(void*, IDWriteTextRenderer*, FLOAT, FLOAT, BOOL, BOOL, IUnknown*) noexcept override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) noexcept override {
        *metrics = {box_.width, box_.ascent + box_.descent, box_.ascent, FALSE};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* metrics) noexcept override {
        *metrics = {};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before,
                                                 DWRITE_BREAK_CONDITION* after) noexcept override {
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
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) noexcept override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ID2D1SimplifiedGeometrySink)) return E_NOINTERFACE;
        *result = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return --refs_; }
    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) noexcept override {}
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) noexcept override {}
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F point, D2D1_FIGURE_BEGIN) noexcept override {
        add({TextOutlineVerb::Move, {point.x + x_, point.y + y_}});
    }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* points, UINT32 count) noexcept override {
        for (UINT32 i = 0; i < count; ++i)
            add({TextOutlineVerb::Line, {points[i].x + x_, points[i].y + y_}});
    }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* curves, UINT32 count) noexcept override {
        for (UINT32 i = 0; i < count; ++i) {
            const auto& c = curves[i];
            add({TextOutlineVerb::Cubic, {c.point1.x + x_, c.point1.y + y_, c.point2.x + x_,
                                         c.point2.y + y_, c.point3.x + x_, c.point3.y + y_}});
        }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END end) noexcept override {
        if (end == D2D1_FIGURE_END_CLOSED) add({TextOutlineVerb::Close});
    }
    HRESULT STDMETHODCALLTYPE Close() noexcept override { return status_; }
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

// Immutable tabular-numbers typography shared across all DirectWrite layouts.
const std::shared_ptr<IDWriteTypography>& tabular_typography() {
    static const std::shared_ptr<IDWriteTypography> typography = []() -> std::shared_ptr<IDWriteTypography> {
        const auto& factory = directwrite_factory();
        if (!factory) return {};
        IDWriteTypography* raw = nullptr;
        if (FAILED(factory->CreateTypography(&raw))) return {};
        auto owned = own(raw);
        owned->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
        owned->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 0});
        return owned;
    }();
    return typography;
}

// Thread-safe bounded cache of immutable IDWriteTextFormat objects so shaping
// labels does not allocate a new COM text format on every call.
std::shared_ptr<IDWriteTextFormat> cached_text_format(uint32_t font, float size, bool wraps) {
    const auto& factory = directwrite_factory();
    if (!factory) return {};
    const uint64_t family_bit = font == 4 ? 1ull : 0ull;
    const uint64_t weight_bit = (font == 2 || font == 3) ? 1ull : 0ull;
    const uint64_t wrap_bit = wraps ? 1ull : 0ull;
    const uint64_t key = (static_cast<uint64_t>(std::bit_cast<uint32_t>(size)) << 3) |
                         (family_bit << 2) | (weight_bit << 1) | wrap_bit;

    static std::mutex cache_mutex;
    static std::unordered_map<uint64_t, std::shared_ptr<IDWriteTextFormat>> cache;
    {
        std::lock_guard lock(cache_mutex);
        if (const auto found = cache.find(key); found != cache.end()) return found->second;
    }

    IDWriteTextFormat* raw_format = nullptr;
    const auto weight = weight_bit ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    if (FAILED(factory->CreateTextFormat(family_bit ? L"Consolas" : L"Segoe UI", nullptr, weight,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         size, L"", &raw_format))) {
        return {};
    }
    auto format = own(raw_format);
    format->SetWordWrapping(wraps ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);

    std::lock_guard lock(cache_mutex);
    if (cache.size() >= 128) cache.clear();
    return cache.emplace(key, std::move(format)).first->second;
}

// DirectWrite resolves shaping, fallback fonts, wrapping, and bidi positions
// when the text engine records these runs.
class RunRecorder final : public IDWriteTextRenderer {
public:
    explicit RunRecorder(text_detail::ParagraphData* paragraph = nullptr) : paragraph_(paragraph) {}
    DirectWriteRuns runs;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) noexcept override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IDWritePixelSnapping) &&
            iid != __uuidof(IDWriteTextRenderer)) return E_NOINTERFACE;
        *result = static_cast<IDWriteTextRenderer*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return --refs_; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* value) noexcept override {
        *value = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* value) noexcept override {
        *value = {1, 0, 0, 1, 0, 0};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* value) noexcept override {
        *value = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode,
                                           const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown* effect) noexcept override {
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
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) noexcept override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT x, FLOAT y, const DWRITE_STRIKETHROUGH* strike,
                                               IUnknown* effect) noexcept override {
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
                                               IUnknown*) noexcept override {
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
    std::array<wchar_t, 256> stack_utf16{};
    std::wstring heap_utf16;
    const wchar_t* utf16_data = nullptr;
    int length = 0;
    // Fast path: UTF-16 code units never exceed UTF-8 byte count, so short
    // labels decode in a single pass with zero heap allocation.
    if (text.size() <= stack_utf16.size()) {
        length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                     static_cast<int>(text.size()), stack_utf16.data(),
                                     static_cast<int>(stack_utf16.size()));
        if (length == 0) return {};
        utf16_data = stack_utf16.data();
    } else {
        length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                     static_cast<int>(text.size()), nullptr, 0);
        if (length == 0) return {};
        heap_utf16.resize(static_cast<size_t>(length));
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                 static_cast<int>(text.size()), heap_utf16.data(), length)) {
            return {};
        }
        utf16_data = heap_utf16.data();
    }

    const auto& factory = directwrite_factory();
    if (!factory) return {};
    const bool wraps = std::isfinite(width);
    const auto format = cached_text_format(font, size, wraps);
    if (!format) return {};
    IDWriteTextLayout* raw_layout = nullptr;
    constexpr float unbounded = std::numeric_limits<float>::max();
    if (FAILED(factory->CreateTextLayout(utf16_data, static_cast<UINT32>(length), format.get(),
                                         wraps ? width : unbounded,
                                         unbounded, &raw_layout))) return {};
    const auto layout = own(raw_layout);
    if (numeric == FontVariantNumeric::TabularNums) {
        const auto& typography = tabular_typography();
        if (!typography) return {};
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
    const bool wraps = std::isfinite(input.width);
    const auto format = cached_text_format(0, 14.0f, wraps);
    if (!format) return {};
    constexpr float unbounded = std::numeric_limits<float>::max();
    IDWriteTextLayout* raw_layout = nullptr;
    if (FAILED(factory->CreateTextLayout(reinterpret_cast<const WCHAR*>(input.utf16.data()),
        static_cast<UINT32>(input.utf16.size()), format.get(), wraps ? input.width : unbounded,
        unbounded, &raw_layout))) return {};
    const auto layout = own(raw_layout);
    const auto& typography = tabular_typography();
    if (!typography) return {};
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

} // namespace kova::ui
