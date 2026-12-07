#include "kova/ui/canvas.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/host_scene_core.hpp"

#include <cairo.h>
#include <webp/decode.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kova::ui;
namespace fs = std::filesystem;

void check(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string("screenshot e2e check failed: ") + std::string(message));
    }
}

struct DecodedImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // straight RGBA8, top-down

    RgbaPixel pixel(int x, int y) const {
        check(x >= 0 && x < width && y >= 0 && y < height, "pixel coordinate out of bounds");
        const size_t offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
        return RgbaPixel{rgba[offset], rgba[offset + 1], rgba[offset + 2], rgba[offset + 3]};
    }
};

DecodedImage decode_png_bytes(std::span<const uint8_t> bytes) {
    constexpr uint8_t kPngSignature[8]{137, 80, 78, 71, 13, 10, 26, 10};
    check(bytes.size() > sizeof(kPngSignature) &&
              std::ranges::equal(kPngSignature, bytes.first(sizeof(kPngSignature))),
          "invalid PNG signature");

    std::span<const uint8_t> remaining = bytes;
    const auto reader = [](void* closure, unsigned char* out, unsigned int length) -> cairo_status_t {
        auto& cursor = *static_cast<std::span<const uint8_t>*>(closure);
        if (length > cursor.size()) return CAIRO_STATUS_READ_ERROR;
        std::memcpy(out, cursor.data(), length);
        cursor = cursor.subspan(length);
        return CAIRO_STATUS_SUCCESS;
    };

    const std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface(
        cairo_image_surface_create_from_png_stream(reader, &remaining), cairo_surface_destroy);
    check(surface && cairo_surface_status(surface.get()) == CAIRO_STATUS_SUCCESS, "decode PNG surface failed");
    const cairo_format_t fmt = cairo_image_surface_get_format(surface.get());
    check(fmt == CAIRO_FORMAT_ARGB32 || fmt == CAIRO_FORMAT_RGB24, "PNG surface is neither ARGB32 nor RGB24");
    cairo_surface_flush(surface.get());

    DecodedImage image;
    image.width = cairo_image_surface_get_width(surface.get());
    image.height = cairo_image_surface_get_height(surface.get());
    image.rgba.resize(static_cast<size_t>(image.width) * static_cast<size_t>(image.height) * 4);

    const uint8_t* src = cairo_image_surface_get_data(surface.get());
    const int stride = cairo_image_surface_get_stride(surface.get());
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            uint32_t argb = 0;
            std::memcpy(&argb, src + y * stride + x * 4, sizeof(argb));
            const size_t dst = (static_cast<size_t>(y) * static_cast<size_t>(image.width) + static_cast<size_t>(x)) * 4;
            if (fmt == CAIRO_FORMAT_RGB24) {
                image.rgba[dst] = static_cast<uint8_t>((argb >> 16) & 255u);
                image.rgba[dst + 1] = static_cast<uint8_t>((argb >> 8) & 255u);
                image.rgba[dst + 2] = static_cast<uint8_t>(argb & 255u);
                image.rgba[dst + 3] = 255u;
            } else {
                const unsigned alpha = argb >> 24;
                if (alpha == 0) {
                    image.rgba[dst] = image.rgba[dst + 1] = image.rgba[dst + 2] = image.rgba[dst + 3] = 0;
                } else {
                    const auto unpremul = [&](unsigned shift) -> uint8_t {
                        return static_cast<uint8_t>(std::min(255u, (((argb >> shift) & 255u) * 255u + alpha / 2u) / alpha));
                    };
                    image.rgba[dst] = unpremul(16);
                    image.rgba[dst + 1] = unpremul(8);
                    image.rgba[dst + 2] = unpremul(0);
                    image.rgba[dst + 3] = static_cast<uint8_t>(alpha);
                }
            }
        }
    }
    return image;
}

