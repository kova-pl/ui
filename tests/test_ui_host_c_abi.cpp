#include "kova/ffi/kova_ui_host_abi.h"
#include "kova/pal/kova_sys_pal.h"
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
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
void set_pal_alloc_fail_on(uintptr_t nth) { *kova_pal_global_slot(6) = nth; }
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

std::vector<uint8_t> make_kvt1_payload(size_t total_len, uint8_t fill) {
    std::vector<uint8_t> buf(total_len, fill);
    buf[0] = 'K';
    buf[1] = 'V';
    buf[2] = 'T';
    buf[3] = '1';
    buf[4] = 1;
    buf[5] = 0;
    buf[6] = 0;
    buf[7] = 0;
    return buf;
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

void test_hatch_concurrent_init_and_oom() {
    set_alloc_fail_on(0);
    // Hatch registry starts uninitialized in slot 0.
    check(*kova_pal_global_slot(0) == 0, "hatch slot starts uninitialized");
    check(!kova_ui_hatch_revoke(1), "revoke before init");
    check(kova_ui_hatch_acquire(1, 1) == 0, "acquire before init");
    check(kova_ui_hatch_resolve(1, 1) == 0, "resolve before init");
    kova_ui_hatch_release(1);
    check(*kova_pal_global_slot(0) == 0, "read-only hatch ops do not allocate");

    set_alloc_fail_on(1);
    check(kova_ui_hatch_publish(0x1000u, 1u) == 0, "hatch init OOM returns 0 without null deref");
    check(*kova_pal_global_slot(0) == 0, "hatch slot remains null after init OOM");
    set_alloc_fail_on(0);

    constexpr int kThreads = 8;
    constexpr int kIters = 40;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> failed{false};
    std::vector<std::vector<int64_t>> thread_ids(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            int64_t last_gen = 0;
            for (int i = 0; i < kIters; ++i) {
                const uint64_t ptr = 0x100000ull + static_cast<uint64_t>(t * 1000 + i + 1);
                const uint32_t kind = static_cast<uint32_t>((t % 3) + 1);
                const int64_t gen = kova_ui_hatch_publish(ptr, kind);
                if (gen <= last_gen) { failed.store(true, std::memory_order_relaxed); return; }
                last_gen = gen;
                thread_ids[t].push_back(gen);

                const int64_t lease = kova_ui_hatch_acquire(gen, kind);
                if (lease <= gen) { failed.store(true, std::memory_order_relaxed); return; }
                last_gen = lease;
                thread_ids[t].push_back(lease);

                if (kova_ui_hatch_resolve(lease, kind) != ptr) { failed.store(true, std::memory_order_relaxed); return; }
                if (kova_ui_hatch_resolve(lease, kind + 10u) != 0) { failed.store(true, std::memory_order_relaxed); return; }
                kova_ui_hatch_release(lease);
                if (kova_ui_hatch_resolve(lease, kind) != 0) { failed.store(true, std::memory_order_relaxed); return; }
                if (!kova_ui_hatch_revoke(gen)) { failed.store(true, std::memory_order_relaxed); return; }
                if (kova_ui_hatch_revoke(gen)) { failed.store(true, std::memory_order_relaxed); return; }
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();

    check(!failed.load(std::memory_order_acquire), "concurrent hatch ops failed");
    check(*kova_pal_global_slot(0) != 0, "hatch slot initialized");
    std::set<int64_t> unique_ids;
    for (const auto& ids : thread_ids) {
        for (int64_t id : ids) {
            check(id > 0, "positive hatch generation");
            check(unique_ids.insert(id).second, "duplicate hatch generation under concurrency");
        }
    }
    check(unique_ids.size() == static_cast<size_t>(kThreads * kIters * 2), "all hatch generations accounted for");
}

void test_transfer_concurrent_read_write() {
    set_alloc_fail_on(0);
    const std::vector<uint8_t> short_payload = make_kvt1_payload(24, 'S');
    const std::vector<uint8_t> long_payload = make_kvt1_payload(2048, 'L');
    void* seed = kova_transfer_write(1, short_payload.data(), short_payload.size());
    check(seed != nullptr && kova_transfer_poll(seed) == 0, "seed concurrent transfer");
    kova_transfer_destroy(seed);

    const uintptr_t base_diff = alloc_count() - free_count();
    constexpr int kWriters = 4;
    constexpr int kReaders = 4;
    constexpr int kIters = 200;
    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;
    threads.reserve(kWriters + kReaders);

    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w]() {
            for (int i = 0; i < kIters; ++i) {
                const auto& src = ((w + i) % 2 == 0) ? short_payload : long_payload;
                void* tk = kova_transfer_write(1, src.data(), src.size());
                if (!tk || kova_transfer_poll(tk) != 0) {
                    failed.store(true, std::memory_order_relaxed);
                    if (tk) kova_transfer_destroy(tk);
                    return;
                }
                kova_transfer_destroy(tk);
            }
        });
    }
    for (int r = 0; r < kReaders; ++r) {
        threads.emplace_back([&]() {
            for (int i = 0; i < kIters; ++i) {
                void* tk = kova_transfer_read(1);
                if (!tk) { failed.store(true, std::memory_order_relaxed); return; }
                const int64_t len = kova_transfer_poll(tk);
                if (len != static_cast<int64_t>(short_payload.size()) &&
                    len != static_cast<int64_t>(long_payload.size())) {
                    kova_transfer_destroy(tk);
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
                std::vector<uint8_t> out(static_cast<size_t>(len), 0);
                const int32_t ok = kova_transfer_copy(tk, out.data(), out.size());
                kova_transfer_destroy(tk);
                const auto& expected = (out.size() == short_payload.size()) ? short_payload : long_payload;
                if (ok != 1 || out != expected) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& t : threads) t.join();
    check(!failed.load(std::memory_order_acquire), "concurrent transfer read/write consistency");
    check((alloc_count() - free_count()) == base_diff, "concurrent transfer exact single-free parity");
}

void test_dimension_bounds_and_oversized_canvas() {
    set_alloc_fail_on(0);
    const float nan_v = std::numeric_limits<float>::quiet_NaN();
    const float inf_v = std::numeric_limits<float>::infinity();
    const float ninf_v = -std::numeric_limits<float>::infinity();

    check(kova_ui_host_create(nan_v, 100.0f) == nullptr, "reject NaN viewport_w");
    check(kova_ui_host_create(100.0f, nan_v) == nullptr, "reject NaN viewport_h");
    check(kova_ui_host_create(inf_v, 100.0f) == nullptr, "reject +Inf viewport_w");
    check(kova_ui_host_create(100.0f, ninf_v) == nullptr, "reject -Inf viewport_h");
    check(kova_ui_host_create(0.0f, 100.0f) == nullptr, "reject 0 viewport_w");
    check(kova_ui_host_create(-10.0f, 100.0f) == nullptr, "reject negative viewport_w");
    check(kova_ui_host_create(100000.0f, 100.0f) == nullptr, "reject oversized viewport_w");
    check(kova_ui_host_create(100.0f, 100000.0f) == nullptr, "reject oversized viewport_h");

    kova_ui_host_t* host = kova_ui_host_create(20000.0f, 20000.0f);
    check(host != nullptr, "create large finite host");
    const kova_ui_node_desc_c_t root_d{KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 0, 20000.0f, 20000.0f, 0.0f, 0.0f, 0.0f, false, "Root", nullptr};
    const uint32_t root = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root_d);
    check(root != KOVA_UI_NO_NODE, "mount root");

    const kova_ui_node_desc_c_t bad_nan_w{KOVA_UI_PRIM_VIEW, 0, 0, nan_v, 10.0f, 0.0f, 0.0f, 0.0f, false, "Bad", nullptr};
    const kova_ui_node_desc_c_t bad_inf_h{KOVA_UI_PRIM_VIEW, 0, 0, 10.0f, inf_v, 0.0f, 0.0f, 0.0f, false, "Bad", nullptr};
    const kova_ui_node_desc_c_t bad_neg_w{KOVA_UI_PRIM_VIEW, 0, 0, -1.0f, 10.0f, 0.0f, 0.0f, 0.0f, false, "Bad", nullptr};
    const kova_ui_node_desc_c_t bad_huge_w{KOVA_UI_PRIM_VIEW, 0, 0, 100000.0f, 10.0f, 0.0f, 0.0f, 0.0f, false, "Bad", nullptr};
    const kova_ui_node_desc_c_t bad_flex{KOVA_UI_PRIM_VIEW, 0, 0, 10.0f, 10.0f, nan_v, 0.0f, 0.0f, false, "Bad", nullptr};
    const kova_ui_node_desc_c_t bad_gap{KOVA_UI_PRIM_VIEW, 0, 0, 10.0f, 10.0f, 0.0f, inf_v, 0.0f, false, "Bad", nullptr};
    const kova_ui_node_desc_c_t bad_pad{KOVA_UI_PRIM_VIEW, 0, 0, 10.0f, 10.0f, 0.0f, 0.0f, -2.0f, false, "Bad", nullptr};
    check(kova_ui_host_mount_node(host, root, &bad_nan_w) == KOVA_UI_NO_NODE, "reject NaN node width");
    check(kova_ui_host_mount_node(host, root, &bad_inf_h) == KOVA_UI_NO_NODE, "reject Inf node height");
    check(kova_ui_host_mount_node(host, root, &bad_neg_w) == KOVA_UI_NO_NODE, "reject negative node width");
    check(kova_ui_host_mount_node(host, root, &bad_huge_w) == KOVA_UI_NO_NODE, "reject oversized node width");
    check(kova_ui_host_mount_node(host, root, &bad_flex) == KOVA_UI_NO_NODE, "reject NaN flex_grow");
    check(kova_ui_host_mount_node(host, root, &bad_gap) == KOVA_UI_NO_NODE, "reject Inf gap");
    check(kova_ui_host_mount_node(host, root, &bad_pad) == KOVA_UI_NO_NODE, "reject negative padding");

    const kova_ui_node_desc_c_t huge_dim_cvs{KOVA_UI_PRIM_CANVAS, 0, 6, 20000.0f, 100.0f, 0.0f, 0.0f, 0.0f, false, "HugeDim", nullptr};
    const kova_ui_node_desc_c_t huge_px_cvs{KOVA_UI_PRIM_CANVAS, 0, 6, 16384.0f, 16384.0f, 0.0f, 0.0f, 0.0f, false, "HugePx", nullptr};
    const kova_ui_node_desc_c_t ok_cvs{KOVA_UI_PRIM_CANVAS, 0, 6, 64.0f, 64.0f, 0.0f, 0.0f, 0.0f, false, "OkCvs", nullptr};
    const uint32_t c_huge_dim = kova_ui_host_mount_node(host, root, &huge_dim_cvs);
    const uint32_t c_huge_px = kova_ui_host_mount_node(host, root, &huge_px_cvs);
    const uint32_t c_ok = kova_ui_host_mount_node(host, root, &ok_cvs);
    check(c_huge_dim && c_huge_px && c_ok && kova_ui_host_commit(host) == 1, "mount & commit canvases");

    const uintptr_t a_before = alloc_count();
    check(!kova_ui_host_paint_drawn_bars(host, c_huge_dim, {1, 2, 3, 255}, nullptr, 0), "reject >MAX_CANVAS_DIM canvas");
    check(!kova_ui_host_paint_drawn_bars(host, c_huge_px, {1, 2, 3, 255}, nullptr, 0), "reject >MAX_CANVAS_PIXELS canvas");
    check(alloc_count() == a_before, "oversized canvases do not allocate");

    const kova_ui_draw_bar_c_t valid_bar{{4.0f, 4.0f, 20.0f, 20.0f}, {11, 22, 33, 255}, 0.0f, "ok"};
    check(kova_ui_host_paint_drawn_bars(host, c_ok, {5, 6, 7, 255}, &valid_bar, 1), "paint valid canvas");
    check_px(host, c_ok, 10, 10, 11, 22, 33, "valid bar pixel");

    const kova_ui_draw_bar_c_t nan_bar{{nan_v, 4.0f, 10.0f, 10.0f}, {99, 99, 99, 255}, 0.0f, "nan"};
    const kova_ui_draw_bar_c_t inf_bar{{4.0f, 4.0f, inf_v, 10.0f}, {99, 99, 99, 255}, 0.0f, "inf"};
    check(!kova_ui_host_paint_drawn_bars(host, c_ok, {8, 9, 10, 255}, &nan_bar, 1), "reject NaN bar");
    check(!kova_ui_host_paint_drawn_bars(host, c_ok, {8, 9, 10, 255}, &inf_bar, 1), "reject Inf bar");
    check_px(host, c_ok, 10, 10, 11, 22, 33, "previous surface preserved after invalid bar");

    kova_ui_rgba_c_t px{};
    check(!kova_ui_host_sample_drawn_pixel(host, c_ok, -1, 0, &px), "oob x < 0");
    check(!kova_ui_host_sample_drawn_pixel(host, c_ok, 0, -1, &px), "oob y < 0");
    check(!kova_ui_host_sample_drawn_pixel(host, c_ok, 64, 0, &px), "oob x >= w");
    check(!kova_ui_host_sample_drawn_pixel(host, c_ok, 0, 64, &px), "oob y >= h");
    check(!kova_ui_host_sample_drawn_pixel(host, c_ok, INT_MAX, INT_MAX, &px), "oob INT_MAX");

    const auto* wrap_ptr = reinterpret_cast<const kova_ui_draw_bar_c_t*>(UINTPTR_MAX - 4u);
    check(!kova_ui_host_paint_drawn_bars(host, c_ok, {8, 9, 10, 255}, wrap_ptr, 1), "reject bars_ptr address wraparound");

    uint32_t hit = 999u;
    check(kova_ui_host_hit_test(host, nan_v, 10.0f) == KOVA_UI_NO_NODE, "hit_test rejects NaN");
    check(kova_ui_host_hit_test(host, 10.0f, inf_v) == KOVA_UI_NO_NODE, "hit_test rejects Inf");
    check(!kova_ui_host_click_at(host, nan_v, 10.0f, &hit) && hit == KOVA_UI_NO_NODE, "click_at rejects NaN");

    // Inverse-transformed 2D hit-test NaN/Inf/overflow/negative-bounds guards.
    const kova_transform2d_c_t id_xf{1.0f, 0.0f, 0.0f, 1.0f, 10.0f, 20.0f};
    const kova_ui_rect_c_t local_box{0.0f, 0.0f, 50.0f, 50.0f};
    const kova_ui_rect_c_t clip_box{0.0f, 0.0f, 200.0f, 200.0f};
    float lx = -999.0f, ly = -999.0f;
    check(kova_hit_test_inverse_transformed(id_xf, local_box, clip_box, 25.0f, 35.0f, &lx, &ly) &&
              std::fabs(lx - 15.0f) < 1e-4f && std::fabs(ly - 15.0f) < 1e-4f,
          "inverse hit_test valid point");
    auto check_inv_reject = [&](kova_transform2d_c_t xf, kova_ui_rect_c_t lb, kova_ui_rect_c_t cb, float wx, float wy, const char* msg) {
        float ox = -777.0f, oy = -888.0f;
        check(!kova_hit_test_inverse_transformed(xf, lb, cb, wx, wy, &ox, &oy) && ox == -777.0f && oy == -888.0f, msg);
    };
    check_inv_reject(id_xf, local_box, clip_box, nan_v, 35.0f, "inv hit rejects NaN world_x");
    check_inv_reject(id_xf, local_box, clip_box, 25.0f, inf_v, "inv hit rejects Inf world_y");
    check_inv_reject({1.0f, 0.0f, 0.0f, 1.0f, nan_v, 20.0f}, local_box, clip_box, 25.0f, 35.0f, "inv hit rejects NaN tx");
    check_inv_reject({1.0f, 0.0f, 0.0f, 1.0f, 10.0f, inf_v}, local_box, clip_box, 25.0f, 35.0f, "inv hit rejects Inf ty");
    check_inv_reject({nan_v, 0.0f, 0.0f, 1.0f, 10.0f, 20.0f}, local_box, clip_box, 25.0f, 35.0f, "inv hit rejects NaN m00");
    check_inv_reject(id_xf, {nan_v, 0.0f, 50.0f, 50.0f}, clip_box, 25.0f, 35.0f, "inv hit rejects NaN local_bounds");
    check_inv_reject(id_xf, local_box, {0.0f, nan_v, 200.0f, 200.0f}, 25.0f, 35.0f, "inv hit rejects NaN ancestor_world_clip");
    check_inv_reject(id_xf, {0.0f, 0.0f, -10.0f, 50.0f}, clip_box, 25.0f, 35.0f, "inv hit rejects negative local_bounds.w");
    check_inv_reject(id_xf, local_box, {0.0f, 0.0f, 200.0f, -5.0f}, 25.0f, 35.0f, "inv hit rejects negative clip.h");
    check_inv_reject({1.0e-2f, 0.0f, 0.0f, 1.0e-2f, -3.0e38f, 0.0f}, local_box, {0.0f, 0.0f, 3.0e38f, 100.0f},
                     2.0e38f, 10.0f, "inv hit rejects overflowed lx/ly");

    kova_ui_host_destroy(host);
}

void test_pal_atomic_write_truncation_and_concurrency() {
    set_pal_alloc_fail_on(0);
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() /
        ("kova_pal_atomic_test_" + std::to_string(static_cast<long long>(kova_pal_proc_pid())));
    (void)kova_pal_fs_remove_all(base.string().c_str());
    check(kova_pal_fs_mkdir_p(base.string().c_str()), "mkdir atomic test dir");

    const fs::path sentinel_path = base / "sentinel.txt";
    const std::string sentinel_data = "SENTINEL_ORIGINAL";
    check(kova_pal_fs_write_atomic(sentinel_path.string().c_str(),
                                   reinterpret_cast<const uint8_t*>(sentinel_data.data()),
                                   sentinel_data.size()),
          "seed sentinel file");

    // Failing atomic writes must never delete or corrupt the existing target.
    check(!kova_pal_fs_write_atomic(sentinel_path.string().c_str(), nullptr, 8), "null data with len > 0 fails");
    check(!kova_pal_fs_write_atomic((base.string() + "/").c_str(),
                                    reinterpret_cast<const uint8_t*>("x"), 1),
          "trailing slash target fails");

    // Path exceeding old 4096-byte fixed buffer must fail cleanly without truncating onto sentinel.
    std::string huge_path = sentinel_path.string();
    huge_path.append(4200, 'a');
    check(!kova_pal_fs_write_atomic(huge_path.c_str(),
                                    reinterpret_cast<const uint8_t*>("overwrite"), 9),
          "oversized path fails cleanly without truncation");

    // OOM during atomic write must fail without touching sentinel.
    set_pal_alloc_fail_on(1);
    check(!kova_pal_fs_write_atomic(sentinel_path.string().c_str(),
                                    reinterpret_cast<const uint8_t*>("oom1"), 4),
          "atomic write OOM 1 fails");
    set_pal_alloc_fail_on(2);
    check(!kova_pal_fs_write_atomic(sentinel_path.string().c_str(),
                                    reinterpret_cast<const uint8_t*>("oom2"), 4),
          "atomic write OOM 2 fails");
    set_pal_alloc_fail_on(0);

    size_t slen = 0;
    uint8_t* sbuf = kova_pal_fs_read_file(sentinel_path.string().c_str(), &slen);
    check(sbuf != nullptr && slen == sentinel_data.size() &&
              std::string_view(reinterpret_cast<const char*>(sbuf), slen) == sentinel_data,
          "sentinel target preserved after all failed atomic writes");
    kova_pal_free(sbuf);

    // Same-process concurrent atomic writes to the exact same path.
    const fs::path shared_path = base / "shared.bin";
    constexpr int kThreads = 8;
    constexpr int kIters = 40;
    constexpr size_t kPayloadLen = 1024;
    std::atomic<bool> failed{false};
    std::vector<std::thread> writers;
    writers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        writers.emplace_back([&, t]() {
            for (int i = 0; i < kIters; ++i) {
                const uint8_t tag = static_cast<uint8_t>(0x20 + ((t * 17 + i) & 0x5f));
                std::vector<uint8_t> payload(kPayloadLen, tag);
                if (!kova_pal_fs_write_atomic(shared_path.string().c_str(), payload.data(), payload.size())) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& w : writers) w.join();
    check(!failed.load(std::memory_order_acquire), "concurrent atomic writes all succeeded");

    size_t rlen = 0;
    uint8_t* rbuf = kova_pal_fs_read_file(shared_path.string().c_str(), &rlen);
    check(rbuf != nullptr && rlen == kPayloadLen, "shared file has full payload length");
    for (size_t i = 1; i < rlen; ++i) {
        check(rbuf[i] == rbuf[0], "shared file payload is not torn");
    }
    kova_pal_free(rbuf);

    // Ensure no leftover temp files remain.
    char* listing = kova_pal_fs_list_dir_lines(base.string().c_str());
    check(listing != nullptr && std::string_view(listing).find(".kova-tmp-") == std::string_view::npos,
          "no leftover temp files after concurrent atomic writes");
    kova_pal_free(listing);
    check(kova_pal_fs_remove_all(base.string().c_str()), "cleanup atomic test dir");
}

void test_pal_oom_injection() {
    set_pal_alloc_fail_on(0);
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() /
        ("kova_pal_oom_test_" + std::to_string(static_cast<long long>(kova_pal_proc_pid())));
    (void)kova_pal_fs_remove_all(base.string().c_str());
    check(kova_pal_fs_mkdir_p(base.string().c_str()), "mkdir oom test dir");

    // Populate >1024 bytes of filenames so list_dir_lines triggers realloc.
    for (int i = 0; i < 60; ++i) {
        const fs::path f = base / ("entry_file_name_for_realloc_test_" + std::to_string(i) + ".txt");
        check(kova_pal_fs_write_file(f.string().c_str(), reinterpret_cast<const uint8_t*>("x"), 1, false), "seed dir entry");
    }
    set_pal_alloc_fail_on(1);
    check(kova_pal_fs_list_dir_lines(base.string().c_str()) == nullptr, "list_dir initial malloc OOM");
    set_pal_alloc_fail_on(2);
    check(kova_pal_fs_list_dir_lines(base.string().c_str()) == nullptr, "list_dir realloc OOM");
    set_pal_alloc_fail_on(0);
    char* listing = kova_pal_fs_list_dir_lines(base.string().c_str());
    check(listing != nullptr && std::strlen(listing) > 1024, "list_dir succeeds after OOM");
    kova_pal_free(listing);

    // Test read_file OOM on initial malloc and realloc (>4096 bytes).
    const fs::path big_file = base / "big.bin";
    const std::vector<uint8_t> big_data(6000, 0x5Au);
    check(kova_pal_fs_write_file(big_file.string().c_str(), big_data.data(), big_data.size(), false), "write big file");
    size_t out_len = 123;
    set_pal_alloc_fail_on(1);
    check(kova_pal_fs_read_file(big_file.string().c_str(), &out_len) == nullptr && out_len == 0, "read_file malloc OOM");
    out_len = 123;
    set_pal_alloc_fail_on(2);
    check(kova_pal_fs_read_file(big_file.string().c_str(), &out_len) == nullptr && out_len == 0, "read_file realloc OOM");
    set_pal_alloc_fail_on(0);
    uint8_t* read_back = kova_pal_fs_read_file(big_file.string().c_str(), &out_len);
    check(read_back != nullptr && out_len == big_data.size(), "read_file succeeds after OOM");
    kova_pal_free(read_back);

    // Test PNG encoder OOM injection.
    const std::array<uint8_t, 64> rgba{};
    out_len = 99;
    set_pal_alloc_fail_on(1);
    check(kova_pal_encode_png_rgba(rgba.data(), 4, 4, &out_len) == nullptr && out_len == 0, "png scan malloc OOM");
    out_len = 99;
    set_pal_alloc_fail_on(2);
    check(kova_pal_encode_png_rgba(rgba.data(), 4, 4, &out_len) == nullptr && out_len == 0, "png out malloc OOM");
    set_pal_alloc_fail_on(0);
    uint8_t* png = kova_pal_encode_png_rgba(rgba.data(), 4, 4, &out_len);
    check(png != nullptr && out_len > 8, "png encode succeeds after OOM");
    kova_pal_free(png);

    // Test kova_ui_host_create OOM via kova_pal_calloc injection.
    set_pal_alloc_fail_on(1);
    check(kova_ui_host_create(120.0f, 80.0f) == nullptr, "host_create OOM via kova_pal_calloc returns nullptr");
    set_pal_alloc_fail_on(0);
    {
        kova_ui_host_t* ok_host = kova_ui_host_create(120.0f, 80.0f);
        check(ok_host != nullptr, "host_create succeeds after OOM");
        kova_ui_host_destroy(ok_host);
    }

#if !defined(_WIN32)
    // Test proc_exec_capture stdout & stderr OOM cleanup paths across every malloc + realloc point.
    const char* argv[] = {
        "/bin/sh",
        "-c",
        "head -c 6000 /dev/zero | tr '\\0' 'O'; head -c 6000 /dev/zero | tr '\\0' 'E' >&2",
        nullptr,
    };
    uintptr_t oom_hits = 0;
    bool reached_ok = false;
    for (uintptr_t fail_nth = 1; fail_nth <= 64; ++fail_nth) {
        uint8_t* out_s = reinterpret_cast<uint8_t*>(0x1);
        uint8_t* err_s = reinterpret_cast<uint8_t*>(0x1);
        size_t out_n = 77, err_n = 88;
        set_pal_alloc_fail_on(fail_nth);
        const int32_t rc = kova_pal_proc_exec_capture(argv, nullptr, nullptr, &out_s, &out_n, &err_s, &err_n);
        if (rc == 0) {
            check(out_s != nullptr && out_n == 6000 && err_s != nullptr && err_n == 6000,
                  "proc_exec_capture full output once past all OOM points");
            kova_pal_free(out_s);
            kova_pal_free(err_s);
            reached_ok = true;
            break;
        }
        check(rc == -1 && out_s == nullptr && out_n == 0 && err_s == nullptr && err_n == 0,
              "proc_exec_capture OOM cleans up stdout/stderr and returns -1");
        ++oom_hits;
    }
    check(reached_ok && oom_hits >= 4, "proc_exec_capture covered stdout & stderr malloc + realloc OOMs");
#else
    // Test Win32 proc_exec_capture >4 KiB dual-stream + cwd/env OOM cleanup without pipe deadlock.
    const char* argv[] = {
        "cmd.exe",
        "/c",
        "for /L %i in (1,1,120) do @(echo OOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOOO& echo EEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEE>&2)",
        nullptr,
    };
    const std::string cwd_str = base.string();
    const char* env_str = "KOVA_PAL_OOM_TEST=1\n";
    uintptr_t oom_hits = 0;
    bool reached_ok = false;
    for (uintptr_t fail_nth = 1; fail_nth <= 512; ++fail_nth) {
        uint8_t* out_s = reinterpret_cast<uint8_t*>(0x1);
        uint8_t* err_s = reinterpret_cast<uint8_t*>(0x1);
        size_t out_n = 77, err_n = 88;
        set_pal_alloc_fail_on(fail_nth);
        const int32_t rc = kova_pal_proc_exec_capture(argv, cwd_str.c_str(), env_str, &out_s, &out_n, &err_s, &err_n);
        if (rc == 0) {
            check(out_s != nullptr && out_n > 4096 && err_s != nullptr && err_n > 4096,
                  "win32 proc_exec_capture full output once past all OOM points");
            kova_pal_free(out_s);
            kova_pal_free(err_s);
            reached_ok = true;
            break;
        }
        check(rc == -1 && out_s == nullptr && out_n == 0 && err_s == nullptr && err_n == 0,
              "win32 proc_exec_capture OOM cleans up without deadlock and returns -1");
        ++oom_hits;
    }
    check(reached_ok && oom_hits >= 6, "win32 proc_exec_capture covered cmdline/cwd/env/pipe OOMs");
#endif

    set_pal_alloc_fail_on(0);
    check(kova_pal_fs_remove_all(base.string().c_str()), "cleanup oom test dir");
}
} // namespace

int main() {
    test_hybrid_drawn_vertical_slice_c_abi();
    test_alloc_failure_atomicity();
    test_hatch_concurrent_init_and_oom();
    test_transfer_concurrent_read_write();
    test_dimension_bounds_and_oversized_canvas();
    test_pal_atomic_write_truncation_and_concurrency();
    test_pal_oom_injection();
    std::puts("Thin native host C ABI & KOV-945 hybrid drawn slice tests PASS");
    return 0;
}
