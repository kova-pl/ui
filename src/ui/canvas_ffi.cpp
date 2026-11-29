#include "kovar/ui/canvas.hpp"

#include <chrono>
#include <optional>

#if defined(_WIN32)
#define CANVAS_ABI extern "C" __declspec(dllexport)
#else
#define CANVAS_ABI extern "C" __attribute__((visibility("default")))
#endif

namespace {
using namespace kovar::ui;

template<class F, class R>
R call(F&& operation, R failure) noexcept {
    try { return operation(); }
    catch (...) { return failure; }
}

CanvasValue unpack(uint64_t word) {
    if (word >> 32) return AnimSlot{static_cast<uint32_t>(word)};
    return std::bit_cast<float>(static_cast<uint32_t>(word));
}

RgbaPixel rgba(uint32_t color) {
    return {static_cast<uint8_t>(color >> 24), static_cast<uint8_t>(color >> 16),
            static_cast<uint8_t>(color >> 8), static_cast<uint8_t>(color)};
}

struct Request {
    CanvasExportRequest pending;
    std::optional<CanvasExport> ready;
};

constexpr size_t stop_size = 5 * sizeof(uint64_t);
constexpr size_t color_size = 4 * sizeof(uint64_t);

CanvasColor unpack_color(const uint64_t* words) {
    return {unpack(words[0]), unpack(words[1]), unpack(words[2]), unpack(words[3])};
}

std::vector<ColorStop> read_stops(const std::byte* buffer, size_t count) {
    if (!buffer && count) throw std::invalid_argument("missing canvas gradient stops");
    std::vector<ColorStop> stops;
    stops.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        uint64_t words[5];
        std::memcpy(words, buffer + i * stop_size, stop_size);
        stops.push_back({unpack(words[0]), unpack_color(words + 1)});
    }
    return stops;
}
} // namespace

CANVAS_ABI OffscreenCanvas* kovar_canvas_create(int32_t width, int32_t height) noexcept {
    return call([&] { return new OffscreenCanvas(width, height); }, static_cast<OffscreenCanvas*>(nullptr));
}

CANVAS_ABI void kovar_canvas_destroy(OffscreenCanvas* canvas) noexcept { delete canvas; }

CANVAS_ABI void kovar_canvas_reset(Canvas* canvas) noexcept { canvas->context().reset(); }

CANVAS_ABI int32_t kovar_canvas_resize(Canvas* canvas, int32_t width, int32_t height) noexcept {
    return call([&] { canvas->resize(width, height); return 1; }, 0);
}

CANVAS_ABI int64_t kovar_canvas_repaint(Canvas* canvas) noexcept {
    return call([&] { return static_cast<int64_t>(canvas->repaint().size()); }, int64_t{-1});
}

CANVAS_ABI int64_t kovar_canvas_pixel(Canvas* canvas, int32_t x, int32_t y) noexcept {
    return call([&] {
        const auto [r, g, b, a] = canvas->raster().pixel_at(x, y);
        return (int64_t(r) << 24) | (int64_t(g) << 16) | (int64_t(b) << 8) | a;
    }, int64_t{-1});
}

CANVAS_ABI uint32_t kovar_canvas_slot_create(Canvas* canvas, float value) noexcept {
    return call([&] { return canvas->animations().create(value).id; }, uint32_t{0});
}

CANVAS_ABI int32_t kovar_canvas_slot_set(Canvas* canvas, uint32_t slot, float value) noexcept {
    return call([&] { canvas->animations().set({slot}, value); return 1; }, 0);
}

CANVAS_ABI uint64_t kovar_canvas_literal(float value) noexcept {
    return std::bit_cast<uint32_t>(value);
}

