#include "kova/ui_host/android_host.hpp"
#include "kova/ui_host/apple_common.hpp"
#include "kova/ui_host/gtk4_host.hpp"
#include "kova/ui_host/ios_host.hpp"
#include "kova/ui_host/macos_host.hpp"
#include "kova/ui_host/win32_host.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <cassert>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <chrono>
#include <limits>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "../src/ui_host/win32/system_tray_win32.cpp"
#include "../src/ui_host/win32/window_manager_win32.cpp"
#if defined(__APPLE__)
#if !defined(__OBJC__)
#error "test_ui_hosts_pal_smoke.cpp must be compiled as Objective-C++ on Apple platforms"
#endif
#include "../src/ui_host/macos/window_manager_macos.mm"
#endif

extern "C" {
void* kova_gtk4_desktop_new(int32_t w, int32_t h) noexcept;
void kova_gtk4_desktop_free(void* h) noexcept;
uint32_t kova_gtk4_desktop_open(void* h, bool nat, char* err, size_t cap) noexcept;
uint32_t kova_gtk4_desktop_close(void* h) noexcept;
uint32_t kova_gtk4_desktop_pump(void* h, uint32_t steps) noexcept;
bool kova_gtk4_desktop_wake(void* h, uint64_t gen) noexcept;
void kova_gtk4_desktop_resize(void* h, int32_t w, int32_t h_px, float sc) noexcept;
uint32_t kova_gtk4_desktop_backend(const void* h) noexcept;
uint32_t kova_gtk4_desktop_native_count(void) noexcept;
uint64_t kova_gtk4_desktop_generation(const void* h) noexcept;
uint64_t kova_gtk4_desktop_wakes(const void* h) noexcept;
bool kova_gtk4_desktop_mapped(const void* h) noexcept;
uint32_t kova_gtk4_desktop_phys_w(const void* h) noexcept;
bool kova_gtk4_desktop_paint_and_hash(void* h, uint32_t bg_rgba, const char* txt, uint64_t* out_hash) noexcept;
}

namespace {
using namespace kova::ui;
using namespace kova::ui_host;

MountBatch build_sample_batch(FrameArena& arena) {
    arena.reset();
    auto push_create = [&](NodeId id, NodeId parent, PrimitiveKind prim, Role role, std::string_view name) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_CREATE_NODE;
        op.node_id = id;
        op.payload.create = {{parent, 0}, id, static_cast<uint8_t>(prim), static_cast<uint8_t>(role),
                             0, 0, arena.copy_string(name), {}};
        arena.push(op);
    };
    auto push_bounds = [&](NodeId id, kova::ui::Rect r, float bw = 0, uint32_t order = 0) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_SET_BOUNDS;
        op.node_id = id;
        op.payload.bounds = {r, bw, order};
        arena.push(op);
    };
    auto push_text = [&](NodeId id, std::string_view txt) {
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_SET_TEXT;
        op.node_id = id;
        op.payload.text = {arena.copy_string(txt), 0, 16.0f, 0, 0, 0, 0};
        arena.push(op);
    };

    push_create(1, 0, PrimitiveKind::View, Role::Group, "Root");
    push_bounds(1, {0, 0, 640, 480});

    push_create(2, 1, PrimitiveKind::Input, Role::TextBox, "Search");
    push_bounds(2, {20, 20, 200, 36}, 1.0f);
    push_text(2, "initial query");

    push_create(3, 1, PrimitiveKind::Text, Role::Button, "Submit");
    push_bounds(3, {240, 20, 120, 36});
    push_text(3, "Run");
    const TextSpanRun spans[1] = {{0, 3, 0x2563ebff, 0xfef08aff, 1}};
    KovaMountOp sop{};
    sop.opcode = KOVA_MOUNT_SET_TEXT_SPANS;
    sop.node_id = 3;
    sop.payload.text_spans = arena.copy_text_spans(spans);
    arena.push(sop);

    push_create(4, 1, PrimitiveKind::Overlay, Role::Dialog, "Modal");
    push_bounds(4, {220, 15, 60, 45});
    return arena.seal();
}

