#include "kova/pal/kova_scene_pal.h"
#include "kova/ui/canvas.hpp"

#include "../src/ui/canvas_replay.hpp"

#include <cairo.h>
#include <webp/decode.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <numbers>

using namespace kova::ui;

namespace {

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T read(CanvasFrame& bytes) {
    check(bytes.size() >= sizeof(T), "truncated test frame");
    T result;
    std::memcpy(&result, bytes.data(), sizeof(result));
    bytes = bytes.subspan(sizeof(result));
    return result;
}

void test_recorder() {
    std::array<std::byte, 128> storage;
    std::pmr::monotonic_buffer_resource memory(storage.data(), storage.size(),
                                                std::pmr::null_memory_resource());
    CanvasRecorder recorder(storage.size(), &memory);
    recorder.begin_path();
    recorder.move_to(1.5f, AnimSlot{7});
    recorder.line_to(3, 4);
    recorder.close_path();
    auto frame = recorder.frame();
    check(frame.data() == storage.data(), "recording bypassed the arena");
    check(frame.size() == 32, "path words should only occupy 32 bytes");
    check(read<CanvasOp>(frame).opcode == CanvasOpcode::BeginPath, "begin path opcode");
    const auto move = read<CanvasOp>(frame);
    check(move.opcode == CanvasOpcode::MoveTo && move.operand_count == 2 &&
          move.animated_operands == 2, "move header");
    check(read<float>(frame) == 1.5f && read<uint32_t>(frame) == 7, "literal and slot payload");
    recorder.reset();
    recorder.draw_text("123", 0, 0, {"test", 12, true});
    check(recorder.frame().data() == storage.data(), "reset should reuse frame storage");
    check(recorder.frame().size() == 35, "text bytes should be inline");
}

void test_retained_tape() {
    CanvasRecorder recorder;
    recorder.save();
    recorder.rect(0, 0, 36, 24);
    recorder.clip();
    recorder.translate(AnimSlot{1}, 0);
    recorder.begin_path();
    recorder.rect(0, 0, 12, 12);
    recorder.set_fill_color({1, 0, 0, 1});
    recorder.fill();
    recorder.set_stroke_color({0, 0, 1, 1});
    recorder.stroke();
    recorder.draw_text("A", 0, 23);
    recorder.restore();
    const std::array first_slots{2.0f};
    const std::array next_slots{27.0f};
    auto first = recorder.snapshot_tape(first_slots);
    auto next = recorder.snapshot_tape(next_slots);

    CanvasRaster expected(48, 24), actual(48, 24);
    expected.render(recorder.frame(), next_slots);
    recorder.reset();
    actual.render_tape({next});
    for (int y = 0; y < 24; ++y) {
        for (int x = 0; x < 48; ++x)
            check(actual.pixel_at(x, y) == expected.pixel_at(x, y), "tape differs from live replay");
    }
    check(actual.pixel_at(30, 5) == RgbaPixel{255, 0, 0, 255}, "translated tape fill is missing");
    check(actual.pixel_at(36, 5).a == 0, "canvas tape escaped its clip");

    first.pop_back();
    bool rejected = false;
    try { actual.render_tape({first}); }
    catch (const std::exception&) { rejected = true; }
    check(rejected, "malformed canvas tape must be rejected");
}

void test_paragraph_paint_only() {
    ShapedParagraphCache cache;
    const TextSpan span{{0, 1}, 0, 15, 700};
    constexpr size_t count = 500;
    std::array<std::string, count> texts;
    for (size_t i = 0; i < count; ++i) {
        texts[i] = "A" + std::to_string(i);
    }
    CanvasRecorder recorder;
    const auto frame = [&](CanvasColor ink) {
        for (size_t i = 0; i < texts.size(); ++i) {
            const auto paragraph = cache.shape(texts[i], std::span(&span, 1), {});
            recorder.reset();
            recorder.draw_paragraph_colors(*paragraph, 0, 0, std::span(&ink, 1));
            (void)recorder.snapshot_tape();
        }
    };
    frame({1, 1, 1, 1});
    const auto misses = cache.cache_misses();
    check(misses == count, "paragraphs should shape once");
    for (unsigned step = 1; step <= 4; ++step) {
        const float light = 1 - step / 4.0f;
        frame({light, light, light, 1});
        check(cache.cache_misses() == misses, "ink updates reshaped paragraphs");
    }
}

void test_paragraph_subpixel_translation() {
    ShapedParagraphCache cache(1, TextBackend::Native);
    const TextSpan spans[]{{{0, 5}, 0, 15, 700}, {{5, 8}, 4, 16, 400, true}};
    const auto paragraph = cache.shape("A中 123", spans, {});
    const CanvasColor inks[]{{1, 0, 0, 1}, {0, 0, 1, 1}};
    for (int dpi : {1, 2}) {
        CanvasRaster animated(160, 64), resting(160, 64);
        CanvasRecorder live, still;
        live.scale(static_cast<float>(dpi), static_cast<float>(dpi));
        live.rect(0, 0, 100, 32);
        live.draw_paragraph_colors(*paragraph, AnimSlot{1}, 2, inks);
        check(is_point_in_path(live.frame(), 1, 1, FillRule::NonZero, std::array{0.0f}),
              "paragraph draw replaced the current path");
        for (int step = 0; step < 8; ++step) {
            const float x = 3 + step / 8.0f;
            const std::array slots{x};
            animated.render(live.frame(), slots);
            still.reset();
            still.scale(static_cast<float>(dpi), static_cast<float>(dpi));
            still.translate(x + 2, 2);
            still.draw_paragraph_colors(*paragraph, 0, 0, inks);
            resting.render_tape({still.snapshot_tape()});
            bool red = false, blue = false;
            for (int y = 0; y < 64; ++y) {
                for (int px = 0; px < 160 - 2 * dpi; ++px) {
                    const auto sample = animated.pixel_at(px, y);
                    const auto expected = resting.pixel_at(px + 2 * dpi, y);
                    const auto near = [](uint8_t a, uint8_t b) { return std::abs(int(a) - b) <= 2; };
                    check(near(sample.r, expected.r) && near(sample.g, expected.g) &&
                          near(sample.b, expected.b) && near(sample.a, expected.a),
                          "moving paragraph altered glyph spacing or raster phase");
                    red |= sample.r > 220 && sample.a > 0;
                    blue |= sample.b > 220 && sample.a > 0;
                }
            }
            check(red && blue, "paragraph did not use both span inks");
        }
    }
    check(cache.cache_misses() == 1, "draw commands reshaped the paragraph");
}

void test_paragraph_colors_inside_grapheme() {
    ShapedParagraphCache cache;
    const TextSpan spans[]{
        {{0, 1}, 0, 32},
        {{1, 3}, 0, 32},
    };
    const auto paragraph = cache.shape("e\u0301", spans, {});
    const auto line = paragraph->lines().front();
    check(paragraph->hit_test(1, line.baseline).utf16_offset == 0 &&
          paragraph->hit_test(line.width - 1, line.baseline).utf16_offset == 2,
          "span boundary must not split the grapheme's caret cell");
    check(paragraph->caret_metrics(1, false).rect.x == 0 &&
          paragraph->caret_metrics(1, true).rect.x == line.width,
          "interior UTF-16 offset should snap to a grapheme edge");

    CanvasRecorder recorder;
    const CanvasColor inks[]{{1, 0, 0, 1}, {0, 0, 1, 1}};
    recorder.draw_paragraph_colors(*paragraph, 4, 0, inks);
    CanvasRaster raster(28, 40);
    raster.render(recorder.frame());
    int top_red = 40, top_blue = 40;
    for (int y = 0; y < 40; ++y) {
        for (int x = 0; x < 28; ++x) {
            const auto pixel = raster.pixel_at(x, y);
            if (pixel.a > 128 && pixel.r == 255) top_red = std::min(top_red, y);
            if (pixel.a > 128 && pixel.b == 255) top_blue = std::min(top_blue, y);
        }
    }
    check(top_blue < top_red && top_red < 40, "combining accent and base must use their own span ink");
}

void test_gradient_masks_and_bitmaps() {
    CanvasRecorder image_commands;
    image_commands.rect(0, 0, 2, 4);
    image_commands.set_fill_color({1, 0, 0, 1});
    image_commands.fill();
    CanvasRaster image(2, 4);
    image.render(image_commands.frame());

    const auto png = decode_canvas_bitmap(image.encode(CanvasImageFormat::PNG));
    const auto webp = decode_canvas_bitmap(image.encode(CanvasImageFormat::WebP));
    check(png.get().width == 2 && png.get().height == 4 && png.get().rgba[0] == 255,
          "asynchronous PNG decode lost dimensions or color");
    check(webp.get().rgba == png.get().rgba, "WebP decode differs from PNG");
    const uint8_t invalid[]{1, 2, 3};
    try {
        (void)decode_canvas_bitmap(invalid).get();
        check(false, "invalid bitmap decoded successfully");
    } catch (const std::invalid_argument&) {}

    CanvasRecorder recorder;
    std::promise<CanvasBitmap> pending;
    check(!recorder.draw_bitmap(pending.get_future().share(), 0, 0, 16, 16) && recorder.frame().empty(),
          "pending bitmap must not block or record");
    const ColorStop fade[]{{0, {0, 0, 0, AnimSlot{1}}}, {1, {0, 0, 0, 1}}};
    const ColorStop half[]{{0, {0, 0, 0, 0.5f}}, {1, {0, 0, 0, 0.5f}}};
    recorder.rect(0, 0, 16, 16);
    recorder.clip();
    recorder.push_linear_gradient_mask(0, 0, 0, 16, fade);
    check(recorder.draw_bitmap(png, 0, 0, 16, 16), "ready bitmap was not recorded");
    recorder.push_linear_gradient_mask(0, 0, 16, 0, half);
    recorder.set_fill_color({0, 0, 1, 1});
    recorder.begin_path();
    recorder.rect(8, 0, 8, 16);
    recorder.fill();
    recorder.fill();
    recorder.pop_mask();
    recorder.pop_mask();
    const std::array first{0.0f}, second{1.0f};
    CanvasRaster actual(20, 16), expected(20, 16);
    actual.render_tape({recorder.snapshot_tape(first)});
    const auto left = actual.pixel_at(3, 7), right = actual.pixel_at(12, 7);
    check(left.r == 255 && left.a > 110 && left.a < 130, "bitmap gradient alpha");
    check(right.r > 115 && right.b > 115 && std::abs(int(left.a) - right.a) <= 1,
          "nested mask must attenuate the composited group once");
    check(actual.pixel_at(17, 7).a == 0, "mask escaped inherited clip");

    const auto damage = compute_damage_rects(recorder.frame(), first, second, {0, 0, 20, 16});
    check(!damage.empty(), "animated mask stop must dirty the group");
    actual.redraw(recorder.frame(), second, damage);
    expected.render_tape({recorder.snapshot_tape(second)});
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 20; ++x)
            check(actual.pixel_at(x, y) == expected.pixel_at(x, y), "mask damage missed changed pixels");
    }
}

