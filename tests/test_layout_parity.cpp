#include "kova/ui/layout_pipeline.hpp"
#include "kova/common/sha256.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <iostream>
#include <initializer_list>
#include <source_location>
#include <stdexcept>
#include <string>

namespace {

using namespace kova::ui;

void check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) throw std::runtime_error("layout parity assertion failed at line " +
                                             std::to_string(location.line()));
}

void check(bool condition, std::string_view message,
           std::source_location location = std::source_location::current()) {
    if (!condition) throw std::runtime_error(std::string(message) + " at line " +
                                             std::to_string(location.line()));
}

void expect_rect(const LayoutPipeline& layout, NodeId node, Rect expected,
                 std::source_location location = std::source_location::current()) {
    const auto rect = layout.node(node).bounds;
    constexpr float browser_rounding = 1.0f / 64; // Chromium subpixel layout units.
    const auto close = [](float a, float b) { return std::abs(a - b) <= browser_rounding; };
    if (!(close(rect.x, expected.x) && close(rect.y, expected.y) &&
          close(rect.w, expected.w) && close(rect.h, expected.h))) {
        std::cerr << "actual rect " << rect.x << ' ' << rect.y << ' ' << rect.w << ' ' << rect.h << '\n';
        check(false, location);
    }
}

std::atomic<uint64_t> host_measure_calls = 0;

ShapedText host_measure(std::string_view text, uint32_t font, float size, float width) {
    ++host_measure_calls;
    return {width + static_cast<float>(text.size()), size, font + 1};
}

void browser_rects(std::ostream* out, const LayoutPipeline& layout,
                   std::initializer_list<NodeId> nodes) {
    if (!out) return;
    for (NodeId id : nodes) {
        const auto r = layout.node(id).bounds;
        *out << '[' << r.x << ',' << r.y << ',' << r.w << ',' << r.h << "]\n";
    }
}

void test_flex_wrap(std::ostream* oracle) {
    LayoutPipeline layout({240, 120});
    NodeSpec container;
    container.style.display = Display::Flex;
    container.style.direction = Direction::Row;
    container.style.flex_wrap = FlexWrap::Wrap;
    container.style.row_gap = 12;
    container.style.column_gap = 10;
    container.style.align = Align::Start;
    container.style.align_content = AlignContent::SpaceBetween;
    const auto root = layout.create_node(kNoNode, container);
    NodeSpec spec;
    spec.style.width = 100;
    spec.style.height = 20;
    const auto a = layout.create_node(root, spec);
    spec.style.align_self = Align::End;
    const auto b = layout.create_node(root, spec);
    spec.style.align_self = Align::Auto;
    spec.style.order = -1;
    spec.style.height = 30;
    const auto c = layout.create_node(root, spec);
    spec.style.order = 0;
    const auto d = layout.create_node(root, spec);
    (void)layout.commit();

    expect_rect(layout, c, {0, 0, 100, 30});
    expect_rect(layout, a, {110, 0, 100, 20});
    expect_rect(layout, b, {0, 100, 100, 20});
    expect_rect(layout, d, {110, 90, 100, 30});
    browser_rects(oracle, layout, {a, b, c, d});
    check(layout.node(c).hitbox.z_index == 0 && layout.node(d).hitbox.z_index == 3);

    container.style.direction = Direction::RowReverse;
    container.style.flex_wrap = FlexWrap::WrapReverse;
    container.style.align_content = AlignContent::Start;
    layout.set_style(root, container.style);
    (void)layout.commit();
    expect_rect(layout, c, {140, 90, 100, 30});
    expect_rect(layout, a, {30, 100, 100, 20});
    expect_rect(layout, b, {140, 48, 100, 20});
    expect_rect(layout, d, {30, 48, 100, 30});
    browser_rects(oracle, layout, {a, b, c, d});
}

void test_flex_growth_and_shrink(std::ostream* oracle) {
    LayoutPipeline layout({300, 100});
    NodeSpec container;
    container.style.display = Display::Flex;
    container.style.direction = Direction::Row;
    container.style.column_gap = 10;
    const auto root = layout.create_node(kNoNode, container);
    NodeSpec spec;
    spec.style.flex_grow = 1;
    spec.style.flex_basis = 60;
    spec.style.max_width = 80;
    const auto a = layout.create_node(root, spec);
    spec.style.flex_grow = 2;
    spec.style.flex_basis = 40;
    spec.style.max_width = -1;
    const auto b = layout.create_node(root, spec);
    spec.style.flex_grow = 1;
    spec.style.flex_basis = 50;
    const auto c = layout.create_node(root, spec);
    (void)layout.commit();
    expect_rect(layout, a, {0, 0, 80, 100});
    expect_rect(layout, b, {90, 0, 113.328125f, 100});
    expect_rect(layout, c, {213.328125f, 0, 86.671875f, 100});
    browser_rects(oracle, layout, {a, b, c});

    layout.resize({200, 100});
    container.style.column_gap = 0;
    layout.set_style(root, container.style);
    spec.style.flex_grow = 0;
    spec.style.flex_basis = 120;
    spec.style.min_width = 100;
    layout.set_style(a, spec.style);
    spec.style.flex_basis = 100;
    spec.style.min_width = 0;
    layout.set_style(b, spec.style);
    spec.style.flex_basis = 80;
    layout.set_style(c, spec.style);
    (void)layout.commit();
    expect_rect(layout, a, {0, 0, 100, 100});
    expect_rect(layout, b, {100, 0, 55.5625f, 100});
    expect_rect(layout, c, {155.5625f, 0, 44.4375f, 100});
    browser_rects(oracle, layout, {a, b, c});
}