void test_gtk4_desktop_lifecycle() {
    Gtk4NativeHost host({320, 200});
    assert(host.pump_desktop_loop(4) == Gtk4HostError::Inactive);
    assert(host.close_desktop_window() == Gtk4HostError::Inactive);
    assert(!host.wake_desktop_loop(0));

    auto verify_cycle = [&](bool native_req) {
        std::string reason;
        const auto rc = host.open_desktop_window(native_req, &reason);
        if (native_req && rc != Gtk4HostError::None) return false;
        assert(rc == Gtk4HostError::None);
        const uint64_t gen1 = host.desktop_snapshot().generation;
        assert(gen1 > 0);
        assert(host.pump_desktop_loop(4) == Gtk4HostError::None);

        // Background thread must not pump, can wake current gen, and cannot wake bogus gen.
        Gtk4HostError bg_pump = Gtk4HostError::None;
        bool bg_wake_ok = false, bg_wake_bad = true;
        const uint64_t w0 = host.desktop_snapshot().wake_count;
        std::thread([&] {
            bg_pump = host.pump_desktop_loop(2);
            bg_wake_bad = host.wake_desktop_loop(gen1 + 99);
            bg_wake_ok = host.wake_desktop_loop(gen1);
        }).join();
        assert(bg_pump == Gtk4HostError::WrongThread && !bg_wake_bad && bg_wake_ok);
        assert(host.desktop_snapshot().wake_count == w0 + 1);
        assert(host.pump_desktop_loop(4) == Gtk4HostError::None);

        // Repeated open while open advances generation; stale generation must not wake new window.
        assert(host.open_desktop_window(native_req, &reason) == Gtk4HostError::None);
        const uint64_t gen2 = host.desktop_snapshot().generation;
        assert(gen2 > gen1);
        const uint64_t w1 = host.desktop_snapshot().wake_count;
        bool stale_woke = true, cur_woke = false;
        std::thread([&] {
            stale_woke = host.wake_desktop_loop(gen1);
            cur_woke = host.wake_desktop_loop(gen2);
        }).join();
        assert(!stale_woke && cur_woke && host.desktop_snapshot().wake_count == w1 + 1);

        // Concurrent background wakes racing against reopen & close cycles (stale gen must never wake).
        std::atomic<bool> stop{false}, stale_hit{false};
        std::thread waker([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (host.wake_desktop_loop(gen1)) stale_hit.store(true, std::memory_order_relaxed);
                (void)host.wake_desktop_loop(0);
            }
        });
        for (int i = 0; i < 6; ++i) {
            assert(host.pump_desktop_loop(4) == Gtk4HostError::None);
            assert(host.open_desktop_window(native_req, &reason) == Gtk4HostError::None);
        }
        assert(host.close_desktop_window() == Gtk4HostError::None);
        stop.store(true, std::memory_order_relaxed);
        waker.join();
        assert(!stale_hit.load(std::memory_order_relaxed));

        const uint64_t closed_gen = host.desktop_snapshot().generation;
        assert(closed_gen > gen2);
        assert(!host.wake_desktop_loop(0) && !host.wake_desktop_loop(gen2) && !host.wake_desktop_loop(closed_gen));
        assert(host.pump_desktop_loop(2) == Gtk4HostError::Inactive);
        assert(host.close_desktop_window() == Gtk4HostError::Inactive);

        // Reopen after close: previous generations remain rejected.
        assert(host.open_desktop_window(native_req, &reason) == Gtk4HostError::None);
        const uint64_t gen3 = host.desktop_snapshot().generation;
        assert(gen3 > closed_gen);
        assert(!host.wake_desktop_loop(gen1) && !host.wake_desktop_loop(gen2) && !host.wake_desktop_loop(closed_gen));
        assert(host.wake_desktop_loop(gen3));
        assert(host.close_desktop_window() == Gtk4HostError::None);
        return true;
    };

    assert(verify_cycle(false));
#if defined(KOVA_HAVE_GTK4)
    const char* d_env = std::getenv("DISPLAY");
    const char* w_env = std::getenv("WAYLAND_DISPLAY");
    if ((d_env && *d_env) || (w_env && *w_env)) {
        assert(verify_cycle(true));
    }
#endif
}