DecodedImage decode_webp_bytes(std::span<const uint8_t> bytes) {
    check(bytes.size() >= 16 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
              std::memcmp(bytes.data() + 8, "WEBPVP8L", 8) == 0,
          "invalid lossless WebP signature");
    int width = 0;
    int height = 0;
    const std::unique_ptr<uint8_t, decltype(&WebPFree)> decoded(
        WebPDecodeRGBA(bytes.data(), bytes.size(), &width, &height), WebPFree);
    check(decoded && width > 0 && height > 0, "WebPDecodeRGBA failed");
    DecodedImage image;
    image.width = width;
    image.height = height;
    image.rgba.assign(decoded.get(), decoded.get() + static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    return image;
}

struct ImageDiffMetrics {
    size_t total_pixels = 0;
    size_t changed_pixels = 0;
    int max_channel_delta = 0;
    double rmse = 0.0;
};

ImageDiffMetrics compare_images(const DecodedImage& a, const DecodedImage& b) {
    check(a.width == b.width && a.height == b.height, "image dimensions must match for diff");
    check(a.rgba.size() == b.rgba.size(), "image buffer sizes must match");
    ImageDiffMetrics metrics;
    metrics.total_pixels = static_cast<size_t>(a.width) * static_cast<size_t>(a.height);
    double sq_sum = 0.0;
    for (size_t i = 0; i < metrics.total_pixels; ++i) {
        bool pixel_changed = false;
        for (size_t c = 0; c < 4; ++c) {
            const int delta = std::abs(static_cast<int>(a.rgba[i * 4 + c]) - static_cast<int>(b.rgba[i * 4 + c]));
            if (delta > 0) pixel_changed = true;
            metrics.max_channel_delta = std::max(metrics.max_channel_delta, delta);
            sq_sum += static_cast<double>(delta * delta);
        }
        if (pixel_changed) ++metrics.changed_pixels;
    }
    metrics.rmse = std::sqrt(sq_sum / static_cast<double>(metrics.total_pixels * 4));
    return metrics;
}

bool pixel_near(RgbaPixel actual, RgbaPixel expected, int tolerance = 2) {
    return std::abs(static_cast<int>(actual.r) - static_cast<int>(expected.r)) <= tolerance &&
           std::abs(static_cast<int>(actual.g) - static_cast<int>(expected.g)) <= tolerance &&
           std::abs(static_cast<int>(actual.b) - static_cast<int>(expected.b)) <= tolerance &&
           std::abs(static_cast<int>(actual.a) - static_cast<int>(expected.a)) <= tolerance;
}

bool region_has_non_uniform_pixels(const DecodedImage& image, int x0, int y0, int w, int h) {
    const RgbaPixel first = image.pixel(x0, y0);
    for (int y = y0; y < y0 + h; ++y) {
        for (int x = x0; x < x0 + w; ++x) {
            if (!pixel_near(image.pixel(x, y), first, 4)) return true;
        }
    }
    return false;
}

void write_bytes(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    check(out.good(), "failed to open output screenshot file for writing");
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    check(out.good(), "failed to write screenshot bytes");
}

struct ScreenshotRecord {
    std::string scene;
    std::string png_file;
    std::string webp_file;
    int width = 0;
    int height = 0;
    size_t png_bytes = 0;
    size_t webp_bytes = 0;
    double png_webp_rmse = 0.0;
    std::string capture_kind = "SoftwareReference";
    bool golden_probes_passed = true;
};

ScreenshotRecord test_dashboard_card_scene(const fs::path& out_dir) {
    constexpr int W = 320, H = 180;
    OffscreenCanvas canvas(W, H);
    auto& ctx = canvas.context();

    // Slate backdrop
    ctx.begin_path();
    ctx.rect(0, 0, W, H);
    ctx.set_fill_color({0.07f, 0.09f, 0.14f, 1.0f});
    ctx.fill();

    // Elevated card with shadow
    ctx.begin_path();
    ctx.rounded_rect(20, 20, 280, 140, 12);
    ctx.set_fill_color({0.14f, 0.18f, 0.25f, 1.0f});
    ctx.set_shadow({0.0f, 0.0f, 0.0f, 0.45f}, 0, 4, 8);
    ctx.fill();

    // Reset shadow for crisp foreground elements
    ctx.set_shadow({0.0f, 0.0f, 0.0f, 0.0f}, 0, 0, 0);

    // Accent header pill
    ctx.begin_path();
    ctx.rounded_rect(36, 36, 120, 24, 6);
    ctx.set_fill_color({0.15f, 0.55f, 0.95f, 1.0f});
    ctx.fill();

    // Green readiness dot
    ctx.begin_path();
    ctx.rounded_rect(268, 40, 16, 16, 8);
    ctx.set_fill_color({0.18f, 0.80f, 0.44f, 1.0f});
    ctx.fill();

    // Typography
    ctx.set_fill_color({0.95f, 0.97f, 1.0f, 1.0f});
    ctx.draw_text("Kova App Infra", 36, 98, CanvasFont{"sans-serif", 18, false});
    ctx.set_fill_color({0.68f, 0.76f, 0.88f, 1.0f});
    ctx.draw_text("v0.4.3 E2E READY", 36, 128, CanvasFont{"monospace", 13, true});

    const auto png = canvas.export_image(CanvasImageFormat::PNG).result.get();
    const auto webp = canvas.export_image(CanvasImageFormat::WebP).result.get();

    const DecodedImage png_img = decode_png_bytes(png.bytes);
    const DecodedImage webp_img = decode_webp_bytes(webp.bytes);
    check(png_img.width == W && png_img.height == H, "dashboard_card PNG dimensions");

    const auto diff = compare_images(png_img, webp_img);
    check(diff.changed_pixels == 0 && diff.max_channel_delta == 0, "dashboard_card PNG vs WebP lossless parity");

    // Golden color probes
    check(pixel_near(png_img.pixel(4, 4), {18, 23, 36, 255}, 3), "dashboard_card backdrop probe");
    check(pixel_near(png_img.pixel(90, 48), {38, 140, 242, 255}, 3), "dashboard_card accent pill probe");
    check(pixel_near(png_img.pixel(276, 48), {46, 204, 112, 255}, 3), "dashboard_card status dot probe");
    check(region_has_non_uniform_pixels(png_img, 36, 76, 180, 62), "dashboard_card rendered text glyphs");

    const fs::path png_path = out_dir / "dashboard_card.png";
    const fs::path webp_path = out_dir / "dashboard_card.webp";
    write_bytes(png_path, png.bytes);
    write_bytes(webp_path, webp.bytes);

    return ScreenshotRecord{
        "dashboard_card", png_path.filename().string(), webp_path.filename().string(),
        W, H, png.bytes.size(), webp.bytes.size(), diff.rmse, "SoftwareReference", true};
}

ScreenshotRecord test_terminal_ansi_grid_scene(const fs::path& out_dir) {
    constexpr int W = 320, H = 160;
    OffscreenCanvas canvas(W, H);
    auto& ctx = canvas.context();

    // Terminal background
    ctx.begin_path();
    ctx.rect(0, 0, W, H);
    ctx.set_fill_color({0.05f, 0.06f, 0.08f, 1.0f});
    ctx.fill();

    // 8 ANSI SGR palette swatches
    constexpr std::array<std::array<float, 3>, 8> kAnsi{{
        {0.15f, 0.16f, 0.20f}, {0.90f, 0.28f, 0.30f}, {0.22f, 0.78f, 0.45f}, {0.95f, 0.76f, 0.20f},
        {0.25f, 0.56f, 0.96f}, {0.75f, 0.42f, 0.92f}, {0.18f, 0.80f, 0.84f}, {0.92f, 0.94f, 0.96f},
    }};
    for (int i = 0; i < 8; ++i) {
        ctx.begin_path();
        ctx.rect(16 + i * 36, 20, 28, 24);
        ctx.set_fill_color({kAnsi[i][0], kAnsi[i][1], kAnsi[i][2], 1.0f});
        ctx.fill();
    }

    // Command prompt text + active block cursor
    ctx.set_fill_color({0.22f, 0.78f, 0.45f, 1.0f});
    ctx.draw_text("$ kova check x/terminal", 16, 86, CanvasFont{"monospace", 14, true});
    ctx.begin_path();
    ctx.rect(236, 72, 10, 18);
    ctx.set_fill_color({0.95f, 0.76f, 0.20f, 1.0f});
    ctx.fill();

    // Bottom status bar
    ctx.begin_path();
    ctx.rect(0, 134, W, 26);
    ctx.set_fill_color({0.12f, 0.22f, 0.38f, 1.0f});
    ctx.fill();
    ctx.set_fill_color({0.95f, 0.97f, 1.0f, 1.0f});
    ctx.draw_text("PTY 80x24 | UTF-8 | 0 zombies", 12, 152, CanvasFont{"monospace", 11, true});

    const auto png = canvas.export_image(CanvasImageFormat::PNG).result.get();
    const auto webp = canvas.export_image(CanvasImageFormat::WebP).result.get();
    const DecodedImage png_img = decode_png_bytes(png.bytes);
    const DecodedImage webp_img = decode_webp_bytes(webp.bytes);
    const auto diff = compare_images(png_img, webp_img);
    check(diff.changed_pixels == 0, "terminal_ansi_grid PNG vs WebP parity");

    // Verify ANSI swatch #1 (red) and #2 (green) and block cursor (yellow)
    check(pixel_near(png_img.pixel(16 + 36 + 10, 32), {230, 71, 77, 255}, 3), "ANSI red swatch probe");
    check(pixel_near(png_img.pixel(16 + 72 + 10, 32), {56, 199, 115, 255}, 3), "ANSI green swatch probe");
    check(pixel_near(png_img.pixel(241, 80), {242, 194, 51, 255}, 3), "terminal block cursor probe");
    check(region_has_non_uniform_pixels(png_img, 14, 70, 200, 26), "terminal prompt text rendered");

    const fs::path png_path = out_dir / "terminal_ansi_grid.png";
    const fs::path webp_path = out_dir / "terminal_ansi_grid.webp";
    write_bytes(png_path, png.bytes);
    write_bytes(webp_path, webp.bytes);

    return ScreenshotRecord{
        "terminal_ansi_grid", png_path.filename().string(), webp_path.filename().string(),
        W, H, png.bytes.size(), webp.bytes.size(), diff.rmse, "SoftwareReference", true};
}

ScreenshotRecord test_animated_state_delta_scene(const fs::path& out_dir) {
    constexpr int W = 240, H = 80;
    OffscreenCanvas canvas(W, H);
    auto& ctx = canvas.context();
    auto& slots = canvas.animations();
    const auto bar_width = slots.create(50.0f);

    ctx.begin_path();
    ctx.rect(0, 0, W, H);
    ctx.set_fill_color({0.10f, 0.12f, 0.16f, 1.0f});
    ctx.fill();

    // Progress track
    ctx.begin_path();
    ctx.rounded_rect(20, 30, 200, 20, 6);
    ctx.set_fill_color({0.20f, 0.24f, 0.30f, 1.0f});
    ctx.fill();

    // Animated fill bar
    ctx.begin_path();
    ctx.rounded_rect(20, 30, bar_width, 20, 6);
    ctx.set_fill_color({0.20f, 0.72f, 0.96f, 1.0f});
    ctx.fill();

    const auto frame0 = canvas.export_image(CanvasImageFormat::PNG).result.get();
    slots.set(bar_width, 170.0f);
    const auto frame1 = canvas.export_image(CanvasImageFormat::PNG).result.get();
    const auto frame1_webp = canvas.export_image(CanvasImageFormat::WebP).result.get();

    const DecodedImage img0 = decode_png_bytes(frame0.bytes);
    const DecodedImage img1 = decode_png_bytes(frame1.bytes);
    const DecodedImage webp1 = decode_webp_bytes(frame1_webp.bytes);

    const auto state_diff = compare_images(img0, img1);
    check(state_diff.changed_pixels > 1500 && state_diff.rmse > 15.0,
          "animated state update must produce measurable visual delta");

    // Static border must remain bit-identical across frames
    for (int x = 0; x < W; ++x) {
        check(img0.pixel(x, 4) == img1.pixel(x, 4), "static top border changed unexpectedly");
        check(img0.pixel(x, H - 5) == img1.pixel(x, H - 5), "static bottom border changed unexpectedly");
    }

    const auto webp_diff = compare_images(img1, webp1);
    check(webp_diff.changed_pixels == 0, "animated_state_delta PNG vs WebP parity");

    const fs::path png0_path = out_dir / "animated_state_frame0.png";
    const fs::path png1_path = out_dir / "animated_state_frame1.png";
    const fs::path webp1_path = out_dir / "animated_state_frame1.webp";
    write_bytes(png0_path, frame0.bytes);
    write_bytes(png1_path, frame1.bytes);
    write_bytes(webp1_path, frame1_webp.bytes);

    return ScreenshotRecord{
        "animated_state_delta", png1_path.filename().string(), webp1_path.filename().string(),
        W, H, frame1.bytes.size(), frame1_webp.bytes.size(), webp_diff.rmse, "SoftwareReference", true};
}

ScreenshotRecord test_clipped_dirty_repaint_scene(const fs::path& out_dir) {
    constexpr int W = 200, H = 100;
    AnimSlots slots;
    const auto badge_x = slots.create(24.0f);

    CanvasRecorder recorder;
    recorder.begin_path();
    recorder.rect(0, 0, W, H);
    recorder.set_fill_color({0.09f, 0.10f, 0.13f, 1.0f});
    recorder.fill();

    recorder.begin_path();
    recorder.rounded_rect(badge_x, 26, 48, 48, 10);
    recorder.set_fill_color({0.92f, 0.36f, 0.42f, 1.0f});
    recorder.set_shadow({0.0f, 0.0f, 0.0f, 0.5f}, 2, 4, 6);
    recorder.fill();

    const auto before = slots.snapshot();
    CanvasRaster incremental(W, H);
    incremental.render(recorder.frame(), before);

    slots.set(badge_x, 120.0f);
    const auto after = slots.snapshot();
    const auto damage = compute_damage_rects(recorder.frame(), before, after, {0, 0, W, H});
    check(!damage.empty(), "damage rects must be non-empty after animated translation");
    incremental.redraw(recorder.frame(), after, damage);

    CanvasRaster reference(W, H);
    reference.render(recorder.frame(), after);

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            check(incremental.pixel_at(x, y) == reference.pixel_at(x, y),
                  "clipped dirty repaint must match full reference render bit-for-bit");
        }
    }

    // Export the final verified state via OffscreenCanvas for visual artifact inspection
    OffscreenCanvas out_canvas(W, H);
    auto& ctx = out_canvas.context();
    ctx.begin_path();
    ctx.rect(0, 0, W, H);
    ctx.set_fill_color({0.09f, 0.10f, 0.13f, 1.0f});
    ctx.fill();
    ctx.begin_path();
    ctx.rounded_rect(120, 26, 48, 48, 10);
    ctx.set_fill_color({0.92f, 0.36f, 0.42f, 1.0f});
    ctx.set_shadow({0.0f, 0.0f, 0.0f, 0.5f}, 2, 4, 6);
    ctx.fill();

    const auto png = out_canvas.export_image(CanvasImageFormat::PNG).result.get();
    const auto webp = out_canvas.export_image(CanvasImageFormat::WebP).result.get();
    const auto diff = compare_images(decode_png_bytes(png.bytes), decode_webp_bytes(webp.bytes));
    check(diff.changed_pixels == 0, "clipped_dirty_repaint PNG vs WebP parity");

    const fs::path png_path = out_dir / "clipped_dirty_repaint.png";
    const fs::path webp_path = out_dir / "clipped_dirty_repaint.webp";
    write_bytes(png_path, png.bytes);
    write_bytes(webp_path, webp.bytes);

    return ScreenshotRecord{
        "clipped_dirty_repaint", png_path.filename().string(), webp_path.filename().string(),
        W, H, png.bytes.size(), webp.bytes.size(), diff.rmse, "SoftwareReference", true};
}