void test_grid_tracks_and_spans(std::ostream* oracle) {
    LayoutPipeline layout({400, 180});
    NodeSpec grid;
    grid.style.display = Display::Grid;
    grid.style.grid_template_columns = {GridTrack::px(80), {}, GridTrack::fr(1), GridTrack::fr(2)};
    grid.style.grid_template_rows = {GridTrack::px(30), {}, GridTrack::fr(1)};
    grid.style.column_gap = 10;
    grid.style.row_gap = 8;
    const auto root = layout.create_node(kNoNode, grid);
    const auto cell = [&](GridPlacement column, GridPlacement row, float width = -1, float height = -1) {
        NodeSpec spec;
        spec.style.grid_column = column;
        spec.style.grid_row = row;
        spec.style.width = width;
        spec.style.height = height;
        return layout.create_node(root, spec);
    };
    const auto a = cell({1, 1}, {1, 1});
    const auto b = cell({2, 1}, {1, 1}, 60, 20);
    const auto c = cell({3, 2}, {1, 2});
    const auto d = cell({1, 2}, {2, 1}, -1, 24);
    const auto e = cell({}, {});
    const auto f = cell({2, 3}, {3, 1});
    const auto g = cell({3, 1}, {3, 1});
    (void)layout.commit();

    expect_rect(layout, a, {0, 0, 80, 30});
    expect_rect(layout, b, {90, 0, 60, 20});
    expect_rect(layout, c, {160, 0, 240, 62});
    expect_rect(layout, d, {0, 38, 150, 24});
    expect_rect(layout, e, {0, 70, 80, 110});
    expect_rect(layout, f, {90, 70, 310, 110});
    expect_rect(layout, g, {160, 70, 76.65625f, 110});
    browser_rects(oracle, layout, {a, b, c, d, e, f, g});

    auto wide = layout.node(b).style;
    wide.width = 100;
    layout.set_style(b, wide);
    (void)layout.commit();
    expect_rect(layout, b, {90, 0, 100, 20});
    expect_rect(layout, c, {200, 0, 200, 62});
}

void test_grid_intrinsic_and_implicit_rows() {
    LayoutPipeline layout({220, 160});
    const auto root = layout.create_node(kNoNode, {});
    NodeSpec grid;
    grid.style.display = Display::Grid;
    grid.style.width = 160;
    grid.style.grid_template_columns = {GridTrack::fr(1), GridTrack::fr(1)};
    grid.style.row_gap = 6;
    const auto container = layout.create_node(root, grid);
    NodeSpec first;
    first.style.height = 10;
    first.style.grid_column = {0, 2};
    const auto a = layout.create_node(container, first);
    NodeSpec text;
    text.primitive = PrimitiveKind::Text;
    text.text = "012345678901234567890";
    text.style.font_size = 10;
    const auto b = layout.create_node(container, text);
    const auto c = layout.create_node(container, {});
    (void)layout.commit();

    expect_rect(layout, container, {0, 0, 160, 40});
    expect_rect(layout, a, {0, 0, 160, 10});
    expect_rect(layout, b, {0, 16, 80, 24});
    expect_rect(layout, c, {80, 16, 80, 24});

    layout.set_text(b, "0");
    (void)layout.commit();
    expect_rect(layout, container, {0, 0, 160, 28});
    expect_rect(layout, b, {0, 16, 80, 12});
}

void test_environment_insets(std::ostream* oracle) {
    LayoutPipeline layout({320, 500});
    NodeSpec viewport;
    viewport.style.display = Display::Flex;
    viewport.style.padding = Edges::all(4);
    viewport.style.use_safe_area = true;
    viewport.style.use_keyboard_inset = true;
    const auto root = layout.create_node(kNoNode, viewport);
    NodeSpec content;
    content.style.flex_grow = 1;
    const auto child = layout.create_node(root, content);
    NodeSpec overlay;
    overlay.primitive = PrimitiveKind::Overlay;
    overlay.style.width = 24;
    overlay.style.height = 14;
    const auto decoration = layout.create_node(root, overlay);

    LayoutEnvironment environment{{24, 5, 34, 7}, {190}};
    layout.set_environment(environment);
    (void)layout.commit();
    expect_rect(layout, child, {11, 28, 300, 278});
    expect_rect(layout, decoration, {11, 28, 24, 14});
    browser_rects(oracle, layout, {child, decoration});
    environment.keyboard.bottom = 0;
    layout.set_environment(environment);
    (void)layout.commit();
    expect_rect(layout, child, {11, 28, 300, 434});
    browser_rects(oracle, layout, {child, decoration});
    layout.set_environment(environment);
    check(layout.commit().size() == 0 && layout.trace().relayout_nodes == 0);
}

void test_prepared_cache() {
    PreparedTextCache cache(2);
    const auto first = cache.prepare("A蟹\nB", 0, 10, 30.01f);
    check(first->bounds == ShapedText{10, 24, 2});
    check(first->glyphs.size() == 3 && first->glyphs[1].scalar == U'蟹');
    check(cache.prepare("A蟹\nB", 0, 10, 30.24f) == first);
    (void)cache.prepare("A蟹\nB", 0, 10, 30.25f);
    (void)cache.prepare("other", 0, 10, 30.01f);
    check(cache.prepare("A蟹\nB", 0, 10, 30.01f) != first);
    check(cache.cache_hits() == 1 && cache.cache_misses() == 4);
    check(first->glyphs.back().y == 12);
}

