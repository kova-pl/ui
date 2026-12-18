#include "kova/ffi/kova_ui_host_abi.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
uintptr_t* kova_pal_global_slot(uint32_t idx);
void* kova_transfer_write(uintptr_t endpoint, const uint8_t* data, size_t size);
void* kova_transfer_read(uintptr_t endpoint);
int64_t kova_transfer_poll(void* ticket);
int32_t kova_transfer_copy(void* ticket, uint8_t* out, size_t size);
void kova_transfer_destroy(void* ticket);
}

namespace {
void check(bool cond, const char* msg) { if (!cond) throw std::runtime_error(msg); }
void set_alloc_fail_on(uintptr_t nth) { *kova_pal_global_slot(3) = nth; }
uintptr_t alloc_count() { return *kova_pal_global_slot(4); }
uintptr_t free_count() { return *kova_pal_global_slot(5); }

void check_px(kova_ui_host_t* h, uint32_t c, int x, int y, uint8_t r, uint8_t g, uint8_t b, const char* msg) {
    kova_ui_rgba_c_t px{};
    check(kova_ui_host_sample_drawn_pixel(h, c, x, y, &px) && px.r == r && px.g == g && px.b == b, msg);
}

void check_clip(const std::array<uint8_t, 13>& expected, const char* msg) {
    std::array<uint8_t, 13> out{};
    void* rt = kova_transfer_read(1);
    check(rt != nullptr && kova_transfer_poll(rt) == 13 && kova_transfer_copy(rt, out.data(), out.size()) == 1 && out == expected, msg);
    kova_transfer_destroy(rt);
}

void test_hybrid_drawn_vertical_slice_c_abi() {
    check(kova_ui_host_abi_version() == KOVA_UI_ABI_VERSION, "ABI version mismatch");
    kova_ui_host_t* host = kova_ui_host_create(420.0f, 280.0f);
    check(host != nullptr, "create host");
    const kova_ui_node_desc_c_t root_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 0, 420.0f, 280.0f, 0.0f, 8.0f, 12.0f, false, "HybridPanel", nullptr};
    const kova_ui_node_desc_c_t title_d{KOVA_UI_PRIM_TEXT, 0, 0, 0.0f, 24.0f, 0.0f, 0.0f, 0.0f, false, nullptr, "Telemetry Metrics"};
    const kova_ui_node_desc_c_t in_d{KOVA_UI_PRIM_INPUT, 0, 10, 0.0f, 32.0f, 0.0f, 0.0f, 0.0f, true, "Metrics Filter", ""};
    const kova_ui_node_desc_c_t chart_d{KOVA_UI_PRIM_CANVAS, 0, 6, 0.0f, 140.0f, 0.0f, 0.0f, 0.0f, true, "Latency Distribution Chart", nullptr};
    const kova_ui_node_desc_c_t btn_d{KOVA_UI_PRIM_VIEW, 0, 4, 0.0f, 32.0f, 0.0f, 0.0f, 0.0f, true, "Reset Filter", "Reset Filter"};
    const uint32_t root = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root_d);
    const uint32_t title = kova_ui_host_mount_node(host, root, &title_d), input = kova_ui_host_mount_node(host, root, &in_d);
    const uint32_t chart = kova_ui_host_mount_node(host, root, &chart_d), button = kova_ui_host_mount_node(host, root, &btn_d);
    check(root && title && input && chart && button && kova_ui_host_commit(host) == 1, "mount & commit");

    kova_ui_rect_c_t in_r{}, chart_r{}, btn_r{};
    check(kova_ui_host_node_bounds(host, input, &in_r) && kova_ui_host_node_bounds(host, chart, &chart_r) &&
              kova_ui_host_node_bounds(host, button, &btn_r), "node bounds");
    check(std::fabs(chart_r.w - 396.0f) < 0.5f && std::fabs(chart_r.h - 140.0f) < 0.5f && in_r.y < chart_r.y && chart_r.y < btn_r.y, "layout");

    const std::array<kova_ui_draw_bar_c_t, 3> bars{{
        {{10.0f, 40.0f, 80.0f, 90.0f}, {56, 173, 250, 255}, 0.0f, "p50: 1.2ms"},
        {{110.0f, 20.0f, 80.0f, 110.0f}, {40, 210, 140, 255}, 0.0f, "p95: 3.4ms"},
        {{210.0f, 60.0f, 80.0f, 70.0f}, {245, 166, 35, 255}, 0.0f, "p99: 6.1ms"},
    }};
    check(kova_ui_host_paint_drawn_bars(host, chart, {18, 23, 36, 255}, bars.data(), bars.size()), "paint drawn bars");
    check_px(host, chart, 4, 4, 18, 23, 36, "bg pixel exact");
    check_px(host, chart, 30, 70, 56, 173, 250, "bar 1 pixel exact");
    check_px(host, chart, 130, 50, 40, 210, 140, "bar 2 pixel exact");

    check(kova_ui_host_focused_node(host) == input && kova_ui_host_input_text(host, input, "latency", 7), "type in input");
    char text_buf[64]{};
    check(kova_ui_host_get_text(host, input, text_buf, sizeof(text_buf)) == 7 && std::string_view(text_buf) == "latency", "retain text");
    check(kova_ui_host_tab_step(host, false) == chart && kova_ui_host_tab_step(host, false) == button &&
              kova_ui_host_tab_step(host, false) == input && kova_ui_host_tab_step(host, true) == button, "tab ring");

    uint32_t hit = 0;
    check(kova_ui_host_click_at(host, chart_r.x + 40.0f, chart_r.y + 60.0f, &hit) && hit == chart &&
              kova_ui_host_focused_node(host) == chart && kova_ui_host_click_count(host, chart) == 1, "chart click");
    check(kova_ui_host_click_at(host, btn_r.x + 20.0f, btn_r.y + 10.0f, &hit) && hit == button &&
              kova_ui_host_focused_node(host) == button && kova_ui_host_click_count(host, button) == 1, "button click");

    const size_t a11y_len = kova_ui_host_accessibility_json(host, nullptr, 0);
    check(a11y_len > 0, "a11y non-empty");
    std::vector<char> a11y_buf(a11y_len + 1, 0);
    (void)kova_ui_host_accessibility_json(host, a11y_buf.data(), a11y_buf.size());
    const std::string a11y_json(a11y_buf.data());
    check(a11y_json.find("Metrics Filter") != std::string::npos && a11y_json.find("Latency Distribution Chart") != std::string::npos &&
              a11y_json.find("p95: 3.4ms") != std::string::npos && a11y_json.find("Reset Filter") != std::string::npos, "a11y tree");
    kova_ui_host_destroy(host);
}