CANVAS_ABI int32_t kovar_canvas_command(Canvas* canvas, uint32_t opcode, uint32_t even_odd,
                                       uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f, uint64_t g) noexcept {
    return call([&] {
        auto& ctx = canvas->context();
        const auto A = unpack(a), B = unpack(b), C = unpack(c), D = unpack(d);
        const auto E = unpack(e), F = unpack(f), G = unpack(g);
        const auto rule = even_odd ? FillRule::EvenOdd : FillRule::NonZero;
        switch (static_cast<CanvasOpcode>(opcode)) {
        case CanvasOpcode::BeginPath: ctx.begin_path(); break;
        case CanvasOpcode::MoveTo: ctx.move_to(A, B); break;
        case CanvasOpcode::LineTo: ctx.line_to(A, B); break;
        case CanvasOpcode::QuadTo: ctx.quad_to(A, B, C, D); break;
        case CanvasOpcode::CubicTo: ctx.cubic_to(A, B, C, D, E, F); break;
        case CanvasOpcode::ArcTo: ctx.arc_to(A, B, C, D, E); break;
        case CanvasOpcode::Rect: ctx.rect(A, B, C, D); break;
        case CanvasOpcode::RoundedRect: ctx.rounded_rect(A, B, C, D, E); break;
        case CanvasOpcode::ClosePath: ctx.close_path(); break;
        case CanvasOpcode::Save: ctx.save(); break;
        case CanvasOpcode::Restore: ctx.restore(); break;
        case CanvasOpcode::Translate: ctx.translate(A, B); break;
        case CanvasOpcode::Rotate: ctx.rotate(A); break;
        case CanvasOpcode::Scale: ctx.scale(A, B); break;
        case CanvasOpcode::Transform: ctx.transform(A, B, C, D, E, F); break;
        case CanvasOpcode::FillColor: ctx.set_fill_color({A, B, C, D}); break;
        case CanvasOpcode::StrokeColor: ctx.set_stroke_color({A, B, C, D}); break;
        case CanvasOpcode::StrokeWidth: ctx.set_stroke_width(A); break;
        case CanvasOpcode::Shadow: ctx.set_shadow({A, B, C, D}, E, F, G); break;
        case CanvasOpcode::Clip: ctx.clip(rule); break;
        case CanvasOpcode::Fill: ctx.fill(rule); break;
        case CanvasOpcode::Stroke: ctx.stroke(); break;
        case CanvasOpcode::PopMask: ctx.pop_mask(); break;
        default: return 0;
        }
        return 1;
    }, 0);
}

CANVAS_ABI void kovar_canvas_write_stop(std::byte* buffer, size_t index, uint64_t offset,
                                         uint64_t r, uint64_t g, uint64_t b, uint64_t a) noexcept {
    const uint64_t stop[]{offset, r, g, b, a};
    std::memcpy(buffer + index * stop_size, stop, stop_size);
}

CANVAS_ABI int32_t kovar_canvas_gradient(Canvas* canvas, uint32_t radial, uint32_t stroke,
                                        uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                        uint64_t e, uint64_t f, const std::byte* buffer,
                                        size_t count) noexcept {
    return call([&] {
        const auto stops = read_stops(buffer, count);
        const auto paint = stroke ? CanvasPaint::Stroke : CanvasPaint::Fill;
        auto& ctx = canvas->context();
        if (radial) ctx.set_radial_gradient(paint, unpack(a), unpack(b), unpack(c),
                                            unpack(d), unpack(e), unpack(f), stops);
        else ctx.set_linear_gradient(paint, unpack(a), unpack(b), unpack(c), unpack(d), stops);
        return 1;
    }, 0);
}

CANVAS_ABI int32_t kovar_canvas_push_linear_gradient_mask(
    Canvas* canvas, uint64_t x0, uint64_t y0, uint64_t x1, uint64_t y1,
    const std::byte* buffer, size_t count) noexcept {
    return call([&] {
        const auto stops = read_stops(buffer, count);
        canvas->context().push_linear_gradient_mask(unpack(x0), unpack(y0), unpack(x1), unpack(y1), stops);
        return 1;
    }, 0);
}

CANVAS_ABI Path2D* kovar_canvas_path_parse(const char* svg, size_t length) noexcept {
    return call([&] { return new Path2D(Path2D::from_svg({svg, length})); }, static_cast<Path2D*>(nullptr));
}

CANVAS_ABI void kovar_canvas_path_destroy(Path2D* path) noexcept { delete path; }

CANVAS_ABI int32_t kovar_canvas_append_path(Canvas* canvas, const Path2D* path) noexcept {
    return call([&] { canvas->context().append_path(*path); return 1; }, 0);
}

CANVAS_ABI int32_t kovar_canvas_draw_text(Canvas* canvas, const char* text, size_t length,
                                         uint64_t x, uint64_t y, const char* font, size_t font_length,
                                         uint64_t size, uint32_t tabular) noexcept {
    return call([&] {
        canvas->context().draw_text({text, length}, unpack(x), unpack(y),
                                    {{font, font_length}, unpack(size), tabular != 0});
        return 1;
    }, 0);
}

