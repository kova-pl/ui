#include "kova/common/json.hpp"
#include "kova/common/sha256.hpp"
#include "kova/ui/paint_color.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/win32_host.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <list>
#include <map>
#include <set>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <imm.h>
#include <msctf.h>
#include <uiautomationcore.h>
#include <uiautomationclient.h>
#include <uiautomationcoreapi.h>
#include "../src/ui_host/win32/win32_transfer.hpp"
#endif

namespace {

using namespace kova::ui;
using namespace kova::ui_host;
using namespace kova::view_backend;
using enum CodecId;
using kova::common::Json;
using kova::common::JsonReader;

void check(bool condition, std::string_view message = "check failed",
           std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << message << '\n';
    std::exit(EXIT_FAILURE);
}

bool approximately(float left, float right, float epsilon = 1e-4f) {
    return std::abs(left - right) <= epsilon;
}

bool same_rect(Rect left, Rect right) {
    return approximately(left.x, right.x) && approximately(left.y, right.y) &&
           approximately(left.w, right.w) && approximately(left.h, right.h);
}

Rect scaled_rect(Rect logical, uint32_t dpi) {
    const auto edge = [&](float value) {
        return std::round(value * static_cast<float>(dpi) /
                          static_cast<float>(kWin32BaseDpi));
    };
    const float left = edge(logical.x);
    const float top = edge(logical.y);
    const float right = edge(logical.x + logical.w);
    const float bottom = edge(logical.y + logical.h);
    return {left, top, right - left, bottom - top};
}

NodeSpec box(float width, float height) {
    NodeSpec node;
    node.style.width = width;
    node.style.height = height;
    return node;
}

void test_plan_layers_flat_band_pruning() {
    Win32ContractNode root{.id = 10, .parent = kNoNode, .surface = Win32Surface::View,
                           .bounds = {0, 0, 400, 300}};
    Win32ContractNode group{.id = 20, .parent = 10, .surface = Win32Surface::Scroll,
                            .bounds = {10, 20, 200, 150}};
    group.composite.opacity = 0.5f;
    group.composite.scroll_y = 12.0f;
    Win32ContractNode gpu_child{.id = 30, .parent = 20, .surface = Win32Surface::Canvas,
                                .bounds = {5, 10, 100, 80}};
    Win32ContractNode after_gpu{.id = 40, .parent = 10, .surface = Win32Surface::Text,
                                .bounds = {0, 180, 120, 24}};
    Win32ContractNode modal{.id = 50, .parent = 10, .surface = Win32Surface::Overlay,
                            .bounds = {40, 40, 120, 90}};
    const std::array tree{root, group, gpu_child, after_gpu, modal};
    // Duplicate surface binding for node 30 verifies last-write-wins deduplication.
    const std::array bindings{
        Win32SurfaceBinding{30, Win32LayerKind::WebView2},
        Win32SurfaceBinding{30, Win32LayerKind::GpuView},
    };
    const auto layers = plan_win32_layers(tree, bindings, 2.0f);
    check(layers.size() == 5, "expected D2D + OpacityGroup + D2D + GpuView + trailing D2D(overlay)");
    check(layers[0].kind == Win32LayerKind::Direct2D && layers[0].paint_nodes == std::vector<NodeId>{10});
    check(layers[1].kind == Win32LayerKind::OpacityGroup && layers[1].node_id == 20 &&
          approximately(layers[1].opacity, 0.5f));
    check(layers[2].kind == Win32LayerKind::Direct2D && layers[2].parent_group == 20 &&
          layers[2].paint_nodes == std::vector<NodeId>{20, 30});
    check(layers[3].kind == Win32LayerKind::GpuView && layers[3].node_id == 30 &&
          layers[3].parent_group == 20 && layers[3].scroll_clip.has_value());
    check(layers[4].kind == Win32LayerKind::Direct2D && layers[4].parent_group == kNoNode &&
          layers[4].paint_nodes == std::vector<NodeId>{40} &&
          layers[4].overlay_nodes == std::vector<NodeId>{50});
}

void test_composition_paint_order() {
    Win32NativeHost host;
    SimWindow sim({120, 80});
    const auto root = sim.create_node(kNoNode, {});
    auto item = box(70, 30);
    item.style.repaint_boundary = true;
    const auto a = sim.create_node(root, item);
    item.style.order = -1;
    const auto b = sim.create_node(root, item);
    host.apply(sim.commit());
    auto visuals = host.visuals();
    check(visuals.size() == 2 && visuals[0].node_id == b && visuals[1].node_id == a);
    item.style.order = 0;
    sim.set_style(b, item.style);
    host.apply(sim.commit());
    visuals = host.visuals();
    check(visuals.size() == 2 && visuals[0].node_id == a && visuals[1].node_id == b);
}

std::vector<NodeId> children(const LayoutPipeline& layout, NodeId parent) {
    std::vector<NodeId> result;
    for (NodeId id = layout.node(parent).first_child; id != kNoNode;
         id = layout.node(id).next_sibling) {
        result.push_back(id);
    }
    return result;
}

void test_role_and_primitive_mapping() {
    struct RoleCase {
        Role role;
        std::string_view name;
        int32_t control_type;
        std::string_view control_name;
        uint8_t heading;
    };
    const std::array roles{
        RoleCase{Role::None, "None", 50033, "Pane", 0},
        RoleCase{Role::Group, "Group", 50026, "Group", 0},
        RoleCase{Role::Heading, "Heading", 50020, "Text", 1},
        RoleCase{Role::Text, "Text", 50020, "Text", 0},
        RoleCase{Role::Button, "Button", 50000, "Button", 0},
        RoleCase{Role::Link, "Link", 50005, "Hyperlink", 0},
        RoleCase{Role::Image, "Image", 50006, "Image", 0},
        RoleCase{Role::List, "List", 50008, "List", 0},
        RoleCase{Role::ListItem, "ListItem", 50007, "ListItem", 0},
        RoleCase{Role::Option, "Option", 50007, "ListItem", 0},
        RoleCase{Role::TextBox, "TextBox", 50004, "Edit", 0},
        RoleCase{Role::Dialog, "Dialog", 50032, "Window", 0},
        RoleCase{Role::Status, "Status", 50017, "StatusBar", 0},
    };
    for (const auto& expected : roles) {
        check(win32_role_name(expected.role) == expected.name,
              "portable role name diverged from SimWindow");
        const auto uia = win32_uia_role(expected.role);
        check(uia.control_type_id == expected.control_type,
              "incorrect UIA control type");
        check(uia.control_type == expected.control_name,
              "incorrect UIA control type name");
        check(uia.heading_level == expected.heading,
              "incorrect UIA heading level");
    }

    const std::array surfaces{
        std::pair{PrimitiveKind::View, Win32Surface::View},
        std::pair{PrimitiveKind::Text, Win32Surface::Text},
        std::pair{PrimitiveKind::Image, Win32Surface::Image},
        std::pair{PrimitiveKind::Scroll, Win32Surface::Scroll},
        std::pair{PrimitiveKind::VirtualList, Win32Surface::VirtualList},
        std::pair{PrimitiveKind::Input, Win32Surface::Input},
        std::pair{PrimitiveKind::Canvas, Win32Surface::Canvas},
        std::pair{PrimitiveKind::Overlay, Win32Surface::Overlay},
    };
    for (const auto& [primitive, expected] : surfaces) {
        check(win32_surface(primitive) == expected,
              "incorrect native primitive mapping");
        check(!win32_surface_name(expected).empty());
    }
    check(win32_surface_name(win32_surface(PrimitiveKind::Overlay)) == "Overlay");
}

void test_utf8_to_utf16() {
    const auto bmp = utf8_to_utf16("A\xE5\xAD\x97");
    check(bmp == u"A\u5b57");

    const auto supplementary = utf8_to_utf16("\xF0\x90\x90\x80");
    check(supplementary.size() == 2);
    check(supplementary[0] == u'\xD801' && supplementary[1] == u'\xDC00');

    const auto emoji = utf8_to_utf16("\xF0\x9F\x98\x80");
    check(emoji.size() == 2);
    check(emoji[0] == u'\xD83D' && emoji[1] == u'\xDE00');

    const auto truncated = utf8_to_utf16(std::string_view("\xF0\x90\x80", 3));
    check(truncated == u"\ufffd");

    const auto bad_continuation = utf8_to_utf16(std::string_view("\xE2\x28\xA1", 3));
    check(bad_continuation.size() == 3);
    check(bad_continuation[0] == u'\ufffd' &&
          bad_continuation[1] == u'(' &&
          bad_continuation[2] == u'\ufffd');

    const auto encoded_surrogate = utf8_to_utf16(std::string_view("\xED\xA0\x80", 3));
    check(encoded_surrogate == u"\ufffd");
}

KovaMountOp make_create(FrameArena& arena, NodeId id, NodeId parent, NodeId before,
                        uint32_t slot, PrimitiveKind primitive, Role role,
                        uint8_t boundary_flags, std::string_view name) {
    KovaMountOp op{};
    op.opcode = KOVA_MOUNT_CREATE_NODE;
    op.node_id = id;
    op.payload.create.placement = {parent, before};
    op.payload.create.structural_slot_id = slot;
    op.payload.create.primitive = static_cast<uint8_t>(primitive);
    op.payload.create.role = static_cast<uint8_t>(role);
    op.payload.create.boundary_flags = boundary_flags;
    op.payload.create.name = arena.copy_string(name);
    return op;
}

KovaMountOp make_bounds(NodeId id, Rect rect, float border_width = 0) {
    KovaMountOp op{};
    op.opcode = KOVA_MOUNT_SET_BOUNDS;
    op.node_id = id;
    op.payload.bounds = {rect, border_width};
    return op;
}

KovaMountOp make_paint(NodeId id, uint32_t bg, uint32_t backdrop = 0) {
    KovaMountOp op{};
    op.opcode = KOVA_MOUNT_SET_PAINT;
    op.node_id = id;
    op.payload.paint.bg = bg;
    op.payload.paint.backdrop = backdrop;
    op.payload.paint.radius = 6;
    return op;
}

KovaMountOp make_composite(NodeId id, float opacity) {
    KovaMountOp op{};
    op.opcode = KOVA_MOUNT_SET_COMPOSITE;
    op.node_id = id;
    op.payload.composite = {1, 0, 0, 1, 0, 0, opacity, 0, 0};
    return op;
}

void test_dispatch_all_ops_and_owned_text() {
    FrameArena arena(8192);
    arena.push(make_create(arena, 1, kNoNode, kNoNode, 10,
                           PrimitiveKind::View, Role::Group, 0, "Root"));
    arena.push(make_create(arena, 2, 1, kNoNode, 20,
                           PrimitiveKind::Text, Role::Text, 0, "ASCII name"));
    arena.push(make_create(arena, 3, 1, kNoNode, 30,
                           PrimitiveKind::View, Role::Group, 0, "Removed"));
    arena.push(make_bounds(2, {10, 20, 100, 50}, 2));
    arena.push(make_paint(2, 0xff112233,
                          static_cast<uint32_t>(WinBackdrop::Mica)));
    arena.push(make_composite(2, 0.8f));

    KovaMountOp text{};
    text.opcode = KOVA_MOUNT_SET_TEXT;
    text.node_id = 2;
    text.payload.text = {arena.copy_string("A\xF0\x90\x90\x80Z"), 7, 18};
    arena.push(text);

    KovaMountOp layer{};
    layer.opcode = KOVA_MOUNT_SET_REPAINT_LAYER;
    layer.node_id = 2;
    layer.payload.repaint_layer = 1;
    arena.push(layer);

    KovaMountOp move{};
    move.opcode = KOVA_MOUNT_MOVE_NODE;
    move.node_id = 3;
    move.payload.move = {1, 2};
    arena.push(move);

    KovaMountOp remove{};
    remove.opcode = KOVA_MOUNT_REMOVE_NODE;
    remove.node_id = 3;
    arena.push(remove);
    const auto sealed = arena.seal();
    std::vector<std::byte> bytes(sealed.bytes().begin(), sealed.bytes().end());

    Win32NativeHost host;
    host.apply(std::span<const std::byte>(bytes));
    // The adapter must own every decoded string, not point into the frame.
    std::fill(bytes.begin(), bytes.end(), std::byte{0x7f});

    const auto* root = host.node(1);
    const auto* text_node = host.node(2);
    check(root != nullptr && text_node != nullptr);
    check(host.node(3) == nullptr, "removed node was retained");
    check(root->children == std::vector<NodeId>{2});
    check(text_node->name == "ASCII name");
    check(text_node->name_utf16 == u"ASCII name");
    check(text_node->text == "A\xF0\x90\x90\x80Z");
    check(text_node->text_utf16.size() == 4);
    check(text_node->text_utf16[0] == u'A');
    check(text_node->text_utf16[1] == u'\xD801' &&
          text_node->text_utf16[2] == u'\xDC00');
    check(text_node->text_utf16[3] == u'Z');
    check(text_node->font_token == 7 && text_node->font_size == 18);
    check(text_node->bounds == Rect{10, 20, 100, 50});
    check(text_node->border_width == 2);
    check(approximately(text_node->composite.opacity, 0.8f));
    check(text_node->paint.bg == 0xff112233);
    check(text_node->repaint_layer && text_node->visual_id != 0);
    check(host.backdrop() == WinBackdrop::Mica);
    check(host.dwm_systembackdrop_type() == 2);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_TREE) == 5);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_LAYOUT) == 2);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_PAINT) == 2);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_COMPOSITE) == 1);
    check(host.last_frame().operations == 10);
    check(host.last_frame().visuals_added == 1);
    check(host.last_frame().text_updates == 1);
    check(host.last_frame().backdrop_changed);
    check(host.total_frames() == 1 && host.total_operations() == 10);

    check(host.visuals().size() == 1);
    check(host.visuals()[0].node_id == 2);
    check(host.visuals()[0].parent_visual_id == 0);
    check(host.visuals()[0].device_bounds == Rect{10, 20, 100, 50});
    check(host.visuals()[0].local_bounds == Rect{10, 20, 100, 50});
}