void test_singular_gradient_mask() {
    CanvasRecorder recorder;
    const ColorStop transparent[]{{0, {0, 0, 0, 0}}, {1, {0, 0, 0, 0}}};
    recorder.rect(1, 1, 6, 6);
    recorder.scale(0, 1);
    recorder.push_linear_gradient_mask(0, 0, 0, 8, transparent);
    recorder.set_fill_color({1, 0, 0, 1});
    recorder.fill();
    recorder.pop_mask();

    CanvasRaster raster(8, 8);
    raster.render(recorder.frame());
    check(raster.pixel_at(4, 4).a == 0, "singular mask leaked a retained path fill");

    recorder.set_fill_color({0, 0, 1, 1});
    recorder.fill();
    raster.render(recorder.frame());
    const auto pixel = raster.pixel_at(4, 4);
    check(pixel.b == 255 && pixel.a == 255, "singular mask pop lost the current path");
}

void test_canvas_html(std::ostream* browser) {
    (void)browser;
    CanvasRecorder recorder;
    recorder.save();
    recorder.rect(0, 0, 36, 24);
    recorder.clip();
    recorder.translate(AnimSlot{1}, 0);
    recorder.begin_path();
    recorder.rect(0, 0, 12, 12);
    recorder.set_fill_color({1, 0, 0, 1});
    recorder.fill();
    recorder.restore();
    recorder.begin_path();
    recorder.append_path(Path2D::from_svg("M38 4 A4 4 0 0 1 46 4 L46 10 L38 10 Z"));
    const std::array stops{ColorStop{0, {0, 1, 0, 1}}, ColorStop{1, {0, 0, 1, 1}}};
    recorder.set_linear_gradient(CanvasPaint::Fill, 38, 0, 46, 0, stops);
    recorder.fill();
    recorder.set_fill_color({0, 0, 0, 1});
    recorder.draw_text("界1👩‍💻</script>", 0, 23, {"sans-serif", 9, true});
    recorder.save();
    recorder.translate(26, 16);
    recorder.begin_path();
    recorder.move_to(20, 0);
    recorder.save();
    recorder.scale(0, 0);
    recorder.move_to(0, 0);
    recorder.restore();
    const auto ellipse_offset = recorder.frame().size();
    recorder.append_path(Path2D::from_svg("M20 0 A10 5 0 0 1 0 0"));
    recorder.set_stroke_color({1, 0, 1, 1});
    recorder.set_stroke_width(2);
    recorder.stroke();
    recorder.restore();
    const auto snapshot = [&](float translate) {
        auto tape = recorder.snapshot_tape(std::array{translate});
        // Drop the SVG MoveTo so the ellipse uses the cursor that survived Restore.
        const auto move = tape.begin() + ellipse_offset;
        tape.erase(move, move + sizeof(CanvasOp) + 2 * sizeof(float));
        return tape;
    };
    const auto first = snapshot(2.0f);
    CanvasRaster native(48, 24);
    native.render_tape({first});
    check(native.pixel_at(36, 21) == RgbaPixel{255, 0, 255, 255},
          "native replay lost the ellipse after restoring a singular transform");
}