void test_gtk4_host() {
    FrameArena arena;
    Gtk4NativeHost host({640, 480});
    host.apply(build_sample_batch(arena));
    assert(host.node_count() == 4);
    assert(host.root() == 1);
    assert(host.hit_test(250, 25) == 4);
    assert(host.hit_test(300, 25) == 3);
    KovaVirtualAxItemC vitems[2]{};
    vitems[0] = {11, static_cast<uint8_t>(Role::Heading), 2, 0, {4, 6, 120, 22}, "h-arch", 6, 0, "Architecture", 12, 0, "", 0, 0};
    vitems[1] = {12, static_cast<uint8_t>(Role::Link), 0, 1, {130, 8, 36, 18}, "cite-1-2", 8, 0, "[1.2]", 5, 0, "cite://1.2", 10, 0};
    assert(host.set_virtual_ax_subtree(3, vitems));
    const auto ax = host.accessibility_tree();
    bool found_vax = false;
    for (const auto& ch : ax.children) {
        if (ch.id == 3 && ch.fragments.size() == 2) {
            assert(ch.fragments[0].descriptor.label == "Architecture");
            assert(ch.fragments[0].descriptor.metadata.heading_level == uint8_t(2));
            assert(ch.fragments[1].descriptor.label == "[1.2]");
            assert(ch.fragments[1].bounds.x == 240.0f + 130.0f);
            found_vax = true;
        }
    }
    assert(found_vax);

    host.set_human_editing(2, true, true);
    assert(host.has_marked_text());
    assert(host.focused_editing_node() == 2);
    arena.reset();
    KovaMountOp top{};
    top.opcode = KOVA_MOUNT_SET_TEXT;
    top.node_id = 2;
    top.payload.text = {arena.copy_string("agent updated"), 0, 16.0f, 0, 0, 0, 0};
    arena.push(top);
    host.apply(arena.seal());
    assert(host.node(2).text == "initial query");
    assert(host.deferred_text_updates() == 1);
    assert(host.agent_act(R"({"ref":"n2","action":"set_value","args":"blocked"})").find("human_editing") != std::string::npos);
    host.end_human_editing();
    assert(host.deferred_text_updates() == 0);
    assert(host.node(2).text == "agent updated");

    assert(host.accessibility_tree_json().find("Submit") != std::string::npos);
    assert(host.agent_query(R"({"text":"Search"})").find("agent updated") != std::string::npos);
    assert(host.agent_act(R"({"ref":"n2","action":"set_value","args":"kova pure"})").find("\"ok\":true") != std::string::npos);
    assert(host.node(2).text == "kova pure");
    test_gtk4_desktop_lifecycle();

    // GTK4 C ABI null-host, invalid-parameter, and exception-guard checks.
    assert(kova_gtk4_desktop_new(0, 100) == nullptr);
    assert(kova_gtk4_desktop_new(100, -1) == nullptr);
    kova_gtk4_desktop_free(nullptr);
    char err_buf[64]{};
    assert(kova_gtk4_desktop_open(nullptr, false, err_buf, sizeof(err_buf)) ==
           static_cast<uint32_t>(Gtk4HostError::Inactive));
    assert(err_buf[0] != '\0');
    assert(kova_gtk4_desktop_open(nullptr, false, nullptr, 16) ==
           static_cast<uint32_t>(Gtk4HostError::InvalidExtent));
    assert(kova_gtk4_desktop_close(nullptr) == static_cast<uint32_t>(Gtk4HostError::Inactive));
    assert(kova_gtk4_desktop_pump(nullptr, 4) == static_cast<uint32_t>(Gtk4HostError::Inactive));
    assert(!kova_gtk4_desktop_wake(nullptr, 1));
    kova_gtk4_desktop_resize(nullptr, 320, 200, 1.0f);
    assert(kova_gtk4_desktop_backend(nullptr) == static_cast<uint32_t>(Gtk4DisplayBackend::Headless));
    assert(kova_gtk4_desktop_generation(nullptr) == 0);
    assert(kova_gtk4_desktop_wakes(nullptr) == 0);
    assert(!kova_gtk4_desktop_mapped(nullptr));
    assert(kova_gtk4_desktop_phys_w(nullptr) == 0);
    uint64_t hash_val = 0x12345678ull;
    assert(!kova_gtk4_desktop_paint_and_hash(nullptr, 0, "hello", &hash_val));
    assert(hash_val == 0);

    void* c_host = kova_gtk4_desktop_new(320, 200);
    assert(c_host != nullptr);
    assert(kova_gtk4_desktop_open(c_host, false, nullptr, 8) ==
           static_cast<uint32_t>(Gtk4HostError::InvalidExtent));
    assert(kova_gtk4_desktop_open(c_host, false, err_buf, sizeof(err_buf)) ==
           static_cast<uint32_t>(Gtk4HostError::None));
    assert(err_buf[0] == '\0');
    const uint64_t c_gen = kova_gtk4_desktop_generation(c_host);
    assert(c_gen > 0);
    assert(kova_gtk4_desktop_wake(c_host, c_gen));
    assert(kova_gtk4_desktop_wakes(c_host) == 1);
    assert(kova_gtk4_desktop_pump(c_host, 4) == static_cast<uint32_t>(Gtk4HostError::None));
    // Invalid resize parameters must not throw across C ABI or corrupt existing size.
    kova_gtk4_desktop_resize(c_host, 0, 200, 1.0f);
    kova_gtk4_desktop_resize(c_host, 400, -5, 1.0f);
    kova_gtk4_desktop_resize(c_host, 400, 300, 0.0f);
    kova_gtk4_desktop_resize(c_host, 400, 300, 99.0f);
    kova_gtk4_desktop_resize(c_host, 400, 300, std::numeric_limits<float>::quiet_NaN());
    assert(kova_gtk4_desktop_phys_w(c_host) == 320);
    kova_gtk4_desktop_resize(c_host, 400, 300, 2.0f);
    assert(kova_gtk4_desktop_phys_w(c_host) == 800);
    // Invalid output parameter out_hash == nullptr must fail safely.
    assert(!kova_gtk4_desktop_paint_and_hash(c_host, 0x112233ffu, "test", nullptr));
    assert(kova_gtk4_desktop_close(c_host) == static_cast<uint32_t>(Gtk4HostError::None));
    assert(!kova_gtk4_desktop_wake(c_host, c_gen));
    kova_gtk4_desktop_free(c_host);
}