void test_all_primitives_dpi_and_accessibility() {
    struct PrimitiveCase {
        PrimitiveKind primitive;
        Role role;
        Win32Surface surface;
        std::string_view name;
        std::string_view text;
    };
    const std::array cases{
        PrimitiveCase{PrimitiveKind::View, Role::Group, Win32Surface::View,
                      "view", ""},
        PrimitiveCase{PrimitiveKind::Text, Role::Text, Win32Surface::Text,
                      "text", "Text \xE5\xAD\x97"},
        PrimitiveCase{PrimitiveKind::Image, Role::Image, Win32Surface::Image,
                      "image", ""},
        PrimitiveCase{PrimitiveKind::Scroll, Role::List, Win32Surface::Scroll,
                      "scroll", ""},
        PrimitiveCase{PrimitiveKind::VirtualList, Role::List,
                      Win32Surface::VirtualList, "virtual-list", ""},
        PrimitiveCase{PrimitiveKind::Input, Role::TextBox, Win32Surface::Input,
                      "input", "Input \xF0\x90\x90\x80"},
        PrimitiveCase{PrimitiveKind::Canvas, Role::Status, Win32Surface::Canvas,
                      "canvas", ""},
        PrimitiveCase{PrimitiveKind::Overlay, Role::Dialog, Win32Surface::Overlay,
                      "overlay", ""},
    };

    SimWindow sim({800, 600});
    NodeSpec root_spec;
    root_spec.role = Role::Group;
    root_spec.name = "Root";
    root_spec.style.width = 800;
    root_spec.style.height = 600;
    root_spec.style.direction = Direction::Row;
    root_spec.style.padding = Edges::all(10);
    root_spec.style.gap = 8;
    const auto root = sim.create_node(kNoNode, root_spec);

    std::array<NodeId, 8> ids{};
    for (size_t index = 0; index < cases.size(); ++index) {
        const auto& expected = cases[index];
        NodeSpec node = box(expected.primitive == PrimitiveKind::Overlay ? 40 : 85, 50);
        node.primitive = expected.primitive;
        node.role = expected.role;
        node.name = std::string(expected.name);
        node.text = std::string(expected.text);
        node.structural_slot_id = static_cast<uint32_t>(100 + index);
        node.style.repaint_boundary =
            expected.primitive == PrimitiveKind::View ||
            expected.primitive == PrimitiveKind::Image;
        if (expected.primitive == PrimitiveKind::Overlay) {
            node.style.overlay_x = 20;
            node.style.overlay_y = 100;
        }
        ids[index] = sim.create_node(root, std::move(node));
    }
    const auto batch = sim.commit();

    Win32NativeHost host;
    host.apply(batch);
    check(host.root() == root);
    check(host.root_ids() == std::vector<NodeId>{root});
    check(host.nodes().size() == 9);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_TREE) != 0);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_LAYOUT) != 0);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_PAINT) != 0);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_COMPOSITE) != 0);

    const auto verify = [&](NodeId id, const PrimitiveCase* expected) {
        const auto& live = sim.layout().node(id);
        const auto* received = host.node(id);
        check(received != nullptr, "SimWindow node missing from Win32 snapshot");
        check(received->primitive == live.primitive);
        check(received->role == live.role);
        check(received->name == live.name);
        check(received->text == live.text);
        check(received->bounds == live.bounds);
        check(same_rect(host.node(id)->physical_bounds, scaled_rect(live.bounds, 96)));
        if (expected != nullptr) {
            check(received->surface == expected->surface);
            check(received->uia == win32_uia_role(expected->role));
        }
    };
    verify(root, nullptr);
    for (size_t index = 0; index < cases.size(); ++index) {
        verify(ids[index], &cases[index]);
    }
    check(host.accessibility_tree_json() == sim.accessibility_tree_json(),
          "accessibility tree diverged from SimWindow");

    size_t expected_visuals = 0;
    std::set<uint32_t> visual_ids;
    for (const auto id : ids) {
        const auto& live = sim.layout().node(id);
        if ((live.boundary_flags & BOUNDARY_REPAINT_LAYER) != 0) {
            ++expected_visuals;
            check(host.node(id)->repaint_layer);
            check(host.node(id)->visual_id != 0);
            visual_ids.insert(host.node(id)->visual_id);
        }
    }
    check(host.visuals().size() == expected_visuals);
    check(visual_ids.size() == expected_visuals);
    for (const auto& visual : host.visuals()) {
        check(visual_ids.contains(visual.id));
        check(host.node(visual.node_id) != nullptr);
        check(host.node(visual.node_id)->visual_id == visual.id);
        check(same_rect(visual.device_bounds, host.node(visual.node_id)->physical_bounds));
    }

    host.set_dpi(144);
    check(host.dpi() == 144 && approximately(host.dpi_scale(), 1.5f));
    check(approximately(host.logical_to_physical(3.5f), 5.0f));
    check(approximately(host.physical_to_logical(150.0f), 100.0f));
    check(host.node(root)->bounds == sim.layout().node(root).bounds);
    check(host.node(root)->physical_bounds == Rect{0, 0, 1200, 900});
    for (const auto id : ids) {
        check(host.node(id)->bounds == sim.layout().node(id).bounds);
        check(same_rect(host.node(id)->physical_bounds,
                        scaled_rect(host.node(id)->world_bounds, 144)));
    }
    for (const auto& visual : host.visuals()) {
        check(same_rect(visual.device_bounds,
                        host.node(visual.node_id)->physical_bounds));
    }

    host.set_dpi(192);
    check(host.dpi() == 192 && approximately(host.dpi_scale(), 2.0f));
    check(host.node(root)->physical_bounds == Rect{0, 0, 1600, 1200});
    check(host.node(ids[0])->physical_bounds ==
          scaled_rect(host.node(ids[0])->world_bounds, 192));
    check(approximately(host.logical_to_physical(3.5f), 7.0f));

    auto root_style = sim.layout().node(root).style;
    root_style.paint.backdrop = static_cast<uint32_t>(WinBackdrop::Mica);
    sim.set_style(root, root_style);
    host.apply(sim.commit());
    check(host.backdrop() == WinBackdrop::Mica);
    check(host.dwm_systembackdrop_type() == 2);
    check(host.last_frame().backdrop_changed);

    root_style.paint.backdrop = static_cast<uint32_t>(WinBackdrop::MicaAlt);
    sim.set_style(root, root_style);
    host.apply(sim.commit());
    check(host.backdrop() == WinBackdrop::MicaAlt);
    check(host.dwm_systembackdrop_type() == 4);
    check(win_backdrop_name(host.backdrop()) == "MicaAlt");

    host.set_backdrop(WinBackdrop::Acrylic);
    check(host.backdrop() == WinBackdrop::Acrylic);
    check(host.dwm_systembackdrop_type() == 3);
}