void test_svg() {
    const auto path = Path2D::from_svg("M+1 .5l2-3 4,5 h2v1 q2 4 4 2t4 0 c1 2 3 4 5 6s3 4 5 6 a5 6 30 0120 10z");
    CanvasRecorder recorder;
    recorder.append_path(path);
    auto frame = recorder.frame();
    for (auto expected : {CanvasOpcode::MoveTo, CanvasOpcode::LineTo, CanvasOpcode::LineTo,
                          CanvasOpcode::LineTo, CanvasOpcode::LineTo, CanvasOpcode::QuadTo,
                          CanvasOpcode::QuadTo, CanvasOpcode::CubicTo, CanvasOpcode::CubicTo,
                          CanvasOpcode::EllipseTo, CanvasOpcode::ClosePath}) {
        const auto op = read<CanvasOp>(frame);
        check(op.opcode == expected, "unexpected normalized SVG command");
        frame = frame.subspan(op.operand_count * sizeof(float));
    }
    check(frame.empty(), "unexpected trailing path commands");
    for (auto invalid : {"L0 0", "M,0 0", "M0 0,", "M1e 2", "M0 0 A1 1 0 2 1 1 2", "M0 0z 1 2", "M+-1 0"}) {
        bool rejected = false;
        try { (void)Path2D::from_svg(invalid); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "malformed SVG accepted");
    }
}

