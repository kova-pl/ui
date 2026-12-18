#include "kova/ui_host/android_host.hpp"
#include "kova/ui_host/apple_common.hpp"
#include "kova/ui_host/gpui_embed.hpp"
#include "kova/ui_host/gtk4_host.hpp"
#include "kova/ui_host/ios_host.hpp"
#include "kova/ui_host/macos_host.hpp"
#include "kova/ui_host/win32_host.hpp"

#include <atomic>
#include <cassert>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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
#endif
}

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

void test_gpui_host() {
    FrameArena arena;
    KovaGpuiView* view = kova_gpui_view_create(KOVA_GPUI_ABI_VERSION);
    assert(view != nullptr);
    assert(kova_gpui_view_set_bounds(view, {10, 20, 640, 480}) == KOVA_GPUI_OK);
    auto batch = build_sample_batch(arena);
    assert(kova_gpui_view_apply(view, batch.bytes().data(), batch.bytes().size()) == KOVA_GPUI_OK);

    auto& surf = gpui_embed_surface(*view);
    assert(surf.hit_test(260, 45) == 4);
    assert(surf.focus(2) && surf.focused_node() == 2);

    constexpr std::string_view kAct = R"({"ref":"n2","action":"set_text","args":"reentrant query"})";
    struct PaintState {
        KovaGpuiView* view;
        std::string_view act_json;
        bool try_reenter = true;
        size_t boxes = 0, texts = 0, reentrant_sink_calls = 0;
        int reentrant_rc = KOVA_GPUI_OK;
        std::string node2_text{};
    } st{view, kAct};
    KovaGpuiPainter painter{};
    painter.context = &st;
    painter.box = [](void* c, const KovaGpuiPaintContext* ctx, const KovaMountPaint*, float) {
        auto* s = static_cast<PaintState*>(c);
        ++s->boxes;
        if (s->try_reenter && ctx->node == 2) {
            s->reentrant_rc = kova_gpui_view_act(
                s->view, s->act_json.data(), s->act_json.size(),
                [](void* out, const char*, size_t) { ++(*static_cast<size_t*>(out)); },
                &s->reentrant_sink_calls);
        }
    };
    painter.text = [](void* c, const KovaGpuiPaintContext* ctx, const KovaGpuiText* t) {
        auto* s = static_cast<PaintState*>(c);
        ++s->texts;
        if (ctx->node == 2) { s->node2_text.assign(t->utf8, t->len); }
        if (t->span_count > 0) { assert(t->spans[0].color == 0x2563ebff); }
    };
    assert(kova_gpui_view_paint(view, &painter) == KOVA_GPUI_OK);
    assert(st.boxes == 1 && st.texts == 2);
    assert(st.reentrant_rc == KOVA_GPUI_INVALID && st.reentrant_sink_calls == 0);
    assert(st.node2_text == "initial query");
    assert(surf.agent_snapshot().find("Modal") != std::string::npos);

    std::string act_reply;
    assert(kova_gpui_view_act(
               view, kAct.data(), kAct.size(),
               [](void* out, const char* j, size_t n) { static_cast<std::string*>(out)->assign(j, n); },
               &act_reply) == KOVA_GPUI_OK);
    assert(act_reply.find("\"ok\":true") != std::string::npos);
    st.try_reenter = false;
    st.node2_text.clear();
    assert(kova_gpui_view_paint(view, &painter) == KOVA_GPUI_OK);
    assert(st.node2_text == "reentrant query");
    assert(surf.agent_snapshot().find("reentrant query") != std::string::npos);
    kova_gpui_view_destroy(view);
}
} // namespace

int main() {
    test_gtk4_host();
    test_win32_host();
    test_android_host();
    test_gpui_host();
    std::printf("PASS smoke_hosts (gtk4, win32, android, gpui over Pure-Kova scene_core.o + host_abi_exports.o)\n");
    return 0;
}