void test_visual_hierarchy_and_removal() {
    SimWindow sim({400, 300});
    NodeSpec root_spec = box(400, 300);
    root_spec.role = Role::Group;
    root_spec.name = "Root";
    root_spec.style.repaint_boundary = true;
    const auto root = sim.create_node(kNoNode, root_spec);

    NodeSpec panel_spec = box(200, 100);
    panel_spec.role = Role::Group;
    panel_spec.name = "Panel";
    panel_spec.style.repaint_boundary = true;
    const auto panel = sim.create_node(root, panel_spec);
    NodeSpec inner_spec = box(50, 20);
    inner_spec.primitive = PrimitiveKind::Text;
    inner_spec.role = Role::Text;
    inner_spec.name = "Inner";
    inner_spec.text = "inside";
    const auto inner = sim.create_node(panel, inner_spec);
    Win32NativeHost host;
    host.apply(sim.commit());
    check(host.visuals().size() == 2);
    check(host.node(root)->visual_id != 0);
    check(host.node(panel)->visual_id != 0);
    check(host.node(inner)->visual_id == 0);

    const auto root_visual = std::find_if(
        host.visuals().begin(), host.visuals().end(),
        [&](const Win32CompositionVisual& visual) { return visual.node_id == root; });
    const auto panel_visual = std::find_if(
        host.visuals().begin(), host.visuals().end(),
        [&](const Win32CompositionVisual& visual) { return visual.node_id == panel; });
    check(root_visual != host.visuals().end());
    check(panel_visual != host.visuals().end());
    check(root_visual->parent_visual_id == 0);
    check(panel_visual->parent_visual_id == host.node(root)->visual_id);
    check(panel_visual->local_bounds.x ==
          host.node(panel)->physical_bounds.x -
              host.node(root)->physical_bounds.x);
    check(panel_visual->local_bounds.y ==
          host.node(panel)->physical_bounds.y -
              host.node(root)->physical_bounds.y);

    host.set_dpi(144);
    check(host.visuals().size() == 2);
    check(host.node(panel)->visual_id != 0);
    for (const auto& visual : host.visuals()) {
        check(same_rect(visual.device_bounds,
                        host.node(visual.node_id)->physical_bounds));
    }

    sim.remove_node(panel);
    host.apply(sim.commit());
    check(host.node(panel) == nullptr);
    check(host.node(inner) == nullptr);
    check(host.visuals().size() == 1);
    check(host.visuals()[0].node_id == root);
    check(host.last_frame().visuals_removed >= 1);
}

void test_keyed_reorder_and_removal() {
    SimWindow sim({300, 200});
    NodeSpec root_spec;
    root_spec.role = Role::Group;
    root_spec.name = "List";
    const auto root = sim.create_node(kNoNode, root_spec);

    std::array<NodeId, 4> rows{};
    const std::array names{"A", "B", "C", "D"};
    for (size_t index = 0; index < rows.size(); ++index) {
        NodeSpec row = box(300, 20);
        row.role = Role::Option;
        row.name = names[index];
        row.structural_slot_id = static_cast<uint32_t>(1000 + index);
        row.style.repaint_boundary = index == 1;
        rows[index] = sim.create_node(root, std::move(row));
    }
    NodeSpec detail = box(100, 20);
    detail.primitive = PrimitiveKind::Text;
    detail.role = Role::Text;
    detail.name = "B detail";
    detail.text = "detail";
    const auto detail_id = sim.create_node(rows[1], detail);

    Win32NativeHost host;
    host.apply(sim.commit());
    check(host.node(rows[1])->children == std::vector<NodeId>{detail_id});

    const std::vector<NodeId> order{rows[3], rows[1], rows[0], rows[2]};
    sim.reorder_children(root, order);
    auto batch = sim.commit();
    host.apply(batch);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_TREE) > 0);
    check(host.node(root)->children == order);
    check(host.node(rows[1])->children == std::vector<NodeId>{detail_id});
    check(host.node(rows[1])->name == "B");
    check(host.accessibility_tree_json() == sim.accessibility_tree_json());

    sim.remove_node(rows[1]);
    batch = sim.commit();
    host.apply(batch);
    const std::vector<NodeId> remaining{rows[3], rows[0], rows[2]};
    check(host.node(root)->children == remaining);
    check(host.node(rows[1]) == nullptr);
    check(host.node(detail_id) == nullptr);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_TREE) > 0);
    check(host.last_frame().visuals_removed >= 1);
    check(host.accessibility_tree_json() == sim.accessibility_tree_json());
    check(children(sim.layout(), root) == remaining);
}

void test_spring_and_host_animation() {
    Win32Spring spring{0, 0, 1, 220, 26};
    uint32_t steps = 0;
    while (!step_win32_spring(spring, kWin32FrameSeconds)) {
        ++steps;
        check(steps < 240, "spring did not settle in two seconds");
    }
    ++steps;
    check(steps <= 120, "spring missed the 120Hz one-second budget");
    check(spring.value == 1 && spring.velocity == 0);

    SimWindow sim({100, 100});
    NodeSpec root_spec;
    root_spec.role = Role::Group;
    const auto root = sim.create_node(kNoNode, root_spec);
    NodeSpec panel = box(100, 100);
    panel.style.repaint_boundary = true;
    const auto panel_id = sim.create_node(root, panel);
    Win32NativeHost host;
    host.apply(sim.commit());
    check(host.node(panel_id)->visual_id != 0);
    check(approximately(host.node(panel_id)->composite.opacity, 1.0f));

    host.animate(panel_id, PropertyId::Opacity, 0.25f);
    check(host.transitions().size() == 1);
    check(host.transitions()[0].spring.value == 1);
    check(host.transitions()[0].spring.target == 0.25f);
    const size_t active = host.step_animations(120);
    check(active == 0, "host spring remained active after one second");
    check(approximately(host.node(panel_id)->composite.opacity, 0.25f));
    check(host.transitions()[0].spring.settled());
    check(approximately(host.visuals()[0].opacity, 0.25f));

    host.animate(panel_id, PropertyId::Opacity, 1.0f);
    check(host.transitions()[0].spring.value == 0.25f);
    check(host.step_animations(120) == 0);
    check(approximately(host.node(panel_id)->composite.opacity, 1.0f));
    host.clear_animations();
    check(host.transitions().empty());
}

void test_virtual_accessibility_snapshot() {
    Win32NativeHost host;
    SimWindow sim({240, 100});
    const auto root = sim.create_node(kNoNode, {});
    NodeSpec scroll_spec{.primitive = PrimitiveKind::Scroll};
    scroll_spec.style.height = 40;
    const auto scroll = sim.create_node(root, scroll_spec);
    NodeSpec view_spec{.primitive = PrimitiveKind::View};
    view_spec.style.height = 200;
    size_t calls = 0;
    bool include_roleless = false;
    view_spec.virtual_accessibility = [&] {
        ++calls;
        std::vector<VirtualAccessNode> fragments;
        if (include_roleless) {
            fragments.push_back({.stable_key = "decoration", .role = Role::None,
                .label = "Decoration", .bounds_in_surface = {10, 30, 50, 20}});
        }
        fragments.push_back({.stable_key = "price", .role = Role::Cell,
            .label = "Total", .value = "$42", .bounds_in_surface = {10, 30, 50, 20}});
        return fragments;
    };
    sim.create_node(scroll, std::move(view_spec));
    host.apply(sim.commit());
    sim.scroll_node(scroll, 0, 15);
    host.apply(sim.last_batch());
    check(calls == 0 && !sim.assistive_tech_active());
    ViewHirUnit unit;
    unit.view_id = 1;
    unit.templates = {{0, {{.structural_slot_id = 1}}}};
    const auto view_hir = serialize_view_hir_json(unit);
    auto& agent = host.install_agent_bridge(view_hir, generate_view_hir_agent_sidecar(view_hir));
    const auto json = agent.accessibility_tree_json();
    check(sim.assistive_tech_active() && calls == 1);
    check(json == sim.accessibility_tree_json());
    check(json.find("\"stable_key\":\"price\",\"role\":\"Cell\",\"name\":\"Total\",\"value\":\"$42\"") !=
          std::string::npos);
    check(json.find("\"bounds\":{\"x\":10,\"y\":15,\"w\":50,\"h\":20}") != std::string::npos);
    include_roleless = true;
    check(agent.accessibility_tree_json() == json, "Win32 agent JSON must omit roleless virtual fragments");
    sim.set_assistive_tech_active(false);
    sim.scroll_node(scroll, 0, 40);
    host.apply(sim.last_batch());
    check(calls == 3 && !sim.assistive_tech_active());
    check(host.accessibility_tree_json().find("stable_key") == std::string::npos);
}

void test_reset_during_accessibility_projection() {
    const auto exercise = [](auto inspect) {
        Win32NativeHost host;
        SimWindow sim({120, 80});
        const auto root = sim.create_node(kNoNode, {});
        size_t reset_calls = 0;
        size_t sibling_calls = 0;
        auto child = box(40, 20);
        child.virtual_accessibility = [&] {
            ++reset_calls;
            host.reset();
            return std::vector<VirtualAccessNode>{{.stable_key = "retired", .role = Role::Text,
                .bounds_in_surface = {0, 0, 10, 10}}};
        };
        sim.create_node(root, child);
        child.virtual_accessibility = [&] {
            ++sibling_calls;
            return std::vector<VirtualAccessNode>{};
        };
        sim.create_node(root, child);
        host.apply(sim.commit());

        inspect(host);
        check(reset_calls == 1 && sibling_calls == 0, "reset must interrupt accessibility projection");
        check(host.root_ids().empty() && host.accessibility_tree_json() == "null");

        SimWindow replacement({120, 80});
        replacement.create_node(kNoNode, {.name = "Replacement"});
        host.apply(replacement.commit());
        check(host.accessibility_tree_json().find("Replacement") != std::string::npos);
    };
    exercise([](Win32NativeHost& host) { check(host.accessibility_tree_json() == "null"); });
#ifdef _WIN32
    exercise([](Win32NativeHost& host) {
        check(host.create_window());
        const auto window = static_cast<HWND>(host.native_window_handle());
        check(SendMessageW(window, WM_GETOBJECT, 0, UiaRootObjectId) == 0,
              "UIA must discard the interrupted tree");
    });
#endif
}