void test_svg_arc_preserves_unrounded_start() {
    CanvasRecorder canvas;
    canvas.append_path(Path2D::from_svg("M0.101 10a10 10 0 0 1 0.0025 0"));
    const auto context = canvas_detail::make_context(nullptr);
    check(canvas_detail::replay(context.get(), canvas.frame(), {}), "SVG arc replay");
    const canvas_detail::Path path(cairo_copy_path(context.get()), cairo_path_destroy);
    canvas_detail::check_status(path->status);
    size_t segments = 0;
    for (size_t i = 0; i < path->num_data; i += path->data[i].header.length) {
        const auto type = path->data[i].header.type;
        if (type != CAIRO_PATH_MOVE_TO && type != CAIRO_PATH_CLOSE_PATH) ++segments;
    }
    check(segments > 0, "SVG arc rounded its start into the endpoint and disappeared");
}

void test_svg_arc_coincident_endpoints_under_transform() {
    CanvasRecorder canvas;
    canvas.rotate(std::numbers::pi_v<float> / 6);
    canvas.translate(3.7f, 1.3f);
    canvas.append_path(Path2D::from_svg("M10 10 A5 5 0 1 0 10 10"));
    const auto context = canvas_detail::make_context(nullptr);
    check(canvas_detail::replay(context.get(), canvas.frame(), {}), "transformed SVG arc replay");
    const canvas_detail::Path path(cairo_copy_path(context.get()), cairo_path_destroy);
    canvas_detail::check_status(path->status);
    for (size_t i = 0; i < path->num_data; i += path->data[i].header.length) {
        const auto type = path->data[i].header.type;
        check(type == CAIRO_PATH_MOVE_TO, "coincident SVG arc became a full ellipse under a transform");
    }
}

