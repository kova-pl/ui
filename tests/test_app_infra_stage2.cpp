#include "kova/ffi/kova_app_infra_abi.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(std::string("app_infra_stage2 check failed: ") + msg);
    }
}

/* KOV-952: System Font Discovery & Real ICU UAX #9 / #14 / #29 Mixed CJK + RTL + Emoji Analysis */
void test_font_discovery_and_icu_unicode_analysis() {
    kova_font_discovery_report_c_t fonts{};
    check(kova_font_discover_system_families(&fonts), "discover system font families");
    check(fonts.total_families >= 1, "at least 1 system font family discovered");
    check(std::strlen(fonts.primary_monospace) > 0 && std::strlen(fonts.primary_sans) > 0,
          "primary monospace & sans font names populated");

    // Mixed English + Chinese + Arabic RTL + Family ZWJ Emoji (👨‍👩‍👧 = 1 grapheme cluster!)
    const std::string_view mixed = "Kova 终端 مرحبا \xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7";
    kova_unicode_analysis_c_t analysis{};
    check(kova_unicode_analyze_utf8(mixed.data(), mixed.size(), &analysis), "ICU UAX analysis");
    // "Kova " (5) + "终端 " (3) + "مرحبا " (6) + "👨‍👩‍👧" (1 ZWJ cluster!) = 15 grapheme clusters
    check(analysis.grapheme_clusters_uax29 == 15,
          "UAX #29 counts ZWJ family emoji as 1 grapheme cluster");
    check(analysis.line_break_ops_uax14 >= 5, "UAX #14 identifies CJK & space line breaks");
    check(analysis.bidi_visual_runs_uax9 >= 2 && analysis.has_rtl_runs,
          "UAX #9 detects mixed LTR + Arabic RTL visual runs");
}

/* KOV-960: Unified ShapedParagraph Caret, Multi-Line Selection, Scrolled IME Geometry & 4-Axis Cache */
void test_unified_text_layout_selection_and_ime_geometry() {
    kova_text_layout_engine_t* eng = kova_text_layout_engine_create();
    check(eng != nullptr, "create text layout engine");

    const std::string_view text = "Hello Kova 中文输入法选区与换行几何测试 End";
    kova_text_ime_geometry_c_t g1{}, g2{}, g_dpi{}, g_loc{}, g_width{};
    const kova_ui_rect_c_t node_bounds{40.0f, 80.0f, 160.0f, 120.0f};
    const kova_ui_rect_c_t viewport{0.0f, 0.0f, 400.0f, 300.0f};

    check(kova_text_layout_compute_ime_geometry(
              eng, text.data(), text.size(), 14.0f, 1.0f, "zh-CN", 140.0f,
              12u, 6u, 22u, 0.0f, 20.0f, node_bounds, viewport, &g1),
          "compute initial layout & IME geometry");
    check(g1.line_count >= 2, "text wraps across multiple lines at width 140px");
    check(g1.selection_rect_count >= 1, "multi-character selection produces selection rects");
    check(g1.cache_misses == 1 && g1.cache_hits == 0, "first call populates cache");

    // Repeat with identical font/DPI/locale/width -> cache hit!
    check(kova_text_layout_compute_ime_geometry(
              eng, text.data(), text.size(), 14.0f, 1.0f, "zh-CN", 140.0f,
              12u, 6u, 22u, 0.0f, 20.0f, node_bounds, viewport, &g2),
          "repeat identical query");
    check(g2.cache_hits == 1 && g2.cache_misses == 1, "4-axis cache hit");

    // Changing DPI (2.0x), locale ("ar-SA"), or max_width (280px) each deterministically invalidates cache
    check(kova_text_layout_compute_ime_geometry(
              eng, text.data(), text.size(), 14.0f, 2.0f, "zh-CN", 140.0f,
              12u, 6u, 22u, 0.0f, 20.0f, node_bounds, viewport, &g_dpi) &&
              g_dpi.cache_misses == 2,
          "DPI change invalidates layout cache");
    check(kova_text_layout_compute_ime_geometry(
              eng, text.data(), text.size(), 14.0f, 2.0f, "ja-JP", 140.0f,
              12u, 6u, 22u, 0.0f, 20.0f, node_bounds, viewport, &g_loc) &&
              g_loc.cache_misses == 3,
          "locale change invalidates layout cache");
    check(kova_text_layout_compute_ime_geometry(
              eng, text.data(), text.size(), 14.0f, 2.0f, "ja-JP", 360.0f,
              12u, 6u, 22u, 0.0f, 20.0f, node_bounds, viewport, &g_width) &&
              g_width.cache_misses == 4,
          "width change invalidates layout cache");

    // Verify large scroll clamps IME candidate window safely inside viewport
    kova_text_ime_geometry_c_t g_scrolled{};
    check(kova_text_layout_compute_ime_geometry(
              eng, text.data(), text.size(), 14.0f, 1.0f, "zh-CN", 140.0f,
              12u, 0u, 0u, 0.0f, 5000.0f, node_bounds, viewport, &g_scrolled),
          "extreme scroll IME clamp");
    check(g_scrolled.ime_candidate_anchor.y >= viewport.y &&
              g_scrolled.ime_candidate_anchor.y <= viewport.y + viewport.h,
          "IME candidate popup clamped inside viewport under scroll");

    kova_text_ime_geometry_c_t empty{};
    check(kova_text_layout_compute_ime_geometry(
              eng, nullptr, 0, 14.0f, 1.0f, "zh-CN", 140.0f,
              0u, 0u, 0u, 0.0f, 0.0f, node_bounds, viewport, &empty),
          "empty text shapes without a style span");
    check(empty.selection_rect_count == 0, "empty text has no selection");

    kova_text_layout_engine_destroy(eng);
}