#ifdef _WIN32
void test_native_pointer_down_up() {
    Win32NativeHost host({.width = 120, .height = 80});
    check(host.create_window() && host.show_window());
    const auto window = static_cast<HWND>(host.native_window_handle());
    auto scene = std::make_shared<SimWindow>(Viewport{120, 80});
    auto item = box(40, 40);
    const auto node = scene->create_node(kNoNode, item);
    (void)scene->commit();

    std::vector<PointerKind> seen;
    std::vector<PointerButton> buttons;
    scene->on_input_event(node, [&](SimWindow&, NodeId id, const InputEvent& event) {
        const auto* pointer = std::get_if<PointerEvent>(&event);
        if (!pointer || (pointer->kind != PointerKind::Down && pointer->kind != PointerKind::Up)) return false;
        check(id == node);
        seen.push_back(pointer->kind);
        buttons.push_back(pointer->button);
        return false;
    });
    check(bind_input(host, scene));

    const auto send = [&](UINT message, WPARAM wparam) {
        return SendMessageW(window, message, wparam, MAKELPARAM(20, 20));
    };
    const auto check_button = [&](UINT down, UINT up, WPARAM pressed, WPARAM released, PointerButton button) {
        seen.clear();
        buttons.clear();
        send(down, pressed);
        check(scene->has_pointer_capture() && GetCapture() == window);
        send(up, released);
        check(!scene->has_pointer_capture() && GetCapture() != window);
        check(seen == std::vector{PointerKind::Down, PointerKind::Up});
        check(buttons == std::vector{button, button});
    };
    check_button(WM_LBUTTONDOWN, WM_LBUTTONUP, MK_LBUTTON, 0, PointerButton::Primary);
    check_button(WM_RBUTTONDOWN, WM_RBUTTONUP, MK_RBUTTON, 0, PointerButton::Secondary);
    check_button(WM_MBUTTONDOWN, WM_MBUTTONUP, MK_MBUTTON, 0, PointerButton::Middle);
    check_button(WM_XBUTTONDOWN, WM_XBUTTONUP, MAKEWPARAM(MK_XBUTTON1, XBUTTON1),
                 MAKEWPARAM(0, XBUTTON1), PointerButton::Back);
    check_button(WM_XBUTTONDOWN, WM_XBUTTONUP, MAKEWPARAM(MK_XBUTTON2, XBUTTON2),
                 MAKEWPARAM(0, XBUTTON2), PointerButton::Forward);

    unsigned cancels = 0;
    scene->on_input_event(node, [&](SimWindow&, NodeId, const InputEvent& event) {
        if (const auto* pointer = std::get_if<PointerEvent>(&event); pointer && pointer->kind == PointerKind::Cancel)
            ++cancels;
        return false;
    });
    send(WM_LBUTTONDOWN, MK_LBUTTON);
    check(scene->has_pointer_capture() && GetCapture() == window);
    auto replacement = std::make_shared<SimWindow>(Viewport{120, 80});
    check(bind_input(host, replacement));
    check(!scene->has_pointer_capture() && GetCapture() != window && cancels == 1);
    check(bind_input(host, scene));
    send(WM_LBUTTONDOWN, MK_LBUTTON);
    check(scene->has_pointer_capture() && GetCapture() == window);
    check(bind_input(host, {}));
    check(!scene->has_pointer_capture() && GetCapture() != window && cancels == 2);

    scene->on_input_event(node, [&](SimWindow&, NodeId, const InputEvent& event) {
        const auto* pointer = std::get_if<PointerEvent>(&event);
        if (!pointer) return false;
        if (pointer->kind == PointerKind::Move) {
            check(bind_input(host, replacement));
            check(!scene->has_pointer_capture() && GetCapture() != window && cancels == 2);
        } else if (pointer->kind == PointerKind::Cancel) {
            ++cancels;
        }
        return false;
    });
    check(bind_input(host, scene));
    send(WM_LBUTTONDOWN, MK_LBUTTON);
    check(scene->has_pointer_capture() && GetCapture() == window);
    send(WM_MOUSEMOVE, MK_LBUTTON);
    check(!scene->has_pointer_capture() && GetCapture() != window && cancels == 3);

    check(bind_input(host, scene));
    send(WM_LBUTTONDOWN, MK_LBUTTON);
    check(scene->has_pointer_capture() && GetCapture() == window);
    scene.reset();
    check(bind_input(host, {}) && GetCapture() != window);
    host.close_window();
}

void test_webview_binding_can_replace_and_remove_itself_during_paint() {
    Win32NativeHost host({.width = 100, .height = 80, .window_mode = Win32WindowMode::Accessory});
    check(host.create_window());
    const auto window = static_cast<HWND>(host.native_window_handle());

    FrameArena arena;
    arena.push(make_create(arena, 1, kNoNode, kNoNode, 1, PrimitiveKind::View, Role::Group, 0, ""));
    arena.push(make_bounds(1, {0, 0, 100, 80}));
    arena.push(make_composite(1, .5f));
    arena.push(make_create(arena, 2, 1, kNoNode, 2, PrimitiveKind::Canvas, Role::Group, 0, ""));
    arena.push(make_bounds(2, {10, 10, 40, 30}));
    host.apply(arena.seal());

    int original_detaches = 0;
    int replacement_binds = 0;
    int replacement_detaches = 0;
    auto lifetime = std::make_shared<int>();
    const std::weak_ptr<int> original_lifetime = lifetime;
    host.set_webview2_visual(2, [&, lifetime = std::move(lifetime)](IDCompositionVisual* visual, GpuViewport) {
        if (!visual) {
            ++original_detaches;
            return true;
        }
        host.set_webview2_visual(2, [&](IDCompositionVisual* replacement, GpuViewport) {
            if (!replacement) {
                ++replacement_detaches;
                return true;
            }
            ++replacement_binds;
            FrameArena removal;
            KovaMountOp op{};
            op.opcode = KOVA_MOUNT_REMOVE_NODE;
            op.node_id = 2;
            removal.push(op);
            host.apply(removal.seal());
            check(replacement_detaches == 0, "node removal detached a WebView during paint");
            return true;
        });
        check(!original_lifetime.expired() && original_detaches == 0,
              "binding replacement retired the active callback during paint");
        return true;
    });

    SendMessageW(window, WM_PAINT, 0, 0);
    check(original_lifetime.expired() && original_detaches == 1 && replacement_binds == 0,
          "the original binding did not retire after the paint traversal");
    SendMessageW(window, WM_PAINT, 0, 0);
    check(replacement_binds == 1 && replacement_detaches == 1 && host.node(2) == nullptr,
          "node removal did not retire the replacement after paint");
}

void test_accessory_recreation_com_lifetime() {
    std::thread([] {
        const HRESULT initial = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        check(initial == S_OK, "test thread unexpectedly owns COM initialization");
        CoUninitialize();

        {
            Win32NativeHost host({.window_mode = Win32WindowMode::Accessory});
            check(host.create_window());
            HWND window = static_cast<HWND>(host.native_window_handle());
            check(window != nullptr);
            SendMessageW(window, WM_CLOSE, 0, 0);
            check(!host.window_created());

            check(host.create_window());
            window = static_cast<HWND>(host.native_window_handle());
            check(window != nullptr);
            SendMessageW(window, WM_CLOSE, 0, 0);
            check(!host.window_created());
        }

        const HRESULT after = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        check(after == S_OK, "window recreation leaked COM initialization");
        CoUninitialize();
    }).join();
}

void test_subtree_pixels() {
    Win32NativeHost host({.width = 100, .height = 80});
    check(host.create_window(), "could not create Win32 render test window");
    host.set_dpi(kWin32BaseDpi);
    HWND window = static_cast<HWND>(host.native_window_handle());

    RECT client{};
    check(GetClientRect(window, &client) != 0);
    check(client.right >= 96 && client.bottom >= 72);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = client.right;
    info.bmiHeader.biHeight = -client.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bitmap_data = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bitmap_data, nullptr, 0);
    HDC dc = CreateCompatibleDC(nullptr);
    check(bitmap != nullptr && bitmap_data != nullptr && dc != nullptr);
    HGDIOBJ previous = SelectObject(dc, bitmap);
    check(previous != nullptr && previous != HGDI_ERROR);

    FrameArena arena(4096);
    const auto add_node = [&](NodeId id, NodeId parent, Rect bounds, uint32_t color,
                              uint8_t flags = 0, PrimitiveKind primitive = PrimitiveKind::View) {
        arena.push(make_create(arena, id, parent, kNoNode, id,
                               primitive, Role::Group, flags, ""));
        arena.push(make_bounds(id, bounds));
        auto paint = make_paint(id, color);
        paint.payload.paint.radius = 0;
        arena.push(paint);
    };
    add_node(1, kNoNode, {0, 0, 100, 80}, 0x0000ffff);
    add_node(2, 1, {10, 10, 20, 20}, 0xff0000ff, BOUNDARY_REPAINT_LAYER);
    add_node(3, 2, {0, 0, 10, 10}, 0x00ff00ff);
    add_node(4, 1, {72, 36, 12, 12}, 0x00ff0080);
    add_node(5, 1, {10, 52, 20, 20}, 0xff0000ff, BOUNDARY_REPAINT_LAYER, PrimitiveKind::Scroll);
    add_node(6, 5, {5, 5, 22, 25}, 0x00ff00ff);
    add_node(7, 1, {60, 52, 20, 20}, 0xff0000ff, BOUNDARY_REPAINT_LAYER, PrimitiveKind::VirtualList);
    add_node(8, 7, {5, 5, 22, 25}, 0x00ff00ff);
    host.apply(arena.seal());

    const auto render = [&] {
        SendMessageW(window, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
        GdiFlush();
    };
    const auto pixel = [&](int x, int y) {
        return static_cast<const uint32_t*>(bitmap_data)[y * client.right + x] & 0x00ffffffu;
    };
    const auto composite = [&](float opacity) {
        FrameArena update(1024);
        auto op = make_composite(2, opacity);
        op.payload.composite.tx = 32;
        op.payload.composite.ty = 24;
        update.push(op);
        host.apply(update.seal());
        render();
    };

    render();
    check(pixel(14, 14) == 0x00ff00, "child was not rendered at its original position");
    composite(0);
    check(host.visuals()[0].opacity == 0);
    check(pixel(14, 14) == 0x0000ff && pixel(46, 38) == 0x0000ff,
          "zero opacity left pixels at the original or translated position");
    composite(1);
    check(pixel(14, 14) == 0x0000ff && pixel(46, 38) == 0x00ff00,
          "translation did not move the repaint subtree");
    composite(128.0f / 255.0f);
    check(pixel(46, 38) == pixel(76, 40),
          "overlapping primitives did not blend as one group");

    for (const int x : {10, 60}) {
        check(pixel(x + 2, 54) == 0xff0000 && pixel(x + 7, 59) == 0x00ff00,
              "unscrolled content and viewport pixels are incorrect");
        check(pixel(x + 22, 59) == 0x0000ff, "unscrolled content escaped the viewport");
    }
    FrameArena scroll_update(1024);
    for (const NodeId id : {5, 7}) {
        auto op = make_composite(id, 1);
        op.payload.composite.scroll_x = 10;
        op.payload.composite.scroll_y = 8;
        scroll_update.push(op);
    }
    host.apply(scroll_update.seal());
    render();
    for (const int x : {10, 60}) {
        check(pixel(x + 2, 54) == 0x00ff00, "scroll offsets did not move the child on both axes");
        check(pixel(x + 18, 54) == 0xff0000, "scroll offsets moved the viewport background");
        check(pixel(x - 2, 54) == 0x0000ff && pixel(x + 7, 50) == 0x0000ff,
              "scrolled content escaped the viewport");
    }

    SelectObject(dc, previous);
    DeleteDC(dc);
    DeleteObject(bitmap);
}
#endif

void test_empty_frames() {
    Win32NativeHost host;
    host.apply(MountBatch{});
    host.apply(std::span<const std::byte>{});
    check(host.total_frames() == 0 && host.total_operations() == 0);
    check(host.root() == kNoNode);
    check(host.accessibility_tree_json() == "null");
}