void test_win32_host() {
    FrameArena arena;
    Win32NativeHost host({.width = 640, .height = 480, .dpi = 144});
    host.apply(build_sample_batch(arena));
    assert(host.nodes().size() == 4);
    assert(host.hit_test(250, 25) == 4);
    assert(host.hit_test(50, 30) == 2);
    assert(std::abs(host.dpi_scale() - 1.5f) < 1e-4f);

    host.animate(3, PropertyId::Opacity, 0.25f);
    assert(host.transitions().size() == 1);
    assert(host.step_animations(120) == 0);
    assert(host.transitions()[0].spring.settled());
    host.clear_animations();
    assert(host.transitions().empty());
    assert(std::abs(host.node(3)->composite.opacity - 0.25f) < 1e-3f);
    KovaVirtualAxItemC wvax[1]{{21, static_cast<uint8_t>(Role::Row), 0, 7, {2, 4, 80, 18}, "r-2", 3, 0, "Selected Row", 12, 0, "focused,selected", 16, 0}};
    assert(host.set_virtual_ax_subtree(3, wvax) && host.accessibility_tree_json().find("Selected Row") != std::string::npos);
    assert(host.accessibility_tree_json().find("Modal") != std::string::npos && host.agent_snapshot().find("Submit") != std::string::npos);
#ifdef _WIN32
    // Verify real native Win32 HWND creation, WM_NCCREATE caption, D2D1+DirectWrite
    // WM_PRINTCLIENT rendering (cached brush/format + pooled opacity layer), and teardown.
    const auto require_win32 = [](bool ok, const char* msg) {
        if (!ok) {
            std::fprintf(stderr, "test_ui_hosts_pal_smoke win32 failed: %s\n", msg);
            std::fflush(stderr);
            std::exit(1);
        }
    };
    Win32NativeHost native({.title = "Kova Win32 PAL Smoke", .width = 320, .height = 200});
    native.apply(build_sample_batch(arena));
    require_win32(native.create_window(), "create_window");
    require_win32(native.window_created(), "window_created");
    HWND hwnd = static_cast<HWND>(native.native_window_handle());
    require_win32(hwnd != nullptr && IsWindow(hwnd), "valid HWND");
    wchar_t caption[128]{};
    const int caption_len = GetWindowTextW(hwnd, caption, 128);
    require_win32(caption_len > 0 &&
                      std::wstring_view(caption, static_cast<size_t>(caption_len)) == L"Kova Win32 PAL Smoke",
                  "WM_NCCREATE window caption");

    RECT client{};
    require_win32(GetClientRect(hwnd, &client) && client.right > 0 && client.bottom > 0, "GetClientRect");
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = client.right;
    bmi.bmiHeader.biHeight = -client.bottom;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HDC dc = CreateCompatibleDC(nullptr);
    require_win32(dib != nullptr && bits != nullptr && dc != nullptr, "create DIB");
    HGDIOBJ prev = SelectObject(dc, dib);
    SendMessageW(hwnd, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
    GdiFlush();
    const auto* px = static_cast<const uint32_t*>(bits);
    const uint32_t bg = px[0] & 0x00ffffffu;
    size_t non_bg = 0;
    for (int i = 0; i < client.right * client.bottom; ++i) {
        if ((px[i] & 0x00ffffffu) != bg) ++non_bg;
    }
    require_win32(bg != 0x00ffffffu && non_bg > 50, "D2D1+DirectWrite rendered pixels");
    SelectObject(dc, prev);
    DeleteDC(dc);
    DeleteObject(dib);

    require_win32(native.show_window(4), "show_window(SW_SHOWNOACTIVATE)");
    (void)native.pump_messages(false);
    native.close_window();
    require_win32(!native.window_created() && native.native_window_handle() == nullptr, "close_window");

    // Regression: Win32SystemTray cross-thread destroy while owner thread pumps messages & callbacks.
    for (int iter = 0; iter < 6; ++iter) {
        auto* tray = new Win32SystemTray();
        std::atomic<HWND> tray_hwnd{nullptr};
        std::atomic<bool> stop_pump{false};
        std::thread owner([&] {
            tray->set_visible(true);
            HWND h = tray->message_window_handle();
            tray_hwnd.store(h, std::memory_order_release);
            while (!stop_pump.load(std::memory_order_acquire)) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                if (h && IsWindow(h)) {
                    PostMessageW(h, WM_APP + 0x101u, 0, WM_LBUTTONUP);
                }
                std::this_thread::yield();
            }
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        });
        while (tray_hwnd.load(std::memory_order_acquire) == nullptr) {
            std::this_thread::yield();
        }
        HWND h = tray_hwnd.load(std::memory_order_acquire);
        require_win32(h != nullptr && IsWindow(h), "tray HWND created on owner thread");
        delete tray;
        require_win32(!IsWindow(h), "tray HWND destroyed synchronously before Win32SystemTray free");
        stop_pump.store(true, std::memory_order_release);
        owner.join();
    }

    // Regression: Win32WindowManager cross-thread force_close & cross-thread destroy with concurrent callbacks.
    for (int iter = 0; iter < 6; ++iter) {
        auto* wm = new Win32WindowManager();
        wm->set_close_veto_callback([](uint64_t) { return true; });
        std::atomic<uint64_t> wid1{0};
        std::atomic<uint64_t> wid2{0};
        std::atomic<HWND> hwnd1{nullptr};
        std::atomic<HWND> hwnd2{nullptr};
        std::atomic<bool> stop_pump{false};
        std::thread owner([&] {
            WinWindowConfig cfg{};
            cfg.title = "CrossThreadWin1";
            cfg.visible = false;
            const uint64_t id1 = wm->create_window(cfg);
            hwnd1.store(wm->native_handle(id1), std::memory_order_release);
            wid1.store(id1, std::memory_order_release);
            cfg.title = "CrossThreadWin2";
            const uint64_t id2 = wm->create_window(cfg);
            hwnd2.store(wm->native_handle(id2), std::memory_order_release);
            wid2.store(id2, std::memory_order_release);
            while (!stop_pump.load(std::memory_order_acquire)) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                HWND h2 = hwnd2.load(std::memory_order_acquire);
                if (h2 && IsWindow(h2)) {
                    PostMessageW(h2, WM_SETFOCUS, 0, 0);
                }
                std::this_thread::yield();
            }
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        });
        while (wid2.load(std::memory_order_acquire) == 0) {
            std::this_thread::yield();
        }
        HWND h1 = hwnd1.load(std::memory_order_acquire);
        HWND h2 = hwnd2.load(std::memory_order_acquire);
        require_win32(h1 != nullptr && IsWindow(h1) && h2 != nullptr && IsWindow(h2), "wm HWNDs created");
        // Cross-thread force_close must destroy h1 on its owning thread and emit Closed.
        require_win32(wm->force_close(wid1.load(std::memory_order_acquire)), "cross-thread force_close");
        require_win32(!IsWindow(h1), "h1 destroyed on owning thread");
        bool saw_closed = false;
        while (auto ev = wm->next_event()) {
            if (ev->kind == WinWmEventKind::Closed && ev->window_id == wid1.load(std::memory_order_acquire)) {
                saw_closed = true;
            }
        }
        require_win32(saw_closed, "Closed event preserved on cross-thread force_close");
        // Cross-thread destructor must synchronously destroy remaining h2 on its owning thread.
        delete wm;
        require_win32(!IsWindow(h2), "h2 destroyed synchronously before Win32WindowManager free");
        stop_pump.store(true, std::memory_order_release);
        owner.join();
    }

    // Regression: Win32WindowManager reentrant delete inside close_veto_cb_ (both veto=true and veto=false).
    for (bool veto_ret : {true, false}) {
        auto* wm = new Win32WindowManager();
        WinWindowConfig cfg{};
        cfg.title = "ReentrantCloseWin";
        cfg.visible = false;
        const uint64_t wid = wm->create_window(cfg);
        HWND h = wm->native_handle(wid);
        require_win32(wid > 0 && h != nullptr && IsWindow(h), "reentrant wm window created");
        bool cb_called = false;
        wm->set_close_veto_callback([&](uint64_t) {
            cb_called = true;
            delete wm;
            wm = nullptr;
            return veto_ret;
        });
        (void)wm->request_close(wid);
        require_win32(cb_called && wm == nullptr && !IsWindow(h), "reentrant delete inside close_veto_cb_ safe");
    }

    // Regression: per-instance thread_local callback depth isolation across two Win32WindowManager instances.
    {
        auto* wm_a = new Win32WindowManager();
        auto* wm_b = new Win32WindowManager();
        WinWindowConfig cfg_a{};
        cfg_a.title = "IsolWinA";
        cfg_a.visible = false;
        const uint64_t wa = wm_a->create_window(cfg_a);
        require_win32(wa > 0, "wm_a window created");

        std::mutex sync_mu;
        std::condition_variable sync_cv;
        bool b_entered = false;
        bool b_release = false;
        bool b_exited = false;
        std::atomic<uint64_t> wb_id{0};
        std::atomic<bool> stop_b{false};

        wm_b->set_close_veto_callback([&](uint64_t) {
            {
                std::lock_guard<std::mutex> lock(sync_mu);
                b_entered = true;
            }
            sync_cv.notify_all();
            std::unique_lock<std::mutex> lock(sync_mu);
            sync_cv.wait(lock, [&] { return b_release; });
            b_exited = true;
            return true;
        });

        std::thread thread_b([&] {
            WinWindowConfig cfg_b{};
            cfg_b.title = "IsolWinB";
            cfg_b.visible = false;
            const uint64_t wb = wm_b->create_window(cfg_b);
            wb_id.store(wb, std::memory_order_release);
            (void)wm_b->request_close(wb);
            while (!stop_b.load(std::memory_order_acquire)) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                std::this_thread::yield();
            }
        });

        {
            std::unique_lock<std::mutex> lock(sync_mu);
            sync_cv.wait(lock, [&] { return b_entered; });
        }
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            {
                std::lock_guard<std::mutex> lock(sync_mu);
                b_release = true;
            }
            sync_cv.notify_all();
        });

        bool waited_for_b = false;
        wm_a->set_close_veto_callback([&](uint64_t) {
            // Thread 1 is inside wm_a callback (depth[A] == 1) while deleting wm_b
            // whose callback is active on thread_b (in_flight[B] == 1).
            delete wm_b;
            wm_b = nullptr;
            std::lock_guard<std::mutex> lock(sync_mu);
            waited_for_b = b_exited;
            return true;
        });
        (void)wm_a->request_close(wa);
        require_win32(waited_for_b, "wm_b destructor waited for thread_b callback despite wm_a active on caller thread");
        stop_b.store(true, std::memory_order_release);
        releaser.join();
        thread_b.join();
        delete wm_a;
    }

    // Regression: Modal child window re-enables parent window on force_close and during teardown.
    {
        Win32WindowManager wm;
        WinWindowConfig parent_cfg{};
        parent_cfg.title = "ModalParent";
        parent_cfg.visible = false;
        const uint64_t pid = wm.create_window(parent_cfg);
        HWND ph = wm.native_handle(pid);
        require_win32(pid > 0 && ph != nullptr && IsWindow(ph), "modal parent created");
        WinWindowConfig modal_cfg{};
        modal_cfg.title = "ModalChild";
        modal_cfg.kind = WinWindowKind::Modal;
        modal_cfg.parent_id = pid;
        modal_cfg.visible = false;
        const uint64_t mid = wm.create_window(modal_cfg);
        require_win32(mid > 0 && !IsWindowEnabled(ph), "modal child disabled parent");
        require_win32(wm.force_close(mid), "modal child force_close");
        require_win32(IsWindowEnabled(ph) != FALSE, "parent re-enabled after modal child close");
    }