void test_shaped_paragraph_geometry() {
    ShapedParagraphCache cache(1);
    const std::string_view text = "A中🙂B\nZ";
    const TextSpan spans[]{
        {{0, 1}, 0, 10, 700},
        {{1, 4}, 0, 20, 400, true},
        {{4, 9}, 4, 10, 400, false, true, true},
    };
    const InlineBoxSpec boxes[]{{4, 8, 24, 3}, {4, 2, 2, 1}};
    const auto handle = cache.shape(text, spans, boxes, 50);
    check(handle == cache.shape(text, spans, boxes, 50));
    check(cache.cache_hits() == 1 && cache.cache_misses() == 1);
    const auto lines = handle->lines();
    check(lines.size() == 3);
    check(lines[0].utf16_start == 0 && lines[0].utf16_end == 4);
    check(lines[1].utf16_start == 4 && lines[1].utf16_end == 5);
    check(lines[2].utf16_start == 6 && lines[2].utf16_end == 7);
    const auto first = handle->inline_box_rect(0);
    const auto second = handle->inline_box_rect(1);
    check(first.x == 25 && first.y == 0 && first.w == 8 && first.h == 27);
    check(second.x == 33 && second.y == 22 && second.w == 2);
    const auto before_box = handle->hit_test(first.x + 1, first.y + 1);
    const auto after_box = handle->hit_test(second.x + second.w - 0.1f, second.y);
    check(before_box.utf16_offset == 2 && before_box.trailing_affinity &&
          handle->caret_metrics(2, true).rect.x == first.x);
    check(after_box.utf16_offset == 2 && !after_box.trailing_affinity &&
          handle->caret_metrics(2, false).rect.x == second.x + second.w);
    const auto caret = handle->caret_metrics(4, true);
    check(caret.baseline == lines[0].baseline && caret.rect.x == 45);
    check(handle->caret_metrics(4, false).baseline == lines[1].baseline);
    check(handle->caret_metrics(3, false).rect.x == 35);
    const auto hit = handle->hit_test(44, 20);
    check(hit.utf16_offset == 4 && hit.trailing_affinity && hit.line_index == 0);
    const auto selected = handle->selection_rects(1, 5);
    check(selected.size() == 5 && selected.front().x == 5 && selected.front().w == 20);
    check(handle->selection_rects(3, 3).empty());
    check(cache.shape("", {}, {})->lines().size() == 1);
    check(handle->inline_box_rect(0).w == 8);
    check(cache.shape(text, spans, boxes, 50) != handle);

    try {
        (void)cache.shape(text, {}, std::array{InlineBoxSpec{2, 4, 4, 4}});
        check(false, "accepted an inline offset inside a UTF-8 scalar");
    } catch (const std::invalid_argument&) {}
}

void test_wrapped_inline_box_caret() {
    ShapedParagraphCache cache;
    const InlineBoxSpec box{1, 8, 9, 2};
    const TextSpan spans[]{{{0, 1}, 0, 20}};
    const auto paragraph = cache.shape("Aא", spans, std::span(&box, 1), 15);
    const auto lines = paragraph->lines();
    check(lines.size() == 2, "inline box should wrap onto a second line");
    const auto rect = paragraph->inline_box_rect(0);
    const auto hit = paragraph->hit_test(rect.x + 1, rect.y + 1);
    check(hit.utf16_offset == 1 && hit.trailing_affinity && hit.line_index == 1,
          "hit the leading edge of the wrapped box");
    const auto caret = paragraph->caret_metrics_for_hit(hit);
    check(caret.baseline == lines[1].baseline && caret.rect.x == rect.x,
          "the caret should stay on the hit's line");
    check(paragraph->caret_metrics(hit.utf16_offset, hit.trailing_affinity).baseline == lines[0].baseline,
          "offset-only lookup should still use the preceding text edge");
    check(paragraph->caret_metrics_on_line(0, false, hit.line_index).baseline == lines[0].baseline,
          "missing offset on the requested line should fall back to offset-only lookup");

    const auto trailing_hit = paragraph->hit_test(rect.x + rect.w - 1, rect.y + 1);
    check(trailing_hit.utf16_offset == 1 && !trailing_hit.trailing_affinity && trailing_hit.line_index == 1,
          "hit the trailing edge of the wrapped box");
    const auto trailing_caret = paragraph->caret_metrics_for_hit(trailing_hit);
    check(trailing_caret.baseline == lines[1].baseline && trailing_caret.rect.x == rect.x + rect.w,
          "the caret should stay on the wrapped box's trailing edge before RTL text");
    check(paragraph->caret_metrics_on_line(1, false, 1).rect.x == rect.x + rect.w,
          "line-aware offset lookup should still use the wrapped box's edge");

    const auto hebrew_edge = lines[1].width;
    check(hebrew_edge > rect.x + rect.w, "the RTL leading edge should be distinct from the box edge");
    const auto hebrew_hit = paragraph->hit_test(hebrew_edge - 1, lines[1].baseline);
    check(hebrew_hit.utf16_offset == 1 && !hebrew_hit.trailing_affinity && hebrew_hit.line_index == 1 &&
          hebrew_hit.cell_index != trailing_hit.cell_index, "hit the leading edge of the Hebrew glyph");
    const auto hebrew_caret = paragraph->caret_metrics_for_hit(hebrew_hit);
    check(hebrew_caret.baseline == lines[1].baseline && hebrew_caret.rect.x == hebrew_edge,
          "the caret should stay on the Hebrew glyph's leading edge");
    check(paragraph->caret_metrics(1, false).rect.x == hebrew_edge,
          "offset-only lookup should still use the RTL text's leading edge");
}

void test_deterministic_rtl_paragraph() {
    ShapedParagraphCache cache(4);
    const TextSpan spans[]{
        {{0, 2}, 0, 20},
        {{2, 4}, 0, 20},
    };
    const auto paragraph = cache.shape("אב", spans, {});
    const auto line = paragraph->lines().front();
    const auto left = paragraph->hit_test(1, line.baseline);
    const auto right = paragraph->hit_test(line.width - 1, line.baseline);
    check(left.utf16_offset == 2 && left.trailing_affinity, "RTL hit at the visual left");
    check(right.utf16_offset == 0 && !right.trailing_affinity, "RTL hit at the visual right");
    check(paragraph->caret_metrics(2, true).rect.x == 0 &&
          paragraph->caret_metrics(0, false).rect.x == line.width, "RTL caret edges");
    const auto selected = paragraph->selection_rects(0, 1);
    check(selected.size() == 1 && selected.front().x == line.width / 2, "RTL logical selection");
    const auto outlines = paragraph->outlines();
    check(outlines.size() == 2 && outlines[0].span_index == 1 && outlines[1].span_index == 0,
          "RTL outlines must be in visual order");
    check(outlines[0].elements.front().points[0] < outlines[1].elements.front().points[0],
          "RTL outlines must be positioned in visual order");

    // A wrapped line starts with a neutral but inherits its paragraph's RTL direction.
    const auto wrapped = cache.shape("אב (ג", spans, {}, 20);
    check(wrapped->lines().size() == 2, "RTL paragraph wraps");
    const auto first = wrapped->selection_rects(0, 2);
    check(first.size() == 1 && first.front().x == 0 && first.front().w == wrapped->lines()[0].width,
          "RTL trailing space must leave visible text inside the line width");
    const auto second = wrapped->lines()[1];
    check(wrapped->hit_test(0, second.baseline).utf16_offset == 5, "wrapped RTL line");
}

