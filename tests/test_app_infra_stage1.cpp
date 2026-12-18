#include "kova/ffi/kova_app_infra_abi.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(std::string("app_infra_stage1 check failed: ") + msg);
    }
}

/* KOV-940 / KOV-948: Precompiled Native Binary Matrix & Symbol/CRT Probes */
void test_native_pkg_matrix_and_runtime_probe() {
    kova_native_runtime_probe_c_t probe{};
    check(kova_native_pkg_probe_runtime(nullptr) == KOVA_PKG_ERR_INVALID_ARG, "null probe rejected");
    check(kova_native_pkg_probe_runtime(&probe) == KOVA_PKG_OK, "runtime C ABI symbol probe must pass");
    check(probe.abi_version == KOVA_APP_INFRA_ABI_VERSION, "ABI version matches");
    check(probe.ptr_bytes == 8 && probe.rect_bytes == 16 && probe.rgba_bytes == 4, "ABI struct layout sizes");
#if KOVA_UI_HAS_WEBP
    check(probe.harfbuzz_linked == 1 && probe.pangocairo_linked == 1 && probe.webp_linked == 1,
          "HarfBuzz, PangoCairo, and WebP precompiled C ABIs linked");
#else
    check(probe.harfbuzz_linked == 1 && probe.pangocairo_linked == 1 && probe.webp_linked == 0,
          "HarfBuzz and PangoCairo linked; WebP disabled (KOVA_UI_ENABLE_WEBP=OFF)");
#endif
    check(std::strlen(probe.harfbuzz_version) > 0 && std::strlen(probe.pango_version) > 0,
          "non-empty HarfBuzz & Pango version strings");

    // 3 desktop target triples pass clean validation
    check(kova_native_pkg_validate_target("aarch64-apple-darwin", KOVA_CRT_APPLE_LIBSYSTEM, 16, 16, true, false) ==
              KOVA_PKG_OK,
          "macOS arm64 valid");
    check(kova_native_pkg_validate_target("x86_64-unknown-linux-gnu", KOVA_CRT_LINUX_GLIBC, 24, 24, true, false) ==
              KOVA_PKG_OK,
          "Linux x86_64 valid");
    check(kova_native_pkg_validate_target("x86_64-pc-windows-msvc", KOVA_CRT_WINDOWS_MSVC_MD, 12, 14, true, false) ==
              KOVA_PKG_OK,
          "Windows x86_64 MSVC /MD valid");

    // Negative cases: wrong CRT, missing target, missing symbols, missing artifact, implicit foreign build
    check(kova_native_pkg_validate_target("x86_64-pc-windows-msvc", KOVA_CRT_WINDOWS_MSVC_MDD_DEBUG, 12, 12, true,
                                          false) == KOVA_PKG_ERR_CRT_MISMATCH,
          "Debug /MDd CRT mismatch rejected");
    check(kova_native_pkg_validate_target("riscv64-unknown-elf", KOVA_CRT_LINUX_GLIBC, 12, 12, true, false) ==
              KOVA_PKG_ERR_UNKNOWN_TARGET,
          "unknown target rejected");
    check(kova_native_pkg_validate_target("aarch64-apple-darwin", KOVA_CRT_APPLE_LIBSYSTEM, 16, 10, true, false) ==
              KOVA_PKG_ERR_SYMBOL_MISMATCH,
          "missing symbols rejected");
    check(kova_native_pkg_validate_target("aarch64-apple-darwin", KOVA_CRT_APPLE_LIBSYSTEM, 16, 16, false, false) ==
              KOVA_PKG_ERR_MISSING_ARTIFACT,
          "missing artifact rejected");
    check(kova_native_pkg_validate_target("aarch64-apple-darwin", KOVA_CRT_APPLE_LIBSYSTEM, 16, 16, true, true) ==
              KOVA_PKG_ERR_FOREIGN_BUILD_FORBIDDEN,
          "implicit foreign compiler invocation rejected");
}