ScreenshotRecord test_rich_text_span_scene(const fs::path& out_dir) {
    constexpr int W = 360, H = 96;
    SimWindow window({W, H});
    const auto root = window.create_node(kNoNode, {
        .primitive = PrimitiveKind::View,
        .style = {
            .width = float(W),
            .height = float(H),
            .padding = {16, 16, 16, 16},
            .paint = {.bg = 0xf8fafcff},
        },
    });
    const auto line = window.create_node(root, {
        .primitive = PrimitiveKind::Text,
        .style = {
            .width = 328,
            .height = 36,
            .font_token = static_cast<uint32_t>(FontToken::Mono),
            .font_size = 20,
            .paint = {.color = 0x172033ff},
        },
        .text = "let kova = 42;",
    });
    const std::array<TextSpanRun, 2> runs{{
        {0, 3, 0xd91b5cff, 0, 0},           // crimson keyword "let"
        {4, 8, 0x0b6bcbff, 0xbae6fdff, 1},  // sky-blue selection bg + preedit underline on "kova"
    }};
    window.set_text_spans(line, runs);

    kova::ui_host::HostSceneCore scene;
    (void)scene.apply(window.commit());

    OffscreenCanvas canvas(W, H);
    scene.rasterize(canvas.context(), {0, 0, float(W), float(H)});

    const auto png = canvas.export_image(CanvasImageFormat::PNG).result.get();
    const auto webp = canvas.export_image(CanvasImageFormat::WebP).result.get();
    const DecodedImage png_img = decode_png_bytes(png.bytes);
    const DecodedImage webp_img = decode_webp_bytes(webp.bytes);
    const auto diff = compare_images(png_img, webp_img);
    check(diff.changed_pixels == 0 && diff.max_channel_delta == 0, "rich_text_spans PNG vs WebP parity");

    // Verify background slate, crimson keyword ink, and sky-blue selection highlight pixels exist!
    check(pixel_near(png_img.pixel(4, 4), {248, 250, 252, 255}, 3), "rich_text_spans backdrop probe");
    bool found_crimson_ink = false;
    bool found_selection_bg = false;
    bool found_dark_base_ink = false;
    for (int y = 12; y < 60; ++y) {
        for (int x = 12; x < 300; ++x) {
            const auto p = png_img.pixel(x, y);
            if (p.r > 180 && p.g < 70 && p.b > 60 && p.b < 130) found_crimson_ink = true;
            if (pixel_near(p, {186, 230, 253, 255}, 4)) found_selection_bg = true;
            if (p.r < 45 && p.g < 55 && p.b < 75) found_dark_base_ink = true;
        }
    }
    check(found_crimson_ink, "rich_text_spans rendered crimson span foreground ink");
    check(found_selection_bg, "rich_text_spans rendered sky-blue span background highlight");
    check(found_dark_base_ink, "rich_text_spans rendered unspanned base foreground ink");

    const fs::path png_path = out_dir / "rich_text_spans.png";
    const fs::path webp_path = out_dir / "rich_text_spans.webp";
    write_bytes(png_path, png.bytes);
    write_bytes(webp_path, webp.bytes);

    return ScreenshotRecord{
        "rich_text_spans", png_path.filename().string(), webp_path.filename().string(),
        W, H, png.bytes.size(), webp.bytes.size(), diff.rmse, "SoftwareReference", true};
}