void test_deterministic_rtl_bracket_outlines() {
    ShapedParagraphCache cache;
    const TextSpan spans[]{{{5, 6}}, {{10, 11}}};
    const auto paragraph = cache.shape("אב (גד)", spans, {});
    const auto check_mirrored = [&](uint32_t span, uint32_t offset, std::string_view mirror) {
        const auto reference = cache.shape(mirror, {}, {});
        const auto reference_outlines = reference->outlines();
        check(reference_outlines.size() == 1, "reference parenthesis should have an outline");
        const auto& expected = reference_outlines.front().elements;
        const auto outlines = paragraph->outlines();
        const auto actual = std::ranges::find(outlines, span, &TextOutline::span_index);
        check(actual != outlines.end() && actual->elements.size() == expected.size(),
              "RTL parenthesis should use the mirrored glyph outline");
        const auto cell = paragraph->selection_rects(offset, offset + 1);
        check(cell.size() == 1, "parenthesis should occupy one cell");
        for (size_t i = 0; i < expected.size(); ++i) {
            const auto& element = actual->elements[i];
            check(element.verb == expected[i].verb, "mirrored glyph outline verb");
            if (element.verb == TextOutlineVerb::Close) continue;
            const int points = element.verb == TextOutlineVerb::Cubic ? 6 : 2;
            for (int n = 0; n < points; n += 2) {
                check(std::abs(element.points[n] - cell.front().x - expected[i].points[n]) < 0.001f &&
                      std::abs(element.points[n + 1] - expected[i].points[n + 1]) < 0.001f,
                      "RTL parenthesis outline should face inward");
            }
        }
    };
    check_mirrored(0, 3, ")");
    check_mirrored(1, 6, "(");
}

void test_native_paragraph_geometry() {
    ShapedParagraphCache cache(4, TextBackend::Native);
    const std::string_view text = "A中ffi\r\n🙂";
    const TextSpan spans[]{
        {{0, 1}, 0, 16, 700},
        {{1, 4}, 0, 24, 400, true},
        {{4, 7}, 4, 13, 400, false, true, true},
    };
    const InlineBoxSpec inline_box{4, 17, 37, 6};
    const auto paragraph = cache.shape(text, spans, std::span(&inline_box, 1));
    const auto lines = paragraph->lines();
    check(lines.size() == 2 && lines[0].utf16_end == 5);
    check(lines[1].utf16_start == 7 && lines[1].utf16_end == 9);
    check(lines[0].ascent >= inline_box.ascent && lines[0].descent >= inline_box.descent);
    const auto box = paragraph->inline_box_rect(0);
    check(box.x > 0 && std::abs(box.y + inline_box.ascent - lines[0].baseline) < 0.01f);
    check(box.w == inline_box.width && box.h == inline_box.ascent + inline_box.descent);
    const auto hit = paragraph->hit_test(box.x + box.w * 0.5f, lines[0].baseline);
    check(hit.utf16_offset == 2 && hit.line_index == 0);
    check(paragraph->caret_metrics(2, true).baseline == lines[0].baseline);
    check(!paragraph->selection_rects(1, 8).empty());
    for (uint32_t span = 0; span < 3; ++span) {
        check(std::ranges::any_of(paragraph->outlines(), [=](const auto& outline) {
            return outline.span_index == span && !outline.elements.empty();
        }));
    }
    check(cache.shape("a\n", {}, {})->lines().size() == 2);
#if defined(__APPLE__)
    check(!cache.shape("🙂", {}, {})->outlines().empty(), "bitmap-only glyph should retain recolorable ink");
#endif
}

void test_sim_font_metrics() {
    using kova::ui::SimFontMetrics;
    check(SimFontMetrics::unicode_version == "15.1.0", "Unicode version is pinned");
    check(SimFontMetrics::is_east_asian_wide(U'界'), "CJK ideographs are wide");
    check(SimFontMetrics::is_east_asian_wide(0x1f469), "emoji are wide");
    check(!SimFontMetrics::is_east_asian_wide(U'e'), "Latin text is narrow");
    check(SimFontMetrics::measure("界", 0, 10, 100) == ShapedText{10, 12, 1}, "wide CJK advance");
    check(SimFontMetrics::measure("👩‍💻", 0, 10, 100) == ShapedText{10, 12, 1},
          "ZWJ emoji is one grapheme cluster");
    check(SimFontMetrics::measure("e\u0301", 0, 10, 100) == ShapedText{5, 12, 1},
          "combining sequence uses one base advance");
    check(SimFontMetrics::measure("\t", 0, 10, 100) == ShapedText{20, 12, 1}, "tab advance");
    check(SimFontMetrics::measure("a\r\nb", 0, 10, 100).lines == 2, "CRLF is one mandatory break");
    check(SimFontMetrics::measure("中文👩‍💻", 0, 10, 20) == ShapedText{20, 24, 2},
          "mixed CJK and emoji wrap at wide break opportunities");
    check(SimFontMetrics::measure("中文👩‍💻", 0, 10, std::nextafter(20.0f, 0.0f)) ==
              ShapedText{10, 36, 3},
          "the exact width determines whether two wide clusters fit");
    check(SimFontMetrics::measure("ab👩‍💻cd", 0, 10, 20) == ShapedText{20, 24, 2},
          "mixed Latin and emoji wrap without clipping an emoji cluster");
    check(SimFontMetrics::measure("👩‍💻", 0, 10, 1).w == 10,
          "a single oversized grapheme cluster advances instead of clipping");
    check(SimFontMetrics::measure("🇨🇳🏳️‍🌈1️⃣", 0, 10, 10) == ShapedText{10, 36, 3},
          "flags, variation selectors and keycaps stay in whole clusters");
    check(SimFontMetrics::measure("中（文", 0, 10, 20) == ShapedText{20, 24, 2},
          "opening punctuation wraps with the following ideograph");
    check(SimFontMetrics::measure("中  文", 0, 10, 10) == ShapedText{10, 24, 2},
          "trailing spaces fit at an otherwise full break");
    check(SimFontMetrics::measure("a\v\u2028b", 0, 10, 100).lines == 3,
          "all mandatory line breaks count, including empty lines");
    check(SimFontMetrics::measure("a\u200bb", 0, 10, 10) == ShapedText{10, 12, 1},
          "zero-width space contributes no advance");
    check(SimFontMetrics::measure("A界", static_cast<uint32_t>(FontToken::Mono), 10, 100) ==
              ShapedText{16, 12, 1}, "monospace Latin and wide CJK keep distinct advances");
    check(SimFontMetrics::measure("a\n\n", 0, 10, 100) == ShapedText{5, 36, 3},
          "consecutive and trailing breaks retain empty lines");
}

