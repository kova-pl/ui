#include "kova/ui/canvas.hpp"
#include "kova/ui/layout_pipeline.hpp"
#include "kova/view_backend/html_emitter.hpp"
#include "kova/view_backend/kview_verifier.hpp"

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
    LayoutPipeline layout({48, 24});
    const auto root = layout.create_node(kNoNode, {});
    NodeSpec spec;
    spec.primitive = PrimitiveKind::Canvas;
    spec.style.width = 48;
    spec.style.height = 24;
    const auto node = layout.create_node(root, spec);
    (void)layout.commit();
    check((layout.node(node).boundary_flags & kova::view_backend::BOUNDARY_REPAINT_LAYER) != 0, "canvas owns a paint layer");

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
    // The next opcode can start at an unaligned byte after the two strings.
    recorder.restore();
    const std::array first_slots{2.0f};
    const std::array next_slots{27.0f};
    auto first = recorder.snapshot_tape(first_slots);
    auto next = recorder.snapshot_tape(next_slots);

    CanvasRaster expected(48, 24), actual(48, 24);
    expected.render(recorder.frame(), next_slots);
    recorder.reset();
    layout.set_canvas_tape(node, {first});
    (void)layout.commit();
    layout.set_canvas_tape(node, {next});
    std::ranges::fill(next, std::byte{});
    const auto repaint = layout.commit();
    check(layout.trace().relayout_nodes == 0 && !layout.visited_in_last_layout(root),
          "canvas update leaves parent layout untouched");
    check(layout.trace().repaint_layers == 1 && repaint.size() == 1 &&
          repaint.op(0).opcode == KOVA_MOUNT_SET_PAINT && repaint.op(0).node_id == node,
          "canvas update repaints only its own layer");
    actual.render_tape(layout.canvas_tape(node));
    for (int y = 0; y < 24; ++y) {
        for (int x = 0; x < 48; ++x)
            check(actual.pixel_at(x, y) == expected.pixel_at(x, y), "tape differs from live replay");
    }
    check(actual.pixel_at(30, 5) == RgbaPixel{255, 0, 0, 255}, "translated tape fill is missing");
    check(actual.pixel_at(36, 5).a == 0, "canvas tape escaped its clip");

    first.pop_back();
    bool rejected = false;
    try { layout.set_canvas_tape(node, {first}); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected && layout.commit().size() == 0, "malformed update disturbed the retained layer");
    layout.set_canvas_tape(node, layout.canvas_tape(node));
    check(layout.commit().size() == 0, "an identical canvas tape should not repaint");
}