void test_hit_testing() {
    CanvasRecorder canvas;
    canvas.append_path(Path2D::from_svg("M0 0 H20 V20 H0z M5 5 H15 V15 H5z"));
    canvas.fill(FillRule::EvenOdd);
    check(is_point_in_path(canvas.frame(), 10, 10), "nonzero winding should fill nested paths");
    check(!is_point_in_path(canvas.frame(), 10, 10, FillRule::EvenOdd), "even-odd hole");
    check(is_point_in_path(canvas.frame(), 2, 10, FillRule::EvenOdd), "even-odd exterior ring");
    check(!is_point_in_path(canvas.frame(), 21, 10), "outside fill");

    canvas.begin_path();
    canvas.append_path(Path2D::from_svg("M0 0 H20 V20 H0z M5 5 V15 H15 V5z"));
    check(!is_point_in_path(canvas.frame(), 10, 10), "opposite windings cancel");
    canvas.begin_path();
    canvas.move_to(0, 0);
    canvas.line_to(10, 0);
    canvas.line_to(0, 10);
    check(is_point_in_path(canvas.frame(), 4, 4), "fill implicitly closes open triangle");
    check(!is_point_in_path(canvas.frame(), 6, 6), "hit test must reject the triangle bounding box");
    canvas.set_stroke_width(2);
    canvas.stroke();
    check(is_point_in_stroke(canvas.frame(), 5, .9f), "inside stroke");
    check(!is_point_in_stroke(canvas.frame(), 5, 1.1f), "outside stroke");
    check(!is_point_in_stroke(canvas.frame(), 0, 5), "stroke leaves the subpath open");

    canvas.reset();
    canvas.save();
    canvas.translate(30, 10);
    canvas.scale(2, 1);
    canvas.append_path(Path2D::from_svg("M0 0\fa-10 10 360 0 1 20 0 a10 -10 -360 0 1 -20 0z"));
    canvas.restore();
    check(is_point_in_path(canvas.frame(), 50, 19), "scaled SVG arcs");
    check(!is_point_in_path(canvas.frame(), 32, 19), "outside ellipse inside its bounds");
    check(!is_point_in_path(canvas.frame(), 9, 9), "restore leaves transformed geometry in place");

    canvas.reset();
    canvas.move_to(0, 0);
    canvas.arc_to(10, 0, 10, 10, 5);
    canvas.line_to(10, 10);
    canvas.set_stroke_width(1);
    check(is_point_in_stroke(canvas.frame(), 8.5355f, 1.4645f), "tangent arc midpoint");
    check(!is_point_in_stroke(canvas.frame(), 10, 0), "arc removes the sharp corner");
    canvas.reset();
    canvas.rounded_rect(0, 0, 10, 10, 4);
    check(is_point_in_path(canvas.frame(), 5, 1), "rounded rectangle top");
    check(!is_point_in_path(canvas.frame(), .1f, .1f), "rounded rectangle corner");
}

void test_close_path_under_singular_transform() {
    CanvasRecorder canvas;
    canvas.move_to(0, 0);
    canvas.line_to(10, 0);
    canvas.line_to(10, 10);
    canvas.save();
    canvas.scale(0, 1);
    canvas.close_path();
    canvas.restore();
    canvas.set_stroke_width(1);
    check(is_point_in_stroke(canvas.frame(), 5, 5),
          "close_path was skipped under a singular transform");
}

void test_animation_and_damage() {
    AnimSlots slots;
    const auto x = slots.create(2);
    const auto red = slots.create(1);
    CanvasRecorder canvas;
    canvas.save();
    canvas.translate(x, 0);
    canvas.rect(0, 2, 4, 4);
    canvas.fill();
    canvas.restore();
    canvas.begin_path();
    canvas.rect(0, 20, 4, 4);
    canvas.fill();
    canvas.begin_path();
    canvas.rect(0, 30, 4, 4);
    canvas.set_fill_color({red, 0, 0});
    canvas.fill();

    const auto before = slots.snapshot();
    const std::vector bytes(canvas.frame().begin(), canvas.frame().end());
    slots.set(x, 30);
    slots.set(red, 0);
    const auto after = slots.snapshot();
    check(std::ranges::equal(bytes, canvas.frame()), "slot changes must leave the op stream unchanged");
    const auto damage = compute_damage_rects(canvas.frame(), before, after, {0, 0, 32, 40});
    check(damage.size() == 3, "only the moved and recolored draws should be invalidated");
    for (auto rect : {Rect{1, 1, 6, 6}, Rect{29, 1, 3, 6}, Rect{0, 29, 5, 6}})
        check(std::ranges::find(damage, rect) != damage.end(), "missing old/new damage or viewport clip");
    check(compute_damage_rects(canvas.frame(), after, after, {0, 0, 32, 40}).empty(), "unchanged slots");

    const auto width = slots.create(2);
    canvas.reset();
    canvas.move_to(0, 10);
    canvas.line_to(20, 10);
    canvas.set_stroke_width(width);
    canvas.stroke();
    const auto thin = slots.snapshot();
    slots.set(width, 6);
    const auto thick = slots.snapshot();
    check(!is_point_in_stroke(canvas.frame(), 10, 12, thin), "thin stroke miss");
    check(is_point_in_stroke(canvas.frame(), 10, 12, thick), "animated stroke hit");
}