void test_accessory_window_policy() {
    const auto interactive = win32_window_policy(Win32WindowMode::Interactive);
    check(interactive.extended_style == 0 && interactive.mouse_activate_result == 0);
    check(interactive.show_command(5) == 5);
    const auto accessory = win32_window_policy(Win32WindowMode::Accessory);
    check((accessory.extended_style & 0x08000000) != 0);
    check(accessory.mouse_activate_result == 3);
    check(accessory.show_command(5) == 4 && accessory.show_command(0) == 0);

#ifdef _WIN32
    const HWND foreground = GetForegroundWindow();
    const HWND focus = GetFocus();
    Win32NativeHost host({.window_mode = Win32WindowMode::Accessory});
    check(host.create_window());
    const auto hwnd = static_cast<HWND>(host.native_window_handle());
    check((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0);
    check(host.show_window(SW_SHOW));
    check(SendMessageW(hwnd, WM_MOUSEACTIVATE, 0, 0) == MA_NOACTIVATE);
    check(GetForegroundWindow() == foreground && GetFocus() == focus);
    SendMessageW(hwnd, WM_CLOSE, 0, 0);
    MSG message{};
    check(!PeekMessageW(&message, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE));
#endif
}

void test_human_editing_guard() {
    SimWindow sim({300, 200});
    const auto root = sim.create_node(kNoNode, box(300, 200));
    auto input = box(140, 30);
    input.primitive = PrimitiveKind::Input;
    input.role = Role::TextBox;
    input.text = "Kova UI";
    const auto name = sim.create_node(root, input);
    input.text = "before";
    const auto other = sim.create_node(root, input);
    Win32NativeHost host;
    host.apply(sim.commit());

    const Win32TextEditState draft{.focused = true, .composing = true,
                                  .selection_start = 1, .selection_end = 4};
    host.set_text_edit_state(name, draft);
    sim.set_text(other, "agent update");
    sim.set_text(name, "competing update");
    host.apply(sim.commit());
    check(host.node(other)->text == "agent update" && host.node(name)->text == "Kova UI");
    check(host.text_edit_state(name) == draft && host.human_editing(name));
    check(host.last_frame().text_updates == 1);

    auto selection = draft;
    selection.composing = false;
    host.set_text_edit_state(name, selection);
    sim.set_text(name, "latest controller update");
    host.apply(sim.commit());
    check(host.node(name)->text == "Kova UI" && host.text_edit_state(name) == selection);

    host.set_text_edit_state(name, {});
    check(!host.human_editing(name));
    check(host.node(name)->text == "latest controller update",
          "guarded SetText was not reconciled when editing ended");

    sim.set_text(name, "human commit");
    host.apply(sim.commit());
    check(host.node(name)->text == "human commit");

    host.set_text_edit_state(name, {.focused = true});
    sim.set_text(name, "stale controller update");
    host.apply(sim.commit());
    check(host.node(name)->text == "human commit");
    sim.set_text(name, "newer human commit");
    host.apply(sim.commit());
    check(host.node(name)->text == "human commit");
    host.set_text_edit_state(name, {});
    check(host.node(name)->text == "newer human commit",
          "latest human commit did not take precedence");
    check(!host.human_editing(name));

    host.set_text_edit_state(name, {.composing = true});
    sim.set_text(name, "composition without focus");
    host.apply(sim.commit());
    check(host.node(name)->text == "newer human commit");
    sim.remove_node(name);
    host.apply(sim.commit());
    check(!host.human_editing(name));

#ifdef _WIN32
    const auto native_input = sim.create_node(root, input);
    host.apply(sim.commit());
    check(host.create_window() && host.show_window());
    const auto parent = static_cast<HWND>(host.native_window_handle());
    const HWND edit = CreateWindowExW(0, L"EDIT", L"human draft", WS_CHILD | WS_VISIBLE,
                                     10, 10, 140, 30, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(edit != nullptr && host.bind_native_editor(native_input, edit));
    SetFocus(edit);
    SendMessageW(edit, EM_SETSEL, 2, 6);
    const auto native_selection = host.text_edit_state(native_input);
    check(native_selection.focused && native_selection.selection_start == 2 &&
          native_selection.selection_end == 6);
    sim.set_text(native_input, "should be guarded");
    sim.set_text(other, "test another control");
    host.apply(sim.commit());
    wchar_t buffer[32]{};
    GetWindowTextW(edit, buffer, 32);
    check(std::wstring_view(buffer) == L"human draft");
    check(GetFocus() == edit && host.text_edit_state(native_input) == native_selection);

    sim.set_text(native_input, "pending native update");
    host.apply(sim.commit());
    GetWindowTextW(edit, buffer, 32);
    check(std::wstring_view(buffer) == L"human draft");
    SetFocus(parent);
    host.set_text_edit_state(native_input, {});
    GetWindowTextW(edit, buffer, 32);
    check(std::wstring_view(buffer) == L"pending native update",
          "pending text was not sent to the native editor");
    check(host.node(native_input)->text == "pending native update");

    sim.set_text(native_input, "new committed value");
    host.apply(sim.commit());
    GetWindowTextW(edit, buffer, 32);
    check(std::wstring_view(buffer) == L"new committed value");
    check(host.bind_native_editor(native_input, nullptr));
    DestroyWindow(edit);
#else
    check(!host.bind_native_editor(other, nullptr));
#endif
}

void test_custom_text_input() {
    SimWindow sim({200, 100});
    const auto canvas = sim.create_node(kNoNode, {.primitive = PrimitiveKind::Canvas});
    Win32NativeHost host;
    host.apply(sim.commit());
    std::optional<Utf16Range> mark;
    std::u16string text;
    Rect caret{16, 24, 2, 10};
    unsigned commands = 0;
    unsigned cancels = 0;
    auto client = std::make_shared<TextInputClient>(TextInputClient{
        .replace_text = [&](auto range, auto value) {
            check(!range);
            text = value;
            mark.reset();
        },
        .set_marked_text = [&](auto, auto value, Utf16Range) {
            text = value;
            if (text.empty()) {
                ++cancels;
                mark.reset();
            } else {
                mark = Utf16Range{2, 2 + static_cast<uint32_t>(text.size())};
            }
        },
        .unmark_text = [&] { mark.reset(); },
        .insert_newline = [&] { commands |= 1; },
        .delete_backward = [&] { commands |= 2; },
        .delete_forward = [&] { commands |= 4; },
        .selection = [] { return TextSelection{2, 4}; },
        .marked_range = [&] { return mark; },
        .text_for_range = [](Utf16Range) { return std::u16string{}; },
        .bounds_for_range = [&](Utf16Range range) -> std::optional<Rect> {
            check(range == Utf16Range{4, 4});
            return caret;
        },
        .character_index_at = [&](TextPoint point) -> std::optional<uint32_t> {
            return approximately(point.x, caret.x) && approximately(point.y, caret.y)
                ? std::optional<uint32_t>{4} : std::nullopt;
        },
    });
    check(host.bind_text_input(canvas, client));
    check(!host.focus_text_input(canvas));
#ifdef _WIN32
    check(host.create_window() && host.show_window() && host.focus_text_input(canvas));
    host.set_dpi(144);
    const auto window = static_cast<HWND>(host.native_window_handle());
    const auto start = [&] {
        SendMessageW(window, WM_IME_STARTCOMPOSITION, 0, 0);
        client->set_marked_text(std::nullopt, u"\u4f60\U00020bb7", {1, 3});
        check(host.text_input_composing(canvas) && mark == Utf16Range{2, 5});
    };
    start();
    auto* owner = host.text_input_context_owner(canvas);
    check(owner != nullptr);
#if defined(__ITfContextOwner_INTERFACE_DEFINED__)
    for (const float y : {24.0f, 34.0f}) {
        caret.y = y;
        const auto physical = scaled_rect(caret, 144);
        POINT origin{static_cast<LONG>(physical.x), static_cast<LONG>(physical.y)};
        check(ClientToScreen(window, &origin));
        RECT bounds{};
        BOOL clipped = TRUE;
        check(owner->GetTextExt(4, 4, &bounds, &clipped) == S_OK && !clipped);
        check(bounds.left == origin.x && bounds.top == origin.y &&
              bounds.right == origin.x + physical.w && bounds.bottom == origin.y + physical.h);
        LONG index = 0;
        check(owner->GetACPFromPoint(&origin, 0, &index) == S_OK && index == 4);
    }
#endif
    SendMessageW(window, WM_KEYDOWN, VK_ESCAPE, 0);
    check(!host.text_input_composing(canvas) && cancels == 1);
    start();
    SendMessageW(window, WM_IME_ENDCOMPOSITION, 0, 0);
    check(!host.text_input_composing(canvas) && cancels == 2);
    SendMessageW(window, WM_CHAR, 0xd83d, 0);
    check(text.empty());
    SendMessageW(window, WM_CHAR, 0xde00, 0);
    check(text == u"\U0001f600");
    SendMessageW(window, WM_IME_CHAR, L'\u597d', 0);
    check(text == u"\u597d");
    SendMessageW(window, WM_CHAR, L'\r', 0);
    SendMessageW(window, WM_CHAR, L'\b', 0);
    SendMessageW(window, WM_KEYDOWN, VK_DELETE, 0);
    check(commands == 7);
    start();
    host.close_window();
    check(!host.window_created() && !mark && cancels == 3);
    check(!host.text_input_context_owner(canvas));
#if defined(__ITfContextOwner_INTERFACE_DEFINED__)
    HWND detached = window;
    check(FAILED(owner->GetWnd(&detached)) && !detached);
    owner->Release();
#else
    reinterpret_cast<IUnknown*>(owner)->Release();
#endif
    check(host.create_window() && host.show_window() && host.focus_text_input(canvas));
    check(!host.text_input_composing(canvas));
    const auto recreated = static_cast<HWND>(host.native_window_handle());
    client->set_marked_text(std::nullopt, u"\u4f60", {1, 1});
    check(host.text_input_composing(canvas));
    SendMessageW(recreated, WM_CLOSE, 0, 0);
    check(!host.window_created() && !mark && cancels == 4);
    MSG quit{};
    PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
    check(host.bind_text_input(canvas, nullptr));
#else
    check(!host.text_input_composing(canvas));
    check(host.bind_text_input(canvas, nullptr));
#endif
    sim.remove_node(canvas);
    host.apply(sim.commit());
    check(!host.bind_text_input(canvas, std::move(client)));
}

void test_unbound_input_text_reconciliation() {
    SimWindow sim({140, 30});
    auto input = box(140, 30);
    input.primitive = PrimitiveKind::Input;
    input.text = "draft";
    const auto id = sim.create_node(kNoNode, input);
    Win32NativeHost host;
    host.apply(sim.commit());

    const auto release = [&](std::string_view text, const PreparedTextHandle& prepared) {
        host.set_text_edit_state(id, {.focused = true});
        {
            FrameArena arena;
            KovaMountOp op{};
            op.opcode = KOVA_MOUNT_SET_TEXT;
            op.node_id = id;
            op.payload.text = {arena.copy_string(text), 4, 18, arena.add_prepared_text(prepared), 7, 3, 1};
            arena.push(op);
            host.apply(arena.seal());
        }
        check(host.node(id)->text != text);
        host.set_text_edit_state(id, {});
        const auto* node = host.node(id);
        check(node->text == text && node->font_token == 4 && node->font_size == 18);
        check(node->text_origin_x == 7 && node->text_origin_y == 3);
        check(node->font_variant_numeric == FontVariantNumeric::TabularNums);
    };

    const auto prepared = prepare_native_text("prepared 42", 4, 18, 133, FontVariantNumeric::TabularNums);
    release("prepared 42", prepared);
    check(host.node(id)->prepared_text == prepared, "editing must retain the batch's prepared text");

    release("legacy 57", {});
#ifdef _WIN32
    const auto* node = host.node(id);
    check(node->legacy_text && node->legacy_text_width == 133);
    check(node->prepared_text && node->prepared_text->format == PreparedTextFormat::DirectWrite &&
          node->prepared_text->platform_runs, "an unbound input must have glyphs immediately after release");
#endif
}

struct AgentReply {
    explicit AgentReply(std::string json) : wire(std::move(json)), root(JsonReader(wire).read()) {}
    AgentReply(const AgentReply&) = delete;
    AgentReply& operator=(const AgentReply&) = delete;

    std::string error_code() const { return root.at("failed_step").at("code").text(); }
    std::string wire;
    Json root;
};

void test_agent_binding_lifetime() {
    ViewHirUnit unit;
    unit.templates.push_back({1, {{.structural_slot_id = 7}}});
    unit.callback_imports.push_back({1, 1, CallbackRole::AgentActionEntry, true, "press"});
    unit.agent_descriptors.push_back({.template_id = 1, .structural_slot_id = 7,
        .component_kind = "button", .label = "Save", .policy_kind = AgentPolicy::Confirm,
        .confirmation_prompt = "Save changes?", .origin = AgentValueOrigin::Public,
        .actions = {{"press", 0, {}}}});
    const auto hir = serialize_view_hir_json(unit);
    const auto sidecar = generate_view_hir_agent_sidecar(hir);

    Win32NativeHost host;
    int approvals = 0;
    int dispatches = 0;
    bool remove_during_approval = false;
    auto& bridge = host.install_agent_bridge(hir, sidecar, {
        .allow = [&](const AgentInvocation& invocation, std::string_view prompt,
                     AgentHost::Time deadline, std::stop_token) {
            check(prompt == "Save changes?" && invocation.action == "press");
            check(deadline > std::chrono::steady_clock::now());
            ++approvals;
            if (remove_during_approval) host.reset();
            return AgentDecision::Allow;
        },
    });
    check(host.agent_bridge() == &bridge);
    const auto mount = [&] {
        FrameArena frame;
        frame.push(make_create(frame, 1, kNoNode, kNoNode, 7, PrimitiveKind::View, Role::Button, 0, "Save"));
        host.apply(frame.seal());
        return host.mount_agent_node(1, {.template_id = 1, .structural_slot_id = 7, .key = "same",
            .dispatch = [&](const AgentInvocation& call, std::stop_token) {
                check(call.callback_import == 0 && call.change.source == ChangeSource::Agent);
                ++dispatches;
                return AgentDispatch{.committed = true};
            }});
    };
    const auto request = [](std::string_view ref) {
        return R"({"steps":[{"ref":")" + std::string(ref) + R"(","action":"press","args":[]}]})";
    };

    const auto first = mount();
    const AgentReply snapshot(bridge.snapshot());
    check(snapshot.root.items().size() == 1);
    const auto ref = snapshot.root.items().front().at("ref").text();
    const AgentReply query(bridge.query(R"({"text":"save","kind":"button"})"));
    check(query.root.at("entries").items().front().at("ref").text() == ref);
    check(AgentReply(bridge.act(request(ref))).root.at("ok").flag());
    check(approvals == 1 && dispatches == 1);

    remove_during_approval = true;
    check(AgentReply(bridge.act(request(ref))).error_code() == "stale_ref");
    check(host.root() == kNoNode && approvals == 2 && dispatches == 1);
    const auto second = mount();
    check(second.idx == first.idx && second.generation != first.generation);
    check(AgentReply(bridge.act(request(ref))).error_code() == "stale_ref");
    check(approvals == 2 && dispatches == 1);
    FrameArena frame;
    frame.push({.opcode = KOVA_MOUNT_REMOVE_NODE, .node_id = 1});
    host.apply(frame.seal());
    check(AgentReply(bridge.snapshot()).root.items().empty());

    Win32NativeHost unattended;
    auto& other_bridge = unattended.install_agent_bridge(hir, sidecar);
    other_bridge.mount({.template_id = 1, .structural_slot_id = 7});
    check(AgentReply(other_bridge.act(request("Save"))).error_code() == "approval_denied");
}

std::string read_settings_fixture(std::string_view name) {
    std::ifstream file(std::filesystem::path(KOVA_UI_FIXTURES_DIR) / name, std::ios::binary);
    check(file.is_open(), "open Settings fixture");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

const Json& settings_node(const Json& view, uint32_t tid, uint32_t slot) {
    for (const auto& entry : view.at("templates").items()) {
        if (entry.at("template_id").number<uint32_t>() != tid) continue;
        for (const auto& node : entry.at("nodes").items()) {
            if (node.at("slot").number<uint32_t>() == slot) return node;
        }
    }
    throw std::logic_error("unknown Settings fixture slot");
}

AgentPolicy fixture_policy(std::string_view name) {
    const std::array names{"Allow", "Confirm", "Secret", "Hidden", "Redact", "Deny"};
    const auto found = std::ranges::find(names, name);
    check(found != names.end());
    return static_cast<AgentPolicy>(found - names.begin());
}

ViewHirUnit settings_hir(const Json& view, const Json& manifest) {
    ViewHirUnit unit;
    for (const auto& entry : view.at("templates").items()) {
        auto& target = unit.templates.emplace_back();
        target.template_id = *entry.at("template_id").number<uint32_t>();
        for (const auto& source : entry.at("nodes").items()) {
            auto& node = target.nodes.emplace_back();
            node.structural_slot_id = *source.at("slot").number<uint32_t>();
            if (source.at("kind").text() == "text") node.primitive = PrimitiveKind::Text;
            if (const auto parent = source.at("parent_slot").number<uint32_t>()) {
                target.nodes.at(*parent - 1).children.push_back(
                    {ChildKind::Node, static_cast<uint32_t>(target.nodes.size() - 1)});
            }
        }
    }
    const auto link = [&](uint32_t tid, uint32_t slot, ChildKind kind, uint32_t child) {
        unit.templates.at(tid - 1).nodes.at(slot - 1).children.push_back(
            {.kind = kind, .index = child, .structural_slot_id = slot,
             .expression = {{.value = {kind == ChildKind::Each ? U32 : Bool, 1, {}}}}});
    };
    for (const auto& wire : manifest.at("nodes").items()) {
        auto& descriptor = unit.agent_descriptors.emplace_back();
        descriptor.template_id = *wire.at("template_id").number<uint32_t>();
        descriptor.structural_slot_id = *wire.at("structural_slot_id").number<uint32_t>();
        const auto& node = settings_node(view, descriptor.template_id, descriptor.structural_slot_id);
        descriptor.component_kind = node.at("kind").text();
        descriptor.label = node.at("label").text();
        check(descriptor.component_kind == wire.at("component_kind").text() &&
              descriptor.label == wire.at("label").text());
        descriptor.origin = node.at("sensitive").flag() ? AgentValueOrigin::Sensitive
                                                        : AgentValueOrigin::Public;
        descriptor.policy_kind = fixture_policy(node.at("policy").text("Allow"));
        check(descriptor.policy_kind == fixture_policy(wire.at("policy_kind").text()));
        descriptor.confirmation_prompt = node.at("confirmation_prompt").text();
        descriptor.agent_flags = *wire.at("agent_flags").number<uint8_t>();
        descriptor.row_text_slot = wire.at("row_text_slot").number<uint32_t>();
        for (const auto& part : wire.at("section_chain").items())
            descriptor.section_chain.push_back(part.text());
        const auto& domain = wire.at("value_domain");
        const std::array domains{"None", "Bool", "Text", "Number", "ClosedItems"};
        const auto kind = std::ranges::find(domains, domain.at("kind").text());
        check(kind != domains.end());
        descriptor.value_domain.kind = static_cast<AgentDomainKind>(kind - domains.begin());
        for (const auto& item : domain.at("items").items())
            descriptor.value_domain.items.push_back({item.at("value").text(), item.at("label").text()});
        for (const auto& action : wire.at("actions").items()) {
            const auto name = action.at("name").text();
            const auto import = *action.at("callback_import").number<uint32_t>();
            check(node.at("bindings").at(name).number<uint32_t>() == import);
            unit.callback_imports.resize(std::max(unit.callback_imports.size(), size_t{import} + 1));
            unit.callback_imports[import] = {import + 1, import + 1, CallbackRole::AgentActionEntry, true, name};
            auto& binding = descriptor.actions.emplace_back(AgentAction{name, import, {}});
            for (const auto& arg : action.at("args").items())
                binding.args.push_back(static_cast<CodecId>(*arg.number<uint16_t>()));
        }
    }
    // ViewHIR needs the row-text source and disclosure parents as logical
    // instances. The compact Settings fixture expresses them implicitly.
    unit.agent_descriptors.push_back({.template_id = 4, .structural_slot_id = 1,
        .component_kind = "text", .label = "Member name",
        .value_domain = {.kind = AgentDomainKind::Text}, .origin = AgentValueOrigin::Public});
    unit.agent_descriptors.push_back({.template_id = 2, .structural_slot_id = 6,
        .component_kind = "text", .label = settings_node(view, 2, 6).at("label").text(),
        .value_domain = {.kind = AgentDomainKind::Text}, .origin = AgentValueOrigin::Public});
    for (const auto& panel : settings_node(view, 1, 1).at("panels").items()) {
        const auto target = *panel.at("template_id").number<uint32_t>();
        if (panel.at("key").text() == "general") {
            link(1, 1, ChildKind::When, target);
            continue;
        }
        auto& nodes = unit.templates.front().nodes;
        const auto slot = static_cast<uint32_t>(nodes.size() + 1);
        nodes.push_back({.structural_slot_id = slot});
        nodes.front().children.push_back({ChildKind::Node, slot - 1});
        link(1, slot, ChildKind::When, target);
        unit.agent_descriptors.push_back({.template_id = 1, .structural_slot_id = slot,
            .component_kind = "tooltip", .label = panel.at("label").text(),
            .origin = AgentValueOrigin::Public, .agent_flags = FLAG_REVEALS_CHILDREN});
    }
    link(3, 1, ChildKind::Each, 4);
    auto& delivery = unit.templates.at(4).nodes;
    delivery.push_back({.structural_slot_id = 3});
    delivery.front().children.push_back({ChildKind::Node, 2});
    unit.agent_descriptors.push_back({.template_id = 5, .structural_slot_id = 3,
        .component_kind = "tooltip", .label = "Email", .section_chain = {"Notifications", "Delivery"},
        .origin = AgentValueOrigin::Public, .agent_flags = FLAG_REVEALS_CHILDREN});
    link(5, 3, ChildKind::When, 6);
    link(5, 1, ChildKind::When, 7);
    link(6, 2, ChildKind::When, 8);
    // The denied reset callback exists in the view even though the sidecar
    // projects no action for it.
    unit.callback_imports[5] = {6, 6, CallbackRole::AgentActionEntry, true, "press"};
    return unit;
}

using FixtureRefs = std::map<std::string, std::string, std::less<>>;

void check_fixture_json(const Json& actual, const Json& expected, const FixtureRefs& refs = {}) {
    const auto resolve = [&](std::string_view key) -> std::string_view {
        const auto found = refs.find(key);
        return found == refs.end() ? key : std::string_view(found->second);
    };
    if (const auto* array = std::get_if<Json::Array>(&expected.value)) {
        check(std::holds_alternative<Json::Array>(actual.value) && actual.items().size() == array->size());
        for (size_t i = 0; i < array->size(); ++i) check_fixture_json(actual.items()[i], (*array)[i], refs);
    } else if (const auto* object = std::get_if<Json::Object>(&expected.value)) {
        check(std::holds_alternative<Json::Object>(actual.value));
        for (const auto& [key, member] : *object) check_fixture_json(actual.at(resolve(key)), member, refs);
    } else if (const auto* value = std::get_if<std::string>(&expected.value)) {
        check(actual.text() == resolve(*value), expected.source);
    } else {
        check(actual.source == expected.source, expected.source);
    }
}

struct SettingsHost {
    SimWindow sim{{480, 300}};
    Win32NativeHost host;
    std::list<AgentState> states;
    Win32AgentBridge& bridge;
    NodeId project = kNoNode;
    int prompts = 0;
    int deletes = 0;
    AgentState* tab = nullptr;
    AgentState* project_state = nullptr;
    AgentState* weekly = nullptr;
    AgentHandle project_handle{};
    AgentHandle list{};
    std::vector<AgentHandle> mateo;
    const Json* mateo_row = nullptr;
    std::function<AgentDecision()> confirm;

    SettingsHost(const Json& view, std::string_view hir, std::string_view sidecar)
        : bridge(host.install_agent_bridge(hir, sidecar, {.allow = [this](
              const AgentInvocation& call, std::string_view prompt, AgentHost::Time, std::stop_token) {
            if (call.reveal) return AgentDecision::Allow;
            check(prompt == "Delete this project member?" && call.callback_import == 8);
            check(host.human_editing(project) && host.text_edit_state(project).selection_end == 7);
            check(host.accessibility_tree_json().find("Approve") == std::string::npos);
            ++prompts;
            return confirm ? confirm() : AgentDecision::Deny;
        }})) {
        auto tabs = box(480, 300);
        tabs.name = "Settings";
        tabs.structural_slot_id = 1;
        const auto root = sim.create_node(kNoNode, tabs);
        std::array<NodeId, 4> nodes{};
        for (uint32_t slot = 1; slot <= nodes.size(); ++slot) {
            const auto& fixture = settings_node(view, 2, slot);
            auto node = box(200, 28);
            node.structural_slot_id = slot;
            node.name = fixture.at("label").text();
            node.text = fixture.at("value").text();
            if (slot < 4) {
                node.primitive = PrimitiveKind::Input;
                node.role = Role::TextBox;
            } else {
                node.role = Role::Button;
            }
            nodes[slot - 1] = sim.create_node(root, node);
        }
        host.apply(sim.commit());
        project = nodes.front();
        auto tabs_mount = binding(1, 1, {}, {.value = text(settings_node(view, 1, 1).at("active_key").text())});
        tab = &states.back();
        const auto settings = host.mount_agent_node(root, std::move(tabs_mount));
        for (uint32_t slot = 1; slot <= nodes.size(); ++slot) {
            AgentState state;
            if (slot < 4) state.value = text(settings_node(view, 2, slot).at("value").text());
            if (slot == 2 || slot == 3) state.is_set = true;
            auto mount = binding(2, slot, settings, std::move(state), {}, nodes[slot - 1]);
            const auto handle = host.mount_agent_node(nodes[slot - 1], std::move(mount));
            if (slot == 1) {
                project_handle = handle;
                project_state = &states.back();
            }
        }
        const auto hidden = bridge.mount(binding(2, 5, settings, {}));
        bridge.mount(binding(2, 6, hidden, {.value = text(settings_node(view, 2, 6).at("value").text())}));
        const auto members = section(1, 2, settings, "members");
        const auto notifications = section(1, 3, settings, "notifications");
        auto collection = binding(3, 1, members, {});
        collection.dispatch = [this](const AgentInvocation& call, std::stop_token) {
            if (call.action != "restore" || !mateo.empty() || call.args.front().text != "m24")
                return AgentDispatch{};
            return AgentDispatch{.committed = true, .restored = mount_member(*mateo_row)};
        };
        list = bridge.mount(std::move(collection));
        for (const auto& row : settings_node(view, 3, 1).at("rows").items()) {
            const auto key = row.at("id").text();
            if (key != "m11" && key != "m24") continue;
            if (key == "m24") mateo_row = &row;
            mount_member(row);
        }
        const auto email = section(5, 3, notifications, {});
        const auto digest = section(6, 2, email, {});
        const auto initial = settings_node(view, 8, 1).at("value").flag();
        auto toggle = binding(8, 1, digest, {.value = Literal{Bool, initial, {}}},
                              {}, kNoNode, ChangeReason::Press);
        weekly = &states.back();
        toggle.default_boolean = initial;
        toggle.history_key = "checked";
        bridge.mount(std::move(toggle));
        bridge.mount(binding(5, 2, notifications, {}));
    }

    static Literal text(std::string value) { return {GermanString24, 0, std::move(value)}; }

    AgentMount binding(uint32_t tid, uint32_t slot, std::optional<AgentHandle> parent,
                       AgentState value, std::string key = {}, NodeId native = kNoNode,
                       std::optional<ChangeReason> reason = {}) {
        auto& state = states.emplace_back(std::move(value));
        return {.template_id = tid, .structural_slot_id = slot, .parent = parent, .key = std::move(key),
                .read = [&state] { return state; },
                .dispatch = [this, &state, native, reason](const AgentInvocation& call, std::stop_token cancel) {
                    if (cancel.stop_requested() || call.expected_version != state.version) return AgentDispatch{};
                    const auto previous = state.value;
                    if (call.action == "set_value") state.value = call.args.front();
                    if (call.action == "clear") state.value = text("");
                    if (state.is_set) state.is_set = !state.value->text.empty();
                    if (native != kNoNode && state.value) {
                        sim.set_text(native, state.value->text);
                        host.apply(sim.commit());
                    }
                    ++state.version;
                    if (reason && call.change.reason != ChangeReason::Restore && previous != state.value) {
                        auto change = call.change;
                        change.reason = *reason;
                        bridge.record_change(call.target, previous, state.value, change);
                    }
                    return AgentDispatch{.committed = true};
                }};
    }

    AgentHandle mount_member(const Json& row) {
        const auto key = row.at("id").text();
        const AgentState name{.value = text(row.at("name").text()), .shown = false};
        const auto label = bridge.mount(binding(4, 1, list, name, key));
        const auto role = bridge.mount(binding(4, 2, list, {.value = text(row.at("role").text())},
                                               key, kNoNode, ChangeReason::ItemPress));
        if (key != "m24") return role;
        const auto menu = section(4, 3, list, {}, key);
        auto& menu_state = states.back();
        bridge.mount(binding(4, 1, menu, name, key));
        auto del = binding(4, 4, menu, {}, key);
        del.dispatch = [this, &menu_state](const AgentInvocation& call, std::stop_token) {
            ++deletes;
            bridge.record_removal(call.target, list, call.change);
            menu_state.is_open = false;
            return AgentDispatch{.committed = true};
        };
        const auto button = bridge.mount(std::move(del));
        mateo = {label, role, menu, button};
        return button;
    }

    AgentHandle section(uint32_t tid, uint32_t slot, AgentHandle parent, std::string panel,
                        std::string key = {}) {
        auto mount = binding(tid, slot, parent, {.is_open = false, .repeats_trigger = !panel.empty()},
                             std::move(key));
        auto& state = states.back();
        mount.disclose = [this, &state, panel = std::move(panel)](const AgentInvocation&) {
            auto previous = tab->value;
            state.is_open = true;
            if (!panel.empty()) tab->value = text(panel);
            return [this, &state, previous = std::move(previous)] {
                state.is_open = false;
                tab->value = previous;
            };
        };
        return bridge.mount(std::move(mount));
    }
};

void test_settings_approval(const Json& view, std::string_view hir, std::string_view sidecar,
                            const Json& scenario) {
    SettingsHost settings(view, hir, sidecar);
    const auto& events = scenario.at("events").items();
    settings.host.set_text_edit_state(settings.project, {.focused = true, .composing = true, .selection_end = 7});
    settings.confirm = [&] {
        const auto& edit = events.at(4);
        const auto before = settings.project_state->value;
        settings.project_state->value = SettingsHost::text(edit.at("value").text());
        ++settings.project_state->version;
        settings.bridge.record_change(settings.project_handle, before, settings.project_state->value,
                                      {ChangeSource::Keyboard, ChangeReason::InputChange});
        const auto selection = *edit.at("selection_utf16").items().back().number<uint32_t>();
        settings.host.set_text_edit_state(settings.project, {.focused = true, .selection_start = selection,
                                                            .selection_end = selection});
        return AgentDecision::Allow;
    };
    const AgentReply receipt(settings.bridge.act(events.at(1).at("request").source));
    check(receipt.root.at("ok").flag(), receipt.wire);
    check(settings.prompts == 1 && settings.deletes == 1 && settings.tab->value->text == "notifications");
    check(settings.host.node(settings.project)->text == "Kova UI" && settings.weekly->value->bits == 1);
    check(settings.host.text_edit_state(settings.project) ==
          Win32TextEditState{.focused = true, .selection_start = 17, .selection_end = 17});

    const auto& expected = events.at(6).at("receipt");
    FixtureRefs refs{{"c6", "c" + std::to_string(settings.list.generation)}};
    const auto& actual_steps = receipt.root.at("steps").items();
    const auto& expected_steps = expected.at("steps").items();
    check(actual_steps.size() == expected_steps.size());
    for (size_t i = 0; i < expected_steps.size(); ++i)
        refs.try_emplace(expected_steps[i].at("ref").text(), actual_steps[i].at("ref").text());
    check_fixture_json(receipt.root, expected, refs);

    // The renderer can retire the unmounted row as soon as the dispatch
    // completes. Keep its old ref to test the restored row's new lifetime.
    const auto old_button = settings.mateo.back();
    for (const auto handle : std::span(settings.mateo).first(3)) check(settings.bridge.unmount(handle));
    settings.mateo.clear();
    const AgentReply undo(settings.bridge.undo_source(UndoSource::Agent));
    const auto& expected_undo = events.at(7).at("expect");
    for (const auto field : {"reverted_entry_ids", "skipped"})
        check_fixture_json(undo.root.at(field), expected_undo.at(field));
    const auto& restored = undo.root.at("restored_keyed_items").items();
    check(restored.size() == 1, undo.wire);
    const auto& expected_item = expected_undo.at("restored_keyed_items").items().front();
    for (const auto field : {"entry_id", "ref_id", "key", "action"})
        check_fixture_json(restored.front().at(field), expected_item.at(field), refs);
    check(settings.mateo.back().generation != old_button.generation);
    check(restored.front().at("generation").number<uint64_t>() == settings.mateo.back().generation);
    check(settings.project_state->value->text == "Kova UI workspace" && settings.weekly->value->bits == 0);
    check(settings.host.human_editing(settings.project));

    const AgentReply history(settings.bridge.history());
    const auto& actual_history = history.root.items();
    const auto& expected_history = scenario.at("history_after_undo").items();
    check(actual_history.size() == expected_history.size(), history.wire);
    for (size_t i = 0; i < 5; ++i) check_fixture_json(actual_history[i], expected_history[i], refs);
    // The shared bridge restores fields in reverse commit order. Validate
    // each Restore record by live field identity and its ordered values.
    const auto restores = std::span(actual_history).subspan(5);
    for (const auto& entry : std::span(expected_history).subspan(5)) {
        const auto actual = std::ranges::find_if(restores, [&](const Json& candidate) {
            return candidate.at("ref_id").text() == refs.at(entry.at("ref_id").text());
        });
        check(actual != restores.end());
        for (const auto& [field, member] : std::get<Json::Object>(entry.value))
            if (field != "id") check_fixture_json(actual->at(field), member, refs);
    }
    const auto stale_request = R"({"steps":[{"ref":")" + refs.at("c8") + R"(","action":"press","args":[]}]})";
    check_fixture_json(AgentReply(settings.bridge.act(stale_request)).root, events.back().at("expect"), refs);
}

void test_settings_fixture() {
    const auto view = read_settings_fixture("settings_page.view.json");
    const AgentReply fixture(view);
    const AgentReply manifest(read_settings_fixture("settings_page.agent.v1.json"));
    check(kova::common::sha256_hex(view) == manifest.root.at("view_digest").text());
    auto unit = settings_hir(fixture.root, manifest.root);
    const auto hir = serialize_view_hir_json(unit);
    const auto sidecar = generate_view_hir_agent_sidecar(hir);

    {
        SettingsHost settings(fixture.root, hir, sidecar);
        const AgentReply expected(read_settings_fixture("settings_snapshot.expected.json"));
        const AgentReply snapshot(settings.bridge.snapshot());
        check_fixture_json(snapshot.root, expected.root.at("entries"));
        check(snapshot.wire.find("fixture-token-initial") == std::string::npos);
        check(snapshot.wire.find("billing@example.invalid") == std::string::npos);
        check(snapshot.wire.find("Recovery codes") == std::string::npos);
    }

    const AgentReply trajectory(read_settings_fixture("settings_trajectory.expected.json"));
    for (const auto& scenario : trajectory.root.at("cases").items()) {
        if (scenario.at("case_id").text() == "settings_page.approve_and_undo") {
            test_settings_approval(fixture.root, hir, sidecar, scenario);
            continue;
        }
        SettingsHost settings(fixture.root, hir, sidecar);
        const Win32TextEditState draft{.focused = true, .composing = true, .selection_start = 4, .selection_end = 7};
        settings.host.set_text_edit_state(settings.project, draft);
        std::string pending_receipt;
        for (const auto& event : scenario.at("events").items()) {
            const auto& request = event.at("request");
            const auto& expected = event.at("expect");
            const auto op = event.at("op").text();
            if (op == "act") {
                const AgentReply receipt(settings.bridge.act(request.source));
                if (!expected.source.empty()) {
                    check_fixture_json(receipt.root, expected);
                } else {
                    pending_receipt = receipt.wire;
                }
            } else if (op == "query") {
                const AgentReply query(settings.bridge.query(request.source));
                check_fixture_json(query.root.at("entries"), expected);
            } else if (op == "undo_source") {
                check_fixture_json(AgentReply(settings.bridge.undo_source(UndoSource::Agent)).root, expected);
            } else if (expected.text() == "approval_requested") {
                check(settings.prompts == 1 && settings.deletes == 0);
            } else if (expected.text() == "act_result") {
                check_fixture_json(AgentReply(pending_receipt).root, event.at("receipt"));
                check(settings.tab->value->text == "general");
            } else {
                check(op == "reject", "unknown Settings replay event");
            }
        }
        const AgentReply history(settings.bridge.history());
        for (const auto key : {"history_after_undo", "expected_history_entries"}) {
            if (!scenario.at(key).source.empty()) check_fixture_json(history.root, scenario.at(key));
        }
        check(settings.host.node(settings.project)->text == "Kova UI");
        check(settings.host.text_edit_state(settings.project) == draft);
    }

    // A hash-consistent sidecar for a different view still cannot authorize
    // Allow on the trusted fixture's sensitive input.
    const auto token = std::ranges::find_if(unit.agent_descriptors, [](const auto& descriptor) {
        return descriptor.template_id == 2 && descriptor.structural_slot_id == 2;
    });
    check(token != unit.agent_descriptors.end());
    token->policy_kind = AgentPolicy::Allow;
    token->origin = AgentValueOrigin::Public;
    const auto public_schema = project_agent_schema(unit);
    token->origin = AgentValueOrigin::Sensitive;
    const auto sensitive_view = serialize_view_hir_json(unit);
    const auto rebound = serialize_agent_sidecar(public_schema, sensitive_view);
    Win32NativeHost host;
    try {
        host.install_agent_bridge(sensitive_view, rebound);
        check(false, "allowed a sensitive field");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find("E_UI_SENSITIVE_EXPOSED") != std::string_view::npos);
    }
    check(host.agent_bridge() == nullptr);
}

#ifdef _WIN32
void test_ole_transfer_data_object() {
    const TransferData expected{
        {{{"text/plain", {'c', 'a', 'f', 0xc3, 0xa9}}, {"text/html", {'<', 'p', '>'}},
          {"application/x-kova-table", {0, 2, 0xff}}}},
        {{{"image/png", {0x89, 'P', 'N', 'G', 0}}, {"image/webp", {'R', 'I', 'F', 'F', 0}}}},
    };
    const auto object = detail::make_clipboard_object(expected);
    check(object && detail::read_clipboard_object(*object.Get()) == expected);
    const auto offer = detail::clipboard_offer(*object.Get());
    check(offer.contains("application/x-kova-table") && offer.contains("image/png"));
    const auto html = detail::read_medium(*object.Get(), detail::clipboard_format("HTML Format"), 1024);
    check(html && detail::html_fragment(*html) == expected[0].formats.at("text/html"));
    const auto text = detail::read_medium(*object.Get(), CF_UNICODETEXT, 1024);
    check(text && detail::utf8_clipboard_text(*text) == expected[0].formats.at("text/plain"));
}
#endif

} // namespace

void test_text_spans_and_paged_node_table() {
    // "fn 你好😀()" -> "fn "(3B, 3 u16), "你好"(6B, 2 u16), "😀"(4B, 2 u16), "()"(2B, 2 u16) => 15B, 9 u16
    const std::string_view code = "fn 你好😀()";
    const std::array<TextSpanRun, 3> runs{{
        {0, 2, 0x3b82f6ff, 0, 0},       // "fn" -> u16 [0, 2)
        {3, 9, 0, 0xe9ddffff, 1},       // "你好" -> u16 [3, 5), inherits default fg
        {9, 13, 0xf97316ff, 0, 0},      // "😀" -> u16 [5, 7) surrogate pair
    }};
    const auto resolved = resolve_win32_text_spans(code, runs, 0x172033ff);
    check(resolved.size() == 5, "expected 5 UTF-16 span segments");
    check(resolved[0] == Win32TextSpanSegment{0, 2, 0x3b82f6ff, 0, 0});
    check(resolved[1] == Win32TextSpanSegment{2, 3, 0x172033ff, 0, 0});
    check(resolved[2] == Win32TextSpanSegment{3, 5, 0x172033ff, 0xe9ddffff, 1});
    check(resolved[3] == Win32TextSpanSegment{5, 7, 0xf97316ff, 0, 0});
    check(resolved[4] == Win32TextSpanSegment{7, 9, 0x172033ff, 0, 0});

    // Split multi-byte UTF-8 offset [3, 4) is safely ignored without corrupting neighbors.
    const std::array<TextSpanRun, 1> bad{{{3, 4, 0xff0000ff, 0, 0}}};
    const auto fallback = resolve_win32_text_spans(code, bad, 0x172033ff);
    check(fallback.size() == 1 && fallback[0] == Win32TextSpanSegment{0, 9, 0x172033ff, 0, 0});

    // Verify HostPagedNodeMap fast-page and extreme sparse NodeId handling in Win32NativeHost.
    Win32NativeHost host;
    FrameArena arena;
    constexpr NodeId root_id = 1;
    constexpr NodeId extreme_id = (1u << 22) + 17u;
    KovaMountOp c_root{.opcode = KOVA_MOUNT_CREATE_NODE, .node_id = root_id};
    c_root.payload.create = {{kNoNode, kNoNode}, 0, uint8_t(PrimitiveKind::View), uint8_t(Role::Group), 0, 0, {}, {}};
    arena.push(c_root);
    KovaMountOp c_ext{.opcode = KOVA_MOUNT_CREATE_NODE, .node_id = extreme_id};
    c_ext.payload.create = {{root_id, kNoNode}, 0, uint8_t(PrimitiveKind::Text), uint8_t(Role::Text), 0, 0, {}, {}};
    arena.push(c_ext);
    KovaMountOp set_sp{.opcode = KOVA_MOUNT_SET_TEXT_SPANS, .node_id = extreme_id};
    set_sp.payload.text_spans = arena.copy_text_spans(runs);
    arena.push(set_sp);
    host.apply(arena.seal());
    const auto* ext_node = host.node(extreme_id);
    check(ext_node != nullptr && ext_node->text_spans.size() == 3);
    check(host.last_frame().dirty_ops(DirtyTier::DIRTY_PAINT) == 1);
}

int main() {
    test_plan_layers_flat_band_pruning();
    test_text_spans_and_paged_node_table();
    test_composition_paint_order();
    constexpr auto color = kova::ui::rgba8_from_rrggbbaa(0x1258b980);
    static_assert(color.r == 0x12 && color.g == 0x58 &&
                  color.b == 0xb9 && color.a == 0x80);
    test_role_and_primitive_mapping();
    test_utf8_to_utf16();
    test_dispatch_all_ops_and_owned_text();
    test_all_primitives_dpi_and_accessibility();
    test_virtual_accessibility_snapshot();
    test_reset_during_accessibility_projection();
    test_visual_hierarchy_and_removal();
    test_keyed_reorder_and_removal();
    test_spring_and_host_animation();
    test_empty_frames();
    test_accessory_window_policy();
    test_human_editing_guard();
    test_custom_text_input();
    test_unbound_input_text_reconciliation();
    test_agent_binding_lifetime();
    test_settings_fixture();
#ifdef _WIN32
    test_native_pointer_down_up();
    test_ole_transfer_data_object();
    test_webview_binding_can_replace_and_remove_itself_during_paint();
    test_accessory_recreation_com_lifetime();
    test_subtree_pixels();
#endif
    std::cout << "test_ui_host_win32: PASS\n";
    return EXIT_SUCCESS;
}