#else
    // Cross-platform (headless) regression: reentrant delete inside close_veto_cb_ and per-instance depth isolation.
    for (bool veto_ret : {true, false}) {
        auto* wm = new Win32WindowManager();
        WinWindowConfig cfg{};
        cfg.title = "HeadlessReentrant";
        cfg.visible = false;
        const uint64_t wid = wm->create_window(cfg);
        assert(wid > 0);
        bool cb_called = false;
        wm->set_close_veto_callback([&](uint64_t) {
            cb_called = true;
            delete wm;
            wm = nullptr;
            return veto_ret;
        });
        assert(!wm->request_close(wid));
        assert(cb_called && wm == nullptr);
    }
    {
        auto* wm_a = new Win32WindowManager();
        auto* wm_b = new Win32WindowManager();
        WinWindowConfig cfg{};
        cfg.title = "HeadlessIsol";
        cfg.visible = false;
        const uint64_t wa = wm_a->create_window(cfg);
        const uint64_t wb = wm_b->create_window(cfg);
        assert(wa > 0 && wb > 0);

        std::mutex sync_mu;
        std::condition_variable sync_cv;
        bool b_entered = false;
        bool b_release = false;
        bool b_exited = false;

        wm_b->set_close_veto_callback([&](uint64_t) {
            {
                std::lock_guard<std::mutex> lock(sync_mu);
                b_entered = true;
            }
            sync_cv.notify_all();
            std::unique_lock<std::mutex> lock(sync_mu);
            sync_cv.wait(lock, [&] { return b_release; });
            b_exited = true;
            return true;
        });

        std::thread thread_b([&] { (void)wm_b->request_close(wb); });
        {
            std::unique_lock<std::mutex> lock(sync_mu);
            sync_cv.wait(lock, [&] { return b_entered; });
        }
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            {
                std::lock_guard<std::mutex> lock(sync_mu);
                b_release = true;
            }
            sync_cv.notify_all();
        });

        bool waited_for_b = false;
        wm_a->set_close_veto_callback([&](uint64_t) {
            delete wm_b;
            wm_b = nullptr;
            std::lock_guard<std::mutex> lock(sync_mu);
            waited_for_b = b_exited;
            return true;
        });
        (void)wm_a->request_close(wa);
        assert(waited_for_b);
        releaser.join();
        thread_b.join();
        delete wm_a;
    }