void test_measure_text() {
    const CanvasFont font{"sans-serif", 24, true};
    const auto narrow = measure_text("1111", font);
    const auto wide = measure_text("8888", font);
    const auto empty = measure_text("", font);
    check(narrow.width > 0 && narrow.ascent > 0 && narrow.descent >= 0, "text metrics");
    check(std::abs(narrow.width - wide.width) < .02f, "tabular digits have equal widths");
    check(empty.width == 0, "empty text width");
    check(measure_text("office", {"sans-serif", 36}).width >
          measure_text("office", {"sans-serif", 12}).width, "font size affects measured width");
    check(measure_text("中文", font).width > 0, "UTF-8 glyphs measure");
}

void test_raster() {
    CanvasRecorder canvas;
    const std::array stops{ColorStop{0, {1, 0, 0}}, ColorStop{1, {0, 0, 1}}};
    canvas.save();
    canvas.rect(0, 0, 10, 6);
    canvas.clip();
    canvas.begin_path();
    canvas.rect(0, 0, 20, 6);
    canvas.set_linear_gradient(CanvasPaint::Fill, 0, 0, 10, 0, stops);
    canvas.fill();
    canvas.restore();
    canvas.begin_path();
    canvas.rounded_rect(0, 9, 12, 10, 1);
    canvas.set_radial_gradient(CanvasPaint::Fill, 6, 14, 0, 6, 14, 5, stops);
    canvas.fill();
    canvas.begin_path();
    canvas.rect(22, 4, 3, 3);
    canvas.set_shadow({0, 0, 1}, 5, 0, 1);
    canvas.set_fill_color({0, 1, 0});
    canvas.fill();
    canvas.set_shadow({0, 0, 0, 0}, 0, 0, 0);
    canvas.set_fill_color({1, 1, 1});
    canvas.draw_text("111", 15, 25, {"sans-serif", 12, true});
    CanvasRaster raster(40, 28);
    raster.render(canvas.frame());
    const auto first = raster.pixel_at(0, 3);
    const auto last = raster.pixel_at(9, 3);
    check(first.r > first.b && last.b > last.r, "linear gradient endpoints");
    check(raster.pixel_at(10, 3).a == 0, "clip constrains gradient");
    check(raster.pixel_at(6, 14).r > raster.pixel_at(6, 14).b &&
          raster.pixel_at(1, 14).b > raster.pixel_at(1, 14).r, "radial gradient");
    check(raster.pixel_at(22, 5) == RgbaPixel{0, 255, 0, 255}, "shadow does not obscure its source");
    check(raster.pixel_at(28, 5) == RgbaPixel{0, 0, 255, 255}, "shadow is offset from its source");
    const auto blur = raster.pixel_at(26, 5);
    check(blur.b == 255 && blur.a > 0 && blur.a < 255, "shadow blur feather");
    bool saw_text = false;
    for (int y = 16; y < 26; ++y)
        for (int x = 16; x < 39; ++x)
            saw_text |= raster.pixel_at(x, y).a > 0;
    check(saw_text, "recorded text painted glyphs");
}

void test_partial_repaint() {
    AnimSlots slots;
    const auto x = slots.create(4);
    CanvasRecorder canvas;
    canvas.rect(0, 0, 38, 3);
    canvas.set_fill_color({1, 0, 0});
    canvas.fill();
    canvas.begin_path();
    canvas.rect(x, 5, 3, 3);
    canvas.set_fill_color({0, 1, 0, .6f});
    canvas.set_shadow({0, 0, 1}, 0, 3, 2);
    canvas.fill();
    const auto before = slots.snapshot();
    CanvasRaster partial(40, 15);
    partial.render(canvas.frame(), before);
    slots.set(x, 18);
    const auto after = slots.snapshot();
    const auto damage = compute_damage_rects(canvas.frame(), before, after, {0, 0, 40, 15});
    partial.redraw(canvas.frame(), after, damage);
    CanvasRaster full(40, 15);
    full.render(canvas.frame(), after);
    for (int y = 0; y < 15; ++y)
        for (int col = 0; col < 40; ++col)
            check(partial.pixel_at(col, y) == full.pixel_at(col, y), "partial repaint differs from full output");
}