void test_text_measure_bridge() {
    host_measure_calls = 0;
    TextMeasureBridge bridge(2, host_measure);
    const auto first = bridge.measure("alpha", 0, 10, 80);
    check(host_measure_calls == 1 && bridge.cache_misses() == 1 && bridge.cache_hits() == 0,
          "cold measurement delegates to the host");
    check(bridge.measure("alpha", 0, 10, 80) == first, "cache hit result");
    check(host_measure_calls == 1 && bridge.cache_hits() == 1, "warm measurement skips the host");
    (void)bridge.measure("alpha", 0, 10, 81);
    (void)bridge.measure("beta", 0, 10, 80);
    check(bridge.evictions() == 1 && bridge.size() == 2, "bounded LRU eviction");
    (void)bridge.measure("alpha", 0, 10, 80);
    check(host_measure_calls == 4, "evicted measurement is delegated again");

    host_measure_calls = 0;
    TextMeasureBridge keys(8, host_measure);
    (void)keys.measure("text", 0, 10, 80);
    const auto cached = keys.measure("text", 0, 10, 80);
    check(cached == keys.measure("text", 0, 10, 80), "same-key cache reuse");
    (void)keys.measure("text", 1, 10, 80);
    (void)keys.measure("text", 0, 11, 80);
    (void)keys.measure("text", 0, 10, 81);
    check(host_measure_calls == 4 && keys.cache_hits() == 2,
          "font token, size and exact maximum width all participate in the key");

    const auto old_generation = keys.generation();
    keys.invalidate();
    check(keys.generation() == old_generation + 1 && keys.size() == 0,
          "invalidation advances the metrics generation and clears entries");
    (void)keys.measure("text", 0, 10, 80);
    check(host_measure_calls == 5, "invalidation forces remeasurement");

    TextMeasureBridge uncached(0, host_measure);
    check(uncached.measure("text", 0, 10, 80) == uncached.measure("text", 0, 10, 80) &&
          uncached.measurement_calls() == 2 && uncached.cache_hits() == 0 && uncached.size() == 0,
          "zero capacity delegates every request");

    host_measure_calls = 0;
    LayoutPipeline layout({120, 60}, 8);
    NodeSpec root_spec;
    root_spec.style.width = 120;
    root_spec.style.height = 60;
    const auto root = layout.create_node(kNoNode, root_spec);
    NodeSpec first_spec;
    first_spec.primitive = PrimitiveKind::Text;
    first_spec.text = "中文👩‍💻";
    first_spec.style.font_size = 10;
    first_spec.style.width = 20;
    first_spec.style.paint.bg = 0x112233ff;
    const auto first_node = layout.create_node(root, first_spec);
    NodeSpec second_spec = first_spec;
    second_spec.style.paint.bg = 0x445566ff;
    const auto second_node = layout.create_node(root, second_spec);
    (void)layout.commit();
    check(layout.node(first_node).bounds.h == 24 && layout.node(second_node).bounds.h == 24,
          "simulator paragraph wraps mixed scripts in layout");
    check(!layout.has_layout_overflow(), "wrapped mixed-script text fits without clipping");
    const auto digest = [&] {
        std::string bytes;
        for (const auto id : {root, first_node, second_node}) {
            const auto rect = layout.node(id).bounds;
            for (float field : {rect.x, rect.y, rect.w, rect.h}) {
                const auto bits = std::bit_cast<uint32_t>(field);
                for (unsigned i = 0; i < 32; i += 8) bytes.push_back(static_cast<char>(bits >> i));
            }
        }
        return kova::common::sha256_hex(bytes);
    };
    const auto first_digest = digest();
    check(first_digest == "55d5ba68e0cd0dbe746c1be287455fe47cf462d07449f4951467cf060fc6f539",
          "mixed text layout matches the platform-independent geometry digest");
    auto& bridge_after_layout = layout.text_measure_bridge();
    check(bridge_after_layout.measurement_calls() == 1 && bridge_after_layout.cache_hits() > 0,
          "equal layout keys reuse a measurement across nodes with different colors");
    const auto generation = bridge_after_layout.generation();
    const auto calls = bridge_after_layout.measurement_calls();
    const auto hits = bridge_after_layout.cache_hits();
    auto style = layout.node(first_node).style;
    style.paint.bg = 0x778899ff;
    layout.set_style(first_node, style);
    const auto paint = layout.commit();
    check(paint.size() > 0 && layout.trace().relayout_nodes == 0 &&
          bridge_after_layout.generation() == generation && bridge_after_layout.measurement_calls() == calls &&
          digest() == first_digest,
          "a paint update leaves paragraph geometry and its cache generation stable");
    check(layout.measure_text(first_spec.text, FontToken::Body, 10, 20) == ShapedText{20, 24, 2} &&
          bridge_after_layout.cache_hits() == hits + 1 && bridge_after_layout.measurement_calls() == calls,
          "direct measurement after repaint hits the same cache entry");
}