#endif

    // Cross-platform Win32 tray & window manager C ABI null/headless contract checks.
    kova_win32_tray_destroy(0);
    kova_win32_tray_set_visible(0, true);
    kova_win32_tray_event_c_t tray_ev{};
    assert(!kova_win32_tray_poll_event(0, &tray_ev));
    const uintptr_t tray_h = kova_win32_tray_create();
    assert(tray_h != 0);
    kova_win32_tray_set_visible(tray_h, true);
    kova_win32_tray_destroy(tray_h);

    kova_win32_wm_destroy(nullptr);
    assert(kova_win32_wm_window_count(nullptr) == 0);
    assert(kova_win32_wm_force_close(nullptr, 1) == 0);
    void* wm_h = kova_win32_wm_create();
    assert(wm_h != nullptr);
    const uint64_t wid = kova_win32_wm_open_window(wm_h, "Headless", 0, 0, 0, 0, 320, 200, 0, 1, 160, 120, 0, 0, 36, 6);
    assert(wid > 0 && kova_win32_wm_window_count(wm_h) == 1);
    assert(kova_win32_wm_force_close(wm_h, wid) == 1);
    assert(kova_win32_wm_window_count(wm_h) == 0);
    kova_win32_wm_destroy(wm_h);
}

#if defined(__APPLE__)
void test_macos_wm_lifetime() {
    @autoreleasepool {
        [NSApplication sharedApplication];

        // 1. Hidden window (visible == false) force_close must clean up entries/delegates and emit Closed.
        {
            MacOsWindowManager mgr;
            MacWindowConfig cfg{};
            cfg.title = "MacHiddenClose";
            cfg.visible = false;
            const uint64_t wid = mgr.create_window(cfg);
            assert(wid > 0 && mgr.window_count() == 1);
            assert(mgr.force_close(wid));
            assert(mgr.window_count() == 0);
            bool saw_closed = false;
            while (auto ev = mgr.next_event()) {
                if (ev->kind == MacWmEventKind::Closed && ev->window_id == wid) {
                    saw_closed = true;
                }
            }
            assert(saw_closed);
        }

        // 2. Cross-thread set_bounds and force_close dispatch synchronously to main thread.
        {
            MacOsWindowManager mgr;
            MacWindowConfig cfg{};
            cfg.title = "MacCrossThreadOps";
            cfg.visible = false;
            const uint64_t wid = mgr.create_window(cfg);
            assert(wid > 0 && mgr.window_count() == 1);
            std::atomic<bool> ops_done{false};
            std::atomic<bool> bounds_ok{false};
            std::atomic<bool> close_ok{false};
            std::thread bg([&] {
                bounds_ok.store(mgr.set_bounds(wid, {20, 20, 420, 300, false}), std::memory_order_release);
                close_ok.store(mgr.force_close(wid), std::memory_order_release);
                ops_done.store(true, std::memory_order_release);
            });
            while (!ops_done.load(std::memory_order_acquire)) {
                [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode
                                      beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
            }
            bg.join();
            assert(bounds_ok.load(std::memory_order_acquire));
            assert(close_ok.load(std::memory_order_acquire));
            assert(mgr.window_count() == 0);
        }

        // 3. Concurrent delegate notifications on main thread racing against background delete,
        //    followed by post-destruction retained-delegate callbacks remaining safe no-ops.
        for (int iter = 0; iter < 6; ++iter) {
            auto* mgr = new MacOsWindowManager();
            mgr->set_close_veto_callback([](uint64_t) { return true; });
            MacWindowConfig cfg{};
            cfg.title = "MacCrossThreadStress";
            cfg.visible = false;
            const uint64_t wid = mgr->create_window(cfg);
            assert(wid > 0 && mgr->window_count() == 1);
            NSWindow* win = mgr->native_window(wid);
            assert(win != nil);
            id<NSWindowDelegate> retained_del = win.delegate;
            assert(retained_del != nil);

            std::atomic<bool> done{false};
            std::thread bg([&] {
                delete mgr;
                done.store(true, std::memory_order_release);
            });
            while (!done.load(std::memory_order_acquire)) {
                NSNotification* n = [NSNotification notificationWithName:NSWindowDidResizeNotification object:win];
                [retained_del windowDidResize:n];
                [retained_del windowDidMove:n];
                [retained_del windowDidBecomeKey:n];
                (void)[retained_del windowShouldClose:win];
                [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode
                                      beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
            }
            bg.join();

            // Post-destruction calls on retained delegate must be safe no-ops.
            NSNotification* post_n = [NSNotification notificationWithName:NSWindowWillCloseNotification object:win];
            assert([retained_del windowShouldClose:win] == YES);
            [retained_del windowWillClose:post_n];
            [retained_del windowDidResize:post_n];
            [retained_del windowDidMove:post_n];
            [retained_del windowDidBecomeKey:post_n];
            [retained_del windowDidChangeBackingProperties:post_n];
        }

        // 4. Reentrant delete inside close_veto_cb_ (both veto=true and veto=false, via request_close and delegate).
        for (bool veto_ret : {true, false}) {
            auto* mgr = new MacOsWindowManager();
            MacWindowConfig cfg{};
            cfg.title = "MacReentrant";
            cfg.visible = false;
            const uint64_t wid = mgr->create_window(cfg);
            assert(wid > 0);
            bool cb_called = false;
            mgr->set_close_veto_callback([&](uint64_t) {
                cb_called = true;
                delete mgr;
                mgr = nullptr;
                return veto_ret;
            });
            assert(!mgr->request_close(wid));
            assert(cb_called && mgr == nullptr);
        }

        // 5. Per-instance thread_local depth isolation: deleting mgr_b inside mgr_a callback on main thread
        //    must still wait for an in-flight delegate callback on mgr_b running on a background thread.
        {
            auto* mgr_a = new MacOsWindowManager();
            auto* mgr_b = new MacOsWindowManager();
            MacWindowConfig cfg{};
            cfg.title = "MacIsol";
            cfg.visible = false;
            const uint64_t wa = mgr_a->create_window(cfg);
            const uint64_t wb = mgr_b->create_window(cfg);
            NSWindow* win_b = mgr_b->native_window(wb);
            id<NSWindowDelegate> del_b = win_b.delegate;
            assert(wa > 0 && wb > 0 && win_b != nil && del_b != nil);

            std::mutex sync_mu;
            std::condition_variable sync_cv;
            bool b_entered = false;
            bool b_release = false;
            bool b_exited = false;
            mgr_b->set_close_veto_callback([&](uint64_t) {
                {
                    std::lock_guard<std::mutex> lock(sync_mu);
                    b_entered = true;
                }
                sync_cv.notify_all();
                std::unique_lock<std::mutex> lock(sync_mu);
                sync_cv.wait(lock, [&] { return b_release; });
                b_exited = true;
                return true;
            });

            std::thread bg_b([&] { (void)[del_b windowShouldClose:win_b]; });
            {
                std::unique_lock<std::mutex> lock(sync_mu);
                sync_cv.wait(lock, [&] { return b_entered; });
            }
            std::thread releaser([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                {
                    std::lock_guard<std::mutex> lock(sync_mu);
                    b_release = true;
                }
                sync_cv.notify_all();
            });

            bool waited_for_b = false;
            mgr_a->set_close_veto_callback([&](uint64_t) {
                delete mgr_b;
                mgr_b = nullptr;
                std::lock_guard<std::mutex> lock(sync_mu);
                waited_for_b = b_exited;
                return true;
            });
            (void)mgr_a->request_close(wa);
            assert(waited_for_b);
            releaser.join();
            bg_b.join();
            delete mgr_a;
        }

        // 6. kova_macos_wm_* C ABI null-pointer and invalid-argument contracts.
        kova_macos_wm_destroy(nullptr);
        assert(kova_macos_wm_open_window(nullptr, "x", 0, 0, 0, 0, 320, 200, 0, 1, 160, 120, 0, 0, 0, 36) == 0);
        assert(kova_macos_wm_set_bounds(nullptr, 1, 0, 0, 320, 200, 0) == 0);
        assert(kova_macos_wm_set_drag_regions(nullptr, 1, nullptr, 0, nullptr, 0) == 0);
        assert(kova_macos_wm_set_close_veto(nullptr, 1, 1) == 0);
        assert(kova_macos_wm_request_close(nullptr, 1) == 0);
        assert(kova_macos_wm_force_close(nullptr, 1) == 0);
        uint8_t ev_kind = 0, ev_max = 0;
        uint64_t ev_id = 0;
        float ev_sc = 0, ev_b[4]{};
        assert(kova_macos_wm_poll_event(nullptr, &ev_kind, &ev_id, &ev_sc, ev_b, &ev_max) == 0);
        assert(kova_macos_wm_window_count(nullptr) == 0);

        void* c_mgr = kova_macos_wm_create();
        assert(c_mgr != nullptr);
        assert(kova_macos_wm_open_window(c_mgr, "BadKind", 9, 0, 0, 0, 320, 200, 0, 1, 160, 120, 0, 0, 0, 36) == 0);
        assert(kova_macos_wm_set_drag_regions(c_mgr, 1, nullptr, 2, nullptr, 0) == 0);
        const uint64_t c_wid = kova_macos_wm_open_window(c_mgr, "CAbiMac", 0, 0, 0, 0, 320, 200, 0, 1, 160, 120, 0, 0, 0, 36);
        assert(c_wid > 0 && kova_macos_wm_window_count(c_mgr) == 1);
        assert(kova_macos_wm_force_close(c_mgr, c_wid) == 1);
        assert(kova_macos_wm_window_count(c_mgr) == 0);
        kova_macos_wm_destroy(c_mgr);
    }
}
#endif

void test_android_host() {
    FrameArena arena;
    std::vector<std::byte> submitted;
    AndroidHostPlatform plat{};
    plat.submit = [&](std::span<const std::byte> wire) { submitted.assign(wire.begin(), wire.end()); };
    plat.measure = [](std::string_view s, uint32_t, float sz, float) { return ShapedText{float(s.size()) * sz * 0.5f, sz, s.empty() ? 0u : 1u}; };
    AndroidNativeHost host(std::move(plat));
    host.apply(build_sample_batch(arena));
    assert(!submitted.empty() && host.node_count() == 4 && host.text_spans_of(3).size() == 1);
    assert(host.hit_test({640, 480}, 250, 25) == 4u);
    KovaVirtualAxItemC avax[2]{{31, static_cast<uint8_t>(Role::Heading), 2, 0, {4, 6, 90, 20}, "ah-1", 4, 0, "Logs", 4, 0, "", 0, 0},
                               {32, static_cast<uint8_t>(Role::Button), 0, 7, {10, 30, 80, 20}, "ab-2", 4, 0, "Copy Line", 9, 0, "focused,selected", 16, 0}};
    assert(host.set_virtual_ax_subtree(3, avax));
    const auto vkids = host.virtual_ax_children(3);
    assert(vkids.size() == 2 && vkids[0].descriptor.metadata.heading_level == uint8_t(2) && vkids[1].bounds.x == 250.0f);
    assert(host.accessibility_tree_json().find("Copy Line") != std::string::npos && host.agent_query(R"({"text":"Submit"})").find("Run") != std::string::npos);
}
} // namespace

int main() {
    test_gtk4_host();
    test_win32_host();
#if defined(__APPLE__)
    test_macos_wm_lifetime();
#endif
    test_android_host();
    std::printf("PASS smoke_hosts (gtk4, win32, android over Pure-Kova scene_core.o + host_abi_exports.o)\n");
    return 0;
}
