#pragma once

#include "kova/ui/prepared_text.hpp"

#include <pango/pangocairo.h>

namespace kova::ui {

struct PangoTextRun {
    std::shared_ptr<PangoFont> font;
    std::shared_ptr<const PangoGlyphString> glyphs;
    float x, y;
};
using PangoTextRuns = std::vector<PangoTextRun>;

PreparedTextHandle shape_pango_text(std::string_view text, uint32_t font, float size, float width,
                                   FontVariantNumeric numeric);
PreparedTextHandle prepare_pango_text(std::string_view text, uint32_t font, float size, float width,
                                     FontVariantNumeric numeric);

} // namespace kova::ui