void test_export() {
    CanvasExportRequest png, webp;
    {
        OffscreenCanvas canvas(12, 8);
        auto& ctx = canvas.context();
        auto& slots = canvas.animations();
        const auto green = slots.create(1);
        ctx.rect(11, 7, 1, 1);
        ctx.set_fill_color({0, green, 1, .5f});
        ctx.fill();
        check(canvas.probe_far_corner({0, 255, 255, 128}), "probe rendered far corner");
        check(!canvas.probe_far_corner({0, 0, 0, 0}), "probe detects mismatched corner");
        png = canvas.export_image(CanvasImageFormat::PNG);
        slots.set(green, 0);
        webp = canvas.export_image(CanvasImageFormat::WebP);
        ctx.reset();
    }
    OffscreenCanvas replacement(1, 1);
    auto fresh = replacement.export_image(CanvasImageFormat::PNG);
    check(png.id != 0 && png.id < webp.id && webp.id < fresh.id, "export IDs survive canvas replacement");
    check(fresh.result.get().id == fresh.id, "replacement request ID");
    const auto p = png.result.get();
    const auto w = webp.result.get();
    check(p.id == png.id && w.id == webp.id, "each export result must carry its own ID");
    constexpr uint8_t signature[]{137, 80, 78, 71, 13, 10, 26, 10};
    check(p.bytes.size() > sizeof(signature) &&
          std::ranges::equal(signature, std::span(p.bytes).first(sizeof(signature))), "PNG signature");
    check(w.bytes.size() >= 16 && std::memcmp(w.bytes.data(), "RIFF", 4) == 0 &&
          std::memcmp(w.bytes.data() + 8, "WEBPVP8L", 8) == 0, "lossless WebP RIFF signature");

    std::span<const uint8_t> input = p.bytes;
    const auto read_png = [](void* data, unsigned char* out, unsigned int count) {
        auto& remaining = *static_cast<std::span<const uint8_t>*>(data);
        if (count > remaining.size()) return CAIRO_STATUS_READ_ERROR;
        std::memcpy(out, remaining.data(), count);
        remaining = remaining.subspan(count);
        return CAIRO_STATUS_SUCCESS;
    };
    const std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> decoded_png(
        cairo_image_surface_create_from_png_stream(read_png, &input), cairo_surface_destroy);
    auto* decoded = decoded_png.get();
    check(cairo_surface_status(decoded) == CAIRO_STATUS_SUCCESS &&
          cairo_image_surface_get_width(decoded) == 12 && cairo_image_surface_get_height(decoded) == 8 &&
          cairo_image_surface_get_format(decoded) == CAIRO_FORMAT_ARGB32, "decode exported PNG with alpha");
    cairo_surface_flush(decoded);
    const auto* data = cairo_image_surface_get_data(decoded);
    const auto stride = cairo_image_surface_get_stride(decoded);
    const auto decoded_rgba = [&](int x, int y) {
        uint32_t pixel;
        std::memcpy(&pixel, data + y * stride + x * 4, sizeof(pixel));
        const unsigned alpha = pixel >> 24;
        if (alpha == 0) return RgbaPixel{};
        return RgbaPixel{static_cast<uint8_t>(((pixel >> 16) & 255) * 255 / alpha),
                         static_cast<uint8_t>(((pixel >> 8) & 255) * 255 / alpha),
                         static_cast<uint8_t>((pixel & 255) * 255 / alpha),
                         static_cast<uint8_t>(alpha)};
    };
    check(decoded_rgba(0, 0) == RgbaPixel{} && decoded_rgba(11, 7) == RgbaPixel{0, 255, 255, 128},
          "decoded PNG RGBA pixels");

    int width = 0, height = 0;
    const std::unique_ptr<uint8_t, decltype(&WebPFree)> decoded_webp(
        WebPDecodeRGBA(w.bytes.data(), w.bytes.size(), &width, &height), WebPFree);
    check(decoded_webp && width == 12 && height == 8, "decode exported WebP");
    const auto* corner = decoded_webp.get() + (width * height - 1) * 4;
    check(std::ranges::equal(std::array<uint8_t, 4>{0, 0, 255, 128}, std::span(corner, 4)) &&
          std::ranges::equal(std::array<uint8_t, 4>{}, std::span(decoded_webp.get(), 4)),
          "decoded WebP snapshots the later slot value");
}