void write_manifest(const fs::path& out_dir, const std::vector<ScreenshotRecord>& records) {
    std::ostringstream os;
    os << "{\n"
       << "  \"schema_version\": 1,\n"
       << "  \"suite\": \"kova_ui_screenshot_e2e\",\n"
       << "  \"capture_kind\": \"SoftwareReference\",\n"
       << "  \"screenshots\": [\n";
    for (size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        os << "    {\n"
           << "      \"scene\": \"" << r.scene << "\",\n"
           << "      \"png_file\": \"" << r.png_file << "\",\n"
           << "      \"webp_file\": \"" << r.webp_file << "\",\n"
           << "      \"width\": " << r.width << ",\n"
           << "      \"height\": " << r.height << ",\n"
           << "      \"png_bytes\": " << r.png_bytes << ",\n"
           << "      \"webp_bytes\": " << r.webp_bytes << ",\n"
           << "      \"png_webp_rmse\": " << r.png_webp_rmse << ",\n"
           << "      \"capture_kind\": \"" << r.capture_kind << "\",\n"
           << "      \"golden_probes_passed\": " << (r.golden_probes_passed ? "true" : "false") << "\n"
           << "    }" << (i + 1 < records.size() ? "," : "") << "\n";
    }
    os << "  ]\n"
       << "}\n";

    std::ofstream out(out_dir / "screenshot_manifest.json", std::ios::trunc);
    check(out.good(), "failed to open screenshot_manifest.json");
    out << os.str();
    check(out.good(), "failed to write screenshot_manifest.json");
}

} // namespace

int main(int argc, char** argv) {
    try {
        fs::path out_dir = fs::temp_directory_path() / "kova-screenshot-e2e";
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--out-dir" && i + 1 < argc) {
                out_dir = fs::path(argv[++i]);
            }
        }
        fs::create_directories(out_dir);

        std::vector<ScreenshotRecord> records;
        records.push_back(test_dashboard_card_scene(out_dir));
        records.push_back(test_terminal_ansi_grid_scene(out_dir));
        records.push_back(test_animated_state_delta_scene(out_dir));
        records.push_back(test_clipped_dirty_repaint_scene(out_dir));
        records.push_back(test_rich_text_span_scene(out_dir));
        write_manifest(out_dir, records);

        std::cout << "kova_ui_screenshot_e2e: passed " << records.size()
                  << " scenes -> " << (out_dir / "screenshot_manifest.json").string() << "\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << "\n";
        return 1;
    }
}