void test_paragraph_paint_only() {
    ShapedParagraphCache cache;
    LayoutPipeline layout({32, 32});
    const auto root = layout.create_node(kNoNode, {});
    NodeSpec spec;
    spec.primitive = PrimitiveKind::Canvas;
    spec.style.width = 32;
    spec.style.height = 32;
    const TextSpan span{{0, 1}, 0, 15, 700};
    constexpr size_t count = 500;
    std::array<NodeId, count> nodes;
    std::array<std::string, count> texts;
    for (size_t i = 0; i < count; ++i) {
        nodes[i] = layout.create_node(root, spec);
        texts[i] = "A" + std::to_string(i);
    }
    (void)layout.commit();
    CanvasRecorder recorder;
    const auto frame = [&](CanvasColor ink) {
        for (size_t i = 0; i < nodes.size(); ++i) {
            const auto paragraph = cache.shape(texts[i], std::span(&span, 1), {});
            recorder.reset();
            recorder.draw_paragraph_colors(*paragraph, 0, 0, std::span(&ink, 1));
            layout.set_canvas_tape(nodes[i], {recorder.snapshot_tape()});
        }
        (void)layout.commit();
    };
    frame({1, 1, 1, 1});
    const auto misses = cache.cache_misses();
    check(misses == count, "paragraphs should shape once");
    for (unsigned step = 1; step <= 4; ++step) {
        const float light = 1 - step / 4.0f;
        frame({light, light, light, 1});
        check(cache.cache_misses() == misses, "ink updates reshaped paragraphs");
        check(layout.trace().relayout_nodes == 0 && layout.trace().repaint_layers == count,
              "ink updates did not remain paint-only");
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
    using namespace kova::view_backend;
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
    const auto next = snapshot(27.0f);
    CanvasRaster native(48, 24);
    native.render_tape({first});
    check(native.pixel_at(36, 21) == RgbaPixel{255, 0, 255, 255},
          "native replay lost the ellipse after restoring a singular transform");

    ViewNode root;
    root.structural_slot_id = 1;
    root.children.push_back({.kind = ChildKind::Node, .index = 1});
    ViewNode canvas;
    canvas.structural_slot_id = 2;
    canvas.primitive = PrimitiveKind::Canvas;
    canvas.dirty_tier = DirtyTier::DIRTY_PAINT;
    canvas.boundary_flags = BOUNDARY_REPAINT_LAYER;
    canvas.props = {{PropertyId::Width, DirtyTier::DIRTY_LAYOUT, {CodecId::F32, std::bit_cast<uint32_t>(48.0f)}},
                    {PropertyId::Height, DirtyTier::DIRTY_LAYOUT, {CodecId::F32, std::bit_cast<uint32_t>(24.0f)}}};
    ViewHirUnit hir;
    hir.target_abi_id = target_abi_id(8);
    hir.state_layout_fingerprint = compute_state_layout_fingerprint(hir.target_abi_id, {});
    hir.templates = {{0, {root, canvas}}};

    const std::array records{KviewCanvasTape{0, 2, first}};
    const auto wire = encode_kview_module(hir, {.canvas_tapes = records});
    ViewHostRegistry registry;
    registry.target_abi_id = hir.target_abi_id;
    registry.state_layout_fingerprint = hir.state_layout_fingerprint;
    const auto verified = verify_kview_module(wire, registry, false);
    check(bool(verified), "Canvas fixture failed wire verification");
    KviewCanvasTapeReader reader(*verified.module->section(SectionTag::CTAP));
    const std::array decoded{reader.next()};
    const auto view = compile_view_hir_to_ssr(hir, {.canvas_tapes = decoded});
    const auto assets = render_ssg(view);
    check(assets && assets->css.find("contain:size paint") != std::string::npos,
          "HTML Canvas2D needs a contained paint layer");
    const auto payload = encode_ssr_canvas_tape({first});
    const auto marker = "data-kova-canvas-tape=\"" + payload + '"';
    check(assets->html.find(marker) != std::string::npos &&
          assets->html.find("getContext('2d')") != std::string::npos &&
          assets->html.find("data-kova-wgsl") == std::string::npos, "SSR Canvas2D payload or replay is missing");
    check(assets->html.find("</script>") == assets->html.rfind("</script>"),
          "canvas text escaped its binary attribute");
    const auto plain = render_ssg(compile_view_hir_to_ssr(hir));
    check(plain && plain->html.find("data-kova-canvas-tape") == std::string::npos &&
          plain->html.find("<script") == std::string::npos, "plain Canvas picked up a replay script");
    std::vector<char> storage(assets->html.size());
    SsrBuffer output(storage);
    check(render_ssr_stream(view, {}, output) == SsrRenderResult::Ok && output.written() == assets->html,
          "streamed Canvas2D output differs from SSG");

    auto rejects = [&](KviewCanvasTape entry, const char* message) {
        try {
            (void)compile_view_hir_to_ssr(hir, {.canvas_tapes = std::span(&entry, 1)});
        } catch (const std::runtime_error&) {
            return;
        }
        check(false, message);
    };
    rejects({0, 1, first}, "SSR CanvasTape attached to a non-Canvas node");
    rejects({0, 3, first}, "SSR CanvasTape attached to an unknown slot");
    rejects({0, 2, std::span(first).first(first.size() - 1)}, "SSR accepted a truncated tape");
    hir.templates[0].nodes[1].boundary_flags = 0;
    rejects(decoded.front(), "SSR CanvasTape attached without a paint boundary");
    check(encode_ssr_canvas_tape({}).empty(), "an empty tape should clear the frame");
    if (!browser) return;

    ShapedParagraphCache paragraphs(1, TextBackend::Native);
    const TextSpan prose_spans[]{{{0, 1}, 0, 11, 700}, {{1, 4}, 4, 11, 400, true}};
    const InlineBoxSpec strut{1, 4, 8, 2};
    const auto paragraph = paragraphs.shape("A中", prose_spans, std::span(&strut, 1));
    const auto box = paragraph->inline_box_rect(0);
    const auto selected = paragraph->selection_rects(0, 2);
    CanvasRecorder prose;
    const CanvasColor inks[]{{1, 0, 0, 1}, {0, 0, 1, 1}};
    prose.draw_paragraph_colors(*paragraph, 1.125f, 0, inks);
    ShapedParagraphCache sim;
    const InlineBoxSpec wrapped_strut{1, 8, 9, 2};
    const TextSpan wrapped_spans[]{{{0, 1}, 0, 20}};
    const auto wrapped = sim.shape("Aא", wrapped_spans, std::span(&wrapped_strut, 1), 15);
    prose.draw_paragraph_colors(*wrapped, 48, 0, std::span(inks).first(1));
    const ColorStop fade[]{{0, {0, 0, 0, 0}}, {1, {0, 0, 0, 1}}};
    const ColorStop half[]{{0, {0, 0, 0, 0.5f}}, {1, {0, 0, 0, 0.5f}}};
    std::promise<CanvasBitmap> decoded_image;
    decoded_image.set_value({1, 1, {0, 255, 0, 255}});
    prose.begin_path();
    prose.rect(0, 12, 24, 12);
    prose.clip();
    prose.push_linear_gradient_mask(0, 12, 0, 24, fade);
    check(prose.draw_bitmap(decoded_image.get_future().share(), 0, 12, 24, 12), "ready browser bitmap");
    prose.push_linear_gradient_mask(0, 12, 0, 24, half);
    prose.set_fill_color({0, 0, 1, 1});
    prose.begin_path();
    prose.rect(12, 12, 12, 12);
    prose.fill();
    prose.fill();
    prose.pop_mask();
    prose.pop_mask();
    // The path recorded inside a mask also survives when the parent resumes.
    prose.save();
    prose.set_stroke_color({1, 0, 0, 1});
    prose.stroke();
    prose.restore();
    const auto prose_tape = prose.snapshot_tape();

    *browser << "<!doctype html><meta charset=utf-8><style>" << assets->css << "</style>"
             << assets->html << "<script>const nextTape = '" << encode_ssr_canvas_tape({next}) << "';"
             << "const proseTape = '" << encode_ssr_canvas_tape({prose_tape}) << "';"
             << "const expectedBoxX = " << box.x << ", expectedSelectionCount = " << selected.size() << ";"
             << R"JS(
const frame = () => new Promise(requestAnimationFrame);
const assert = (test, message) => { if (!test) throw new Error(message); };
const canvas = document.querySelector('canvas');
const ctx = canvas.getContext('2d', {willReadFrequently: true});
const parent = canvas.parentElement;
const attribute = 'data-kova-canvas-tape';
const width = canvas.getBoundingClientRect().width;
const height = canvas.getBoundingClientRect().height;
const geometry = () => JSON.stringify([parent.getBoundingClientRect(), canvas.getBoundingClientRect()]);
const pixel = (x, y) => [...ctx.getImageData(Math.floor(x * canvas.width / width),
                                          Math.floor(y * canvas.height / height), 1, 1).data].join(',');
const mutations = [];
new MutationObserver(records => mutations.push(...records)).observe(parent, {attributes: true, subtree: true});
(async () => {
    const result = document.body.appendChild(document.createElement('pre'));
    result.id = 'canvas-test';
    try {
        const before = geometry();
        await frame(); await frame(); await frame();
        assert(geometry() === before, 'initial backing resize changed extent');
        assert(width === 48 && height === 24, 'incorrect CSS canvas extent');
        assert(pixel(5, 5) === '255,0,0,255', 'initial frame did not paint');
        assert(pixel(40, 5) !== '0,0,0,0', 'ellipse path and gradient did not paint');
        const [red, green, blue, alpha] = pixel(36, 21).split(',').map(Number);
        assert(red > 200 && green < 50 && blue > 200 && alpha > 200,
               'ellipse lost after restoring a singular transform');
        let textPixels = 0;
        for (let y = 13; y < 24; ++y)
            for (let x = 0; x < 24; ++x)
                if (pixel(x, y) !== '0,0,0,0') ++textPixels;
        assert(textPixels > 0, 'text run did not paint');
        mutations.length = 0;
        canvas.setAttribute(attribute, nextTape);
        await frame(); await frame();
        assert(pixel(5, 5) === '0,0,0,0', 'old frame pixels survived');
        assert(pixel(30, 5) === '255,0,0,255', 'translated frame pixels missing');
        assert(pixel(37, 5) === '0,0,0,0', 'clip was ignored');
        assert(geometry() === before, 'paint update changed extent');
        assert(mutations.length === 1 && mutations[0].attributeName === attribute,
               'paint update touched geometry attributes');
        canvas.setAttribute(attribute, proseTape);
        await frame(); await frame();
        assert(geometry() === before, 'prose tape affected geometry');
        let redInk = 0, blueInk = 0;
        for (let y = 0; y < 12; ++y) {
            for (let x = 0; x < 30; ++x) {
                const [r, g, b, a] = pixel(x, y).split(',').map(Number);
                if (r > 200 && g === 0 && b === 0 && a > 50) ++redInk;
                if (r === 0 && g === 0 && b > 200 && a > 50) ++blueInk;
            }
        }
        assert(redInk > 0 && blueInk > 0, 'paragraph span inks missing');
        const geometryApi = document[Symbol.for('kova.canvas2d')];
        const paragraphs = geometryApi.paragraphs(canvas);
        assert(paragraphs.length === 2 && paragraphs[0].origin_x === 1.125, 'paragraph geometry missing');
        const paragraph = paragraphs[0];
        const line = paragraph.lines()[0], box = paragraph.inline_box_rect(0);
        assert(line.utf16_end === 2 && Math.abs(box.x - expectedBoxX) < 0.001 &&
               box.w === 4 && box.y + 8 === line.baseline, 'inline box geometry differs from native');
        const hit = paragraph.hit_test(box.x + 1, line.baseline);
        const caret = paragraph.caret_metrics(hit.utf16_offset, hit.trailing_affinity);
        assert(hit.utf16_offset === 1 && hit.line_index === 0 && hit.trailing_affinity &&
               Math.abs(caret.rect.x - box.x) < 0.001 && caret.baseline === line.baseline,
               'hit test or caret differs from native');
        assert(paragraph.selection_rects(0, 2).length === expectedSelectionCount,
               'selection geometry differs from native');
        const wrapped = paragraphs[1], wrappedBox = wrapped.inline_box_rect(0), wrappedLine = wrapped.lines()[1];
        const wrappedHit = wrapped.hit_test(wrappedBox.x + 1, wrappedBox.y + 1);
        assert(wrappedHit.utf16_offset === 1 && wrappedHit.line_index === 1 && wrappedHit.trailing_affinity,
               'hit on the leading edge of a wrapped inline box');
        const wrappedCaret = wrapped.caret_metrics_for_hit(wrappedHit);
        assert(wrappedCaret.baseline === wrappedLine.baseline && wrappedCaret.rect.x === wrappedBox.x,
               'caret on the wrapped box moved to the previous line');
        assert(wrapped.caret_metrics(1, true).baseline === wrapped.lines()[0].baseline,
               'offset-only caret should use the preceding text edge');
        const trailingHit = wrapped.hit_test(wrappedBox.x + wrappedBox.w - 1, wrappedBox.y + 1);
        assert(trailingHit.utf16_offset === 1 && trailingHit.line_index === 1 && !trailingHit.trailing_affinity,
               'hit on the trailing edge of a wrapped inline box');
        const trailingCaret = wrapped.caret_metrics_for_hit(trailingHit);
        assert(trailingCaret.baseline === wrappedLine.baseline &&
               trailingCaret.rect.x === wrappedBox.x + wrappedBox.w,
               'caret on the wrapped box moved to the far edge of the RTL text');
        assert(wrapped.caret_metrics(1, false, 1).rect.x === wrappedBox.x + wrappedBox.w,
               'line-aware offset lookup should use the wrapped box edge');
        const hebrewEdge = wrappedLine.width;
        assert(hebrewEdge > wrappedBox.x + wrappedBox.w, 'RTL leading edge should be distinct from the box edge');
        const hebrewHit = wrapped.hit_test(hebrewEdge - 1, wrappedLine.baseline);
        assert(hebrewHit.utf16_offset === 1 && hebrewHit.line_index === 1 && !hebrewHit.trailing_affinity &&
               hebrewHit.cell_index !== trailingHit.cell_index, 'hit on the leading edge of the Hebrew glyph');
        const hebrewCaret = wrapped.caret_metrics_for_hit(hebrewHit);
        assert(hebrewCaret.baseline === wrappedLine.baseline && hebrewCaret.rect.x === hebrewEdge,
               'caret should stay on the Hebrew glyph leading edge');
        assert(wrapped.caret_metrics(1, false).rect.x === hebrewEdge,
               'offset-only caret should use the leading edge of the RTL text');
        const greenFade = pixel(4, 18).split(',').map(Number);
        assert(greenFade[1] === 255 && greenFade[3] >= 125 && greenFade[3] <= 150,
               'gradient mask did not fade the bitmap');
        const overlap = pixel(18, 18).split(',').map(Number);
        assert(overlap[1] > 115 && overlap[2] > 115 && Math.abs(overlap[3] - greenFade[3]) <= 1,
               'nested mask did not composite the layer once');
        assert(pixel(26, 18) === '0,0,0,0', 'mask escaped its parent clip');
        const [borderR, borderG] = pixel(12, 18).split(',').map(Number);
        assert(borderR > 50 && borderG < 180, 'mask pop replaced the current path');
        canvas.setAttribute(attribute, '');
        await frame(); await frame();
        assert(pixel(30, 5) === '0,0,0,0', 'empty tape did not clear the frame');
        assert(!geometryApi.paragraphs(canvas).length, 'empty tape left paragraph geometry');
        result.textContent = 'PASS';
    } catch (error) {
        result.textContent = error.message;
    }
})();
</script>)JS";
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