void test_analytical_damage_and_bitmap_fastpath() {
    AnimSlots slots;
    const auto anim_x = slots.create(12.0f);
    const auto anim_alpha = slots.create(0.8f);

    CanvasRecorder scene;
    // 1,000 static rounded/rect cards + 2 animated elements
    for (int i = 0; i < 1000; ++i) {
        scene.begin_path();
        const float px = static_cast<float>((i % 40) * 12);
        const float py = static_cast<float>((i / 40) * 12);
        scene.rounded_rect(px, py, 10, 10, 2);
        scene.set_fill_color({0.2f, 0.3f, 0.4f, 1.0f});
        scene.fill();
    }
    scene.save();
    scene.begin_path();
    scene.rect(0, 0, 256, 256);
    scene.clip();
    scene.begin_path();
    scene.rounded_rect(anim_x, 24, 20, 16, 4);
    scene.set_shadow({0, 0, 0, 0.5f}, 2, 3, 2);
    scene.set_fill_color({0.9f, 0.2f, 0.1f, anim_alpha});
    scene.fill();
    scene.restore();

    const auto before = slots.snapshot();
    slots.set(anim_x, 96.0f);
    slots.set(anim_alpha, 1.0f);
    const auto after = slots.snapshot();

    // Verify pixel-exact partial repaint equivalence on a 256x128 raster.
    CanvasRaster partial(256, 128), full(256, 128);
    partial.render(scene.frame(), before);
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Rect> damage;
    constexpr int kDamageIters = 500;
    for (int i = 0; i < kDamageIters; ++i) {
        damage = compute_damage_rects(scene.frame(), before, after, {0, 0, 256, 128});
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double damage_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / kDamageIters;
    check(damage.size() == 2, "analytical damage must isolate old and new animated bounds");
    partial.redraw(scene.frame(), after, damage);
    full.render(scene.frame(), after);
    for (int y = 0; y < 128; ++y) {
        for (int x = 0; x < 256; ++x) {
            check(partial.pixel_at(x, y) == full.pixel_at(x, y),
                  "analytical damage partial redraw pixel mismatch");
        }
    }
    // Compare against 2-pass Cairo recording surface baseline on equivalent 1k-card scene.
    CanvasRecorder cairo_scene;
    cairo_scene.begin_path();
    cairo_scene.move_to(0, 0);
    cairo_scene.line_to(0, 0);
    for (int i = 0; i < 1000; ++i) {
        cairo_scene.begin_path();
        cairo_scene.rounded_rect(static_cast<float>((i % 40) * 12), static_cast<float>((i / 40) * 12), 10, 10, 2);
        cairo_scene.set_fill_color({0.2f, 0.3f, 0.4f, 1.0f});
        cairo_scene.fill();
    }
    cairo_scene.begin_path();
    cairo_scene.rounded_rect(anim_x, 24, 20, 16, 4);
    cairo_scene.set_fill_color({0.9f, 0.2f, 0.1f, anim_alpha});
    cairo_scene.fill();
    const auto tc0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 50; ++i) {
        (void)compute_damage_rects(cairo_scene.frame(), before, after, {0, 0, 256, 128});
    }
    const auto tc1 = std::chrono::steady_clock::now();
    const double cairo_us = std::chrono::duration<double, std::micro>(tc1 - tc0).count() / 50.0;
    std::cout << "1k-card Canvas compute_damage_rects: Cairo 2-pass " << cairo_us
              << " us -> Analytical 1-pass " << damage_us << " us (" << (cairo_us / damage_us) << "x)\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--browser-canvas") {
            test_canvas_html(&std::cout);
            return 0;
        }
        check(argc == 1, "expected --browser-canvas or no arguments");
        test_recorder();
        test_retained_tape();
        test_paragraph_paint_only();
        test_paragraph_subpixel_translation();
        test_paragraph_colors_inside_grapheme();
        test_gradient_masks_and_bitmaps();
        test_singular_gradient_mask();
        test_canvas_html(nullptr);
        test_svg();
        test_svg_arc_preserves_unrounded_start();
        test_svg_arc_coincident_endpoints_under_transform();
        test_hit_testing();
        test_close_path_under_singular_transform();
        test_animation_and_damage();
        test_measure_text();
        test_raster();
        test_partial_repaint();
        test_export();
        test_analytical_damage_and_bitmap_fastpath();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