CANVAS_ABI void kovar_canvas_write_color(std::byte* buffer, size_t index, uint64_t r,
                                        uint64_t g, uint64_t b, uint64_t a) noexcept {
    const uint64_t words[]{r, g, b, a};
    std::memcpy(buffer + index * color_size, words, color_size);
}

CANVAS_ABI int32_t kovar_canvas_draw_paragraph_colors(
    Canvas* canvas, const ShapedParagraphHandle* paragraph, uint64_t x, uint64_t y,
    const std::byte* buffer, size_t count) noexcept {
    return call([&] {
        if (!paragraph || !*paragraph || count != (*paragraph)->span_count() || (!buffer && count)) return 0;
        std::vector<CanvasColor> colors;
        colors.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            uint64_t words[4];
            std::memcpy(words, buffer + i * color_size, color_size);
            colors.push_back(unpack_color(words));
        }
        canvas->context().draw_paragraph_colors(**paragraph, unpack(x), unpack(y), colors);
        return 1;
    }, 0);
}

CANVAS_ABI BitmapHandle* kovar_canvas_decode_bitmap(const uint8_t* buffer, size_t length) noexcept {
    return call([&] {
        if (!buffer) return static_cast<BitmapHandle*>(nullptr);
        return new BitmapHandle(decode_canvas_bitmap({buffer, length}));
    }, static_cast<BitmapHandle*>(nullptr));
}

CANVAS_ABI void kovar_canvas_bitmap_destroy(BitmapHandle* bitmap) noexcept { delete bitmap; }

CANVAS_ABI int32_t kovar_canvas_draw_bitmap(Canvas* canvas, const BitmapHandle* bitmap,
                                           uint64_t x, uint64_t y, uint64_t w, uint64_t h) noexcept {
    return call([&] {
        if (!bitmap) return int32_t{-1};
        return int32_t(canvas->context().draw_bitmap(*bitmap, unpack(x), unpack(y), unpack(w), unpack(h)));
    }, int32_t{-1});
}

CANVAS_ABI int32_t kovar_canvas_measure_text(Canvas* canvas, const char* text, size_t length,
                                            const char* font, size_t font_length, uint64_t size,
                                            uint32_t tabular, void* out) noexcept {
    return call([&] {
        const auto metrics = measure_text({text, length}, {{font, font_length}, unpack(size), tabular != 0},
                                          canvas->animations().snapshot());
        std::memcpy(out, &metrics, sizeof(metrics));
        return 1;
    }, 0);
}

CANVAS_ABI int32_t kovar_canvas_hit_test(Canvas* canvas, float x, float y,
                                        uint32_t stroke, uint32_t even_odd) noexcept {
    return call([&] {
        const auto frame = canvas->context().frame();
        const auto slots = canvas->animations().snapshot();
        if (stroke) return int32_t(is_point_in_stroke(frame, x, y, slots));
        return int32_t(is_point_in_path(frame, x, y, even_odd ? FillRule::EvenOdd : FillRule::NonZero, slots));
    }, -1);
}

CANVAS_ABI Request* kovar_canvas_export(OffscreenCanvas* canvas, uint32_t webp) noexcept {
    return call([&] {
        return new Request{canvas->export_image(webp ? CanvasImageFormat::WebP : CanvasImageFormat::PNG), {}};
    }, static_cast<Request*>(nullptr));
}

CANVAS_ABI uint64_t kovar_canvas_request_id(const Request* request) noexcept { return request->pending.id; }

CANVAS_ABI void kovar_canvas_request_destroy(Request* request) noexcept { delete request; }

CANVAS_ABI int64_t kovar_canvas_poll(Request* request, uint64_t id) noexcept {
    return call([&]() -> int64_t {
        if (request->pending.id != id) return -2;
        if (!request->ready) {
            if (request->pending.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return -1;
            request->ready = request->pending.result.get();
        }
        if (request->ready->id != id) return -2;
        return static_cast<int64_t>(request->ready->bytes.size());
    }, int64_t{-2});
}

CANVAS_ABI int32_t kovar_canvas_copy(Request* request, uint64_t id, uint8_t* out, size_t length) noexcept {
    if (!request->ready || request->ready->id != id || request->ready->bytes.size() != length) return 0;
    std::memcpy(out, request->ready->bytes.data(), length);
    return 1;
}

CANVAS_ABI int32_t kovar_canvas_probe(OffscreenCanvas* canvas, uint32_t expected) noexcept {
    return call([&] { return int32_t(canvas->probe_far_corner(rgba(expected))); }, -1);
}