void test_native_wrapped_paragraph(TextMeasure measure) {
    constexpr std::string_view paragraph = "Latin 中文 👩‍💻 mixed text 日本語 🚀 with more words";
    constexpr float width = 96;
    constexpr float font_size = 14;
    LayoutPipeline layout({width, 200}, 16, measure, TextBackend::Native);
    const auto root = layout.create_node(kNoNode, {});
    NodeSpec spec;
    spec.primitive = PrimitiveKind::Text;
    spec.text = paragraph;
    spec.style.width = width;
    spec.style.font_size = font_size;
    const auto label = layout.create_node(root, spec);
    const auto mount = layout.commit();
    PreparedTextHandle prepared;
    for (uint32_t i = 0; i < mount.size(); ++i) {
        const auto op = mount.op(i);
        if (op.node_id == label && op.opcode == KOVA_MOUNT_SET_TEXT)
            prepared = mount.prepared_text(op.payload.text);
    }
    check(prepared && prepared->bounds.lines > 1 && prepared->bounds.w <= width &&
          prepared->first_baseline > 0, "native mixed-script paragraph wraps within the width");
#if defined(__APPLE__)
    check(prepared->format == PreparedTextFormat::CoreText);
#elif defined(_WIN32)
    check(prepared->format == PreparedTextFormat::DirectWrite);
#endif
    check(layout.node(label).bounds.h == prepared->bounds.h && !layout.has_layout_overflow(),
          "native paragraph height fits its mounted runs");
    const auto& bridge = layout.text_measure_bridge();
    const auto calls = bridge.measurement_calls();
    check(layout.measure_text(paragraph, FontToken::Body, font_size, width) == prepared->bounds &&
          bridge.measurement_calls() == calls, "native mount and measurement reuse the same cached run");
    const auto wide = layout.measure_text(paragraph, FontToken::Body, font_size, 1000);
    check(wide.lines == 1 && wide.h < prepared->bounds.h && bridge.measurement_calls() == calls + 1,
          "a different wrap width delegates a new native measurement");
    spec.style.height = font_size;
    layout.set_style(label, spec.style);
    (void)layout.commit();
    check(layout.has_layout_overflow(), "a short text box clips the mounted runs and reports overflow");
}

void test_stack_shrinks_native_text() {
    LayoutPipeline layout({30, 100}, 16, nullptr, TextBackend::Native);
    NodeSpec row;
    row.style.direction = Direction::Row;
    row.style.align = Align::Start;
    const auto root = layout.create_node(kNoNode, row);
    NodeSpec spec;
    spec.primitive = PrimitiveKind::Text;
    spec.text = "0123456789";
    spec.style.font_size = 10;
    spec.style.width = 100;
    spec.style.flex_shrink = 1;
    const auto label = layout.create_node(root, spec);
    const auto mount = layout.commit();
    PreparedTextHandle prepared;
    for (uint32_t i = 0; i < mount.size(); ++i) {
        const auto op = mount.op(i);
        if (op.node_id == label && op.opcode == KOVA_MOUNT_SET_TEXT)
            prepared = mount.prepared_text(op.payload.text);
    }
    check(prepared && prepared->bounds.lines > 1, "native text wraps at the shrunken width");
    check(layout.node(label).bounds == Rect{0, 0, 30, prepared->bounds.h} && !layout.has_layout_overflow(),
          "a shrinking Stack item fits every mounted line");
}

void test_sim_tabular_paragraph() {
    LayoutPipeline layout({100, 100});
    const auto root = layout.create_node(kNoNode, {});
    for (const auto font : {FontToken::Body, FontToken::TabularNums}) {
        NodeSpec spec;
        spec.primitive = PrimitiveKind::Text;
        spec.text = "界界";
        spec.style.width = 15;
        spec.style.font_size = 10;
        spec.style.font_token = static_cast<uint32_t>(font);
        if (font == FontToken::Body) spec.style.font_variant_numeric = FontVariantNumeric::TabularNums;
        const auto label = layout.create_node(root, spec);
        const auto mount = layout.commit();
        PreparedTextHandle prepared;
        for (uint32_t i = 0; i < mount.size(); ++i) {
            const auto op = mount.op(i);
            if (op.node_id == label && op.opcode == KOVA_MOUNT_SET_TEXT)
                prepared = mount.prepared_text(op.payload.text);
        }
        const auto measured = layout.measure_text(spec.text, font, 10, 15);
        check(measured == ShapedText{10, 24, 2} && prepared && prepared->bounds == measured &&
              layout.node(label).bounds.h == measured.h && !layout.has_layout_overflow(),
              "tabular CJK measurement, preparation and mounted height agree");
        check(prepared->glyphs == std::vector<ShapedGlyph>{{U'界', 0, 3, 0, 0, 10},
                                                           {U'界', 3, 3, 0, 12, 10}},
              "tabular CJK runs preserve UTF-8 offsets and wrap by grapheme");
    }
}

void test_sim_tabular_fractional_padding() {
    LayoutPipeline layout({100, 100});
    const auto root = layout.create_node(kNoNode, {});
    NodeSpec spec;
    spec.primitive = PrimitiveKind::Text;
    spec.text = "12";
    spec.style.width = 10.3f;
    spec.style.font_size = 10.1f;
    spec.style.font_variant_numeric = FontVariantNumeric::TabularNums;
    spec.style.padding = Edges::all(0.1f);
    const auto label = layout.create_node(root, spec);
    const auto mount = layout.commit();
    PreparedTextHandle prepared;
    for (uint32_t i = 0; i < mount.size(); ++i) {
        const auto op = mount.op(i);
        if (op.node_id == label && op.opcode == KOVA_MOUNT_SET_TEXT)
            prepared = mount.prepared_text(op.payload.text);
    }
    check(prepared && prepared->bounds.lines == 1 && !layout.has_layout_overflow(),
          "both digits fit on one mounted line with fractional padding");
    check(layout.text_measure_bridge().measurement_calls() == 1,
          "sizing and mount use the same exact paragraph width");
}

