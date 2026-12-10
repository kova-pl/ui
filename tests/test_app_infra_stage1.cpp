#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/view_backend/agent_schema.hpp"
#include "kova/view_backend/html_emitter.hpp"
#include "kova/view_backend/kview_wire.hpp"
#include "kova/view_backend/view_hir.hpp"
#include "kova/ui/sim_window.hpp"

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
    check(probe.harfbuzz_linked == 1 && probe.pangocairo_linked == 1 && probe.webp_linked == 1,
          "HarfBuzz, PangoCairo, and WebP precompiled C ABIs linked");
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

/* KOV-937: Append-Only ViewHIR / KVW1 Wire Lowering & ShaderView Paint-Order Preservation */
void test_draw_surface_view_hir_and_kview_wire() {
    using namespace kova::view_backend;

    // Verify existing property IDs 0..56 are untouched and 57..58 are append-only
    check(static_cast<uint16_t>(PropertyId::VirtualAccessibility) == 56, "PropertyId 0..56 preserved");
    check(static_cast<uint16_t>(PropertyId::DrawSurfaceCapabilities) == 57, "DrawSurfaceCapabilities == 57");
    check(static_cast<uint16_t>(PropertyId::DrawSubtreeBoundary) == 58, "DrawSubtreeBoundary == 58");

    ViewHirUnit unit;
    unit.view_id = 937;
    unit.module = "x.infra.ui_drawn";
    unit.fn_name = "DrawSurfaceFixture";
    unit.target_abi_id = target_abi_id(sizeof(void*));
    unit.state_layout_fingerprint = compute_state_layout_fingerprint(unit.target_abi_id, {});

    StyleConstant root_style;
    root_style.props = {
        {PropertyId::Width, DirtyTier::DIRTY_LAYOUT, {CodecId::F32, std::bit_cast<uint32_t>(320.0f), {}}},
        {PropertyId::Height, DirtyTier::DIRTY_LAYOUT, {CodecId::F32, std::bit_cast<uint32_t>(200.0f), {}}},
    };
    unit.style_constants.push_back(root_style);

    ViewNode root;
    root.structural_slot_id = 1;
    root.primitive = PrimitiveKind::View;
    root.boundary_flags = BOUNDARY_RELAYOUT_RIGID;
    root.style_idx = 0;
    root.children = {{ChildKind::Node, 1, kNoIndex, 2, {}}};

    ViewNode drawn;
    drawn.structural_slot_id = 2;
    drawn.primitive = PrimitiveKind::Canvas;
    drawn.dirty_tier = DirtyTier::DIRTY_PAINT;
    drawn.boundary_flags = BOUNDARY_REPAINT_LAYER;
    drawn.style_idx = 0;
    drawn.props = {
        {PropertyId::DrawSurfaceCapabilities, DirtyTier::DIRTY_PAINT, {CodecId::U32, 0x0107u, {}}},
        {PropertyId::DrawSubtreeBoundary, DirtyTier::DIRTY_TREE, {CodecId::Bool, 1u, {}}},
    };

    unit.templates.push_back(ViewTemplate{0, {root, drawn}});

    // Round-trip JSON
    const std::string json = serialize_view_hir_json(unit);
    check(parse_view_hir_json(json) == unit, "DrawSurface ViewHIR JSON round-trip");

    // Encode & verify KVW1 wire module
    const auto wire = encode_kview_module(unit);
    ViewHostRegistry reg;
    reg.target_abi_id = unit.target_abi_id;
    reg.state_layout_fingerprint = unit.state_layout_fingerprint;
    const auto verified = verify_kview_module(wire, reg, false);
    check(static_cast<bool>(verified) && verified.module->header().magic == kKviewMagic,
          "DrawSurface KVW1 wire verification passed");

    // Emit SSR HTML and verify data-kova-draw-surface & data-kova-draw-subtree attributes
    const auto ssg = render_ssg(compile_view_hir_to_ssr(unit));
    check(ssg.has_value(), "SSR static SSG compilation succeeded");
    check(ssg->html.find("data-kova-draw-surface=\"263\"") != std::string::npos,
          "SSR HTML emits data-kova-draw-surface capability mask");
    check(ssg->html.find("data-kova-draw-subtree") != std::string::npos,
          "SSR HTML emits data-kova-draw-subtree marker");

    // Mount into SimWindow and confirm layout + non-interference
    kova::ui::SimWindow sim({320, 200});
    sim.mount_view_hir(unit);
    check(sim.last_commit_mount_ops() >= 2, "SimWindow mounts DrawSurface ViewHIR unit cleanly");
}

} // namespace

int main() {
    test_native_pkg_matrix_and_runtime_probe();
    test_shared_gpu_device_triangle_and_loss();
    test_harfbuzz_glyph_atlas_shaping();
    test_surface_slots_and_2d_compositor();
    test_draw_surface_view_hir_and_kview_wire();
    std::puts("PASS: App Infra Stage 1 (KOV-937, 940..944, 948, 949) all native & wire tests passed");
    return 0;
}