/* KOV-942: Shared Host GPU Device, Two Independent Textures, Triangle Readback & Device Loss */
void test_shared_gpu_device_triangle_and_loss() {
    kova_ui_host_t* host = kova_ui_host_create(320.0f, 240.0f);
    check(host != nullptr, "create host");

    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    check(dev != nullptr, "create first shared GPU device");
    check(kova_gpu_device_create_for_host(host) == nullptr,
          "second GPU device for same host must be rejected");

    kova_gpu_texture_handle_c_t tex1{}, tex2{};
    check(kova_gpu_texture_create(dev, 128, 128, &tex1), "allocate texture 1");
    check(kova_gpu_texture_create(dev, 96, 96, &tex2), "allocate texture 2");
    check(kova_gpu_device_active_textures(dev) == 2, "two independent textures active");

    check(kova_gpu_clear_texture(dev, tex1, {12, 16, 24, 255}), "clear tex1");
    check(kova_gpu_clear_texture(dev, tex2, {30, 10, 40, 255}), "clear tex2");

    // Render an RGB barycentric triangle into tex1
    check(kova_gpu_render_triangle(
              dev, tex1,
              {64.0f, 16.0f, {255, 40, 40, 255}},
              {16.0f, 112.0f, {40, 255, 80, 255}},
              {112.0f, 112.0f, {40, 100, 255, 255}}),
          "render triangle into tex1");

    std::vector<uint8_t> rgba1(128 * 128 * 4);
    check(kova_gpu_texture_readback_rgba(dev, tex1, rgba1.data(), rgba1.size()), "readback tex1");
    // Top-left corner stays backdrop (12, 16, 24)
    check(rgba1[0] == 12 && rgba1[1] == 16 && rgba1[2] == 24, "outside triangle stays clear color");
    // Centroid (64, 80) has interpolated non-backdrop RGB
    const size_t centroid_off = (80 * 128 + 64) * 4;
    check(rgba1[centroid_off] > 60 && rgba1[centroid_off + 1] > 60 && rgba1[centroid_off + 2] > 60,
          "triangle interior has interpolated RGB pixels");

    // Verify valid PNG encoding signature
    const size_t png_len = kova_gpu_texture_encode_png(dev, tex1, nullptr, 0);
    check(png_len > 64, "triangle PNG non-empty");
    std::vector<uint8_t> png(png_len);
    check(kova_gpu_texture_encode_png(dev, tex1, png.data(), png.size()) == png_len, "encode triangle PNG");
    constexpr uint8_t kPngSig[8]{137, 80, 78, 71, 13, 10, 26, 10};
    check(std::memcmp(png.data(), kPngSig, 8) == 0, "valid PNG header");

    // Resize tex2 and release it
    check(kova_gpu_texture_resize(dev, &tex2, 160, 120) && tex2.width == 160 && tex2.height == 120,
          "resize tex2");
    check(kova_gpu_texture_release(dev, tex2), "release tex2");
    check(kova_gpu_device_active_textures(dev) == 1, "active texture count decremented");
    check(!kova_gpu_clear_texture(dev, tex2, {0, 0, 0, 255}), "released texture handle rejected");

    // Device loss invalidates remaining handles and increments epoch on recovery
    check(kova_gpu_simulate_device_lost(dev, "driver_reset") == 1, "device loss invalidates 1 live texture");
    check(kova_gpu_device_is_lost(dev), "device reports lost state");
    check(!kova_gpu_clear_texture(dev, tex1, {0, 0, 0, 255}), "operations rejected while lost");
    check(kova_gpu_recover_device(dev) == 2 && !kova_gpu_device_is_lost(dev), "device recovers at epoch 2");
    check(!kova_gpu_clear_texture(dev, tex1, {0, 0, 0, 255}), "stale epoch-1 texture handle rejected after recovery");

    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

/* KOV-944: HarfBuzz + PangoCairo Shaping, Ligatures/CJK Clusters, Atlas Cache & Missing Glyph */
void test_harfbuzz_glyph_atlas_shaping() {
    kova_glyph_atlas_t* atlas = kova_glyph_atlas_create(512, 512);
    check(atlas != nullptr, "create glyph atlas");

    // Shape Latin + CJK mixed run
    const std::string_view mixed = "fi Kova 你好终端";
    std::array<kova_shaped_glyph_c_t, 64> glyphs{};
    const size_t n1 = kova_glyph_atlas_shape_run(
        atlas, "sans-serif", 16.0f, 1.0f, mixed.data(), mixed.size(), glyphs.data(), glyphs.size());
    check(n1 >= 8, "shaped Latin + CJK glyph run");

    bool has_non_zero_ink = false;
    for (size_t i = 0; i < n1; ++i) {
        check(glyphs[i].x_advance >= 0.0f, "non-negative advance");
        for (uint32_t y = 0; y < glyphs[i].atlas_h && !has_non_zero_ink; ++y) {
            for (uint32_t x = 0; x < glyphs[i].atlas_w; ++x) {
                if (kova_glyph_atlas_sample_alpha(atlas, glyphs[i].atlas_x + x, glyphs[i].atlas_y + y) > 32) {
                    has_non_zero_ink = true;
                    break;
                }
            }
        }
    }
    check(has_non_zero_ink, "glyph atlas contains rasterized ink pixels");

    kova_glyph_atlas_stats_c_t stats1{};
    kova_glyph_atlas_get_stats(atlas, &stats1);
    check(stats1.cache_misses > 0, "initial shaping populates atlas");

    // Repeat identical run at 1.0x scale -> 100% cache hits, zero new uploads
    const size_t n2 = kova_glyph_atlas_shape_run(
        atlas, "sans-serif", 16.0f, 1.0f, mixed.data(), mixed.size(), glyphs.data(), glyphs.size());
    check(n2 == n1, "deterministic glyph count on repeat");
    kova_glyph_atlas_stats_c_t stats2{};
    kova_glyph_atlas_get_stats(atlas, &stats2);
    check(stats2.upload_epoch == stats1.upload_epoch && stats2.cache_hits > stats1.cache_hits,
          "repeated shaping hits glyph atlas cache with zero redundant uploads");

    // Missing / Private-Use Supplementary glyph U+10FFFD diagnostic check
    const char pua_utf8[] = "\xF4\x8F\xBF\xBD"; // U+10FFFD
    std::array<kova_shaped_glyph_c_t, 8> pua_glyphs{};
    const size_t npua = kova_glyph_atlas_shape_run(
        atlas, "monospace", 14.0f, 1.0f, pua_utf8, 4, pua_glyphs.data(), pua_glyphs.size());
    check(npua >= 1, "unassigned PUA scalar shaped without crash");

    kova_glyph_atlas_destroy(atlas);
}

/* KOV-941 / KOV-943 / KOV-949: SurfaceSlot Capabilities, Move/Resize/DPI & Dual-Layer Compositing */
void test_surface_slots_and_2d_compositor() {
    kova_host_surface_caps_c_t appkit_child{}, win32_sub{}, gtk_wayland{};
    kova_query_host_surface_caps(KOVA_HOST_MACOS_APPKIT, KOVA_SURFACE_EMBEDDED_CHILD_VIEW, &appkit_child);
    kova_query_host_surface_caps(KOVA_HOST_WINDOWS_WIN32, KOVA_SURFACE_RESTRICTED_SUBWINDOW, &win32_sub);
    kova_query_host_surface_caps(KOVA_HOST_LINUX_GTK4_WAYLAND, KOVA_SURFACE_SHARED_TEXTURE, &gtk_wayland);
    check(appkit_child.arbitrary_z_order && appkit_child.rounded_clip, "AppKit embedded child NSView full compositing");
    check(!win32_sub.rounded_clip && !win32_sub.native_overlay_above, "Win32 child HWND restricted mode disclosed");
    check(gtk_wayland.fractional_dpi && gtk_wayland.native_overlay_above, "GTK4 Wayland shared texture capabilities");

    kova_ui_host_t* host = kova_ui_host_create(300.0f, 200.0f);
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_glyph_atlas_t* atlas = kova_glyph_atlas_create(512, 512);

    // Mount two embedded SurfaceSlots with different bounds, scissor clips, and opacities
    const uint32_t slot_a = kova_surface_slot_mount(
        dev, KOVA_HOST_MACOS_APPKIT, KOVA_SURFACE_EMBEDDED_CHILD_VIEW,
        {20.0f, 20.0f, 160.0f, 120.0f}, 1.0f, 1.0f);
    const uint32_t slot_b = kova_surface_slot_mount(
        dev, KOVA_HOST_LINUX_GTK4_WAYLAND, KOVA_SURFACE_SHARED_TEXTURE,
        {100.0f, 60.0f, 160.0f, 110.0f}, 1.0f, 0.5f);
    check(slot_a != 0 && slot_b != 0, "mounted two embedded surface slots");

    // Clip slot_a to x < 140
    check(kova_surface_slot_set_clip_and_opacity(dev, slot_a, {20.0f, 20.0f, 120.0f, 120.0f}, 1.0f),
          "set scissor clip on slot_a");

    kova_surface_slot_info_c_t info_a{}, info_b{};
    check(kova_surface_slot_get_info(dev, slot_a, &info_a) &&
              kova_surface_slot_get_info(dev, slot_b, &info_b),
          "query surface slot info");

    // Draw rounded rect + border + 2x2 image + glyph run into slot_a
    check(kova_gpu_clear_texture(dev, info_a.texture, {30, 144, 255, 255}), "fill slot_a blue");
    check(kova_render_2d_fill_rounded_rect(dev, info_a.texture, {12.0f, 12.0f, 96.0f, 48.0f}, 10.0f,
                                           {20, 30, 48, 255}),
          "draw rounded rect");
    check(kova_render_2d_stroke_border(dev, info_a.texture, {12.0f, 12.0f, 96.0f, 48.0f}, 10.0f, 2.0f,
                                       {80, 220, 160, 255}),
          "draw border");
    const std::array<uint8_t, 16> mini_img{
        255, 0, 0, 255, 0, 255, 0, 255,
        0, 0, 255, 255, 255, 255, 0, 255,
    };
    check(kova_render_2d_blit_rgba_image(dev, info_a.texture, {12.0f, 70.0f, 24.0f, 24.0f},
                                         mini_img.data(), 2, 2),
          "blit RGBA image");
    check(kova_render_2d_draw_glyph_run(dev, info_a.texture, atlas, "monospace", 14.0f, 18.0f, 42.0f,
                                        "KOVA", 4, {255, 255, 255, 255}),
          "draw glyph run from atlas");

    // Fill slot_b pure red (with 0.5 slot opacity)
    check(kova_gpu_clear_texture(dev, info_b.texture, {240, 40, 40, 255}), "fill slot_b red");

    std::vector<uint8_t> scene(300 * 200 * 4);
    check(kova_composite_surface_slots_rgba(dev, 300, 200, {16, 20, 28, 255}, scene.data(), scene.size()),
          "composite dual surface slots");

    // Pixel (5, 5): backdrop (16, 20, 28)
    check(scene[(5 * 300 + 5) * 4 + 0] == 16 && scene[(5 * 300 + 5) * 4 + 2] == 28, "backdrop preserved");
    // Pixel (160, 30): inside slot_a logical bounds (20..180) BUT clipped out by scissor_clip (20..140)!
    check(scene[(30 * 300 + 160) * 4 + 0] == 16 && scene[(30 * 300 + 160) * 4 + 2] == 28,
          "slot_a scissor clip prevents drawing past x=140");
    // Pixel (120, 120): overlap of slot_a blue (30, 144, 255) and 50% opacity slot_b red (240, 40, 40)
    const uint8_t ov_r = scene[(120 * 300 + 120) * 4 + 0];
    const uint8_t ov_b = scene[(120 * 300 + 120) * 4 + 2];
    check(ov_r > 120 && ov_b > 110, "50% opacity overlap blends red over blue");

    const size_t png_len = kova_composite_surface_slots_png(dev, 300, 200, {16, 20, 28, 255}, nullptr, 0);
    check(png_len > 100, "composited scene PNG generated");

    // Test HiDPI 2.0x move + resize & unmount
    check(kova_surface_slot_move_resize(dev, slot_a, {24.0f, 24.0f, 200.0f, 100.0f}, 2.0f),
          "move & resize slot_a to 2.0x HiDPI");
    check(kova_surface_slot_get_info(dev, slot_a, &info_a) &&
              info_a.pixel_width == 400 && info_a.pixel_height == 200,
          "2.0x HiDPI backing texture resized to 400x200");
    check(kova_surface_slot_unmount(dev, slot_a) && !kova_surface_slot_unmount(dev, slot_a),
          "unmount releases slot texture cleanly");

    kova_glyph_atlas_destroy(atlas);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}


/* PR-02 (R5-2): Atlas Packing Bounds (Oversized + Exhausted Space) & Cache Hit Preservation */
void test_glyph_atlas_packing_bounds_and_cache() {
    kova_glyph_atlas_t* atlas = kova_glyph_atlas_create(64, 64);
    check(atlas != nullptr, "create 64x64 glyph atlas");

    // 1. Oversized unpackable glyphs must not publish invalid rects or mutate shelf/upload state,
    //    while preserving positive horizontal advances for text layout.
    std::array<kova_shaped_glyph_c_t, 8> big_glyphs{};
    const size_t nbig = kova_glyph_atlas_shape_run(
        atlas, "sans-serif", 96.0f, 1.0f, "MW", 2, big_glyphs.data(), big_glyphs.size());
    check(nbig >= 1, "oversized run still shapes glyphs");
    for (size_t i = 0; i < nbig; ++i) {
        check(big_glyphs[i].x_advance > 0.0f, "oversized glyph preserves positive advance");
        check(big_glyphs[i].atlas_w == 0 && big_glyphs[i].atlas_h == 0 &&
                  big_glyphs[i].atlas_x == 0 && big_glyphs[i].atlas_y == 0,
              "oversized unpackable glyph publishes empty atlas rect");
    }
    kova_glyph_atlas_stats_c_t st0{};
    kova_glyph_atlas_get_stats(atlas, &st0);
    check(st0.cache_misses == 0 && st0.upload_epoch == 0,
          "failed oversized packing does not increment misses or upload_epoch");

    // 2. Normal packing after failed oversized pack still succeeds, stays in-bounds, and hits cache on repeat.
    std::array<kova_shaped_glyph_c_t, 16> ok_glyphs{};
    const size_t nok1 = kova_glyph_atlas_shape_run(
        atlas, "monospace", 12.0f, 1.0f, "Kova", 4, ok_glyphs.data(), ok_glyphs.size());
    check(nok1 >= 4, "normal run shapes after oversized failure");
    uint32_t packed_ok = 0;
    for (size_t i = 0; i < nok1; ++i) {
        check(ok_glyphs[i].x_advance > 0.0f, "normal glyph positive advance");
        if (ok_glyphs[i].atlas_w > 0 || ok_glyphs[i].atlas_h > 0) {
            check(ok_glyphs[i].atlas_w > 0 && ok_glyphs[i].atlas_h > 0 &&
                      ok_glyphs[i].atlas_x + ok_glyphs[i].atlas_w <= 64u &&
                      ok_glyphs[i].atlas_y + ok_glyphs[i].atlas_h <= 64u,
                  "packed glyph rect lies strictly inside 64x64 atlas");
            packed_ok += 1;
        }
    }
    check(packed_ok >= 4, "normal glyphs pack cleanly into 64x64 atlas");
    kova_glyph_atlas_stats_c_t st1{};
    kova_glyph_atlas_get_stats(atlas, &st1);
    check(st1.cache_misses > 0 && st1.upload_epoch > 0, "normal glyphs populate atlas");

    const size_t nok2 = kova_glyph_atlas_shape_run(
        atlas, "monospace", 12.0f, 1.0f, "Kova", 4, ok_glyphs.data(), ok_glyphs.size());
    check(nok2 == nok1, "repeat run count matches");
    kova_glyph_atlas_stats_c_t st2{};
    kova_glyph_atlas_get_stats(atlas, &st2);
    check(st2.upload_epoch == st1.upload_epoch && st2.cache_hits > st1.cache_hits,
          "repeat run hits atlas cache with zero redundant uploads");

    // 3. Exhaust remaining 64x64 atlas capacity: all published rects stay in-bounds and overflowed glyphs stay empty.
    const std::string_view full_text =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!@#$%^&*()";
    std::array<kova_shaped_glyph_c_t, 96> fill_glyphs{};
    const size_t nfill = kova_glyph_atlas_shape_run(
        atlas, "sans-serif", 16.0f, 1.0f, full_text.data(), full_text.size(),
        fill_glyphs.data(), fill_glyphs.size());
    check(nfill >= full_text.size(), "atlas exhaustion run shapes all characters");
    uint32_t overflow_empty = 0;
    for (size_t i = 0; i < nfill; ++i) {
        check(fill_glyphs[i].x_advance > 0.0f, "exhausted-atlas glyph preserves advance");
        if (fill_glyphs[i].atlas_w == 0 && fill_glyphs[i].atlas_h == 0) {
            check(fill_glyphs[i].atlas_x == 0 && fill_glyphs[i].atlas_y == 0,
                  "unpacked glyph has zeroed atlas origin");
            overflow_empty += 1;
        } else {
            check(fill_glyphs[i].atlas_w > 0 && fill_glyphs[i].atlas_h > 0 &&
                      fill_glyphs[i].atlas_x + fill_glyphs[i].atlas_w <= 64u &&
                      fill_glyphs[i].atlas_y + fill_glyphs[i].atlas_h <= 64u,
                  "every packed glyph rect stays inside 64x64 atlas");
        }
    }
    check(overflow_empty > 0, "64x64 atlas exercises remaining-space exhaustion");

    // Rendering an oversized unpackable run onto a texture must succeed cleanly without OOB reads.
    kova_ui_host_t* host = kova_ui_host_create(128.0f, 128.0f);
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_gpu_texture_handle_c_t tex{};
    check(kova_gpu_texture_create(dev, 128, 128, &tex), "create scratch texture for oversized glyph draw");
    check(kova_gpu_clear_texture(dev, tex, {16, 16, 20, 255}), "clear scratch texture");
    check(kova_render_2d_draw_glyph_run(dev, tex, atlas, "sans-serif", 96.0f, 8.0f, 96.0f, "MW", 2,
                                        {255, 255, 255, 255}),
          "draw oversized unpackable run without OOB");

    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
    kova_glyph_atlas_destroy(atlas);
}

/* PR-02 (R5-2): MonoGrid Ring Addressing, Geometry Changes, Seam Draws & Negative-Bearing Clipping */
void test_mono_grid_ring_addressing_and_negative_bearing() {
    constexpr uint32_t kCols = 16;
    constexpr uint32_t kRows = 8;
    constexpr uint32_t kW = 160;
    constexpr uint32_t kH = 128;
    constexpr uint32_t kBg = 0x12161EFFu;

    kova_ui_host_t* host = kova_ui_host_create(static_cast<float>(kW), static_cast<float>(kH));
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_pal_mono_font_t* font = kova_pal_mono_font_create("monospace", 14.0f, 1.0f);
    check(host != nullptr && dev != nullptr && font != nullptr, "create host, device, mono font");

    kova_gpu_texture_handle_c_t tex_inc{}, tex_ref{};
    check(kova_gpu_texture_create(dev, kW, kH, &tex_inc) && kova_gpu_texture_create(dev, kW, kH, &tex_ref),
          "create incremental and reference textures");

    auto make_row_content = [](uint16_t row, uint32_t content_id,
                               std::vector<kova_mono_bg_span_c_t>& spans,
                               std::vector<kova_mono_glyph_inst_c_t>& glyphs) {
        const uint32_t span_col =
            ((0x30u + (content_id * 29u) % 160u) << 24) |
            ((0x40u + (content_id * 53u) % 160u) << 16) |
            ((0x50u + (content_id * 71u) % 160u) << 8) | 0xFFu;
        spans.push_back({row, 0, 10, 0, span_col, 0.0f});
        spans.push_back({row, 10, 5, 1, 0xC84060A0u, 4.0f});
        // First-column glyphs across regular/bold/italic/underline styles exercise negative bearing clipping.
        static constexpr uint32_t kCol0Cps[4] = {'j', 'f', 'g', '/'};
        const uint8_t st = static_cast<uint8_t>((content_id & 3u) | ((content_id & 1u) ? 4u : 0u));
        glyphs.push_back({kCol0Cps[content_id & 3u], 0, row, 0xF0F4FFFFu, 1, st, 0});
        glyphs.push_back({static_cast<uint32_t>('A' + (content_id % 26u)), 2, row, 0x80E0FFFFu, 1, 1, 0});
        glyphs.push_back({static_cast<uint32_t>('0' + (content_id % 10u)), 4, row, 0xFFE080FFu, 1, 4, 0});
        // Color emoji codepoint (renders via color_slab when emoji font is present, mono fallback otherwise).
        glyphs.push_back({0x1F600u, 6, row, 0xFFFFFFFFu, 2, 0, 0});
    };

    auto make_batch = [&](float pad, float cell_h, bool full_clear, const uint64_t* dirty_mask,
                          const std::vector<kova_mono_bg_span_c_t>& spans,
                          const std::vector<kova_mono_glyph_inst_c_t>& glyphs) {
        kova_mono_grid_batch_c_t b{};
        b.cols = kCols;
        b.rows = kRows;
        b.padding_px = pad;
        b.cell_w_px = 10.0f;
        b.cell_h_px = cell_h;
        b.baseline_px = std::min(12.0f, cell_h - 2.0f);
        b.default_bg_rgba8 = kBg;
        b.full_clear = full_clear;
        b.dirty_row_bitset = dirty_mask;
        b.dirty_bitset_words = dirty_mask ? 1u : 0u;
        b.bg_spans = spans.empty() ? nullptr : spans.data();
        b.bg_span_count = static_cast<uint32_t>(spans.size());
        b.glyphs = glyphs.empty() ? nullptr : glyphs.data();
        b.glyph_count = static_cast<uint32_t>(glyphs.size());
        return b;
    };

    // 1. Initial full draw (pad = 0, cell_h = 16) including col=0 negative-bearing italic glyphs.
    std::vector<kova_mono_bg_span_c_t> init_spans;
    std::vector<kova_mono_glyph_inst_c_t> init_glyphs;
    for (uint16_t r = 0; r < kRows; ++r) make_row_content(r, r, init_spans, init_glyphs);
    const auto b_init = make_batch(0.0f, 16.0f, true, nullptr, init_spans, init_glyphs);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_inc, font, &b_init), "initial full draw into tex_inc");

    // 2. Scroll +2 rows on compatible integer geometry -> ring activates (origin_y = 32, seam at logical y = 96).
    std::vector<kova_mono_bg_span_c_t> scroll_spans;
    std::vector<kova_mono_glyph_inst_c_t> scroll_glyphs;
    make_row_content(6, 8, scroll_spans, scroll_glyphs);
    make_row_content(7, 9, scroll_spans, scroll_glyphs);
    const uint64_t dirty_scroll = (1ull << 6) | (1ull << 7);
    const auto b_scroll = make_batch(0.0f, 16.0f, false, &dirty_scroll, scroll_spans, scroll_glyphs);
    const kova_mono_grid_scroll_c_t sc_up{2, 0, kRows, 0};
    check(kova_pal_draw_mono_grid_to_texture_scroll(dev, tex_inc, font, &b_scroll, &sc_up),
          "ring scroll +2 rows");
    check(kova_pal_texture_is_ring_active(dev, tex_inc),
          "compatible integer geometry keeps ring scroll fast path active");

    // 3. Incremental draw on rows 5 & 6 right across the ring seam (y=80..96 and y=96..112).
    std::vector<kova_mono_bg_span_c_t> seam_spans;
    std::vector<kova_mono_glyph_inst_c_t> seam_glyphs;
    make_row_content(5, 15, seam_spans, seam_glyphs);
    make_row_content(6, 16, seam_spans, seam_glyphs);
    const uint64_t dirty_seam = (1ull << 5) | (1ull << 6);
    const auto b_seam = make_batch(0.0f, 16.0f, false, &dirty_seam, seam_spans, seam_glyphs);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_inc, font, &b_seam),
          "incremental draw adjacent to ring seam");
    check(kova_pal_texture_is_ring_active(dev, tex_inc),
          "compatible incremental draw preserves active ring");

    // Independent full redraw of the exact logical final state (rows: 2,3,4,5,6,15,16,9) into tex_ref.
    std::vector<kova_mono_bg_span_c_t> ref_spans;
    std::vector<kova_mono_glyph_inst_c_t> ref_glyphs;
    const uint32_t expected_ids[kRows] = {2, 3, 4, 5, 6, 15, 16, 9};
    for (uint16_t r = 0; r < kRows; ++r) make_row_content(r, expected_ids[r], ref_spans, ref_glyphs);
    const auto b_ref = make_batch(0.0f, 16.0f, true, nullptr, ref_spans, ref_glyphs);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_ref, font, &b_ref), "independent full redraw into tex_ref");

    std::vector<uint8_t> rgba_inc(static_cast<size_t>(kW) * kH * 4u, 0);
    std::vector<uint8_t> rgba_ref(static_cast<size_t>(kW) * kH * 4u, 0);
    check(kova_gpu_texture_readback_rgba(dev, tex_inc, rgba_inc.data(), rgba_inc.size()) &&
              kova_gpu_texture_readback_rgba(dev, tex_ref, rgba_ref.data(), rgba_ref.size()),
          "readback ring incremental and full redraw textures");
    check(rgba_inc == rgba_ref, "ring incremental output matches independent full redraw pixel-for-pixel");

    // 4. Integer padding change (0 -> 4) while ring is active: row 5 [84, 100) straddles old seam y=96.
    std::vector<uint8_t> linear_ref = rgba_ref;
    std::vector<kova_mono_bg_span_c_t> pad_spans;
    std::vector<kova_mono_glyph_inst_c_t> pad_glyphs;
    make_row_content(5, 21, pad_spans, pad_glyphs);
    make_row_content(6, 22, pad_spans, pad_glyphs);
    const uint64_t dirty_pad = (1ull << 5) | (1ull << 6);
    const auto b_pad = make_batch(4.0f, 16.0f, false, &dirty_pad, pad_spans, pad_glyphs);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_inc, font, &b_pad),
          "incremental draw after integer padding change");
    check(!kova_pal_texture_is_ring_active(dev, tex_inc),
          "incompatible integer padding change materializes active ring");
    check(kova_pal_draw_mono_grid_rgba(linear_ref.data(), kW, kH, kW * 4u, font, &b_pad),
          "linear reference draw after integer padding change");
    check(kova_gpu_texture_readback_rgba(dev, tex_inc, rgba_inc.data(), rgba_inc.size()),
          "readback after integer padding change");
    check(rgba_inc == linear_ref, "integer padding change matches linear reference pixel-for-pixel");

    // 5. Re-establish active ring (pad = 0, cell_h = 16, origin_y = 32), then change integer cell_h (16 -> 14):
    //    row 6 [84, 98) directly straddles old seam y=96.
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_inc, font, &b_init), "reset full grid before cell_h change");
    check(kova_pal_draw_mono_grid_to_texture_scroll(dev, tex_inc, font, &b_scroll, &sc_up),
          "re-activate ring before cell_h change");
    check(kova_pal_texture_is_ring_active(dev, tex_inc), "ring re-activated");
    check(kova_gpu_texture_readback_rgba(dev, tex_inc, linear_ref.data(), linear_ref.size()),
          "snapshot linear reference before cell_h change");

    std::vector<kova_mono_bg_span_c_t> ch_spans;
    std::vector<kova_mono_glyph_inst_c_t> ch_glyphs;
    make_row_content(6, 31, ch_spans, ch_glyphs);
    make_row_content(7, 32, ch_spans, ch_glyphs);
    const uint64_t dirty_ch = (1ull << 6) | (1ull << 7);
    const auto b_ch = make_batch(0.0f, 14.0f, false, &dirty_ch, ch_spans, ch_glyphs);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_inc, font, &b_ch),
          "incremental draw after integer cell_h change");
    check(!kova_pal_texture_is_ring_active(dev, tex_inc),
          "incompatible integer cell_h change materializes active ring");
    check(kova_pal_draw_mono_grid_rgba(linear_ref.data(), kW, kH, kW * 4u, font, &b_ch),
          "linear reference draw after integer cell_h change");
    check(kova_gpu_texture_readback_rgba(dev, tex_inc, rgba_inc.data(), rgba_inc.size()),
          "readback after integer cell_h change");
    check(rgba_inc == linear_ref, "integer cell_h change matches linear reference pixel-for-pixel");

    kova_pal_mono_font_destroy(font);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

} // namespace

int main() {
    test_native_pkg_matrix_and_runtime_probe();
    test_shared_gpu_device_triangle_and_loss();
    test_harfbuzz_glyph_atlas_shaping();
    test_surface_slots_and_2d_compositor();
    test_glyph_atlas_packing_bounds_and_cache();
    test_mono_grid_ring_addressing_and_negative_bearing();
    std::puts("PASS: App Infra Stage 1 native & PAL C11 ABI tests passed");
    return 0;
}