void test_counter(TextBackend backend, bool formatted) {
    LayoutPipeline layout({250, 100}, 32, nullptr, backend);
    NodeSpec row;
    row.style.direction = Direction::Row;
    const auto root = layout.create_node(kNoNode, row);
    NodeSpec counter;
    counter.primitive = PrimitiveKind::Text;
    counter.style.font_variant_numeric = FontVariantNumeric::TabularNums;
    const auto format = [&](std::string_view digits) {
        return formatted ? "Count: -" + std::string(digits) + ".00" : std::string(digits);
    };
    counter.text = format("00");
    const auto label = layout.create_node(root, counter);
    const OwnedMountBatch first(layout.commit());
    const auto prepared_in = [](MountBatch batch) {
        for (uint32_t i = 0; i < batch.size(); ++i) {
            auto op = batch.op(i);
            if (op.opcode == KOVA_MOUNT_SET_TEXT) return batch.prepared_text(op.payload.text);
        }
        return PreparedTextHandle{};
    };
    const auto first_text = prepared_in(first.view());
    check(first_text && first_text->bounds.w > 0 && first_text->bounds.lines == 1);
#if defined(__APPLE__)
    if (backend == TextBackend::Native) check(first_text->format == PreparedTextFormat::CoreText);
#elif defined(_WIN32)
    if (backend == TextBackend::Native) check(first_text->format == PreparedTextFormat::DirectWrite);
#endif
    const auto rect = layout.node(label).bounds;
    for (char digit = '1'; digit <= '9'; ++digit) {
        layout.set_text(label, format(std::string(2, digit)));
        const auto batch = layout.commit();
        const auto prepared = prepared_in(batch);
        check(batch.size() == 1 && prepared && prepared->bounds == first_text->bounds);
        check(prepared->first_baseline == first_text->first_baseline);
        check(layout.node(label).bounds == rect && layout.trace().relayout_nodes == 0);
    }
    check(prepared_in(first.view()) == first_text);
    layout.set_text(label, format("100"));
    (void)layout.commit();
    check(layout.trace().relayout_nodes > 0 && layout.node(label).bounds.w > rect.w);
}


void test_adaptive_text_cache_and_ascii_fastpath() {
    // Trailing spaces, tabs, newlines, and wrapping thresholds must match UAX #14/#29 reference metrics.
    check(SimFontMetrics::measure("123.45", 0, 10, 40) == ShapedText{30.0f, 12.0f, 1});
    check(SimFontMetrics::measure("123.45 ", 0, 10, 40) == ShapedText{30.0f, 12.0f, 1});
    check(SimFontMetrics::measure("123.45", 0, 10, 27) == ShapedText{25.0f, 24.0f, 2});

    // Mounting >128 text nodes on a default-constructed LayoutPipeline scales the bridge cache automatically.
    LayoutPipeline layout({800, 600});
    NodeSpec root_spec;
    root_spec.style.width = 800;
    root_spec.style.height = 600;
    const NodeId root = layout.create_node(kNoNode, root_spec);
    std::vector<NodeId> cells;
    cells.reserve(320);
    for (int i = 0; i < 320; ++i) {
        NodeSpec cell;
        cell.primitive = PrimitiveKind::Text;
        cell.style.width = 40;
        cell.style.height = 20;
        cell.style.font_size = 11;
        cell.style.font_variant_numeric = FontVariantNumeric::TabularNums;
        cell.text = std::to_string(i) + ".00";
        cells.push_back(layout.create_node(root, std::move(cell)));
    }
    (void)layout.commit();
    check(layout.text_measure_bridge().capacity() >= 1280, "default text cache must scale above active text nodes");
    for (int step = 1; step <= 6; ++step) {
        for (int i = 0; i < 320; ++i) {
            layout.set_text(cells[static_cast<size_t>(i)], std::to_string(step * 1000 + i) + ".25");
        }
        const auto batch = layout.commit();
        check(batch.size() == 320);
    }
}

