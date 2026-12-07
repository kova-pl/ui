#include "prepared_text_pango.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace kova::ui {
namespace {

constexpr float scale = PANGO_SCALE;

int pango_units(float value) {
    return static_cast<int>(std::min(double{value} * scale, double{G_MAXINT}));
}

struct ThreadPangoShaper {
    std::shared_ptr<PangoFontMap> fonts{pango_cairo_font_map_new(), g_object_unref};
    std::shared_ptr<PangoContext> context{pango_font_map_create_context(fonts.get()), g_object_unref};
    std::shared_ptr<PangoLayout> layout{pango_layout_new(context.get()), g_object_unref};
    std::unique_ptr<PangoFontDescription, decltype(&pango_font_description_free)> description{
        pango_font_description_new(), pango_font_description_free};
    std::unique_ptr<PangoAttrList, decltype(&pango_attr_list_unref)> tabular_attrs{
        [] {
            auto* attrs = pango_attr_list_new();
            pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum=1,kern=0"));
            return attrs;
        }(),
        pango_attr_list_unref};
    uint32_t last_font = UINT32_MAX;
    int last_size_units = -1;
    bool last_tabular = false;

    ThreadPangoShaper() {
        pango_layout_set_wrap(layout.get(), PANGO_WRAP_WORD_CHAR);
    }
};

} // namespace

PreparedTextHandle shape_pango_text(std::string_view text, uint32_t font, float size, float width,
                                   FontVariantNumeric numeric) {
    auto prepared = std::make_shared<PreparedText>();
    prepared->format = PreparedTextFormat::Pango;
    if (text.empty()) return prepared;
    if (text.size() > G_MAXINT || !g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr))
        return {};

    thread_local ThreadPangoShaper shaper;
    const int size_units = pango_units(size);
    if (shaper.last_font != font || shaper.last_size_units != size_units) {
        pango_font_description_set_family(shaper.description.get(), font == 4 ? "monospace" : "sans-serif");
        pango_font_description_set_absolute_size(shaper.description.get(), size_units);
        pango_font_description_set_weight(
            shaper.description.get(), (font == 2 || font == 3) ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
        pango_layout_set_font_description(shaper.layout.get(), shaper.description.get());
        shaper.last_font = font;
        shaper.last_size_units = size_units;
    }
    const bool tabular = numeric == FontVariantNumeric::TabularNums;
    if (shaper.last_tabular != tabular) {
        pango_layout_set_attributes(shaper.layout.get(), tabular ? shaper.tabular_attrs.get() : nullptr);
        shaper.last_tabular = tabular;
    }
    auto* layout = shaper.layout.get();
    pango_layout_set_text(layout, text.data(), static_cast<int>(text.size()));
    pango_layout_set_width(layout, std::isfinite(width) ? pango_units(width) : -1);

    prepared->first_baseline = pango_layout_get_baseline(layout) / scale;
    int w, h;
    pango_layout_get_size(layout, &w, &h);
    prepared->bounds = {w / scale, h / scale, static_cast<size_t>(pango_layout_get_line_count(layout))};
    auto runs = std::make_shared<PangoTextRuns>();
    const std::unique_ptr<PangoLayoutIter, decltype(&pango_layout_iter_free)> iter(
        pango_layout_get_iter(layout), pango_layout_iter_free);
    do {
        const auto* run = pango_layout_iter_get_run_readonly(iter.get());
        if (!run || !run->item->analysis.font) continue;
        PangoRectangle rect{};
        pango_layout_iter_get_run_extents(iter.get(), nullptr, &rect);
#if PANGO_VERSION_CHECK(1, 50, 0)
        const int baseline = pango_layout_iter_get_run_baseline(iter.get());
#else
        const int baseline = pango_layout_iter_get_baseline(iter.get());
#endif
        auto* face = static_cast<PangoFont*>(g_object_ref(run->item->analysis.font));
        runs->push_back({std::shared_ptr<PangoFont>(face, g_object_unref),
                         std::shared_ptr<PangoGlyphString>(pango_glyph_string_copy(run->glyphs),
                                                           pango_glyph_string_free),
                         rect.x / scale, baseline / scale});
    } while (pango_layout_iter_next_run(iter.get()));
    prepared->platform_runs = std::move(runs);
    return prepared;
}

#if !defined(__APPLE__) && !defined(_WIN32)
PreparedTextHandle shape_platform_text(std::string_view text, uint32_t font, float size, float width,
                                       FontVariantNumeric numeric) {
    return shape_pango_text(text, font, size, width, numeric);
}
#endif

} // namespace kova::ui
