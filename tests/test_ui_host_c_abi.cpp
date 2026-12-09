#include "kova/ffi/kova_ui_host_abi.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

void test_hybrid_drawn_vertical_slice_c_abi() {
    check(kova_ui_host_abi_version() == KOVA_UI_ABI_VERSION, "ABI version mismatch");

    kova_ui_host_t* host = kova_ui_host_create(420.0f, 280.0f);
    check(host != nullptr, "create host");

    // Root Column container: padding 12, gap 8
    kova_ui_node_desc_c_t root_desc{};
    root_desc.primitive = KOVA_UI_PRIM_VIEW;
    root_desc.direction = KOVA_UI_DIR_COLUMN;
    root_desc.width = 420.0f;
    root_desc.height = 280.0f;
    root_desc.gap = 8.0f;
    root_desc.padding = 12.0f;
    root_desc.name = "HybridPanel";
    const uint32_t root = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root_desc);
    check(root != KOVA_UI_NO_NODE, "mount root");

    // 1. Header Text
    kova_ui_node_desc_c_t title_desc{};
    title_desc.primitive = KOVA_UI_PRIM_TEXT;
    title_desc.height = 24.0f;
    title_desc.text = "Telemetry Metrics";
    const uint32_t title = kova_ui_host_mount_node(host, root, &title_desc);
    check(title != KOVA_UI_NO_NODE, "mount title");

    // 2. Native Input (focusable #1)
    kova_ui_node_desc_c_t input_desc{};
    input_desc.primitive = KOVA_UI_PRIM_INPUT;
    input_desc.height = 32.0f;
    input_desc.role = 10; // Role::TextBox
    input_desc.focusable = true;
    input_desc.name = "Metrics Filter";
    input_desc.text = "";
    const uint32_t input = kova_ui_host_mount_node(host, root, &input_desc);
    check(input != KOVA_UI_NO_NODE, "mount native input");

    // 3. Embedded Self-Drawn GPU/Canvas Chart Surface (focusable #2)
    kova_ui_node_desc_c_t chart_desc{};
    chart_desc.primitive = KOVA_UI_PRIM_CANVAS;
    chart_desc.height = 140.0f;
    chart_desc.role = 6; // Role::Image
    chart_desc.focusable = true;
    chart_desc.name = "Latency Distribution Chart";
    const uint32_t chart = kova_ui_host_mount_node(host, root, &chart_desc);
    check(chart != KOVA_UI_NO_NODE, "mount drawn chart");

    // 4. Native Sibling Button (focusable #3)
    kova_ui_node_desc_c_t btn_desc{};
    btn_desc.primitive = KOVA_UI_PRIM_VIEW;
    btn_desc.height = 32.0f;
    btn_desc.role = 4; // Role::Button
    btn_desc.focusable = true;
    btn_desc.name = "Reset Filter";
    btn_desc.text = "Reset Filter";
    const uint32_t button = kova_ui_host_mount_node(host, root, &btn_desc);
    check(button != KOVA_UI_NO_NODE, "mount native button");

    check(kova_ui_host_commit(host) == 1, "first commit epoch");

    // Verify parent Flex layout bounds for Native Input, Drawn Chart, and Native Button
    kova_ui_rect_c_t in_rect{}, chart_rect{}, btn_rect{};
    check(kova_ui_host_node_bounds(host, input, &in_rect), "input bounds");
    check(kova_ui_host_node_bounds(host, chart, &chart_rect), "chart bounds");
    check(kova_ui_host_node_bounds(host, button, &btn_rect), "button bounds");
    check(std::fabs(chart_rect.w - 396.0f) < 0.5f && std::fabs(chart_rect.h - 140.0f) < 0.5f,
          "parent allocated exact 396x140 bounds to drawn chart");
    check(in_rect.y < chart_rect.y && chart_rect.y < btn_rect.y,
          "vertical flow order Input -> Drawn Chart -> Button");

    // Paint self-drawn bars into the chart surface & verify real offscreen RGBA pixels
    const std::array<kova_ui_draw_bar_c_t, 3> bars{{
        {{10.0f, 40.0f, 80.0f, 90.0f}, {56, 173, 250, 255}, 0.0f, "p50: 1.2ms"},
        {{110.0f, 20.0f, 80.0f, 110.0f}, {40, 210, 140, 255}, 0.0f, "p95: 3.4ms"},
        {{210.0f, 60.0f, 80.0f, 70.0f}, {245, 166, 35, 255}, 0.0f, "p99: 6.1ms"},
    }};
    check(kova_ui_host_paint_drawn_bars(host, chart, {18, 23, 36, 255}, bars.data(), bars.size()),
          "paint drawn bars");

    kova_ui_rgba_c_t bg_px{}, bar1_px{}, bar2_px{};
    check(kova_ui_host_sample_drawn_pixel(host, chart, 4, 4, &bg_px), "sample background pixel");
    check(kova_ui_host_sample_drawn_pixel(host, chart, 30, 70, &bar1_px), "sample bar 1 pixel");
    check(kova_ui_host_sample_drawn_pixel(host, chart, 130, 50, &bar2_px), "sample bar 2 pixel");
    check(bg_px.r == 18 && bg_px.g == 23 && bg_px.b == 36, "offscreen background pixel exact");
    check(bar1_px.r == 56 && bar1_px.g == 173 && bar1_px.b == 250, "offscreen bar 1 pixel exact");
    check(bar2_px.r == 40 && bar2_px.g == 210 && bar2_px.b == 140, "offscreen bar 2 pixel exact");

    // Verify keyboard Tab focus ring: Native Input -> Drawn Chart -> Native Button -> Native Input
    check(kova_ui_host_focused_node(host) == input, "initial focus on native input");
    check(kova_ui_host_input_text(host, input, "latency", 7), "type in native input");
    char text_buf[64]{};
    check(kova_ui_host_get_text(host, input, text_buf, sizeof(text_buf)) == 7 &&
              std::string_view(text_buf) == "latency",
          "native input retains typed text");

    check(kova_ui_host_tab_step(host, false) == chart, "Tab moves focus from Input to Drawn Chart");
    check(kova_ui_host_tab_step(host, false) == button, "Tab moves focus from Drawn Chart to Native Button");
    check(kova_ui_host_tab_step(host, false) == input, "Tab wraps back to Native Input");
    check(kova_ui_host_tab_step(host, true) == button, "Shift+Tab moves backward to Native Button");

    // Verify pointer hit-testing and click routing across Drawn Chart vs Native Button
    uint32_t hit = 0;
    check(kova_ui_host_click_at(host, chart_rect.x + 40.0f, chart_rect.y + 60.0f, &hit) && hit == chart,
          "click inside chart routes to drawn surface");
    check(kova_ui_host_focused_node(host) == chart && kova_ui_host_click_count(host, chart) == 1,
          "drawn chart click updates focus and handler count");

    check(kova_ui_host_click_at(host, btn_rect.x + 20.0f, btn_rect.y + 10.0f, &hit) && hit == button,
          "click inside sibling button routes to native button without canvas swallowing");
    check(kova_ui_host_focused_node(host) == button && kova_ui_host_click_count(host, button) == 1,
          "native button click updates focus and handler count");

    // Verify Virtual Accessibility / CDP semantic tree includes both native siblings & virtual chart bars
    const size_t a11y_len = kova_ui_host_accessibility_json(host, nullptr, 0);
    check(a11y_len > 0, "accessibility JSON non-empty");
    std::vector<char> a11y_buf(a11y_len + 1, 0);
    (void)kova_ui_host_accessibility_json(host, a11y_buf.data(), a11y_buf.size());
    const std::string a11y_json(a11y_buf.data());
    check(a11y_json.find("Metrics Filter") != std::string::npos &&
              a11y_json.find("Latency Distribution Chart") != std::string::npos &&
              a11y_json.find("p95: 3.4ms") != std::string::npos &&
              a11y_json.find("Reset Filter") != std::string::npos,
          "semantic tree exposes native input, drawn chart, virtual bars, and native button");

    kova_ui_host_destroy(host);
}

} // namespace

int main() {
    test_hybrid_drawn_vertical_slice_c_abi();
    std::puts("Thin native host C ABI & KOV-945 hybrid drawn slice tests PASS");
    return 0;
}