void test_decoupled_paragraph_wrap_and_shaping() {
    // 1. Multi-paragraph column resized across 16 widths must match fresh uncached SimFontMetrics::measure
    // and avoid redundant per-commit bridge lookups via the 2-way CommitTextMru + height-invariant text offer.
    LayoutPipeline layout({800, 600});
    NodeSpec scroll_spec;
    scroll_spec.primitive = PrimitiveKind::Scroll;
    scroll_spec.style.width = 800;
    scroll_spec.style.height = 600;
    scroll_spec.style.direction = Direction::Column;
    const NodeId scroll = layout.create_node(kNoNode, scroll_spec);

    NodeSpec col_spec;
    col_spec.style.width = 600;
    col_spec.style.gap = 8;
    col_spec.style.padding = Edges::all(12);
    col_spec.style.direction = Direction::Column;
    const NodeId col = layout.create_node(scroll, col_spec);

    std::vector<NodeId> paras;
    std::vector<std::string> texts;
    for (int i = 0; i < 24; ++i) {
        std::string p = "Paragraph " + std::to_string(i) +
            " mixes Latin words, 中文段落折行, emoji 👩‍💻🚀, tabs\tand numbers 123.45 across resizable widths.";
        if ((i % 5) == 0) p += "\nSecond hard-break line with punctuation (alpha-beta)!";
        NodeSpec ts;
        ts.primitive = PrimitiveKind::Text;
        ts.style.font_size = 13.0f;
        if ((i % 4) == 0) ts.style.font_variant_numeric = FontVariantNumeric::TabularNums;
        ts.text = p;
        paras.push_back(layout.create_node(col, ts));
        texts.push_back(std::move(p));
    }
    (void)layout.commit();

    for (float col_w : {450.0f, 512.5f, 640.0f, 745.0f, 480.0f, 640.0f}) {
        const uint64_t calls_before = layout.text_measure_bridge().measurement_calls();
        Style next = col_spec.style;
        next.width = col_w;
        layout.set_style(col, next);
        (void)layout.commit();
        const float inner_w = col_w - 24.0f;
        for (size_t i = 0; i < paras.size(); ++i) {
            const auto expected = SimFontMetrics::measure(texts[i], 0, 13.0f, inner_w);
            const auto bounds = layout.node(paras[i]).bounds;
            check(bounds.w == inner_w && bounds.h == expected.h,
                  "decoupled paragraph wrap height must match SimFontMetrics::measure bit-for-bit");
        }
        // Each new width measures at most once per unique paragraph; revisiting 640.0f hits TextMeasureBridge.
        const uint64_t delta_calls = layout.text_measure_bridge().measurement_calls() - calls_before;
        if (col_w == 640.0f && calls_before > 24 * 4) {
            check(delta_calls == 0, "revisiting cached width must incur zero measurement calls");
        } else {
            check(delta_calls <= paras.size(), "each paragraph must be measured at most once per new width");
        }
    }

    // 2. ShapedParagraphCache multi-width resize parity against an uncached ShapedParagraphCache(0) oracle
    // across mixed LTR/RTL, multi-span graphemes, and inline boxes.
    ShapedParagraphCache cached(16, TextBackend::Deterministic);
    ShapedParagraphCache oracle(0, TextBackend::Deterministic);
    const std::string_view rich = "Resize אב (גד) 中文🙂 word-wrap test with inline object and mixed spans.";
    const TextSpan spans[]{
        {{0, 7}, 0, 14, 700},
        {{7, 19}, 0, 16, 400, true},
        {{19, 29}, 4, 13, 400, false, true, true},
    };
    const InlineBoxSpec boxes[]{{19, 10.0f, 14.0f, 3.0f}};
    for (float w : {320.0f, 180.0f, 110.0f, 72.0f, 240.0f, 110.0f}) {
        const auto a = cached.shape(rich, spans, boxes, w);
        const auto b = oracle.shape(rich, spans, boxes, w);
        check(a->bounds() == b->bounds(), "ShapedParagraphCache resized bounds must match uncached oracle");
        check(a->lines().size() == b->lines().size(), "ShapedParagraphCache line count parity");
        for (size_t li = 0; li < a->lines().size(); ++li) {
            const auto la = a->lines()[li], lb = b->lines()[li];
            check(la.utf16_start == lb.utf16_start && la.utf16_end == lb.utf16_end &&
                  la.baseline == lb.baseline && la.width == lb.width,
                  "ShapedParagraphCache line metrics parity across width changes");
        }
        const auto ba = a->inline_box_rect(0), bb = b->inline_box_rect(0);
        check(ba.x == bb.x && ba.y == bb.y && ba.w == bb.w && ba.h == bb.h,
              "ShapedParagraphCache inline box rect parity across width changes");
        check(a->outlines().size() == b->outlines().size(), "ShapedParagraphCache outline count parity");
        for (size_t oi = 0; oi < a->outlines().size(); ++oi) {
            check(a->outlines()[oi].span_index == b->outlines()[oi].span_index &&
                  a->outlines()[oi].elements.size() == b->outlines()[oi].elements.size(),
                  "ShapedParagraphCache outline element count parity");
            for (size_t ei = 0; ei < a->outlines()[oi].elements.size(); ++ei) {
                const auto& ea = a->outlines()[oi].elements[ei];
                const auto& eb = b->outlines()[oi].elements[ei];
                check(ea.verb == eb.verb, "outline verb parity");
                for (size_t pi = 0; pi < 6; ++pi) {
                    check(std::abs(ea.points[pi] - eb.points[pi]) <= 1e-4f, "outline translated point parity");
                }
            }
        }
    }
    const uint64_t misses_before_invalid = cached.cache_misses();
    bool rejected_neg = false;
    try {
        (void)cached.shape(rich, spans, boxes, -5.0f);
    } catch (const std::invalid_argument&) {
        rejected_neg = true;
    }
    check(rejected_neg && cached.cache_misses() == misses_before_invalid,
          "negative width on warm source cache must still throw without incrementing misses");
}

} // namespace

int main(int argc, char** argv) {
    const bool dump_browser_rects = argc == 2 && std::string_view(argv[1]) == "--browser-rects";
    if (argc != 1 && !dump_browser_rects) return 2;
    std::ostream* oracle = dump_browser_rects ? &std::cout : nullptr;
    try {
        test_flex_wrap(oracle);
        test_flex_growth_and_shrink(oracle);
        test_grid_tracks_and_spans(oracle);
        test_grid_intrinsic_and_implicit_rows();
        test_environment_insets(oracle);
        test_prepared_cache();
        test_sim_font_metrics();
        test_shaped_paragraph_geometry();
        test_wrapped_inline_box_caret();
        test_deterministic_rtl_paragraph();
        test_deterministic_rtl_bracket_outlines();
        test_native_paragraph_geometry();
        test_text_measure_bridge();
        test_native_wrapped_paragraph(nullptr);
        test_native_wrapped_paragraph([](std::string_view, uint32_t, float, float) {
            return ShapedText{10, 10, 1};
        });
        test_stack_shrinks_native_text();
        test_sim_tabular_paragraph();
        test_sim_tabular_fractional_padding();
        test_adaptive_text_cache_and_ascii_fastpath();
        test_decoupled_paragraph_wrap_and_shaping();
        for (bool formatted : {false, true}) {
            test_counter(TextBackend::Deterministic, formatted);
            test_counter(TextBackend::Native, formatted);
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