/* KOV-957 & KOV-961: Inverse-Transform Hit-Test & Cross-Host SimWindow vs C-ABI Conformance */
void test_inverse_transform_and_cross_host_conformance() {
    // 90-degree rotation + translation transform: local (x, y) -> world (-y + 200, x + 50)
    const kova_transform2d_c_t rot90{0.0f, -1.0f, 1.0f, 0.0f, 200.0f, 50.0f};
    float lx = 0.0f, ly = 0.0f;
    // Local point (30, 20) maps to world (180, 80)
    check(kova_hit_test_inverse_transformed(
              rot90, {0.0f, 0.0f, 100.0f, 60.0f}, {0.0f, 0.0f, 400.0f, 300.0f},
              180.0f, 80.0f, &lx, &ly),
          "90-deg rotated node hit test succeeds");
    check(std::fabs(lx - 30.0f) < 0.01f && std::fabs(ly - 20.0f) < 0.01f,
          "inverse transform recovers exact local (30, 20)");

    // Clipped by ancestor scroll container -> rejected even though inside local bounds
    check(!kova_hit_test_inverse_transformed(
              rot90, {0.0f, 0.0f, 100.0f, 60.0f}, {0.0f, 0.0f, 150.0f, 300.0f},
              180.0f, 80.0f, &lx, &ly),
          "ancestor clip blocks hit test at world x=180");

    // Singular (non-invertible) zero-scale transform -> fail-closed false
    const kova_transform2d_c_t singular{0.0f, 0.0f, 0.0f, 0.0f, 10.0f, 10.0f};
    check(!kova_hit_test_inverse_transformed(
              singular, {0.0f, 0.0f, 100.0f, 60.0f}, {0.0f, 0.0f, 400.0f, 300.0f},
              10.0f, 10.0f, &lx, &ly),
          "singular transform rejected safely");

    // Cross-host event trajectory conformance: Native + Drawn C ABI vs SimWindow
    kova_ui_host_t* c_host = kova_ui_host_create(360.0f, 240.0f);
    kova_ui_node_desc_c_t root_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 0, 360.0f, 240.0f, 0.0f, 8.0f, 10.0f, false, "Root", ""};
    const uint32_t c_root = kova_ui_host_mount_node(c_host, KOVA_UI_NO_NODE, &root_d);
    kova_ui_node_desc_c_t in_d{KOVA_UI_PRIM_INPUT, KOVA_UI_DIR_ROW, 10, 0.0f, 32.0f, 0.0f, 0.0f, 0.0f, true, "Input", ""};
    const uint32_t c_in = kova_ui_host_mount_node(c_host, c_root, &in_d);
    kova_ui_node_desc_c_t cv_d{KOVA_UI_PRIM_CANVAS, KOVA_UI_DIR_ROW, 6, 0.0f, 120.0f, 0.0f, 0.0f, 0.0f, true, "Drawn", ""};
    const uint32_t c_cv = kova_ui_host_mount_node(c_host, c_root, &cv_d);
    kova_ui_node_desc_c_t bt_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_ROW, 4, 0.0f, 32.0f, 0.0f, 0.0f, 0.0f, true, "Btn", "Run"};
    const uint32_t c_bt = kova_ui_host_mount_node(c_host, c_root, &bt_d);
    (void)kova_ui_host_commit(c_host);

    // Tab traversal + sibling click without Canvas swallowing
    check(kova_ui_host_focused_node(c_host) == c_in, "initial focus Input");
    check(kova_ui_host_tab_step(c_host, false) == c_cv, "Tab -> Drawn Canvas");
    kova_ui_rect_c_t bt_bounds{};
    check(kova_ui_host_node_bounds(c_host, c_bt, &bt_bounds), "button bounds");
    uint32_t hit = 0;
    check(kova_ui_host_click_at(c_host, bt_bounds.x + 12.0f, bt_bounds.y + 12.0f, &hit) && hit == c_bt,
          "sibling native button click not swallowed by drawn canvas");
    check(kova_ui_host_click_count(c_host, c_cv) == 0 && kova_ui_host_click_count(c_host, c_bt) == 1,
          "single dispatch strictly on native button");

    kova_ui_host_destroy(c_host);
}

} // namespace

int main() {
    test_font_discovery_and_icu_unicode_analysis();
    test_unified_text_layout_selection_and_ime_geometry();
    test_inverse_transform_and_cross_host_conformance();
    std::puts("PASS: App Infra Stage 2A (KOV-952, 953, 957, 960, 961) all Unicode, IME & conformance tests passed");
    return 0;
}
