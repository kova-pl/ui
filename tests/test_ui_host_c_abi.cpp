#include "kova/ffi/kova_ui_host_abi.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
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
int64_t kova_ui_hatch_publish(uint64_t view_ptr, uint32_t kind);
bool kova_ui_hatch_revoke(int64_t generation);
int64_t kova_ui_hatch_acquire(int64_t key, uint32_t kind);
uint64_t kova_ui_hatch_resolve(int64_t lease, uint32_t kind);
void kova_ui_hatch_release(int64_t lease);
struct kova_transform2d_c_t {
    float m00;
    float m01;
    float m10;
    float m11;
    float tx;
    float ty;
};
bool kova_hit_test_inverse_transformed(
    kova_transform2d_c_t xf,
    kova_ui_rect_c_t local_bounds,
    kova_ui_rect_c_t ancestor_world_clip,
    float world_x,
    float world_y,
    float* out_local_x,
    float* out_local_y);
}

namespace {
void check(bool cond, const char* msg) { if (!cond) throw std::runtime_error(msg); }
void set_alloc_fail_on(uintptr_t nth) { *kova_pal_global_slot(3) = nth; }
uintptr_t alloc_count() { return *kova_pal_global_slot(4); }
uintptr_t free_count() { return *kova_pal_global_slot(5); }

bool is_valid_utf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80) {
            ++i;
        } else if ((b0 & 0xE0) == 0xC0) {
            if (i + 1 >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            if ((b1 & 0xC0) != 0x80 || b0 < 0xC2) return false;
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0) {
            if (i + 2 >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false;
            if (b0 == 0xED && b1 >= 0xA0) return false;
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0) {
            if (i + 3 >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false;
            if (b0 > 0xF4 || (b0 == 0xF4 && b1 >= 0x90)) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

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

void test_bounds_nonfinite_and_oversized_canvas() {
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();

    check(kova_ui_host_create(qnan, 100.0f) == nullptr, "reject NaN viewport_w");
    check(kova_ui_host_create(100.0f, qnan) == nullptr, "reject NaN viewport_h");
    check(kova_ui_host_create(pinf, 100.0f) == nullptr, "reject +Inf viewport_w");
    check(kova_ui_host_create(100.0f, ninf) == nullptr, "reject -Inf viewport_h");
    check(kova_ui_host_create(0.0f, 100.0f) == nullptr, "reject zero viewport_w");
    check(kova_ui_host_create(-1.0f, 100.0f) == nullptr, "reject negative viewport_w");
    check(kova_ui_host_create(16385.0f, 100.0f) == nullptr, "reject oversized viewport_w");
    check(kova_ui_host_create(100.0f, 16385.0f) == nullptr, "reject oversized viewport_h");

    kova_ui_host_t* host = kova_ui_host_create(10000.0f, 10000.0f);
    check(host != nullptr, "create bounded large host");
    const kova_ui_node_desc_c_t root_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 0, 10000.0f, 10000.0f, 0.0f, 0.0f, 0.0f, false, "Root", nullptr};
    const uint32_t root = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root_d);
    check(root != KOVA_UI_NO_NODE, "mount root");

    const kova_ui_node_desc_c_t bad_nan{KOVA_UI_PRIM_VIEW, 0, 0, qnan, 20.0f, 0.0f, 0.0f, 0.0f, false, nullptr, nullptr};
    const kova_ui_node_desc_c_t bad_inf{KOVA_UI_PRIM_VIEW, 0, 0, 20.0f, pinf, 0.0f, 0.0f, 0.0f, false, nullptr, nullptr};
    const kova_ui_node_desc_c_t bad_gap{KOVA_UI_PRIM_VIEW, 0, 0, 20.0f, 20.0f, 0.0f, ninf, 0.0f, false, nullptr, nullptr};
    const kova_ui_node_desc_c_t bad_pad{KOVA_UI_PRIM_VIEW, 0, 0, 20.0f, 20.0f, 0.0f, 0.0f, 20000.0f, false, nullptr, nullptr};
    const kova_ui_node_desc_c_t bad_neg{KOVA_UI_PRIM_VIEW, 0, 0, -5.0f, 20.0f, 0.0f, 0.0f, 0.0f, false, nullptr, nullptr};
    check(kova_ui_host_mount_node(host, root, &bad_nan) == KOVA_UI_NO_NODE, "reject NaN node width");
    check(kova_ui_host_mount_node(host, root, &bad_inf) == KOVA_UI_NO_NODE, "reject Inf node height");
    check(kova_ui_host_mount_node(host, root, &bad_gap) == KOVA_UI_NO_NODE, "reject -Inf node gap");
    check(kova_ui_host_mount_node(host, root, &bad_pad) == KOVA_UI_NO_NODE, "reject oversized node padding");
    check(kova_ui_host_mount_node(host, root, &bad_neg) == KOVA_UI_NO_NODE, "reject negative node width");

    const kova_ui_node_desc_c_t huge_cvs_d{KOVA_UI_PRIM_CANVAS, 0, 6, 9000.0f, 9000.0f, 0.0f, 0.0f, 0.0f, false, "HugeCanvas", nullptr};
    const uint32_t huge_cvs = kova_ui_host_mount_node(host, root, &huge_cvs_d);
    check(huge_cvs != KOVA_UI_NO_NODE && kova_ui_host_commit(host) == 1, "mount & commit oversized canvas node");
    const uintptr_t a_before = alloc_count();
    check(!kova_ui_host_paint_drawn_bars(host, huge_cvs, {1, 2, 3, 255}, nullptr, 0), "reject oversized drawn canvas");
    check(alloc_count() == a_before, "oversized canvas must not allocate");
    kova_ui_rgba_c_t px{};
    check(!kova_ui_host_sample_drawn_pixel(host, huge_cvs, 0, 0, &px), "no surface after oversized reject");

    kova_ui_host_destroy(host);
}

void test_invalid_bars_and_hit_test_hardening() {
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();

    kova_ui_host_t* host = kova_ui_host_create(120.0f, 80.0f);
    check(host != nullptr, "create host for bar/hit tests");
    const kova_ui_node_desc_c_t root_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 0, 120.0f, 80.0f, 0.0f, 0.0f, 0.0f, false, "R", nullptr};
    const kova_ui_node_desc_c_t cvs_d{KOVA_UI_PRIM_CANVAS, 0, 6, 100.0f, 60.0f, 0.0f, 0.0f, 0.0f, true, "C", nullptr};
    const uint32_t root = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root_d);
    const uint32_t cvs = kova_ui_host_mount_node(host, root, &cvs_d);
    check(cvs != KOVA_UI_NO_NODE && kova_ui_host_commit(host) == 1, "commit bar test tree");

    const std::array<kova_ui_draw_bar_c_t, 6> bars{{
        {{qnan, 10.0f, 20.0f, 20.0f}, {255, 0, 0, 255}, 0.0f, "bad_nan"},
        {{10.0f, pinf, 20.0f, 20.0f}, {255, 0, 0, 255}, 0.0f, "bad_inf"},
        {{10.0f, 10.0f, ninf, 20.0f}, {255, 0, 0, 255}, 0.0f, "bad_ninf"},
        {{3e38f, 10.0f, 3e38f, 20.0f}, {255, 0, 0, 255}, 0.0f, "bad_overflow_sum"},
        {{10.0f, 10.0f, -5.0f, 20.0f}, {255, 0, 0, 255}, 0.0f, "bad_neg_w"},
        {{20.0f, 15.0f, 25.0f, 20.0f}, {12, 180, 240, 255}, 0.0f, "good_bar"},
    }};
    check(kova_ui_host_paint_drawn_bars(host, cvs, {5, 6, 7, 255}, bars.data(), bars.size()), "paint with invalid bars skipped");
    check_px(host, cvs, 2, 2, 5, 6, 7, "bg untouched");
    check_px(host, cvs, 25, 20, 12, 180, 240, "valid bar drawn");

    const size_t a11y_len = kova_ui_host_accessibility_json(host, nullptr, 0);
    std::vector<char> a11y_buf(a11y_len + 1, 0);
    (void)kova_ui_host_accessibility_json(host, a11y_buf.data(), a11y_buf.size());
    const std::string a11y(a11y_buf.data());
    check(a11y.find("good_bar") != std::string::npos, "valid bar present in a11y");
    check(a11y.find("bad_nan") == std::string::npos && a11y.find("bad_inf") == std::string::npos &&
              a11y.find("bad_overflow_sum") == std::string::npos, "invalid bars skipped from a11y");

    // Failed paint with bar_count overflow / null bars must preserve existing surface
    check(!kova_ui_host_paint_drawn_bars(host, cvs, {99, 99, 99, 255}, nullptr, 1), "reject null bars with count > 0");
    check(!kova_ui_host_paint_drawn_bars(host, cvs, {99, 99, 99, 255}, bars.data(), std::numeric_limits<size_t>::max()), "reject overflowing bar_count");
    check_px(host, cvs, 25, 20, 12, 180, 240, "existing surface preserved on failed paint");

    // Non-finite hit-test and click_at inputs
    check(kova_ui_host_hit_test(host, qnan, 10.0f) == KOVA_UI_NO_NODE, "reject NaN hit_test x");
    check(kova_ui_host_hit_test(host, 10.0f, pinf) == KOVA_UI_NO_NODE, "reject Inf hit_test y");
    uint32_t hit_sentinel = 777;
    check(!kova_ui_host_click_at(host, qnan, 10.0f, &hit_sentinel) && hit_sentinel == 777, "reject NaN click_at without mutating out");
    check(!kova_ui_host_click_at(host, 10.0f, ninf, &hit_sentinel) && hit_sentinel == 777, "reject -Inf click_at without mutating out");

    // Inverse-transformed hit-test non-finite inputs & non-finite determinant/inverse
    const kova_ui_rect_c_t unit_rect{0.0f, 0.0f, 100.0f, 100.0f};
    const kova_transform2d_c_t id_xf{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    float lx = -1.0f, ly = -1.0f;
    check(kova_hit_test_inverse_transformed(id_xf, unit_rect, unit_rect, 25.0f, 35.0f, &lx, &ly) &&
              std::fabs(lx - 25.0f) < 0.01f && std::fabs(ly - 35.0f) < 0.01f, "valid inverse hit test");
    lx = -2.0f; ly = -2.0f;
    check(!kova_hit_test_inverse_transformed(id_xf, unit_rect, unit_rect, qnan, 10.0f, &lx, &ly) && lx == -2.0f && ly == -2.0f,
          "reject NaN world_x in inverse hit test");
    const kova_transform2d_c_t nan_xf{qnan, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    check(!kova_hit_test_inverse_transformed(nan_xf, unit_rect, unit_rect, 10.0f, 10.0f, &lx, &ly), "reject NaN matrix");
    const kova_transform2d_c_t ovf_det_xf{1e20f, 0.0f, 0.0f, 1e20f, 0.0f, 0.0f};
    check(!kova_hit_test_inverse_transformed(ovf_det_xf, unit_rect, unit_rect, 10.0f, 10.0f, &lx, &ly), "reject infinite determinant");
    const kova_ui_rect_c_t inf_clip{0.0f, 0.0f, pinf, 100.0f};
    check(!kova_hit_test_inverse_transformed(id_xf, unit_rect, inf_clip, 10.0f, 10.0f, &lx, &ly), "reject non-finite clip");

    // Double destroy & post-destroy safety
    const uintptr_t f_before = free_count();
    kova_ui_host_destroy(nullptr);
    kova_ui_host_destroy(host);
    check(free_count() == f_before + 1, "first destroy frees canvas surface once");
    kova_ui_host_destroy(host);
    check(free_count() == f_before + 1, "second destroy is a safe no-op");
    check(kova_ui_host_commit(host) == 0 && kova_ui_host_hit_test(host, 10.0f, 10.0f) == 0 &&
              kova_ui_host_focused_node(host) == 0, "post-destroy ABI calls safely rejected");

    // ABA handle safety: immediate re-create after destroy must not alias stale handle
    kova_ui_host_t* host2 = kova_ui_host_create(120.0f, 80.0f);
    check(host2 != nullptr && host2 != host, "new host handle must not alias destroyed handle");
    kova_ui_host_destroy(host);
    check(kova_ui_host_commit(host) == 0, "stale handle commit rejected while host2 is live");
    check(kova_ui_host_commit(host2) == 1, "live host2 unaffected by stale handle destroy/commit");
    kova_ui_host_destroy(host2);
}

void test_hatch_oom_and_slot_reuse() {
    set_alloc_fail_on(0);
    // Reset slot 0 only if unused; in this test suite hatch has not been touched yet.
    const uintptr_t saved_slot0 = *kova_pal_global_slot(0);
    *kova_pal_global_slot(0) = 0;

    // 1. Header allocation OOM on first publish
    set_alloc_fail_on(1);
    check(kova_ui_hatch_publish(0x1000u, 1) == 0, "hatch publish returns 0 on registry OOM");
    check(*kova_pal_global_slot(0) == 0, "hatch registry slot remains null after OOM");
    check(!kova_ui_hatch_revoke(1), "hatch revoke safe when uninitialized");
    check(kova_ui_hatch_acquire(1, 1) == 0, "hatch acquire safe when uninitialized");
    check(kova_ui_hatch_resolve(1, 1) == 0, "hatch resolve safe when uninitialized");
    kova_ui_hatch_release(1);

    // 2. Header succeeds, initial views buffer allocation OOM (2nd alloc)
    set_alloc_fail_on(2);
    check(kova_ui_hatch_publish(0x1000u, 2) == 0, "hatch publish returns 0 on initial views buffer OOM");
    check(*kova_pal_global_slot(0) != 0, "hatch registry header initialized before views OOM");
    set_alloc_fail_on(0);

    // 3. Fill initial views capacity (4) and trigger views growth OOM on 5th active view
    std::array<int64_t, 5> active_views{};
    for (size_t i = 0; i < 4; ++i) {
        active_views[i] = kova_ui_hatch_publish(0x1100u + i * 16u, 2);
        check(active_views[i] == static_cast<int64_t>(i + 1), "failed views OOM must not pollute generation counter");
    }
    set_alloc_fail_on(1);
    check(kova_ui_hatch_publish(0x1200u, 2) == 0, "hatch publish returns 0 on views growth OOM");
    set_alloc_fail_on(0);
    active_views[4] = kova_ui_hatch_publish(0x1200u, 2);
    check(active_views[4] == 5, "views growth succeeds after OOM clears without generation pollution");

    // 4. Acquire OOM on initial leases buffer allocation and on leases growth
    set_alloc_fail_on(1);
    check(kova_ui_hatch_acquire(active_views[0], 2) == 0, "hatch acquire returns 0 on initial leases OOM");
    set_alloc_fail_on(0);
    std::array<int64_t, 5> active_leases{};
    for (size_t i = 0; i < 4; ++i) {
        active_leases[i] = kova_ui_hatch_acquire(active_views[0], 2);
        check(active_leases[i] > 0, "hatch acquire succeeds after initial leases OOM clears");
        check(kova_ui_hatch_resolve(active_leases[i], 2) == 0x1100u, "acquired lease resolves view_ptr");
    }
    set_alloc_fail_on(1);
    check(kova_ui_hatch_acquire(active_views[0], 2) == 0, "hatch acquire returns 0 on leases growth OOM");
    set_alloc_fail_on(0);
    active_leases[4] = kova_ui_hatch_acquire(active_views[0], 2);
    check(active_leases[4] > 0 && kova_ui_hatch_resolve(active_leases[4], 2) == 0x1100u, "leases growth succeeds after OOM clears");

    // Clean up active views & leases so all slots are dead and reusable
    for (int64_t l : active_leases) {
        kova_ui_hatch_release(l);
    }
    for (int64_t v : active_views) {
        check(kova_ui_hatch_revoke(v), "revoke active view before reuse loop");
    }

    // 5. Publish, acquire, resolve, revoke, release across 32 rounds:
    // after round 1 warm-up, alloc_count must remain constant across rounds 2..=32
    uintptr_t allocs_after_warmup = 0;
    for (uint64_t round = 1; round <= 32; ++round) {
        const uint64_t ptr_val = 0x2000u + round * 16u;
        const int64_t gen = kova_ui_hatch_publish(ptr_val, 2);
        check(gen > 0, "hatch publish succeeds in reuse loop");
        const int64_t lease = kova_ui_hatch_acquire(gen, 2);
        check(lease > 0, "hatch acquire succeeds in reuse loop");
        check(kova_ui_hatch_resolve(lease, 2) == ptr_val, "hatch resolve returns exact view_ptr");
        check(kova_ui_hatch_resolve(lease, 3) == 0, "hatch resolve rejects mismatched kind");
        check(kova_ui_hatch_revoke(gen), "hatch revoke succeeds");
        check(!kova_ui_hatch_revoke(gen), "hatch double revoke returns false");
        check(kova_ui_hatch_resolve(lease, 2) == 0, "revoked view invalidates lease");
        kova_ui_hatch_release(lease);
        if (round == 1) {
            allocs_after_warmup = alloc_count();
        } else {
            check(alloc_count() == allocs_after_warmup, "dead view and lease slots must be reused without allocation");
        }
    }

    if (saved_slot0 != 0) {
        *kova_pal_global_slot(0) = saved_slot0;
    }
}

void test_utf8_truncation_and_json_control_escaping() {
    kova_ui_host_t* host = kova_ui_host_create(240.0f, 120.0f);
    check(host != nullptr, "create host for utf8/json test");
    const kova_ui_node_desc_c_t root_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 0, 240.0f, 120.0f, 0.0f, 0.0f, 0.0f, false, "R", nullptr};
    const kova_ui_node_desc_c_t txt_d{KOVA_UI_PRIM_TEXT, 0, 9, 0.0f, 24.0f, 0.0f, 0.0f, 0.0f, false, "Label", ""};
    const uint32_t root = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root_d);
    const uint32_t txt = kova_ui_host_mount_node(host, root, &txt_d);
    check(txt != KOVA_UI_NO_NODE && kova_ui_host_commit(host) == 1, "commit utf8 test");

    // 4 Chinese characters = 12 UTF-8 bytes
    const std::string zh = "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C"; // 你好世界
    check(zh.size() == 12, "zh byte len");
    check(kova_ui_host_set_text(host, txt, zh.data(), zh.size()), "set zh text");

    for (size_t cap = 1; cap <= 15; ++cap) {
        std::vector<char> buf(cap, 'X');
        const size_t full_len = kova_ui_host_get_text(host, txt, buf.data(), cap);
        check(full_len == 12, "get_text always returns full byte length");
        const std::string_view out(buf.data());
        check(is_valid_utf8(out), "truncated get_text must be valid UTF-8");
        check(out.size() < cap, "truncated get_text NUL-terminated within cap");
        if (cap <= 3) {
            check(out.empty(), "cap 1..3 truncates before first 3-byte char");
        } else if (cap <= 6) {
            check(out == zh.substr(0, 3), "cap 4..6 truncates to 1 Chinese char");
        } else if (cap <= 9) {
            check(out == zh.substr(0, 6), "cap 7..9 truncates to 2 Chinese chars");
        } else if (cap <= 12) {
            check(out == zh.substr(0, 9), "cap 10..12 truncates to 3 Chinese chars");
        } else {
            check(out == zh, "cap >= 13 writes full Chinese string");
        }
    }

    // Control characters: \b (0x08), \f (0x0c), \x01, \x1f, quote, backslash, \n, \r, \t + Chinese
    std::string ctrl;
    ctrl.push_back('\b');
    ctrl.push_back('\f');
    ctrl.push_back('\x01');
    ctrl.push_back('\x1f');
    ctrl.append("\"\\\n\r\t");
    ctrl.append(zh);
    check(kova_ui_host_set_text(host, txt, ctrl.data(), ctrl.size()), "set control-char text");

    const size_t jlen = kova_ui_host_accessibility_json(host, nullptr, 0);
    check(jlen > 0, "a11y json non-empty");
    std::vector<char> jbuf(jlen + 1, 0);
    const size_t jlen2 = kova_ui_host_accessibility_json(host, jbuf.data(), jbuf.size());
    check(jlen2 == jlen, "a11y json length stable");
    const std::string json(jbuf.data());
    check(json.size() == jlen, "a11y json full copy matches length");
    check(is_valid_utf8(json), "a11y json is valid UTF-8");
    for (unsigned char c : json) {
        check(c >= 0x20, "a11y json must escape all control chars < 0x20");
    }
    check(json.find("\\b") != std::string::npos, "a11y json escapes \\b");
    check(json.find("\\f") != std::string::npos, "a11y json escapes \\f");
    check(json.find("\\u0001") != std::string::npos, "a11y json escapes \\x01");
    check(json.find("\\u001f") != std::string::npos, "a11y json escapes \\x1f");
    check(json.find(zh) != std::string::npos, "a11y json preserves Chinese UTF-8");

    // Truncated accessibility JSON must stay valid UTF-8 and still report full length
    for (size_t cap = 1; cap <= jlen + 1; ++cap) {
        std::vector<char> tbuf(cap, 'Z');
        const size_t reported = kova_ui_host_accessibility_json(host, tbuf.data(), cap);
        check(reported == jlen, "truncated a11y json returns full length");
        check(is_valid_utf8(std::string_view(tbuf.data())), "truncated a11y json is valid UTF-8");
    }

    kova_ui_host_destroy(host);
}
} // namespace

int main() {
    test_hybrid_drawn_vertical_slice_c_abi();
    test_alloc_failure_atomicity();
    test_bounds_nonfinite_and_oversized_canvas();
    test_invalid_bars_and_hit_test_hardening();
    test_hatch_oom_and_slot_reuse();
    test_utf8_truncation_and_json_control_escaping();
    std::puts("Thin native host C ABI & KOV-945 hybrid drawn slice tests PASS");
    return 0;
}
