#include "kova/ui_host/android_host.hpp"
#include "kova/ui_host/apple_common.hpp"
#include "kova/ui_host/gpui_embed.hpp"
#include "kova/ui_host/gtk4_host.hpp"
#include "kova/ui_host/ios_host.hpp"
#include "kova/ui_host/macos_host.hpp"
#include "kova/ui_host/win32_host.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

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
    auto push_bounds = [&](NodeId id, Rect r, float bw = 0, uint32_t order = 0) {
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

void test_gtk4_host() {
    FrameArena arena;
    Gtk4NativeHost host({640, 480});
    host.apply(build_sample_batch(arena));
    assert(host.node_count() == 4);
    assert(host.root() == 1);
    assert(host.hit_test(250, 25) == 4);
    assert(host.hit_test(300, 25) == 3);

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
    assert(host.accessibility_tree_json().find("Modal") != std::string::npos);
    assert(host.agent_snapshot().find("Submit") != std::string::npos);
}

void test_android_host() {
    FrameArena arena;
    std::vector<std::byte> submitted;
    AndroidHostPlatform plat{};
    plat.submit = [&](std::span<const std::byte> wire) { submitted.assign(wire.begin(), wire.end()); };
    plat.measure = [](std::string_view t, uint32_t, float sz, float) {
        return ShapedText{static_cast<float>(t.size()) * sz * 0.5f, sz, t.empty() ? 0u : 1u};
    };
    AndroidNativeHost host(std::move(plat));
    host.apply(build_sample_batch(arena));
    assert(!submitted.empty());
    assert(host.node_count() == 4);
    assert(host.text_spans_of(3).size() == 1);
    assert(host.hit_test({640, 480}, 250, 25) == 4u);
    assert(host.accessibility_tree_json().find("Search") != std::string::npos);
    assert(host.agent_query(R"({"text":"Submit"})").find("Run") != std::string::npos);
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

    size_t boxes = 0, texts = 0;
    struct PaintCount { size_t* b; size_t* t; } pc{&boxes, &texts};
    KovaGpuiPainter painter{};
    painter.context = &pc;
    painter.box = [](void* c, const KovaGpuiPaintContext*, const KovaMountPaint*, float) { ++(*static_cast<PaintCount*>(c)->b); };
    painter.text = [](void* c, const KovaGpuiPaintContext*, const KovaGpuiText* t) {
        ++(*static_cast<PaintCount*>(c)->t);
        if (t->span_count > 0) { assert(t->spans[0].color == 0x2563ebff); }
    };
    assert(kova_gpui_view_paint(view, &painter) == KOVA_GPUI_OK);
    assert(boxes == 1 && texts == 2);
    assert(surf.agent_snapshot().find("Modal") != std::string::npos);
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