void test_alloc_failure_atomicity() {
    set_alloc_fail_on(0);
    const uintptr_t a0 = alloc_count(), f0 = free_count();
    kova_ui_host_t* host = kova_ui_host_create(120.0f, 80.0f);
    check(host != nullptr, "oom host");
    const kova_ui_node_desc_c_t root_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 0, 120.0f, 80.0f, 0.0f, 0.0f, 0.0f, false, "R", nullptr};
    const kova_ui_node_desc_c_t cvs_d{KOVA_UI_PRIM_CANVAS, 0, 6, 100.0f, 60.0f, 0.0f, 0.0f, 0.0f, true, "C", nullptr};
    const uint32_t root = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root_d), cvs = kova_ui_host_mount_node(host, root, &cvs_d);
    check(cvs != KOVA_UI_NO_NODE && kova_ui_host_commit(host) == 1, "oom mount/commit");
    const kova_ui_draw_bar_c_t bar1{{10.0f, 10.0f, 20.0f, 20.0f}, {200, 50, 60, 255}, 0.0f, "b1"};
    const kova_ui_draw_bar_c_t bar2{{10.0f, 10.0f, 20.0f, 20.0f}, {90, 180, 70, 255}, 0.0f, "b2"};
    kova_ui_rgba_c_t px{};

    set_alloc_fail_on(1);
    check(!kova_ui_host_paint_drawn_bars(host, cvs, {10, 20, 30, 255}, &bar1, 1), "first paint OOM");
    check(alloc_count() == a0 && free_count() == f0 && !kova_ui_host_sample_drawn_pixel(host, cvs, 5, 5, &px), "no surface on first OOM");
    check(kova_ui_host_paint_drawn_bars(host, cvs, {10, 20, 30, 255}, &bar1, 1) && alloc_count() == a0 + 1 && free_count() == f0, "retry first paint");
    check_px(host, cvs, 2, 2, 10, 20, 30, "first bg");
    check_px(host, cvs, 15, 15, 200, 50, 60, "first bar");

    set_alloc_fail_on(1);
    check(!kova_ui_host_paint_drawn_bars(host, cvs, {40, 50, 60, 255}, &bar2, 1) && alloc_count() == a0 + 1 && free_count() == f0, "replace paint OOM");
    check_px(host, cvs, 2, 2, 10, 20, 30, "preserved bg");
    check_px(host, cvs, 15, 15, 200, 50, 60, "preserved bar");
    check(kova_ui_host_paint_drawn_bars(host, cvs, {40, 50, 60, 255}, &bar2, 1) && alloc_count() == a0 + 2 && free_count() == f0 + 1, "retry replace");
    check_px(host, cvs, 2, 2, 40, 50, 60, "new bg");
    check_px(host, cvs, 15, 15, 90, 180, 70, "new bar");
    kova_ui_host_destroy(host);
    check(alloc_count() - a0 == free_count() - f0, "canvas alloc/free parity");

    const std::array<uint8_t, 13> env1{'K', 'V', 'T', '1', 1, 0, 0, 0, 'a', 'l', 'p', 'h', 'a'};
    const std::array<uint8_t, 13> env2{'K', 'V', 'T', '1', 1, 0, 0, 0, 'b', 'e', 't', 'a', '!'};
    void* wt = kova_transfer_write(1, env1.data(), env1.size());
    check(wt != nullptr && kova_transfer_poll(wt) == 0, "seed clipboard");
    kova_transfer_destroy(wt);
    const uintptr_t ta = alloc_count(), tf = free_count();
    set_alloc_fail_on(1);
    check(kova_transfer_write(1, env2.data(), env2.size()) == nullptr && alloc_count() == ta && free_count() == tf, "write copy OOM");
    set_alloc_fail_on(2);
    check(kova_transfer_write(1, env2.data(), env2.size()) == nullptr && alloc_count() == ta + 1 && free_count() == tf + 1, "write ticket OOM");
    check_clip(env1, "clipboard preserved after write OOM");
    check(alloc_count() == ta + 3 && free_count() == tf + 3, "read parity");
    set_alloc_fail_on(1);
    check(kova_transfer_read(1) == nullptr && alloc_count() == ta + 3 && free_count() == tf + 3, "read ticket OOM");
    set_alloc_fail_on(2);
    check(kova_transfer_read(1) == nullptr && alloc_count() == ta + 4 && free_count() == tf + 4, "read copy OOM cleans ticket");
    wt = kova_transfer_write(1, env2.data(), env2.size());
    check(wt != nullptr && kova_transfer_poll(wt) == 0, "retry write env2");
    kova_transfer_destroy(wt);
    check_clip(env2, "read env2");
    check(alloc_count() == ta + 8 && free_count() == tf + 8, "transfer replace & read parity");
    set_alloc_fail_on(0);
}
} // namespace

int main() {
    test_hybrid_drawn_vertical_slice_c_abi();
    test_alloc_failure_atomicity();
    std::puts("Thin native host C ABI & KOV-945 hybrid drawn slice tests PASS");
    return 0;
}
