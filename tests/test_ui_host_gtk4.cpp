#include "kova/common/json.hpp"
#include "kova/ui/paint_color.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/ui_host/gtk4_host.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <iostream>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(KOVA_HAVE_GTK4)
#include "../src/ui_host/gtk4/gtk4_agent_bridge.hpp"
#include <gtk/gtk.h>
#if defined(KOVA_GTK4_TEST_X11) && defined(GDK_WINDOWING_X11)
#include <gdk/x11/gdkx.h>
#undef None
#undef Status
#undef Success
#endif
#if defined(__linux__) && GTK_CHECK_VERSION(4, 14, 0) && __has_include(<linux/dma-heap.h>)
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif
#endif

namespace {

using namespace kova::ui;
using namespace kova::ui_host;
using namespace kova::view_backend;
using enum CodecId;
using enum DirtyTier;
using enum MountOpcode;
using enum PrimitiveKind;

void check(bool condition, std::string_view message = "check failed",
           std::source_location at = std::source_location::current()) {
    if (condition) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << message << '\n';
    std::exit(EXIT_FAILURE);
}

bool close(float left, float right, float epsilon = 0.0001f) {
    return std::abs(left - right) <= epsilon;
}

std::vector<NodeId> children(const LayoutPipeline& layout, NodeId parent) {
    std::vector<NodeId> result;
    for (NodeId id = layout.node(parent).first_child; id != kNoNode;
         id = layout.node(id).next_sibling) {
        result.push_back(id);
    }
    return result;
}

void check_tree_parity(const Gtk4NativeHost& host, const LayoutPipeline& layout, NodeId id) {
    const auto& expected = layout.node(id);
    const auto& actual = host.node(id);
    check(actual.id == id, "host node ID mismatch");
    check(actual.parent == expected.parent, "host parent mismatch");
    check(actual.primitive == expected.primitive, "host primitive mismatch");
    check(actual.role == expected.role, "host role mismatch");
    check(actual.name == expected.name, "host accessible name mismatch");
    check(actual.text == expected.text, "host text mismatch");
    check(actual.bounds == expected.bounds, "host bounds mismatch");
    check(actual.border_width == expected.style.border_width, "host border width mismatch");
    check(actual.boundary_flags == expected.boundary_flags, "host boundary flags mismatch");
    check(actual.repaint_boundary ==
              ((expected.boundary_flags & BOUNDARY_REPAINT_LAYER) != 0),
          "host repaint boundary mismatch");
    const auto expected_children = children(layout, id);
    check(actual.children == expected_children, "host child order mismatch");
    for (const NodeId child : expected_children) check_tree_parity(host, layout, child);
}

NodeSpec box(float width, float height, Role role = Role::None, std::string name = {}) {
    NodeSpec spec;
    spec.style.width = width;
    spec.style.height = height;
    spec.role = role;
    spec.name = std::move(name);
    return spec;
}

NodeSpec primitive_box(PrimitiveKind primitive, float width, float height,
                       Role role = Role::None, std::string name = {}) {
    NodeSpec spec = box(width, height, role, std::move(name));
    spec.primitive = primitive;
    return spec;
}

void set_host_text(Gtk4NativeHost& host, NodeId id, std::string_view text) {
    FrameArena batch(1024);
    KovaMountOp op{};
    op.opcode = KOVA_MOUNT_SET_TEXT;
    op.node_id = id;
    op.payload.text = {batch.copy_string(text), 0, 14};
    batch.push(op);
    host.apply(batch.seal());
}

constexpr std::array<Role, 13> all_roles{
    Role::None, Role::Group, Role::Heading, Role::Text, Role::Button, Role::Link,
    Role::Image, Role::List, Role::ListItem, Role::Option, Role::TextBox, Role::Dialog,
    Role::Status,
};

#if defined(KOVA_HAVE_GTK4)
template <class Predicate>
bool render_tree_contains(GskRenderNode* node, const Predicate& matches) {
    if (!node) return false;
    if (matches(node)) return true;
    switch (gsk_render_node_get_node_type(node)) {
    case GSK_CONTAINER_NODE:
        for (guint i = 0; i < gsk_container_node_get_n_children(node); ++i) {
            if (render_tree_contains(gsk_container_node_get_child(node, i), matches)) return true;
        }
        return false;
    case GSK_TRANSFORM_NODE:
        return render_tree_contains(gsk_transform_node_get_child(node), matches);
    case GSK_ROUNDED_CLIP_NODE:
        return render_tree_contains(gsk_rounded_clip_node_get_child(node), matches);
    case GSK_CLIP_NODE:
        return render_tree_contains(gsk_clip_node_get_child(node), matches);
    case GSK_OPACITY_NODE:
        return render_tree_contains(gsk_opacity_node_get_child(node), matches);
    default:
        return false;
    }
}

void check_native_paint_and_repaint_layer(Gtk4NativeHost& host, NodeId view) {
    host.present_native();
    GtkWidget* widget = host.native_widget(view);
    GtkWidget* mount = gtk_widget_get_parent(widget);
    const auto snapshot_view = [&] {
        gtk_test_widget_wait_for_draw(mount);
        GtkSnapshot* snapshot = gtk_snapshot_new();
        gtk_widget_snapshot_child(gtk_widget_get_parent(mount), mount, snapshot);
        return gtk_snapshot_free_to_node(snapshot);
    };
    const auto has_color = [](GskRenderNode* contents, const GdkRGBA& expected) {
        return render_tree_contains(contents, [&](GskRenderNode* node) {
            if (gsk_render_node_get_node_type(node) != GSK_COLOR_NODE) return false;
            const auto& color = *gsk_color_node_get_color(node);
            return close(color.red, expected.red) && close(color.green, expected.green) &&
                   close(color.blue, expected.blue) && close(color.alpha, expected.alpha);
        });
    };
    const auto set_paint = [&](uint32_t bg, bool set_bounds) {
        FrameArena batch(1024);
        if (set_bounds) {
            KovaMountOp bounds{};
            bounds.opcode = KOVA_MOUNT_SET_BOUNDS;
            bounds.node_id = view;
            bounds.payload.bounds = {host.node(view).bounds, 2};
            batch.push(bounds);
        }
        KovaMountOp paint{};
        paint.opcode = KOVA_MOUNT_SET_PAINT;
        paint.node_id = view;
        paint.payload.paint = {.bg = bg, .color = 0, .border_color = 0xe7c44bff,
                               .shadow = 2, .backdrop = 0, .radius = 9};
        batch.push(paint);
        host.apply(batch.seal());
    };
    const auto set_boundary = [&](bool enabled) {
        FrameArena batch(1024);
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_SET_REPAINT_LAYER;
        op.node_id = view;
        op.payload.repaint_layer = enabled;
        batch.push(op);
        host.apply(batch.seal());
    };

    const GdkRGBA initial_color{0x12 / 255.0f, 0x58 / 255.0f, 0xb9 / 255.0f, 0x80 / 255.0f};
    const GdkRGBA updated_color{0xd2 / 255.0f, 0x5c / 255.0f, 0x16 / 255.0f, 1};
    auto* before = snapshot_view();
    check(!has_color(before, updated_color), "view already had the updated background");
    if (before) gsk_render_node_unref(before);

    set_paint(0xd25c16ff, true);
    auto* painted = snapshot_view();
    check(has_color(painted, updated_color), "GTK CSS did not render the updated background");
    check(render_tree_contains(painted, [](GskRenderNode* node) {
        return gsk_render_node_get_node_type(node) == GSK_BORDER_NODE &&
               close(gsk_border_node_get_widths(node)[0], 2) &&
               close(gsk_border_node_get_outline(node)->corner[0].width, 9);
    }), "GTK CSS did not render the requested border and radius");
    check(render_tree_contains(painted, [](GskRenderNode* node) {
        return gsk_render_node_get_node_type(node) == GSK_OUTSET_SHADOW_NODE;
    }), "GTK CSS did not render the box shadow");
    gsk_render_node_unref(painted);

    set_boundary(true);
    auto* snapshot = snapshot_view();
    auto* retained = host.native_render_node(view);
    check(retained && render_tree_contains(snapshot, [&](GskRenderNode* node) {
        return node == retained;
    }), "the retained repaint node was absent from the emitted GTK snapshot");
    gsk_render_node_unref(snapshot);

    set_paint(0x1258b980, false);
    snapshot = snapshot_view();
    retained = host.native_render_node(view);
    check(retained && has_color(retained, initial_color) && !has_color(retained, updated_color) &&
              render_tree_contains(snapshot, [&](GskRenderNode* node) { return node == retained; }),
          "SetPaint did not update the attached repaint snapshot");
    gsk_render_node_unref(snapshot);

    set_boundary(false);
    check(host.native_render_node(view) == nullptr &&
              gtk_widget_get_parent(widget) == mount && host.native_widget(view) == widget,
          "disabling the layer did not clear its snapshot while preserving the widget");
    snapshot = snapshot_view();
    check(has_color(snapshot, initial_color), "paint disappeared when disabling the layer");
    gsk_render_node_unref(snapshot);
}
#endif

void test_all_primitives_and_parity() {
    SimWindow sim({800, 1200});
    NodeSpec root_spec;
    root_spec.role = Role::Group;
    root_spec.name = "native root";
    const NodeId root = sim.create_node(kNoNode, std::move(root_spec));

    const NodeId view = sim.create_node(
        root, primitive_box(View, 320, 72, Role::Group, "toolbar"));
    auto text_spec = primitive_box(Text, 220, 44, Role::Heading, "heading");
    text_spec.text = "Orders 世界";
    const NodeId text = sim.create_node(root, std::move(text_spec));
    const NodeId image = sim.create_node(
        root, primitive_box(Image, 64, 64, Role::Image, "orders icon"));
    const NodeId scroll = sim.create_node(
        root, primitive_box(Scroll, 260, 120, Role::List, "orders list"));
    const NodeId virtual_list = sim.create_node(
        root, primitive_box(VirtualList, 260, 120, Role::List, "virtual orders"));
    auto input_spec = primitive_box(Input, 240, 36, Role::TextBox, "filter");
    input_spec.text = "paid";
    const NodeId input = sim.create_node(root, std::move(input_spec));
    auto canvas_spec = primitive_box(Canvas, 120, 90, Role::None, "sparkline");
    canvas_spec.style.repaint_boundary = true;
    const NodeId canvas = sim.create_node(root, std::move(canvas_spec));
    auto overlay_spec = primitive_box(Overlay, 160, 100, Role::Dialog, "dialog");
    overlay_spec.style.overlay_x = 32;
    overlay_spec.style.overlay_y = 24;
    const NodeId overlay = sim.create_node(root, std::move(overlay_spec));
    (void)sim.commit();

    Gtk4NativeHost host({800, 1200});
#if defined(KOVA_HAVE_GTK4)
    std::string native_error;
    const bool native_started = host.initialize_native(&native_error);
#endif
    host.apply_mount_batch(sim.last_batch());
    check(host.root() == root, "host root mismatch");
    check(host.node_count() == 9, "host node count mismatch");
    check_tree_parity(host, sim.layout(), root);
    check(host.accessibility_tree_json() == sim.accessibility_tree_json(),
          "accessibility tree parity");

    std::array<bool, 8> seen{};
    for (const NodeId id : host.preorder()) {
        const auto primitive = host.node(id).primitive;
        const auto index = static_cast<size_t>(primitive);
        check(index < seen.size(), "unknown primitive in host replay");
        seen[index] = true;
        check(accessible_role_name(accessible_role_for(host.node(id).role)) ==
                  accessible_role_name(static_cast<AccessibleRole>(host.node(id).role)),
              "accessibility role mapping mismatch");
    }
    check(std::all_of(seen.begin(), seen.end(), [](bool value) { return value; }),
          "host did not materialize all eight primitives");
    check(host.node(text).text_measurement.width > 0 &&
              host.node(text).text_measurement.height > 0,
          "portable Pango mirror measurement is empty");
    check(host.node(input).text_measurement.width > 0,
          "input text measurement is empty");
    check(host.node(image).primitive == Image && host.node(scroll).primitive == Scroll &&
              host.node(virtual_list).primitive == VirtualList &&
              host.node(canvas).primitive == Canvas && host.node(overlay).primitive == Overlay,
          "not all primitive IDs replayed");

    host.set_linux_props(view, {"  order-toolbar \t"});
    check(host.gtk_css_class(view) == "order-toolbar", "CSS class was not trimmed");
    LinuxProps owned_props{"accent-card"};
    host.set_linux_props(view, owned_props);
    std::fill(owned_props.gtk_css_class.begin(), owned_props.gtk_css_class.end(), 'x');
    check(host.gtk_css_class(view) == "accent-card", "LinuxProps string must be owned");
    host.set_linux_props(view, {"secondary-panel"});
    check(host.gtk_css_class(view) == "secondary-panel", "CSS class replacement failed");
    bool rejected = false;
    try {
        host.set_linux_props(view, {"bad class; color: red"});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected && host.gtk_css_class(view) == "secondary-panel",
          "unsafe CSS class was accepted or mutated");
    host.set_linux_props(view, {});
    check(host.gtk_css_class(view).empty(), "empty LinuxProps did not clear the class");
    host.set_linux_props(view, {"order-toolbar"});
    check(host.stats().css_updates == 5, "CSS update accounting");

    auto probe_spec = primitive_box(Text, 100, 20, Role::Status, "probe");
    probe_spec.text = "owned";
    const NodeId probe = sim.create_node(root, std::move(probe_spec));
    (void)sim.commit();
    host.apply_mount_batch(sim.last_batch());
    sim.set_text(probe, "changed after mount");
    (void)sim.commit();
    host.apply_mount_batch(sim.last_batch());
    (void)sim.commit();
    check(host.node(probe).text == "changed after mount",
          "host text retained a MountBatch pointer");
    check(host.node(root).name == "native root",
          "host accessible name retained a MountBatch pointer");
    check(host.accessibility_tree_json() == sim.accessibility_tree_json(),
          "accessibility parity after text mutation");

    for (const Role role : all_roles) {
        const auto mapped = accessible_role_for(role);
        check(accessible_role_name(mapped) == accessible_role_name(static_cast<AccessibleRole>(role)),
              "role table order changed");
        check(!atspi_role_name(mapped).empty(), "missing AT-SPI role name");
    }
    check(primitive_name(View) == "View" && primitive_name(Overlay) == "Overlay",
          "primitive labels");
    check(!sanitize_gtk_css_class("9starts-with-digit") &&
              !sanitize_gtk_css_class("not valid") &&
              !sanitize_gtk_css_class(std::string(65, 'a')),
          "CSS sanitizer accepted an unsafe identifier");
    check(sanitize_gtk_css_class(" _valid-class_9 ") == std::string("_valid-class_9"),
          "CSS sanitizer rejected a valid identifier");

#if defined(KOVA_HAVE_GTK4)
    if (native_started) {
        check(host.native_ready(), "native GTK4 host did not become ready");
        check(host.native_window() != nullptr && host.native_root() != nullptr,
              "native window/root missing");
        check(GTK_IS_BOX(gtk_widget_get_first_child(host.native_window())),
              "native window must contain a GtkBox");
        check(GTK_IS_FIXED(host.native_root()), "native root must be a GtkFixed");
        check(GTK_IS_FIXED(host.native_widget(view)), "View must map to GtkFixed");
        check(GTK_IS_WIDGET(host.native_widget(text)), "prepared Text widget missing");
        check(std::string_view(gtk_widget_get_css_name(host.native_widget(text))) == "label",
              "Text widget must support native label styling");
        check(GTK_IS_PICTURE(host.native_widget(image)), "Image must map to GtkPicture");
        check(GTK_IS_SCROLLED_WINDOW(host.native_widget(scroll)),
              "Scroll must map to GtkScrolledWindow");
        check(GTK_IS_SCROLLED_WINDOW(host.native_widget(virtual_list)),
              "VirtualList must map to GtkScrolledWindow");
        check(GTK_IS_ENTRY(host.native_widget(input)), "Input must map to GtkEntry");
        check(GTK_IS_DRAWING_AREA(host.native_widget(canvas)),
              "Canvas must map to GtkDrawingArea");
        check(GTK_IS_OVERLAY(host.native_widget(overlay)), "Overlay must map to GtkOverlay");
        check(host.native_accessible_role(text) == GTK_ACCESSIBLE_ROLE_HEADING,
              "GTK accessible heading role mismatch");
        check(host.native_accessible_role(overlay) == GTK_ACCESSIBLE_ROLE_DIALOG,
              "GTK accessible dialog role mismatch");
        check(gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(host.native_widget(text))) ==
                  GTK_ACCESSIBLE_ROLE_HEADING,
              "GTK widget accessible role was not applied");
        check(gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(host.native_widget(canvas))) ==
                  GTK_ACCESSIBLE_ROLE_NONE,
              "GTK widget role-none parity");
        check(host.native_text_measurement(text).width > 0,
              "Pango native text measurement is empty");
        host.present_native();
        auto* text_widget = host.native_widget(text);
        auto* text_mount = gtk_widget_get_parent(text_widget);
        gtk_test_widget_wait_for_draw(text_mount);
        auto* text_snapshot = gtk_snapshot_new();
        gtk_widget_snapshot_child(text_mount, text_widget, text_snapshot);
        auto* text_node = gtk_snapshot_free_to_node(text_snapshot);
        check(render_tree_contains(text_node, [](auto* node) {
            return gsk_render_node_get_node_type(node) == GSK_TEXT_NODE;
        }), "native text widget did not submit GskTextNode");
        gsk_render_node_unref(text_node);
        check(gtk_widget_has_css_class(host.native_widget(view), "order-toolbar"),
              "LinuxProps CSS class was not applied");
        host.set_linux_props(view, {"secondary-panel"});
        check(!gtk_widget_has_css_class(host.native_widget(view), "order-toolbar") &&
                  gtk_widget_has_css_class(host.native_widget(view), "secondary-panel"),
              "LinuxProps CSS replacement did not update the GTK widget");
        host.set_linux_props(view, {"order-toolbar"});
        auto* entry = GTK_EDITABLE(host.native_widget(input));
        gtk_editable_set_text(entry, "live user input");
        gtk_editable_set_position(entry, 5);
        int parent_changes = 0;
        auto* entry_mount = gtk_widget_get_parent(GTK_WIDGET(entry));
        const auto handler = g_signal_connect(entry_mount, "notify::parent", G_CALLBACK(+[](
            GObject*, GParamSpec*, gpointer count) { ++*static_cast<int*>(count); }),
            &parent_changes);

        FrameArena paint_batch(1024);
        KovaMountOp paint{};
        paint.opcode = KOVA_MOUNT_SET_PAINT;
        paint.node_id = view;
        paint.payload.paint.bg = 0x1258b980;
        paint_batch.push(paint);
        host.apply(paint_batch.seal());

        FrameArena bounds_batch(1024);
        KovaMountOp bounds{};
        bounds.opcode = KOVA_MOUNT_SET_BOUNDS;
        bounds.node_id = input;
        bounds.payload.bounds = {{12, 26, 260, 36}, 0};
        bounds_batch.push(bounds);
        host.apply(bounds_batch.seal());

        auto* parent = GTK_FIXED(gtk_widget_get_parent(entry_mount));
        auto* placement = gtk_fixed_get_child_transform(parent, entry_mount);
        float x = 0, y = 0;
        gsk_transform_to_translate(placement, &x, &y);
        check(close(x, 12) && close(y, 26), "bounds update did not move the GtkEntry");
        check(std::string_view(gtk_editable_get_text(entry)) == "live user input" &&
                  gtk_editable_get_position(entry) == 5 && parent_changes == 0,
              "paint or bounds update disturbed the live GtkEntry");
        g_signal_handler_disconnect(entry_mount, handler);

        gtk_window_set_focus(GTK_WINDOW(host.native_window()), nullptr);
        set_host_text(host, input, "from model");
        check(std::string_view(gtk_editable_get_text(entry)) == "from model",
              "SetText did not update the GtkEntry");
        const auto update_composite = [&](NodeId id, const Composite& composite) {
            FrameArena batch(1024);
            KovaMountOp op{};
            op.opcode = KOVA_MOUNT_SET_COMPOSITE;
            op.node_id = id;
            op.payload.composite = composite;
            batch.push(op);
            host.apply(batch.seal());
        };

        const auto check_transform = [&](const Composite& expected) {
            graphene_matrix_t matrix;
            auto* transform = gtk_fixed_get_child_transform(parent, entry_mount);
            gsk_transform_to_matrix(transform, &matrix);
            double a = 0, b = 0, c = 0, d = 0, tx = 0, ty = 0;
            check(graphene_matrix_to_2d(&matrix, &a, &b, &c, &d, &tx, &ty),
                  "GtkEntry child transform was not affine");
            check(close(a, expected.a) && close(b, expected.b) &&
                      close(c, expected.c) && close(d, expected.d) &&
                      close(tx, 12 + expected.tx) && close(ty, 26 + expected.ty),
                  "GtkEntry child transform did not match the presented composite");
        };
        const auto initial = host.presented_composite(input);
        check_transform(initial);
        const Composite target{1.5f, 0.25f, -0.5f, 0.75f, 30, 15, 1, 0, 0};
        update_composite(input, target);
        check_transform(host.presented_composite(input));
        host.advance_frame_clock(std::chrono::milliseconds(100));
        const auto animated = host.presented_composite(input);
        check(animated.tx > initial.tx && animated.tx < target.tx,
              "GtkEntry translation spring did not advance");
        check_transform(animated);
        host.step_frame_clock();
        check_transform(host.presented_composite(input));

        const Composite identity{1, 0, 0, 1, 0, 0, 1, 0, 0};
        update_composite(input, identity);
        host.advance_frame_clock(std::chrono::seconds(3));
        check_transform(identity);
        auto* root_mount = gtk_widget_get_parent(host.native_widget(root));
        update_composite(root, target);
        host.advance_frame_clock(std::chrono::seconds(3));
        check(gtk_fixed_get_child_transform(GTK_FIXED(host.native_root()), root_mount) != nullptr,
              "root transform was not applied");
        update_composite(root, identity);
        host.advance_frame_clock(std::chrono::seconds(3));
        check(gtk_fixed_get_child_transform(GTK_FIXED(host.native_root()), root_mount) == nullptr,
              "identity transform was not cleared");
        check_native_paint_and_repaint_layer(host, view);
        host.shutdown_native();
    } else {
        std::cout << "GTK4 native widgets skipped: " << native_error << '\n';
    }
#endif
}

void test_coalesced_shape_dirty_and_same_batch_replace() {
    FrameArena arena(4096);
    KovaMountOp root_op{};
    root_op.opcode = KOVA_MOUNT_CREATE_NODE;
    root_op.node_id = 1;
    root_op.payload.create = {{kNoNode, kNoNode}, 1, static_cast<uint8_t>(View),
                              static_cast<uint8_t>(Role::Group), 0, 0, {}};
    arena.push(root_op);

    KovaMountOp child_op{};
    child_op.opcode = KOVA_MOUNT_CREATE_NODE;
    child_op.node_id = 2;
    child_op.payload.create = {{1, kNoNode}, 2, static_cast<uint8_t>(Text),
                               static_cast<uint8_t>(Role::Text), 0, 0, {}};
    arena.push(child_op);

    // Emit multiple bounds + text updates and a remove + recreate of the same ID in one batch.
    KovaMountOp bounds{};
    bounds.opcode = KOVA_MOUNT_SET_BOUNDS;
    bounds.node_id = 2;
    bounds.payload.bounds = {{0, 0, 80, 24}, 0};
    arena.push(bounds);

    KovaMountOp text{};
    text.opcode = KOVA_MOUNT_SET_TEXT;
    text.node_id = 2;
    text.payload.text = {arena.copy_string("stale"), 0, 14};
    arena.push(text);

    KovaMountOp remove{};
    remove.opcode = KOVA_MOUNT_REMOVE_NODE;
    remove.node_id = 2;
    arena.push(remove);

    arena.push(child_op);
    bounds.payload.bounds = {{0, 0, 160, 28}, 0};
    arena.push(bounds);
    text.payload.text = {arena.copy_string("fresh text"), 0, 16};
    arena.push(text);

    Gtk4NativeHost host({400, 200});
    host.apply_mount_batch(arena.seal());
    check(host.node(2).text == "fresh text");
    check(host.node(2).text_measurement.width > 0 && host.node(2).text_measurement.height > 0,
          "recreated text node in same batch must still measure shape");
}

void test_owned_batch_memory() {
    FrameArena arena(4096);
    KovaMountOp create{};
    create.opcode = KOVA_MOUNT_CREATE_NODE;
    create.node_id = 41;
    create.payload.create = {
        {kNoNode, kNoNode}, 7, static_cast<uint8_t>(Text), static_cast<uint8_t>(Role::Heading),
        0, 0, arena.copy_string("owned accessible name"),
    };
    arena.push(create);

    KovaMountOp bounds{};
    bounds.opcode = KOVA_MOUNT_SET_BOUNDS;
    bounds.node_id = 41;
    bounds.payload.bounds = {{0, 0, 180, 40}, 0};
    arena.push(bounds);

    KovaMountOp text{};
    text.opcode = KOVA_MOUNT_SET_TEXT;
    text.node_id = 41;
    text.payload.text = {arena.copy_string("owned text payload"), 2, 18};
    arena.push(text);

    KovaMountOp composite{};
    composite.opcode = KOVA_MOUNT_SET_COMPOSITE;
    composite.node_id = 41;
    composite.payload.composite = {1, 0, 0, 1, 0, 0, 0.75f, 0, 0};
    arena.push(composite);

    Gtk4NativeHost host;
    host.apply_mount_batch(arena.seal());
    check(host.node(41).name == "owned accessible name", "CreateNode name was borrowed");
    check(host.node(41).text == "owned text payload", "SetText payload was borrowed");
    arena.reset();
    (void)arena.copy_string(std::string(512, 'Z'));
    host.apply_mount_batch(arena.seal());
    check(host.node(41).name == "owned accessible name",
          "CreateNode string changed after arena reuse");
    check(host.node(41).text == "owned text payload",
          "SetText string changed after arena reuse");
    check(close(host.node(41).composite.opacity, 0.75f), "first composite did not snap");
    check(close(host.presented_composite(41).opacity, 0.75f),
          "presented composite did not snap on mount");
}

void test_dirty_tiers_and_repaint_isolation() {
    SimWindow sim({800, 600});
    NodeSpec root_spec;
    root_spec.name = "root";
    root_spec.style.repaint_boundary = true;
    const NodeId root = sim.create_node(kNoNode, std::move(root_spec));
    NodeSpec panel_spec = box(320, 220, Role::Group, "panel");
    panel_spec.style.repaint_boundary = true;
    panel_spec.style.paint.bg = 0xff202020;
    const NodeId panel = sim.create_node(root, std::move(panel_spec));
    auto first_spec = primitive_box(Text, 120, 28, Role::Text, "first");
    first_spec.text = "alpha";
    const NodeId first = sim.create_node(panel, std::move(first_spec));
    auto second_spec = primitive_box(Text, 120, 28, Role::Text, "second");
    second_spec.text = "beta";
    const NodeId second = sim.create_node(panel, std::move(second_spec));
    (void)sim.commit();

    Gtk4NativeHost host({800, 600});
    host.apply_mount_batch(sim.last_batch());
    const auto initial_root_layer = host.gsk_layer(root);
    const auto initial_panel_layer = host.gsk_layer(panel);
    check(initial_root_layer && initial_panel_layer, "repaint layers were not created");
    check(host.node(first).repaint_layer == panel && host.node(second).repaint_layer == panel,
          "descendants escaped the nearest repaint boundary");
    check(initial_panel_layer->nodes == 3, "panel layer node accounting");

    auto counts = [&](DirtyTier tier) {
        return host.stats().dirty_ops[static_cast<size_t>(tier)];
    };
    const auto base_tree = counts(DIRTY_TREE);
    const auto base_layout = counts(DIRTY_LAYOUT);
    const auto base_paint = counts(DIRTY_PAINT);
    const auto base_composite = counts(DIRTY_COMPOSITE);
    const auto base_gsk_reuses = host.stats().gsk_reuses;

    auto style = sim.layout().node(first).style;
    style.composite.opacity = 0.4f;
    sim.set_style(first, style);
    auto batch = sim.commit();
    check(batch.size() == 1 && batch.op(0).opcode == KOVA_MOUNT_SET_COMPOSITE,
          "composite tier must emit SetComposite");
    host.apply_mount_batch(batch);
    check(counts(DIRTY_COMPOSITE) == base_composite + 1, "composite tier accounting");
    check(host.gsk_layer(panel)->generation == initial_panel_layer->generation &&
              host.gsk_layer(root)->generation == initial_root_layer->generation,
          "composite update rebuilt a GSK layer");
    check(host.stats().gsk_reuses > base_gsk_reuses, "composite update did not reuse GSK content");
    check(close(host.presented_composite(first).opacity, 1.0f),
          "composite update should start from mounted state");

    style.paint.bg = 0xffff0000;
    sim.set_style(first, style);
    batch = sim.commit();
    check(batch.size() == 1 && batch.op(0).opcode == KOVA_MOUNT_SET_PAINT,
          "paint tier must emit SetPaint");
    host.apply_mount_batch(batch);
    check(counts(DIRTY_PAINT) == base_paint + 1, "paint tier accounting");
    const auto painted_root = host.gsk_layer(root);
    const auto painted_panel = host.gsk_layer(panel);
    check(painted_panel->generation == initial_panel_layer->generation + 1,
          "panel GSK layer was not invalidated");
    check(painted_root->generation == initial_root_layer->generation,
          "child paint leaked into the parent repaint layer");

    sim.set_text(first, "alpha revised");
    batch = sim.commit();
    check(batch.size() == 1 && batch.op(0).opcode == KOVA_MOUNT_SET_TEXT,
          "layout tier must emit SetText");
    host.apply_mount_batch(batch);
    check(counts(DIRTY_LAYOUT) == base_layout + 1, "layout tier accounting");
    check(host.gsk_layer(panel)->generation == painted_panel->generation + 1,
          "text layout did not invalidate its repaint layer");

    std::vector<NodeId> order{second, first};
    sim.reorder_children(panel, order);
    batch = sim.commit();
    host.apply_mount_batch(batch);
    check(counts(DIRTY_TREE) > base_tree, "tree tier accounting");
    check(host.children(panel) == order && children(sim.layout(), panel) == order,
          "keyed/tree order parity");
    check(host.gsk_layer(panel)->generation > painted_panel->generation + 1,
          "tree reorder did not invalidate paint");

    sim.remove_node(second);
    batch = sim.commit();
    host.apply_mount_batch(batch);
    check(!host.contains(second) && host.children(panel) == std::vector<NodeId>{first},
          "node removal parity");
    check(host.gsk_layer(panel)->nodes == 2, "removed subtree was not dropped from the layer");

    style = sim.layout().node(panel).style;
    style.repaint_boundary = false;
    sim.set_style(panel, style);
    batch = sim.commit();
    host.apply_mount_batch(batch);
    check(!host.gsk_layer(panel), "disabled repaint boundary still owns a layer");
    check(host.node(first).repaint_layer == root,
          "descendants did not return to the inherited repaint layer");

    style.repaint_boundary = true;
    sim.set_style(panel, style);
    batch = sim.commit();
    host.apply_mount_batch(batch);
    const auto restored = host.gsk_layer(panel);
    check(restored && restored->render_node_id > initial_panel_layer->render_node_id,
          "re-enabled repaint boundary did not get a new GSK node");
    check(host.accessibility_tree_json() == sim.accessibility_tree_json(),
          "accessibility parity after layer/tree changes");
}

ViewNode hir_text_node(uint32_t slot) {
    ViewNode node;
    node.structural_slot_id = slot;
    node.primitive = Text;
    node.props = {{PropertyId::Text, DIRTY_LAYOUT, {GermanString24, 0, "row"}}};
    return node;
}

ChildBinding hir_each(uint32_t template_id, uint32_t slot, uint32_t signal) {
    ChildBinding binding;
    binding.kind = ChildKind::Each;
    binding.index = template_id;
    binding.structural_slot_id = slot;
    binding.expression = {{ExprOp::ReadSignal, {}, signal}};
    return binding;
}

void test_keyed_hir_reorder_and_removal() {
    SimWindow sim({400, 300});
    const SignalId count = sim.create_signal({U32, 3, {}});
    std::vector<uint64_t> keys{11, 22, 33};

    ViewHirUnit unit;
    unit.view_id = 91;
    unit.field_imports = {{1, 0, SignalHandle8, 8, 0, 8}};
    ViewNode root;
    root.structural_slot_id = 1;
    root.children = {hir_each(2, 10, 0)};
    unit.templates = {{0, {root}}, {2, {hir_text_node(20)}}};

    HirHostBindings bindings;
    bindings.resolve_signal = [&](const FieldImport& field) {
        check(field.field_id == 0);
        return count;
    };
    bindings.item_keys = [&](HirLocation location, uint32_t expected) {
        check(location.view_id == 91 && location.structural_slot_id == 10);
        check(expected == keys.size());
        return keys;
    };
    bindings.accessibility = [](HirLocation location) -> Accessibility {
        if (location.item_keys.empty()) return {Role::Group, "keyed root"};
        return {Role::Option, "key " + std::to_string(location.item_keys.back())};
    };
    sim.mount_view_hir(unit, std::move(bindings));

    Gtk4NativeHost host;
    host.apply_mount_batch(sim.last_batch());
    const NodeId root_id = sim.layout().root();
    auto remount_order = children(sim.layout(), root_id);
    check(remount_order.size() == 3, "initial keyed mount count");
    check(host.children(root_id) == remount_order, "initial keyed host order");
    for (size_t index = 0; index < remount_order.size(); ++index) {
        check(host.node(remount_order[index]).name == "key " + std::to_string(keys[index]),
              "keyed accessibility name");
    }
    check(host.accessibility_tree_json() == sim.accessibility_tree_json(),
          "keyed accessibility parity");

    const NodeId removed = remount_order[2];
    keys = {33, 11, 22};
    sim.refresh_hir_children(root_id, 10);
    auto batch = sim.commit();
    host.apply_mount_batch(batch);
    const auto reordered = children(sim.layout(), root_id);
    check(reordered.size() == 3 && host.children(root_id) == reordered,
          "keyed reorder host order");
    check(reordered[0] == removed && host.node(reordered[0]).name == "key 33",
          "keyed retained identity was not preserved");
    check(host.accessibility_tree_json() == sim.accessibility_tree_json(),
          "keyed reorder accessibility parity");

    keys = {22, 44, 11};
    sim.refresh_hir_children(root_id, 10);
    batch = sim.commit();
    host.apply_mount_batch(batch);
    const auto updated = children(sim.layout(), root_id);
    check(updated.size() == 3 && host.children(root_id) == updated,
          "keyed removal host order");
    check(!host.contains(removed), "keyed removal retained an obsolete node");
    check(host.node(updated[1]).name == "key 44", "keyed insertion accessibility name");
    check(host.accessibility_tree_json() == sim.accessibility_tree_json(),
          "keyed removal accessibility parity");
}

void test_spring_clock() {
    SimWindow sim({200, 100});
    const NodeId root = sim.create_node(kNoNode, box(200, 100, Role::Group, "root"));
    const NodeId child = sim.create_node(root, box(100, 40, Role::Group, "child"));
    (void)sim.commit();
    const auto initial = sim.last_batch();

    Gtk4NativeHost left;
    Gtk4NativeHost right;
    left.apply_mount_batch(initial);
    right.apply_mount_batch(initial);

    auto style = sim.layout().node(child).style;
    style.composite.opacity = 0.2f;
    style.composite.tx = 16;
    sim.set_style(child, style);
    const auto animated = sim.commit();
    left.apply_mount_batch(animated);
    right.apply_mount_batch(animated);
    check(close(left.node(child).composite.opacity, 0.2f), "target opacity mismatch");
    check(close(left.presented_composite(child).opacity, 1.0f),
          "presented opacity should animate from the previous value");
    check(left.springs_animating() && right.springs_animating(), "springs are not active");

    left.advance_frame_clock(std::chrono::seconds(1));
    right.advance_frame_clock(std::chrono::milliseconds(500));
    right.advance_frame_clock(std::chrono::milliseconds(500));
    const auto left_presented = left.presented_composite(child);
    const auto right_presented = right.presented_composite(child);
    check(close(left_presented.opacity, right_presented.opacity) &&
              close(left_presented.tx, right_presented.tx),
          "spring stepping depended on elapsed-time chunking");
    check(left.stats().frame_steps == right.stats().frame_steps,
          "120 Hz frame counts diverged");

    for (int step = 0; step < 600; ++step) left.step_frame_clock();
    check(!left.springs_animating(), "springs did not settle");
    check(close(left.presented_composite(child).opacity, 0.2f) &&
              close(left.presented_composite(child).tx, 16.0f),
          "springs did not converge to the target");
    check(left.stats().frame_steps > 600, "frame stepping was not counted");
}

void test_invalid_operations() {
    Gtk4NativeHost host;
    bool rejected = false;
    try {
        host.set_linux_props(99, {"valid"});
    } catch (const std::out_of_range&) {
        rejected = true;
    }
    check(rejected, "LinuxProps accepted a missing node");

    rejected = false;
    try {
        Gtk4NativeHost invalid({-1, 10});
        (void)invalid;
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected, "negative viewport was accepted");

    host.apply_mount_batch(MountBatch{});
    check(host.node_count() == 0 && host.root() == kNoNode, "empty batch mutated the host");
}

void test_prepared_text() {
    Gtk4NativeHost host;
    constexpr auto digits = "0123456789";
    auto work = std::async(std::launch::async, [&] {
        return host.prepare_text(digits, 0, 16, 200, true);
    });
    const auto prepared = work.get();
    check(prepared->measurement.width > 0 && prepared->measurement.height > 0 &&
          prepared->measurement.lines == 1);
    const auto wrapped = host.measure_text("Wrapping text across several lines", 0, 16, 48);
    check(wrapped.lines > 1 && wrapped.width <= 48);
    check(host.measure_text("", 0, 16, 48).width == 0);
#if defined(KOVA_HAVE_GTK4)
    check(host.prepare_text(digits, 0, 16, 200, true) == prepared);
    check(host.prepare_text(digits, 0, 16, 200, false) != prepared);
    check(prepared->runs.size() == 1 && prepared->runs.front().glyphs.size() == 10);
    const auto& glyphs = prepared->runs.front().glyphs;
    check(std::ranges::all_of(glyphs, [&](const auto& glyph) {
        return glyph.advance > 0 && glyph.advance == glyphs.front().advance;
    }), "tabular digits had different advances");
    const auto multilingual = host.prepare_text("A العربية\n世界", 0, 16, 0);
    check(multilingual->measurement.lines == 2 && multilingual->runs.size() >= 3 &&
          multilingual->runs.back().baseline > multilingual->runs.front().baseline);
    auto* node = gtk4_text_render_node(*prepared, 0x123456ff);
    check(node && gsk_render_node_get_node_type(node) == GSK_TEXT_NODE &&
          gsk_text_node_get_num_glyphs(node) == glyphs.size());
    gsk_render_node_unref(node);
    check(gtk4_text_render_node({}, 0xffffffff) == nullptr);
#endif
}

#if defined(KOVA_HAVE_GTK4)
void test_native_text_typography() {
    SimWindow sim({300, 180});
    auto spec = primitive_box(Text, 300, 180);
    spec.text = "Typography";
    const auto id = sim.create_node(kNoNode, std::move(spec));
    (void)sim.commit();
    Gtk4NativeHost host({300, 180});
    host.apply(sim.last_batch());
    if (!host.initialize_native()) return;

    auto* widget = host.native_widget(id);
    auto* display = gtk_widget_get_display(widget);
    auto* provider = gtk_css_provider_new();
    constexpr char css[] =
        "label.large-type { font-family: monospace; font-size: 32px; font-weight: 700; }"
        "label.small-type { font-family: serif; font-size: 16px; font-weight: 400; }";
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(provider, css);
#else
    gtk_css_provider_load_from_data(provider, css, -1);
#endif
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    const auto check_drawn_font = [&](float expected_size, PangoWeight weight) {
        auto* mount = gtk_widget_get_parent(widget);
        gtk_test_widget_wait_for_draw(mount);
        auto* snapshot = gtk_snapshot_new();
        gtk_widget_snapshot_child(mount, widget, snapshot);
        auto* render = gtk_snapshot_free_to_node(snapshot);
        float size = 0;
        check(render_tree_contains(render, [&](auto* node) {
            if (gsk_render_node_get_node_type(node) != GSK_TEXT_NODE) return false;
            auto* font = pango_font_describe_with_absolute_size(gsk_text_node_get_font(node));
            const bool matches = pango_font_description_get_weight(font) == weight;
            size = pango_font_description_get_size(font) / float(PANGO_SCALE);
            pango_font_description_free(font);
            return matches;
        }), "native text glyphs use the wrong font weight");
        gsk_render_node_unref(render);
        check(close(size, expected_size, 0.1f), "native text glyph size was " + std::to_string(size) +
              " px, expected " + std::to_string(expected_size) + " px");
    };
    host.present_native();
    check_drawn_font(host.node(id).font_size, PANGO_WEIGHT_NORMAL);
    const auto base = host.native_text_measurement(id);
    host.set_linux_props(id, {.gtk_css_class = "large-type"});
    check_drawn_font(32, PANGO_WEIGHT_BOLD);
    const auto large = host.native_text_measurement(id);
    check(large.width > base.width && large.height > base.height);
    host.set_linux_props(id, {.gtk_css_class = "small-type"});
    check_drawn_font(16, PANGO_WEIGHT_NORMAL);
    check(host.native_text_measurement(id).width < large.width);
    gtk_style_context_remove_provider_for_display(display, GTK_STYLE_PROVIDER(provider));
    g_object_unref(provider);
    check_drawn_font(host.node(id).font_size, PANGO_WEIGHT_NORMAL);
    check(host.native_text_measurement(id).width == base.width);
}

void test_native_text_wraps_at_content_width() {
    SimWindow sim({260, 180});
    auto spec = primitive_box(Text, 260, 180);
    spec.text = "alpha beta gamma delta";
    const auto id = sim.create_node(kNoNode, std::move(spec));
    Gtk4NativeHost host({260, 180});
    host.apply(sim.commit());
    if (!host.initialize_native()) return;

    auto* widget = host.native_widget(id);
    auto* mount = gtk_widget_get_parent(widget);
    auto* display = gtk_widget_get_display(widget);
    auto* provider = gtk_css_provider_new();
    constexpr char css[] =
        "label.wrap-test { font-family: monospace; font-size: 16px; padding: 0; }"
        "label.wrap-test.padded { padding: 0 60px; }";
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(provider, css);
#else
    gtk_css_provider_load_from_data(provider, css, -1);
#endif
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    host.set_linux_props(id, {.gtk_css_class = "wrap-test"});
    host.present_native();

    const auto check_lines = [&](int content_width, uint32_t lines) {
        gtk_test_widget_wait_for_draw(mount);
        check(gtk_widget_get_width(widget) == content_width && host.node(id).bounds.w == 260);
        auto* snapshot = gtk_snapshot_new();
        gtk_widget_snapshot_child(mount, widget, snapshot);
        auto* render = gtk_snapshot_free_to_node(snapshot);
        std::vector<float> baselines;
        render_tree_contains(render, [&](auto* node) {
            if (gsk_render_node_get_node_type(node) == GSK_TEXT_NODE) {
                const auto baseline = gsk_text_node_get_offset(node)->y;
                if (std::ranges::find(baselines, baseline) == baselines.end()) baselines.push_back(baseline);
            }
            return false;
        });
        if (render) gsk_render_node_unref(render);
        check(baselines.size() == lines, "native glyphs did not wrap to the allocated content width");
        const auto measurement = host.native_text_measurement(id);
        check(measurement.lines == lines && measurement.width <= content_width);
    };

    check_lines(260, 1);
    gtk_widget_add_css_class(widget, "padded");
    check_lines(140, 2);
    gtk_widget_remove_css_class(widget, "padded");
    check_lines(260, 1);
    gtk_widget_set_margin_end(widget, 120);
    check_lines(140, 2);
    gtk_style_context_remove_provider_for_display(display, GTK_STYLE_PROVIDER(provider));
    g_object_unref(provider);
}
#endif

#if defined(KOVA_HAVE_GTK4)
void test_input_rebinding() {
    Gtk4NativeHost host({100, 80});
    if (!host.initialize_native()) return;
    auto scene = std::make_shared<SimWindow>(Viewport{100, 80});
    const auto node = scene->create_node(kNoNode, {});
    (void)scene->commit();
    unsigned cancels = 0;
    scene->on_input_event(node, [&](SimWindow&, NodeId, const InputEvent& event) {
        if (const auto* pointer = std::get_if<PointerEvent>(&event); pointer && pointer->kind == PointerKind::Cancel)
            ++cancels;
        return false;
    });
    const auto down = PointerEvent{PointerKind::Down, 10, 10, PointerButton::Primary};
    check(bind_input(host, scene));
    scene->pointer_event(down);
    check(scene->has_pointer_capture());
    auto replacement = std::make_shared<SimWindow>(Viewport{100, 80});
    check(bind_input(host, replacement));
    check(!scene->has_pointer_capture() && cancels == 1);
    check(bind_input(host, scene));
    scene->pointer_event(down);
    check(scene->has_pointer_capture());
    check(bind_input(host, {}));
    check(!scene->has_pointer_capture() && cancels == 2);

    scene->on_input_event(node, [&](SimWindow&, NodeId, const InputEvent& event) {
        const auto* pointer = std::get_if<PointerEvent>(&event);
        if (!pointer) return false;
        if (pointer->kind == PointerKind::Move) {
            check(bind_input(host, replacement));
            check(!scene->has_pointer_capture() && cancels == 2);
        } else if (pointer->kind == PointerKind::Cancel) {
            ++cancels;
        }
        return false;
    });
    check(bind_input(host, scene));
    scene->pointer_event(down);
    check(scene->has_pointer_capture());
    scene->pointer_event({PointerKind::Move, 20, 20});
    check(!scene->has_pointer_capture() && cancels == 3);
}

#if defined(KOVA_GTK4_TEST_X11) && defined(GDK_WINDOWING_X11)
void check_input_rebinding_from_cursor_notification(bool apply_batch) {
    Gtk4NativeHost host({100, 80});
    if (!host.initialize_native()) return;
    auto* root = host.native_root();
    auto* display = gtk_widget_get_display(root);
    if (!GDK_IS_X11_DISPLAY(display)) return;
    auto* xdisplay = gdk_x11_display_get_xdisplay(display);
    auto scene = std::make_shared<SimWindow>(Viewport{100, 80});
    const auto node = scene->create_node(kNoNode, primitive_box(View, 100, 80));
    scene->set_cursor(node, CursorStyle::Crosshair);
    host.apply(scene->commit());

    auto* controllers = gtk_widget_observe_controllers(root);
    const auto controller_count = g_list_model_get_n_items(controllers);
    g_object_unref(controllers);
    host.present_native();
    auto* window = host.native_window();
    gtk_test_widget_wait_for_draw(window);
    const graphene_point_t point{20, 20};
    auto* widget = gtk_widget_pick(root, point.x, point.y, GTK_PICK_DEFAULT);
    check(widget != nullptr);
    auto* original_cursor = gdk_cursor_new_from_name("default", nullptr);
    check(original_cursor != nullptr);
    gtk_widget_set_cursor(widget, original_cursor);
    check(bind_input(host, scene));

    auto* native = GTK_NATIVE(window);
    auto* surface = gtk_native_get_surface(native);
    const auto xid = gdk_x11_surface_get_xid(surface);
    Window pointer_root = 0, pointer_child = 0;
    int old_x = 0, old_y = 0, window_x = 0, window_y = 0;
    unsigned pointer_mask = 0;
    const bool restore_pointer = XQueryPointer(xdisplay, xid, &pointer_root, &pointer_child,
        &old_x, &old_y, &window_x, &window_y, &pointer_mask);
    graphene_point_t native_point{};
    check(gtk_widget_compute_point(root, window, &point, &native_point));
    double offset_x = 0, offset_y = 0;
    gtk_native_get_surface_transform(native, &offset_x, &offset_y);
    const auto scale = gdk_surface_get_scale_factor(surface);
    const auto x = std::lround((native_point.x - offset_x) * scale);
    const auto y = std::lround((native_point.y - offset_y) * scale);
    XWarpPointer(xdisplay, 0, xid, 0, 0, 0, 0, x - 1, y);
    XWarpPointer(xdisplay, 0, xid, 0, 0, 0, 0, x, y);
    XFlush(xdisplay);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (gtk_widget_get_cursor(widget) == original_cursor && std::chrono::steady_clock::now() < deadline) {
        if (!g_main_context_iteration(nullptr, FALSE)) g_usleep(1000);
    }
    auto* installed = gtk_widget_get_cursor(widget);
    const auto* cursor_name = installed ? gdk_cursor_get_name(installed) : nullptr;
    check(cursor_name && std::string_view(cursor_name) == "crosshair");

    struct Rebind {
        Gtk4NativeHost& host;
        std::shared_ptr<SimWindow> scene;
        unsigned notifications = 0;
    } rebind{host, std::make_shared<SimWindow>(Viewport{100, 80})};
    rebind.scene->create_node(kNoNode, {});
    (void)rebind.scene->commit();
    const auto handler = g_signal_connect(widget, "notify::cursor", G_CALLBACK(+[](
        GtkWidget*, GParamSpec*, gpointer data) {
        auto& binding = *static_cast<Rebind*>(data);
        ++binding.notifications;
        check(bind_input(binding.host, binding.scene));
    }), &rebind);

    if (apply_batch) {
        // Use another explicit cursor so refresh would install it after restoring the old cursor.
        scene->set_cursor(node, CursorStyle::Grab);
        scene->set_name(node, "Cursor change");
        const auto batch = scene->commit();
        check(batch.size() > 0);
        host.apply_mount_batch(batch);
    } else {
        auto replacement = std::make_shared<SimWindow>(Viewport{100, 80});
        check(bind_input(host, replacement));
    }
    g_signal_handler_disconnect(widget, handler);
    check(rebind.notifications == 1 && gtk_widget_get_cursor(widget) == original_cursor);
    g_object_unref(original_cursor);
    rebind.scene->pointer_event({PointerKind::Down, 10, 10, PointerButton::Primary});
    check(rebind.scene->has_pointer_capture());
    check(bind_input(host, {}) && !rebind.scene->has_pointer_capture());
    controllers = gtk_widget_observe_controllers(root);
    check(g_list_model_get_n_items(controllers) == controller_count);
    g_object_unref(controllers);
    if (restore_pointer) XWarpPointer(xdisplay, 0, pointer_root, 0, 0, 0, 0, old_x, old_y);
    XFlush(xdisplay);
}

void test_input_rebinding_from_cursor_notification() {
    check_input_rebinding_from_cursor_notification(false);
    check_input_rebinding_from_cursor_notification(true);
}
#endif

void test_native_transfer() {
    Gtk4NativeHost host({100, 80});
    if (!host.initialize_native()) return;
    auto scene = std::make_shared<SimWindow>(Viewport{100, 80});
    check(bind_drop_target(host, scene) && bind_drop_target(host, {}));
    const TransferData expected{
        {{{"text/plain", {'t', 'x', 't'}}, {"text/html", {'<', 'b', '>'}},
          {"application/x-keel-grid", {0, 1, 0}}}},
        {{{"image/jpeg", {0xff, 0xd8, 0}}}},
    };
    check(set_drag_data(host, expected) && set_drag_data(host, {}));
    // Use an isolated GdkClipboard to leave the display clipboard untouched.
    auto* display = gtk_widget_get_display(host.native_root());
    auto* clipboard = GDK_CLIPBOARD(g_object_new(GDK_TYPE_CLIPBOARD, "display", display, nullptr));
    const auto transfer = host_transfer(host, clipboard);
    const auto check_read = [&](const TransferData& items) {
        bool done = false;
        transfer.read_clipboard([&](auto data) { check(data == items); done = true; });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            g_main_context_iteration(nullptr, FALSE);
        }
        check(done, "GdkClipboard did not complete the read");
    };
    check_read({});
    check(transfer.write_clipboard(expected));
    check_read(expected);

    // Advertise a zero-byte representation without the Keel envelope.
    auto* bytes = g_bytes_new_static("", 0);
    auto* provider = gdk_content_provider_new_for_bytes("text/plain", bytes);
    g_bytes_unref(bytes);
    check(gdk_clipboard_set_content(clipboard, provider));
    g_object_unref(provider);
    check_read({{{{"text/plain", {}}}}});
    g_object_unref(clipboard);
}

void test_custom_text_input() {
    SimWindow sim({300, 160});
    const auto root = sim.create_node(kNoNode, primitive_box(View, 300, 160));
    const auto canvas = sim.create_node(root, primitive_box(Canvas, 220, 80, Role::TextBox));
    Gtk4NativeHost host({300, 160});
    host.apply(sim.commit());
    std::optional<Utf16Range> mark;
    std::u16string text;
    Utf16Range selected;
    Rect caret{22, 31, 2, 14};
    unsigned cancels = 0;
    bool detach_on_mark_query = false;
    bool throw_on_mark_query = false;
    bool throw_on_cancel = false;
    unsigned teardown_exceptions = 0;
    auto client = std::make_shared<TextInputClient>(TextInputClient{
        .replace_text = [&](auto range, auto value) {
            check(!range && mark == Utf16Range{2, 5});
            text = value;
            mark.reset();
        },
        .set_marked_text = [&](auto range, auto value, Utf16Range local) {
            check(!range);
            if (throw_on_cancel && value.empty()) {
                ++teardown_exceptions;
                throw std::runtime_error("text cancellation failed");
            }
            selected = local;
            text = value;
            if (text.empty()) {
                ++cancels;
                mark.reset();
            } else {
                mark = Utf16Range{2, 2 + static_cast<uint32_t>(text.size())};
            }
        },
        .unmark_text = [] {},
        .insert_newline = [] {},
        .delete_backward = [] {},
        .delete_forward = [] {},
        .selection = [] { return TextSelection{2, 4}; },
        .marked_range = [&] {
            if (throw_on_mark_query) {
                ++teardown_exceptions;
                throw std::runtime_error("marked range query failed");
            }
            const auto result = mark;
            if (detach_on_mark_query) check(host.bind_text_input(canvas, nullptr));
            return result;
        },
        .text_for_range = [](Utf16Range) { return std::u16string{}; },
        .bounds_for_range = [&](Utf16Range range) -> std::optional<Rect> {
            check(range == Utf16Range{4, 4});
            return caret;
        },
        .character_index_at = [](TextPoint) -> std::optional<uint32_t> { return {}; },
    });
    check(host.bind_text_input(canvas, client));
    if (!host.initialize_native()) return;
    host.present_native();
    gtk_test_widget_wait_for_draw(host.native_window());
    check(host.focus_text_input(canvas) && host.focused_editing_node() == canvas);
    auto* im = host.native_input_context(canvas);
    check(GTK_IS_IM_MULTICONTEXT(im));

    // Replace the two IM vfuncs temporarily so the test can control the
    // signal sequence and observe the rectangle delivered to the IM module.
    struct ImeState { const char* text; int cursor; GdkRectangle anchor; };
    ImeState ime{"nihao", 3, {}};
    g_object_set_data(G_OBJECT(im), "kova-test-ime", &ime);
    auto* klass = GTK_IM_CONTEXT_GET_CLASS(im);
    const auto get_preedit = klass->get_preedit_string;
    const auto set_cursor = klass->set_cursor_location;
    klass->get_preedit_string = +[](GtkIMContext* context, char** value, PangoAttrList** attrs, int* cursor) {
        const auto& state = *static_cast<ImeState*>(g_object_get_data(G_OBJECT(context), "kova-test-ime"));
        if (value) *value = g_strdup(state.text);
        if (attrs) *attrs = pango_attr_list_new();
        if (cursor) *cursor = state.cursor;
    };
    klass->set_cursor_location = +[](GtkIMContext* context, GdkRectangle* range) {
        static_cast<ImeState*>(g_object_get_data(G_OBJECT(context), "kova-test-ime"))->anchor = *range;
    };
    g_signal_emit_by_name(im, "preedit-changed");
    check(text == u"nihao" && selected == Utf16Range{3, 3});
    check(host.has_marked_text() && host.text_input_composing(canvas) && !host.text_input_composing(root));
    ime.text = "𠮷好";
    ime.cursor = 1;
    g_signal_emit_by_name(im, "preedit-changed");
    check(text == u"𠮷好" && selected == Utf16Range{2, 2} && mark == Utf16Range{2, 5});
    const auto first_anchor = ime.anchor;
    caret.y += 12;
    host.apply(sim.commit());
    check(ime.anchor.x == first_anchor.x && ime.anchor.y == first_anchor.y + 12);

    ime.text = "";
    ime.cursor = 0;
    g_signal_emit_by_name(im, "preedit-changed");
    check(host.has_marked_text());
    g_signal_emit_by_name(im, "commit", "您好");
    while (g_main_context_iteration(nullptr, FALSE)) {}
    check(text == u"您好" && !mark && cancels == 0);

    ime.text = "你好";
    ime.cursor = 2;
    g_signal_emit_by_name(im, "preedit-changed");
    ime.text = "";
    ime.cursor = 0;
    g_signal_emit_by_name(im, "preedit-changed");
    while (g_main_context_iteration(nullptr, FALSE)) {}
    check(text.empty() && !host.has_marked_text() && cancels == 1);

    ime.text = "你好";
    ime.cursor = 2;
    g_signal_emit_by_name(im, "preedit-changed");
    ime.text = "";
    ime.cursor = 0;
    detach_on_mark_query = true;
    g_object_ref(im);
    g_signal_emit_by_name(im, "preedit-changed");
    while (g_main_context_iteration(nullptr, FALSE)) {}
    check(!host.native_input_context(canvas) && !mark && cancels == 2);
    klass->get_preedit_string = get_preedit;
    klass->set_cursor_location = set_cursor;
    g_object_unref(im);

    detach_on_mark_query = false;
    check(host.bind_text_input(canvas, client) && host.focus_text_input(canvas));
    client->set_marked_text(std::nullopt, u"你好", {2, 2});
    check(host.has_marked_text());
    host.shutdown_native();
    check(!mark && cancels == 3);
    check(host.initialize_native() && host.native_input_context(canvas));
    host.present_native();
    gtk_test_widget_wait_for_draw(host.native_window());
    check(host.focus_text_input(canvas) && !host.has_marked_text());
    host.shutdown_native();
    check(cancels == 3);

    for (bool query_throws : {true, false}) {
        check(host.initialize_native() && host.native_input_context(canvas));
        host.present_native();
        gtk_test_widget_wait_for_draw(host.native_window());
        check(host.focus_text_input(canvas));
        client->set_marked_text(std::nullopt, u"你好", {2, 2});
        throw_on_mark_query = query_throws;
        throw_on_cancel = !query_throws;
        host.shutdown_native();
        check(!host.native_ready() && !host.native_window() && !host.native_input_context(canvas));
        check(teardown_exceptions == (query_throws ? 1u : 2u));
        throw_on_mark_query = false;
        throw_on_cancel = false;
    }
}
#endif

void test_ime_deferral() {
    SimWindow sim({300, 160});
    auto spec = primitive_box(Input, 220, 40, Role::TextBox);
    spec.text = "initial";
    const auto input = sim.create_node(kNoNode, std::move(spec));
    (void)sim.commit();
    Gtk4NativeHost host({300, 160});
    host.apply(sim.last_batch());

    host.set_human_editing(input, true, true);
    check(host.focused_editing_node() == input && host.has_marked_text());
    set_host_text(host, input, "outdated");
    set_host_text(host, input, "latest");
    check(host.deferred_text_updates() == 1 && host.node(input).text == "initial");
    host.set_human_editing(input, false, true);
    check(!host.focused_editing_node() && host.has_marked_text());
    host.flush_deferred_text();
    check(host.deferred_text_updates() == 1);
    host.end_human_editing();
    check(!host.has_marked_text() && host.deferred_text_updates() == 0 &&
          host.node(input).text == "latest");

#if defined(KOVA_HAVE_GTK4)
    if (host.initialize_native()) {
        host.present_native();
        gtk_test_widget_wait_for_draw(host.native_window());
        auto* window = GTK_WINDOW(host.native_window());
        auto* entry = GTK_EDITABLE(host.native_widget(input));
        auto* delegate = gtk_editable_get_delegate(entry);
        check(GTK_IS_TEXT(delegate) && gtk_widget_grab_focus(GTK_WIDGET(delegate)));
        gtk_editable_set_text(entry, "abé甲");
        gtk_editable_select_region(entry, 2, 4);
        g_signal_emit_by_name(delegate, "preedit-changed", "に");
        check(host.has_marked_text() && host.focused_editing_node() == input);
        set_host_text(host, input, "agent value");
        int start = 0, end = 0;
        check(gtk_editable_get_selection_bounds(entry, &start, &end) && start == 2 && end == 4);
        check(std::string_view(gtk_editable_get_text(entry)) == "abé甲");

        // The delegate reports its last preedit before the committed edit.
        g_signal_emit_by_name(delegate, "preedit-changed", "");
        gtk_editable_delete_selection(entry);
        int cursor = 2;
        gtk_editable_insert_text(entry, "日本", -1, &cursor);
        check(!host.has_marked_text() && cursor == 4);
        host.flush_deferred_text();
        check(std::string_view(gtk_editable_get_text(entry)) == "ab日本" &&
              host.deferred_text_updates() == 1);
        gtk_window_set_focus(window, nullptr);
        while (g_main_context_iteration(nullptr, FALSE)) {}
        check(!host.focused_editing_node() && host.deferred_text_updates() == 0 &&
              std::string_view(gtk_editable_get_text(entry)) == "agent value");

        check(gtk_widget_grab_focus(GTK_WIDGET(delegate)));
        g_signal_emit_by_name(delegate, "preedit-changed", "に");
        set_host_text(host, input, "deferred across restart");
        g_signal_emit_by_name(delegate, "preedit-changed", "");
        check(host.deferred_text_updates() == 1);
        host.shutdown_native();
        check(!host.focused_editing_node() && !host.has_marked_text() &&
              host.deferred_text_updates() == 0 && host.node(input).text == "deferred across restart");
        check(host.initialize_native());
        entry = GTK_EDITABLE(host.native_widget(input));
        check(std::string_view(gtk_editable_get_text(entry)) == "deferred across restart");

        host.set_human_editing(input, false, true);
        set_host_text(host, input, "explicitly guarded across restart");
        host.shutdown_native();
        check(host.has_marked_text() && host.deferred_text_updates() == 1 &&
              host.node(input).text == "deferred across restart");
        check(host.initialize_native());
        host.end_human_editing();
        entry = GTK_EDITABLE(host.native_widget(input));
        check(host.deferred_text_updates() == 0 &&
              std::string_view(gtk_editable_get_text(entry)) == "explicitly guarded across restart");
    }
#endif

    host.set_human_editing(input, true, true);
    set_host_text(host, input, "pending on removal");
    FrameArena batch(1024);
    KovaMountOp remove{};
    remove.opcode = KOVA_MOUNT_REMOVE_NODE;
    remove.node_id = input;
    batch.push(remove);
    host.apply(batch.seal());
    check(host.deferred_text_updates() == 0 && !host.focused_editing_node() &&
          !host.has_marked_text());
}

void test_scroll_offsets() {
    SimWindow sim({220, 170});
    const auto scroll = sim.create_node(kNoNode, primitive_box(Scroll, 220, 170));
    sim.create_node(scroll, box(640, 720));
    (void)sim.commit();
    Gtk4NativeHost host({220, 170});
    host.apply(sim.last_batch());
    const auto move = [&](float x, float y) {
        FrameArena batch(1024);
        KovaMountOp op{};
        op.opcode = KOVA_MOUNT_SET_COMPOSITE;
        op.node_id = scroll;
        op.payload.composite = {1, 0, 0, 1, 0, 0, 1, x, y};
        batch.push(op);
        host.apply(batch.seal());
        const auto shown = host.presented_composite(scroll);
        check(shown.scroll_x == x && shown.scroll_y == y);
    };
    move(24, 61);
    check(!host.springs_animating());
#if defined(KOVA_HAVE_GTK4)
    if (host.initialize_native()) {
        host.present_native();
        gtk_test_widget_wait_for_draw(host.native_window());
        auto* widget = GTK_SCROLLED_WINDOW(host.native_widget(scroll));
        auto* x = gtk_scrolled_window_get_hadjustment(widget);
        auto* y = gtk_scrolled_window_get_vadjustment(widget);
        check(gtk_adjustment_get_value(x) == 24 && gtk_adjustment_get_value(y) == 61,
              "GTK did not apply the initial offset after allocation");
        move(32, 90);
        check(gtk_adjustment_get_value(x) == 32 && gtk_adjustment_get_value(y) == 90,
              "GTK offset did not update synchronously");
        gtk_adjustment_set_value(y, 110);
        check(host.presented_composite(scroll).scroll_y == 110);

        const auto resize_range = [](GtkAdjustment* adjustment, double max_offset) {
            const auto page = gtk_adjustment_get_page_size(adjustment);
            gtk_adjustment_configure(adjustment, gtk_adjustment_get_value(adjustment),
                                     0, page + max_offset, 1, page, page);
        };
        resize_range(x, 10);
        resize_range(y, 40);
        check(gtk_adjustment_get_value(x) == 10 && gtk_adjustment_get_value(y) == 40);
        const auto requested = host.presented_composite(scroll);
        check(requested.scroll_x == 32 && requested.scroll_y == 110 &&
              host.node(scroll).composite.scroll_y == 110,
              "layout clamping replaced a requested offset");
        resize_range(y, 70);
        check(gtk_adjustment_get_value(y) == 70 && host.presented_composite(scroll).scroll_y == 110);
        gtk_adjustment_set_value(x, 7);
        resize_range(x, 200);
        resize_range(y, 200);
        check(gtk_adjustment_get_value(x) == 7 && host.presented_composite(scroll).scroll_x == 7 &&
              gtk_adjustment_get_value(y) == 110,
              "range growth did not restore the latest requested offsets");

        g_object_ref(x);
        g_object_ref(y);
        auto* next_x = GTK_ADJUSTMENT(g_object_ref_sink(gtk_adjustment_new(0, 0, 0, 1, 10, 0)));
        auto* next_y = GTK_ADJUSTMENT(g_object_ref_sink(gtk_adjustment_new(0, 0, 0, 1, 10, 0)));
        gtk_scrolled_window_set_hadjustment(widget, next_x);
        gtk_scrolled_window_set_vadjustment(widget, next_y);
        gtk_adjustment_set_value(x, 11);
        gtk_adjustment_set_value(y, 12);
        check(host.presented_composite(scroll).scroll_x == 7 &&
              host.presented_composite(scroll).scroll_y == 110,
              "replaced adjustments still publish input to the host");
        resize_range(next_x, 200);
        resize_range(next_y, 200);
        check(gtk_adjustment_get_value(next_x) == 7 && gtk_adjustment_get_value(next_y) == 110,
              "replacement adjustments did not restore the requested offsets");
        gtk_adjustment_set_value(next_x, 26);
        gtk_adjustment_set_value(next_y, 42);
        check(host.presented_composite(scroll).scroll_x == 26 &&
              host.presented_composite(scroll).scroll_y == 42,
              "replacement adjustments did not publish input for both axes");

        g_object_ref(widget);
        host.shutdown_native();
        for (auto* adjustment : {x, y, next_x, next_y}) {
            resize_range(adjustment, 200);
            gtk_adjustment_set_value(adjustment, 15);
            g_object_unref(adjustment);
        }
        gtk_scrolled_window_set_hadjustment(widget, nullptr);
        g_object_unref(widget);
        check(host.presented_composite(scroll).scroll_x == 26 &&
              host.presented_composite(scroll).scroll_y == 42,
              "adjustments still publish input after node teardown");
    }
#endif
}

#if defined(KOVA_HAVE_GTK4)
void test_native_scroll_composite_updates() {
    LayoutPipeline layout({220, 170});
    auto spec = primitive_box(Scroll, 220, 170);
    spec.style.composite.scroll_y = 20;
    const auto scroll = layout.create_node(kNoNode, std::move(spec));
    layout.create_node(scroll, box(640, 720));
    Gtk4NativeHost host({220, 170});
    host.set_native_scroll_handler([&](NodeId id, ScrollAxis axis, float offset) {
        layout.sync_scroll_offset(id, axis, offset);
    });
    host.apply(layout.commit());
    if (!host.initialize_native()) return;
    host.present_native();
    gtk_test_widget_wait_for_draw(host.native_window());

    auto* widget = GTK_SCROLLED_WINDOW(host.native_widget(scroll));
    auto* x = gtk_scrolled_window_get_hadjustment(widget);
    auto* y = gtk_scrolled_window_get_vadjustment(widget);
    gtk_adjustment_set_value(x, 40);
    gtk_adjustment_set_value(y, 60);

    auto style = layout.node(scroll).style;
    check(style.composite.scroll_x == 40 && style.composite.scroll_y == 60,
          "native scrolling did not update the retained layout");
    style.composite.opacity = 0.5f;
    layout.set_style(scroll, style);
    const auto opacity_batch = layout.commit();
    check(opacity_batch.size() == 1 && opacity_batch.op(0).opcode == KOVA_MOUNT_SET_COMPOSITE);
    check(opacity_batch.op(0).payload.composite == style.composite,
          "the opacity batch carried stale scroll offsets");
    host.apply(opacity_batch);
    check(gtk_adjustment_get_value(x) == 40 && gtk_adjustment_get_value(y) == 60 &&
          host.node(scroll).composite == style.composite,
          "an opacity update reset native scrolling");

    gtk_adjustment_set_value(x, 45);
    gtk_adjustment_set_value(y, 65);
    style = layout.node(scroll).style;
    style.composite.opacity = 0.75f;
    layout.set_style(scroll, style);
    const auto queued_batch = layout.commit();
    gtk_adjustment_set_value(x, 50);
    gtk_adjustment_set_value(y, 70);
    host.apply(queued_batch);
    const auto composite = host.node(scroll).composite;
    check(gtk_adjustment_get_value(x) == 50 && gtk_adjustment_get_value(y) == 70 &&
          composite.scroll_x == 50 && composite.scroll_y == 70 && composite.opacity == 0.75f,
          "a queued opacity update overwrote newer native scrolling");
    check(layout.commit().size() == 0, "native scrolling was echoed back to the host");

    style = layout.node(scroll).style;
    style.composite.scroll_y = 65;
    layout.set_style(scroll, style);
    host.apply(layout.commit());
    check(gtk_adjustment_get_value(x) == 50 && gtk_adjustment_get_value(y) == 65 &&
          host.presented_composite(scroll).scroll_x == 50 && host.presented_composite(scroll).scroll_y == 65,
          "a model scroll update did not preserve native input on the other axis");
}
#endif

void test_gpu_view() {
    SimWindow sim({120, 100});
    auto spec = primitive_box(Canvas, 120, 100);
    spec.style.repaint_boundary = true;
    const auto canvas = sim.create_node(kNoNode, std::move(spec));
    (void)sim.commit();
    Gtk4NativeHost host({120, 100});
    host.apply(sim.last_batch());
    check(!host.gpu_surface(canvas));

    auto pixels = std::make_shared<std::array<std::byte, 16>>();
    (*pixels)[0] = std::byte{0x11};
    (*pixels)[1] = std::byte{0x22};
    (*pixels)[2] = std::byte{0x33};
    (*pixels)[3] = std::byte{0xff};
    const std::weak_ptr pixel_owner = pixels;
    Gtk4GpuFrame frame{.width = 2, .height = 2,
                       .memory = Gtk4MemoryFrame{*pixels, 8, pixels}};
    const auto first = host.submit_gpu_frame(canvas, frame);
    check(first.width == 2 && first.height == 2 && !first.requested_dmabuf &&
          first.backing == Gtk4GpuBacking::Memory);
    auto invalid = frame;
    invalid.memory->stride = 5;
    bool rejected = false;
    try {
        host.submit_gpu_frame(canvas, std::move(invalid));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected && host.gpu_surface(canvas)->frame == first.frame);

#if defined(KOVA_HAVE_GTK4)
    auto* memory = host.native_gpu_texture(canvas);
    check(GDK_IS_MEMORY_TEXTURE(memory) && gdk_texture_get_width(memory) == 2);
    std::array<uint32_t, 4> downloaded{};
    gdk_texture_download(memory, reinterpret_cast<guchar*>(downloaded.data()), 8);
    check(downloaded.front() == 0xff112233);
    g_object_ref(memory);
#endif
    auto dma_owner = std::make_shared<int>(1);
    const std::weak_ptr dma_lifetime = dma_owner;
    frame.dmabuf = Gtk4DmabufFrame{
        .fourcc = 0xffffffff, .planes = {{0, 8, 0}}, .owner = dma_owner,
    };
    const auto fallback = host.submit_gpu_frame(canvas, frame);
    check(fallback.frame > first.frame && fallback.requested_dmabuf &&
          fallback.backing == Gtk4GpuBacking::Memory);
    dma_owner.reset();
    pixels.reset();

#if defined(KOVA_HAVE_GTK4)
    if (host.initialize_native()) {
        host.present_native();
        gtk_test_widget_wait_for_draw(host.native_window());
        const auto current = host.submit_gpu_frame(canvas, frame);
        check(current.requested_dmabuf && current.backing == Gtk4GpuBacking::Memory);
        gtk_test_widget_wait_for_draw(host.native_window());
        check(render_tree_contains(host.native_render_node(canvas), [&](auto* node) {
            return gsk_render_node_get_node_type(node) == GSK_TEXTURE_NODE &&
                   gsk_texture_node_get_texture(node) == host.native_gpu_texture(canvas);
        }), "GpuView did not snapshot the GdkMemoryTexture");
        host.shutdown_native();
    }
#endif

    frame.memory.reset();
    const auto unavailable = host.submit_gpu_frame(canvas, std::move(frame));
    check(unavailable.requested_dmabuf && unavailable.backing == Gtk4GpuBacking::Unavailable);
    check(!dma_lifetime.expired());
    host.detach_gpu_surface(canvas);
    check(!host.gpu_surface(canvas) && dma_lifetime.expired());
#if defined(KOVA_HAVE_GTK4)
    check(!pixel_owner.expired() && !host.native_gpu_texture(canvas));
    g_object_unref(memory);
#endif
    check(pixel_owner.expired());
}

#if defined(DMA_HEAP_IOCTL_ALLOC) && defined(KOVA_HAVE_GTK4)
void test_linux_dmabuf_import() {
    Gtk4NativeHost host({120, 100});
    if (!host.initialize_native()) return;
    auto* display = gtk_widget_get_display(host.native_window());
    constexpr uint32_t abgr8888 = 0x34324241; // DRM_FORMAT_ABGR8888
    constexpr uint64_t linear = 0;
    if (!gdk_dmabuf_formats_contains(gdk_display_get_dmabuf_formats(display), abgr8888, linear)) return;
    const int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap < 0) return;
    dma_heap_allocation_data request{.len = 4096, .fd_flags = O_RDWR | O_CLOEXEC};
    const auto result = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &request);
    ::close(heap);
    if (result != 0) return;
    std::shared_ptr<const int> fd(new int(request.fd), [](const int* fd) {
        ::close(*fd);
        delete fd;
    });
    SimWindow sim({120, 100});
    const auto canvas = sim.create_node(kNoNode, primitive_box(Canvas, 120, 100));
    (void)sim.commit();
    host.apply(sim.last_batch());
    const auto imported = host.submit_gpu_frame(canvas, {
        .width = 32, .height = 32,
        .dmabuf = Gtk4DmabufFrame{
            .fourcc = abgr8888, .modifier = linear, .planes = {{*fd, 128, 0}}, .owner = fd,
        },
    });
    check(imported.backing == Gtk4GpuBacking::Dmabuf &&
          GDK_IS_DMABUF_TEXTURE(host.native_gpu_texture(canvas)));
}
#endif

void test_portal_backend() {
    struct Mock final : Gtk4PortalBackend {
        Gtk4FileDialogRequest request;
        Gtk4FileDialogCompletion pending;
        std::string queried;
        Gtk4PortalSettings settings;

        void choose_file(Gtk4FileDialogRequest next, _GtkWidget* parent,
                         Gtk4FileDialogCompletion completion) override {
            check(parent == nullptr);
            request = std::move(next);
            pending = std::move(completion);
        }

        Gtk4PortalSettings read_settings(std::string_view name_space) override {
            queried = name_space;
            return settings;
        }
    };
    Gtk4NativeHost host;
    auto mock = std::make_shared<Mock>();
    host.set_portal_backend(mock);
    std::optional<Gtk4FileDialogResult> response;
    const auto complete = [&](Gtk4FileDialogResult result) { response = std::move(result); };
    host.choose_file({.mode = Gtk4FileDialogMode::OpenMultiple, .title = "Open invoices",
                      .initial_folder_uri = "file:///tmp"}, complete);
    check(!response && mock->pending && mock->request.title == "Open invoices" &&
          mock->request.mode == Gtk4FileDialogMode::OpenMultiple &&
          mock->request.initial_folder_uri == "file:///tmp");
    std::exchange(mock->pending, {})({
        .status = Gtk4PortalStatus::Success, .uris = {"file:///tmp/2026%20Q4.csv", "smb://host/invoices"},
    });
    check(response->status == Gtk4PortalStatus::Success && response->uris.size() == 2 &&
          response->uris.front() == "file:///tmp/2026%20Q4.csv");
    host.choose_file({.mode = Gtk4FileDialogMode::Save, .suggested_name = "invoices.csv"}, complete);
    check(mock->request.suggested_name == "invoices.csv");
    std::exchange(mock->pending, {})({.status = Gtk4PortalStatus::Cancelled});
    check(response->status == Gtk4PortalStatus::Cancelled && response->uris.empty());

    mock->settings = {
        .status = Gtk4PortalStatus::Success,
        .values = {{"color-scheme", uint32_t{1}}, {"contrast", uint32_t{1}},
                   {"reduced-motion", uint32_t{1}}, {"accent-color", std::array{0.2, 0.5, 0.8}}},
    };
    const auto dark = host.portal_appearance();
    check(mock->queried == "org.freedesktop.appearance" && dark.color_scheme == Gtk4ColorScheme::Dark &&
          dark.accent_color == std::array{0.2, 0.5, 0.8} && dark.high_contrast && dark.reduced_motion);
    mock->settings.values["color-scheme"] = uint32_t{2};
    mock->settings.values["accent-color"] = std::array{-0.1, 0.5, 0.8};
    const auto light = host.portal_appearance();
    check(light.color_scheme == Gtk4ColorScheme::Light && !light.accent_color);
    mock->settings.values["color-scheme"] = uint32_t{9};
    check(host.portal_appearance().color_scheme == Gtk4ColorScheme::NoPreference);
    host.set_portal_backend(nullptr);
    host.choose_file({}, complete);
    check(response->status == Gtk4PortalStatus::Unavailable);
    check(host.read_portal_settings("org.freedesktop.appearance").status == Gtk4PortalStatus::Unavailable);
}

#if defined(KOVA_HAVE_GTK4) && defined(__linux__)
void wait_for_chooser(auto ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        check(std::chrono::steady_clock::now() < deadline, "timed out waiting for the native chooser");
        if (!g_main_context_iteration(nullptr, FALSE)) g_usleep(1000);
    }
}

GtkWindow* find_mapped_chooser(std::string_view title) {
    auto* windows = gtk_window_get_toplevels();
    for (guint i = 0; i < g_list_model_get_n_items(windows); ++i) {
        auto* window = GTK_WINDOW(g_list_model_get_item(windows, i));
        const auto* label = gtk_window_get_title(window);
        if (GTK_IS_FILE_CHOOSER_DIALOG(window) && gtk_widget_get_mapped(GTK_WIDGET(window)) &&
            label && label == title) {
            return window;
        }
        g_object_unref(window);
    }
    return nullptr;
}

void test_native_file_chooser_teardown() {
    Gtk4NativeHost host;
    if (!host.initialize_native()) return;
    host.present_native();
    gtk_test_widget_wait_for_draw(host.native_window());

    const auto open = [](Gtk4NativeHost& owner, const char* title, int& completions) {
        owner.choose_file({.title = title}, [&completions](Gtk4FileDialogResult result) {
            check(result.status == Gtk4PortalStatus::Cancelled && result.uris.empty());
            check(++completions == 1, "chooser completed twice during teardown");
        });
        check(completions == 0);
        GtkWindow* dialog = nullptr;
        wait_for_chooser([&] { return (dialog = find_mapped_chooser(title)) != nullptr; });
        return dialog;
    };

    int first_completions = 0;
    int second_completions = 0;
    int other_completions = 0;
    GtkWindow* other_dialog;
    {
        Gtk4NativeHost other;
        check(other.initialize_native());
        other.present_native();
        gtk_test_widget_wait_for_draw(other.native_window());

        auto* first = open(host, "Kova shutdown chooser 1", first_completions);
        auto* second = open(host, "Kova shutdown chooser 2", second_completions);
        other_dialog = open(other, "Kova destructor chooser", other_completions);

        host.shutdown_native();
        check(first_completions == 1 && second_completions == 1,
              "shutdown did not cancel every pending chooser");
        check(!gtk_widget_get_mapped(GTK_WIDGET(first)) && !gtk_widget_get_mapped(GTK_WIDGET(second)),
              "a chooser remained mapped after its host shut down");
        check(other_completions == 0 && gtk_widget_get_mapped(GTK_WIDGET(other_dialog)),
              "shutdown cancelled a different window's chooser");
        g_object_unref(first);
        g_object_unref(second);
        host.shutdown_native();
    }
    check(other_completions == 1 && !gtk_widget_get_mapped(GTK_WIDGET(other_dialog)),
          "host destruction left a chooser active");
    g_object_unref(other_dialog);
    while (g_main_context_iteration(nullptr, FALSE)) {}
}

#if !GTK_CHECK_VERSION(4, 10, 0)
void test_native_file_chooser() {
    Gtk4NativeHost host;
    if (!host.initialize_native()) return;
    host.present_native();
    gtk_test_widget_wait_for_draw(host.native_window());

    auto* path = g_dir_make_tmp("kova-gtk-chooser-XXXXXX", nullptr);
    check(path != nullptr);
    auto* folder = g_file_new_for_path(path);
    auto* folder_uri = g_file_get_uri(folder);
    constexpr auto suggested_name = "Quarterly report.csv";
    auto* saved_file = g_file_get_child(folder, suggested_name);
    auto* saved_uri = g_file_get_uri(saved_file);
    g_object_unref(saved_file);

    using enum Gtk4FileDialogMode;
    const std::array cases{
        std::pair{Open, GTK_FILE_CHOOSER_ACTION_OPEN},
        std::pair{OpenMultiple, GTK_FILE_CHOOSER_ACTION_OPEN},
        std::pair{Save, GTK_FILE_CHOOSER_ACTION_SAVE},
        std::pair{SelectFolder, GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER},
    };
    for (const auto [mode, action] : cases) {
        constexpr std::string_view title = "Kova native chooser test";
        std::optional<Gtk4FileDialogResult> result;
        host.choose_file({.mode = mode, .title = std::string(title), .initial_folder_uri = folder_uri,
                          .suggested_name = suggested_name}, [&](Gtk4FileDialogResult response) {
            check(!result, "native chooser completed twice");
            result = std::move(response);
        });
        check(!result, "native chooser did not open asynchronously");

        GtkWindow* dialog = nullptr;
        wait_for_chooser([&] { return (dialog = find_mapped_chooser(title)) != nullptr; });
        auto* chooser = GTK_FILE_CHOOSER(dialog);
        check(gtk_window_get_modal(dialog) && GTK_WIDGET(gtk_window_get_transient_for(dialog)) ==
              host.native_window());
        check(gtk_file_chooser_get_action(chooser) == action &&
              bool(gtk_file_chooser_get_select_multiple(chooser)) == (mode == OpenMultiple));
        if (mode == Save) {
            auto* name = gtk_file_chooser_get_current_name(chooser);
            check(name && std::string_view(name) == suggested_name);
            g_free(name);
            wait_for_chooser([&] {
                auto* current = gtk_file_chooser_get_current_folder(chooser);
                if (!current) return false;
                const bool ready = g_file_equal(current, folder);
                g_object_unref(current);
                return ready;
            });
            gtk_dialog_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
        } else if (mode == SelectFolder) {
            gtk_window_close(dialog);
        } else {
            gtk_dialog_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
        }
        wait_for_chooser([&] { return result.has_value(); });
        g_object_unref(dialog);
        if (mode == Save) {
            check(result->status == Gtk4PortalStatus::Success &&
                  result->uris == std::vector<std::string>{saved_uri}, "native Save returned the wrong URI");
        } else {
            check(result->status == Gtk4PortalStatus::Cancelled && result->uris.empty());
        }
    }
    g_free(saved_uri);
    g_free(folder_uri);
    check(g_file_delete(folder, nullptr, nullptr));
    g_object_unref(folder);
    g_free(path);
}
#endif
#endif

#if defined(KOVA_HAVE_GTK4) && !defined(_WIN32)
void test_native_portal_settings() {
    constexpr auto interface_xml = R"(
      <node><interface name="org.freedesktop.portal.Settings">
        <method name="ReadAll">
          <arg type="as" direction="in"/>
          <arg type="a{sa{sv}}" direction="out"/>
        </method>
      </interface></node>)";
    struct Service {
        GDBusNodeInfo* info;
        GDBusConnection* connection = nullptr;
        guint registration = 0;
        int requests = 0;
    } service{g_dbus_node_info_new_for_xml(interface_xml, nullptr)};
    check(service.info != nullptr);
    auto* guid = g_dbus_generate_guid();
    auto* server = g_dbus_server_new_sync("unix:tmpdir=/tmp", G_DBUS_SERVER_FLAGS_NONE,
                                          guid, nullptr, nullptr, nullptr);
    g_free(guid);
    check(server != nullptr);
    g_signal_connect(server, "new-connection", G_CALLBACK((+[](GDBusServer*, GDBusConnection* connection,
                                                               gpointer data) -> gboolean {
        auto& service = *static_cast<Service*>(data);
        static const GDBusInterfaceVTable methods{
            .method_call = +[](GDBusConnection*, const gchar*, const gchar*, const gchar*,
                              const gchar* method, GVariant* args, GDBusMethodInvocation* call,
                              gpointer data) {
                auto& service = *static_cast<Service*>(data);
                ++service.requests;
                check(std::string_view(method) == "ReadAll");
                auto* namespaces = g_variant_get_child_value(args, 0);
                check(g_variant_n_children(namespaces) == 1);
                auto* requested = g_variant_get_child_value(namespaces, 0);
                const std::string name = g_variant_get_string(requested, nullptr);
                g_variant_unref(requested);
                g_variant_unref(namespaces);
                if (name == "org.example.unavailable") {
                    g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR,
                        G_DBUS_ERROR_SERVICE_UNKNOWN, "test portal unavailable");
                    return;
                }
                check(name == "org.freedesktop.appearance");
                GVariantBuilder values, reply;
                g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
                g_variant_builder_add(&values, "{sv}", "color-scheme", g_variant_new_uint32(2));
                g_variant_builder_add(&values, "{sv}", "accent-color", g_variant_new("(ddd)", 0.1, 0.25, 0.5));
                g_variant_builder_add(&values, "{sv}", "unsupported", g_variant_new("(ii)", 1, 2));
                g_variant_builder_init(&reply, G_VARIANT_TYPE("a{sa{sv}}"));
                g_variant_builder_add(&reply, "{sa{sv}}", name.c_str(), &values);
                g_dbus_method_invocation_return_value(call, g_variant_new("(a{sa{sv}})", &reply));
            },
        };
        service.connection = G_DBUS_CONNECTION(g_object_ref(connection));
        service.registration = g_dbus_connection_register_object(connection,
            "/org/freedesktop/portal/desktop", service.info->interfaces[0], &methods,
            &service, nullptr, nullptr);
        check(service.registration != 0);
        return TRUE;
    })), &service);
    g_dbus_server_start(server);
    const std::string address = g_dbus_server_get_client_address(server);
    auto request = std::async(std::launch::async, [&] {
        auto* connection = g_dbus_connection_new_for_address_sync(address.c_str(),
            G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, nullptr);
        check(connection != nullptr);
        Gtk4NativeHost host;
        host.set_portal_backend(make_gtk4_portal_backend(connection));
        g_object_unref(connection);

        const auto settings = host.read_portal_settings("org.freedesktop.appearance");
        check(settings.status == Gtk4PortalStatus::Success && settings.values.size() == 2);
        const auto appearance = host.portal_appearance();
        check(appearance.color_scheme == Gtk4ColorScheme::Light &&
              appearance.accent_color == std::array{0.1, 0.25, 0.5});
        check(host.read_portal_settings("org.example.unavailable").status == Gtk4PortalStatus::Unavailable);
        host.choose_file({}, [](Gtk4FileDialogResult result) {
            check(result.status == Gtk4PortalStatus::Unavailable);
        });
    });
    while (request.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
    }
    request.get();
    check(service.requests == 3 && service.connection != nullptr);
    g_dbus_connection_unregister_object(service.connection, service.registration);
    g_object_unref(service.connection);
    g_dbus_server_stop(server);
    g_object_unref(server);
    g_dbus_node_info_unref(service.info);
}
#endif

void test_text_spans_sync() {
    SimWindow window({320, 80});
    const auto text_id = window.create_node(kNoNode, {
        .primitive = PrimitiveKind::Text,
        .style = {.width = 280, .height = 24},
        .text = "fn render() -> UiNode",
    });
    const std::array<TextSpanRun, 2> runs{{
        {0, 2, 0x8125b0ff, 0, 0},
        {15, 21, 0x0b6bcbff, 0xcfe3ffff, 1},
    }};
    window.set_text_spans(text_id, runs);

    Gtk4NativeHost host({320, 80});
    host.apply(window.commit());
    const auto& node = host.node(text_id);
    check(node.text_spans.size() == 2, "GTK4 host must retain SetTextSpans runs");
    check(node.text_spans[0] == runs[0] && node.text_spans[1] == runs[1], "GTK4 span mismatch");

    window.set_text_spans(text_id, {});
    host.apply(window.commit());
    check(host.node(text_id).text_spans.empty(), "GTK4 host must clear empty SetTextSpans");
}

void test_agent_bridge() {
    using kova::common::JsonReader;
    const auto code = [](const std::string& reply) {
        return JsonReader(reply).read().at("failed_step").at("code").text();
    };
    ViewHirUnit hir;
    hir.templates.push_back({1, {}});
    auto& tree = hir.templates.front().nodes;
    const auto add = [&](std::string kind, std::string label, bool field, uint32_t parent) {
        const auto index = static_cast<uint32_t>(tree.size());
        if (parent) tree[parent - 1].children.push_back({ChildKind::Node, index});
        tree.emplace_back().structural_slot_id = index + 1;
        auto& node = hir.agent_descriptors.emplace_back();
        node.template_id = 1;
        node.structural_slot_id = index + 1;
        node.component_kind = std::move(kind);
        node.label = std::move(label);
        node.origin = AgentValueOrigin::Public;
        if (field) {
            const auto import = static_cast<uint32_t>(hir.callback_imports.size());
            hir.callback_imports.push_back(
                {import + 1, import + 101, CallbackRole::AgentActionEntry, true, "set_value"});
            node.actions.push_back({"set_value", import, {GermanString24}});
        }
        return &node;
    };
    add("Accordion", "Preferences", false, 0)->agent_flags = FLAG_REVEALS_CHILDREN;
    add("Input", "Alias", true, 1)->section_chain = {"Preferences"};
    add("Input", "Token", true, 0)->origin = AgentValueOrigin::Sensitive;
    add("Input", "Private note", true, 0)->policy_kind = AgentPolicy::Redact;
    auto* guarded = add("Input", "Guarded", true, 0);
    guarded->policy_kind = AgentPolicy::Confirm;
    guarded->confirmation_prompt = "Change guarded value?";
    const auto view = serialize_view_hir_json(hir);

    Gtk4NativeHost host({300, 150});
    SimWindow sim({300, 150});
    const auto input = sim.create_node(kNoNode, primitive_box(Input, 200, 40, Role::TextBox));
    (void)sim.commit();
    host.apply(sim.last_batch());
    const auto sidecar = generate_view_hir_agent_sidecar(view);
    Gtk4AgentBridge bridge(view, sidecar);
    bridge.set_host(&host);
    const auto word = [](std::string text) { return Literal{GermanString24, 0, std::move(text)}; };
    bool open = false;
    uint64_t panel_version = 0;
    const auto panel = bridge.mount({
        .template_id = 1, .structural_slot_id = 1,
        .read = [&] { return AgentState{.is_open = open, .version = panel_version}; },
        .disclose = [&](const AgentInvocation& call) -> std::function<void()> {
            check(call.reveal && !open && call.expected_version == panel_version);
            open = true;
            ++panel_version;
            return [&] { open = false; ++panel_version; };
        },
    });
    AgentState alias{.value = word("before")};
    AgentState token{.value = word("private-token"), .is_set = true, .error = "private-error"};
    AgentState note{.value = word("private-note"), .is_set = true};
    AgentState value{.value = word("current")};
    uint64_t last_turn = 0;
    const auto bind = [&](uint32_t slot, AgentState& state, std::optional<AgentHandle> parent = {}) {
        return bridge.mount({
            .template_id = 1, .structural_slot_id = slot, .parent = parent,
            .read = [&state] { return state; },
            .dispatch = [&, slot](const AgentInvocation& call, std::stop_token) {
                check(call.change.source == ChangeSource::Agent && call.change.turn_id > last_turn);
                check(call.expected_version == state.version);
                last_turn = call.change.turn_id;
                state.value = call.args.front();
                ++state.version;
                if (slot == 5) set_host_text(host, input, state.value->text);
                return AgentDispatch{.committed = true};
            },
        });
    };
    const auto old = bind(2, alias, panel);
    bind(3, token);
    bind(4, note);
    const auto guard = bind(5, value);
    const auto snapshot = bridge.snapshot();
    check(snapshot.find("[redacted]") != std::string::npos &&
          snapshot.find("private-") == std::string::npos);
    check(bridge.query(R"({"text":"Token"})").find("private-token") == std::string::npos);
    check(code(bridge.act(R"({"steps":[{"ref":"Token","action":"expect","args":["private-token"]}]})"))
          == "policy_denied");
    check(JsonReader(bridge.act(
        R"({"steps":[{"ref":"Private note","action":"expect","args":["is_set"]}]})"))
          .read().at("ok").flag());

    int confirmations = 0;
    int authorizations = 0;
    auto decision = AgentDecision::Allow;
    auto authorized = false;
    bridge.set_options({
        .confirm = [&](std::string_view prompt, const AgentInvocation& call) {
            ++confirmations;
            check(call.reveal ? call.target == panel : call.target == guard &&
                  prompt == "Change guarded value?");
            return decision;
        },
        .authorize_expect = [&](const AgentInvocation& call) {
            ++authorizations;
            check(call.action == "expect" && call.target == guard);
            return authorized;
        },
    });
    constexpr std::string_view expect =
        R"({"steps":[{"ref":"Guarded","action":"expect","args":["current"]}]})";
    check(code(bridge.act(expect)) == "policy_denied" && confirmations == 0);
    authorized = true;
    check(JsonReader(bridge.act(expect)).read().at("ok").flag());
    check(confirmations == 0 && authorizations == 2 && value.version == 0);
    check(JsonReader(bridge.query(R"({"text":"Alias","closed":true})")).read()
              .at("entries").items().size() == 1 && !open && confirmations == 1);
    check(JsonReader(bridge.act(R"({"steps":[{"ref":"Alias","action":"set_value","args":["after"]}]})"))
              .read().at("ok").flag() && open && alias.value == word("after"));
    constexpr std::string_view write =
        R"({"steps":[{"ref":"Guarded","action":"set_value","args":["new"]}]})";
    decision = AgentDecision::Cancel;
    check(code(bridge.act(write)) == "cancelled" && value.version == 0);
    decision = AgentDecision::Allow;
    host.set_human_editing(input, true, true);
    check(JsonReader(bridge.act(write)).read().at("ok").flag() && value.value == word("new"));
    check(host.deferred_text_updates() == 1 && host.node(input).text.empty());
    host.end_human_editing();
    check(host.node(input).text == "new");
    const auto old_ref = "c" + std::to_string(old.generation);
    check(bridge.is_live(old) && bridge.unmount(panel) && !bridge.is_live(old));
    check(!bridge.unmount(old) && bridge.is_live(guard));
    check(code(bridge.act("{\"steps\":[{\"ref\":\"" + old_ref +
                          "\",\"action\":\"set_value\",\"args\":[\"stale\"]}]}")) == "stale_ref");
    bridge.set_options({});
    check(code(bridge.act(write)) == "approval_denied");

    std::optional<AgentDecision> response;
    check(host.present_confirmation("Continue?", [&](AgentDecision choice) { response = choice; }));
    check(host.confirmation_visible() && host.confirmation_prompt() == "Continue?");
    check(!host.present_confirmation("Second prompt", [](AgentDecision) {}));
    host.resolve_confirmation(AgentDecision::Allow);
    check(response == AgentDecision::Allow && !host.confirmation_visible());

#if defined(KOVA_HAVE_GTK4)
    if (host.initialize_native()) {
        host.present_native();
        gtk_test_widget_wait_for_draw(host.native_window());
        gtk_widget_grab_focus(host.native_widget(input));
        struct Approval {
            Gtk4NativeHost& host;
            GtkWidget* focused;
        } approval{host, gtk_window_get_focus(GTK_WINDOW(host.native_window()))};
        check(approval.focused != nullptr);
        const auto click = g_idle_add(+[](gpointer data) -> gboolean {
            const auto& [host, focused] = *static_cast<Approval*>(data);
            check(host.confirmation_visible() && host.confirmation_prompt() == "Change guarded value?");
            check(gtk_window_get_focus(GTK_WINDOW(host.native_window())) == focused);
            auto* overlay = gtk_widget_get_parent(host.native_root());
            auto* allow = gtk_widget_get_last_child(gtk_widget_get_last_child(overlay));
            check(GTK_IS_BUTTON(allow) && !gtk_widget_get_focusable(allow));
            g_signal_emit_by_name(allow, "clicked");
            return G_SOURCE_REMOVE;
        }, &approval);
        const auto approved = JsonReader(bridge.act(write)).read().at("ok").flag();
        if (!approved) g_source_remove(click);
        check(approved && !host.confirmation_visible() &&
              gtk_window_get_focus(GTK_WINDOW(host.native_window())) == approval.focused);

        AgentBridge timed(view, sidecar, {
            .allow = [&](const AgentInvocation&, std::string_view prompt, AgentHost::Time deadline,
                         std::stop_token cancel) {
                return kova::ui_host::detail::confirm_native_approval(host, prompt, deadline, cancel);
            },
            .max_approval_age = std::chrono::milliseconds(250),
        });
        timed.mount({
            .template_id = 1, .structural_slot_id = 5,
            .read = [&] { return value; },
            .dispatch = [](const AgentInvocation&, std::stop_token) {
                check(false, "an expired or cancelled approval dispatched an action");
                return AgentDispatch{};
            },
        });
        check(code(timed.act(write)) == "approval_expired" && !host.confirmation_visible() &&
              gtk_window_get_focus(GTK_WINDOW(host.native_window())) == approval.focused);

        std::stop_source stop;
        g_idle_add(+[](gpointer data) -> gboolean {
            static_cast<std::stop_source*>(data)->request_stop();
            return G_SOURCE_REMOVE;
        }, &stop);
        check(code(timed.act(write, stop.get_token())) == "cancelled" && !host.confirmation_visible());

        g_idle_add(+[](gpointer window) -> gboolean {
            gtk_widget_set_visible(GTK_WIDGET(window), FALSE);
            return G_SOURCE_REMOVE;
        }, host.native_window());
        check(code(timed.act(write)) == "cancelled" && !host.confirmation_visible());
    }
#endif
}

void test_virtual_accessibility() {
    SimWindow sim({220, 100});
    Gtk4NativeHost host({220, 100});
    const auto root = sim.create_node(kNoNode, {});
    NodeSpec scroll_spec{.primitive = PrimitiveKind::Scroll};
    scroll_spec.style.height = 45;
    const auto scroll = sim.create_node(root, scroll_spec);
    NodeSpec canvas_spec{.primitive = PrimitiveKind::Canvas};
    canvas_spec.style.height = 200;
    size_t calls = 0;
    canvas_spec.virtual_accessibility = [&] {
        ++calls;
        return std::vector<VirtualAccessNode>{{.stable_key = "title", .role = Role::Heading,
            .label = "Notes", .value = "Three entries", .metadata = {5, "Section"},
            .bounds_in_surface = {5, 24, 100, 16}}};
    };
    sim.create_node(scroll, std::move(canvas_spec));
    host.apply_mount_batch(sim.commit());
    sim.scroll_node(scroll, 0, 30);
    host.apply_mount_batch(sim.last_batch());
    check(!sim.assistive_tech_active() && calls == 0, "GTK frames must leave the provider idle");
#if defined(KOVA_HAVE_GTK4)
#if GTK_CHECK_VERSION(4, 10, 0)
    if (host.initialize_native()) {
        auto* overlay = gtk_widget_get_parent(host.native_root());
        auto* layer = gtk_widget_get_last_child(overlay);
        check(layer != host.native_root() && gtk_widget_get_first_child(layer) == nullptr &&
              !sim.assistive_tech_active(), "GTK overlay must remain empty before inspection");
        auto* child = gtk_accessible_get_first_accessible_child(GTK_ACCESSIBLE(layer));
        check(child && sim.assistive_tech_active(), "GTK inspection must activate the provider");
        check(gtk_accessible_get_accessible_role(child) == GTK_ACCESSIBLE_ROLE_HEADING &&
              !gtk_widget_get_can_target(GTK_WIDGET(child)) && !gtk_widget_get_focusable(GTK_WIDGET(child)),
              "virtual heading must be accessible and input-transparent");
        g_object_unref(child);
    }
#endif
#endif
    ViewHirUnit unit;
    unit.view_id = 1;
    unit.templates = {{0, {{.structural_slot_id = 1}}}};
    const auto view_hir = serialize_view_hir_json(unit);
    Gtk4AgentBridge agent(view_hir, generate_view_hir_agent_sidecar(view_hir), &host);
    const auto tree = agent.accessibility_tree_json();
    check(sim.assistive_tech_active() && calls > 0, "GTK snapshot must activate the provider");
    check(tree == sim.accessibility_tree_json(), "GTK and simulator fragment snapshots must match");
    check(tree.find("\"heading_level\":5,\"role_description\":\"Section\"") != std::string::npos &&
          tree.find("\"value\":\"Three entries\"") != std::string::npos &&
          tree.find("\"bounds\":{\"x\":5,\"y\":0,\"w\":100,\"h\":10}") != std::string::npos,
          "GTK snapshot must preserve heading metadata and clipped viewport bounds");
    const size_t inspected = calls;
    sim.set_assistive_tech_active(false);
    sim.scroll_node(scroll, 0, 40);
    host.apply_mount_batch(sim.last_batch());
    check(!sim.assistive_tech_active() && calls == inspected, "inactive GTK frames must stay lazy");
    check(host.accessibility_tree_json().find("stable_key") == std::string::npos,
          "offscreen fragments must be clipped out");
}

#if defined(KOVA_HAVE_GTK4)
#if GTK_CHECK_VERSION(4, 10, 0)
void test_virtual_accessibility_retries_initial_provider_failure() {
    Gtk4NativeHost host({220, 100});
    if (!host.initialize_native()) {
        std::cout << "GTK4 initial virtual accessibility retry test skipped because no display is available\n";
        return;
    }

    SimWindow sim({220, 100});
    const auto root = sim.create_node(kNoNode, {});
    auto surface = primitive_box(Canvas, 220, 40);
    surface.virtual_accessibility = [] {
        return std::vector<VirtualAccessNode>{{.stable_key = "first", .role = Role::Heading,
            .label = "First", .bounds_in_surface = {0, 0, 20, 10}}};
    };
    sim.create_node(root, surface);
    bool fail = true;
    size_t calls = 0;
    surface.virtual_accessibility = [&] {
        ++calls;
        if (fail) throw std::runtime_error("initial provider failure");
        return std::vector<VirtualAccessNode>{{.stable_key = "second", .role = Role::Text,
            .label = "Second", .bounds_in_surface = {0, 0, 20, 10}}};
    };
    sim.create_node(root, std::move(surface));
    sim.set_assistive_tech_active(true);
    host.apply_mount_batch(sim.commit());
    check(calls == 1, "the active provider must run during the first refresh");

    auto* overlay = gtk_widget_get_parent(host.native_root());
    auto* layer = gtk_widget_get_last_child(overlay);
    check(layer && layer != host.native_root() && gtk_widget_get_visible(layer),
          "the inspection layer must remain visible after the first refresh fails");
    check(!gtk_widget_get_first_child(layer), "the failed refresh must leave the layer empty");

    fail = false;
    auto* first = gtk_accessible_get_first_accessible_child(GTK_ACCESSIBLE(layer));
    check(first && calls == 2, "native inspection must retry the provider without another mount batch");
    auto* second = gtk_accessible_get_next_accessible_sibling(first);
    check(second, "the retry must publish both providers' fragments");
    gtk_test_accessible_assert_property(first, GTK_ACCESSIBLE_PROPERTY_LABEL, "First");
    gtk_test_accessible_assert_property(second, GTK_ACCESSIBLE_PROPERTY_LABEL, "Second");
    g_object_unref(second);
    g_object_unref(first);
}
#endif

void test_virtual_accessibility_provider_failure() {
    Gtk4NativeHost host({220, 100});
    if (!host.initialize_native()) {
        std::cout << "GTK4 virtual accessibility rollback test skipped because no display is available\n";
        return;
    }

    SimWindow sim({220, 100});
    const auto root = sim.create_node(kNoNode, {});
    bool updated = false;
    bool fail = false;
    size_t failures = 0;
    NodeSpec surface{.primitive = PrimitiveKind::Canvas};
    surface.style.height = 40;
    surface.virtual_accessibility = [&] {
        return std::vector<VirtualAccessNode>{
            {.stable_key = "stable", .role = Role::Heading, .label = updated ? "Updated" : "Original",
             .bounds_in_surface = {0, 0, updated ? 40.0f : 20.0f, 10}},
            {.stable_key = updated ? "new" : "old", .role = Role::Text,
             .bounds_in_surface = {0, 10, 20, 10}}};
    };
    sim.create_node(root, surface);
    surface.virtual_accessibility = [&] {
        if (fail) {
            ++failures;
            throw std::runtime_error("provider failure");
        }
        return std::vector<VirtualAccessNode>{{.stable_key = "later", .role = Role::Text,
            .bounds_in_surface = {0, 0, 20, 10}}};
    };
    sim.create_node(root, std::move(surface));
    sim.set_assistive_tech_active(true);
    host.apply_mount_batch(sim.commit());

    auto* overlay = gtk_widget_get_parent(host.native_root());
    auto* layer = gtk_widget_get_last_child(overlay);
    auto* stable = gtk_widget_get_first_child(layer);
    check(stable && gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(stable)) == GTK_ACCESSIBLE_ROLE_HEADING);
    auto* stale = gtk_widget_get_next_sibling(stable);
    check(stale != nullptr);
    auto* later = gtk_widget_get_next_sibling(stale);
    check(later && !gtk_widget_get_next_sibling(later));
    g_object_ref(stale);

    updated = true;
    fail = true;
    host.apply_mount_batch(sim.commit());
    check(failures > 0, "the later provider must throw during refresh");
    check(gtk_widget_get_first_child(layer) == stable && gtk_widget_get_next_sibling(stable) == stale &&
          gtk_widget_get_next_sibling(stale) == later && !gtk_widget_get_next_sibling(later),
          "a failed refresh must preserve all published widgets in order");
    int width = 0;
    gtk_widget_get_size_request(stable, &width, nullptr);
    check(width == 20, "a failed refresh must preserve earlier widget bounds");
    gtk_test_accessible_assert_property(stable, GTK_ACCESSIBLE_PROPERTY_LABEL, "Original");

    fail = false;
    (void)host.accessibility_tree();
    check(gtk_widget_get_first_child(layer) == stable && gtk_widget_get_parent(stale) == nullptr,
          "retry must reuse the stable widget and remove the stale widget");
    auto* added = gtk_widget_get_next_sibling(stable);
    check(added && gtk_widget_get_next_sibling(added) == later && !gtk_widget_get_next_sibling(later));
    gtk_widget_get_size_request(stable, &width, nullptr);
    check(width == 40, "retry must publish the new bounds");
    gtk_test_accessible_assert_property(stable, GTK_ACCESSIBLE_PROPERTY_LABEL, "Updated");
    g_object_unref(stale);
}
#endif

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--virtual-accessibility") {
        test_virtual_accessibility();
#if defined(KOVA_HAVE_GTK4)
#if GTK_CHECK_VERSION(4, 10, 0)
        test_virtual_accessibility_retries_initial_provider_failure();
#endif
        test_virtual_accessibility_provider_failure();
#endif
        return EXIT_SUCCESS;
    }
#if defined(KOVA_HAVE_GTK4) && defined(__linux__)
    // Exercise the GTK dialog behind GtkFileChooserNative without an external portal.
    g_setenv("GTK_USE_PORTAL", "0", TRUE);
#endif
    constexpr auto color = kova::ui::rgba8_from_rrggbbaa(0x1258b980);
    static_assert(color.r == 0x12 && color.g == 0x58 &&
                  color.b == 0xb9 && color.a == 0x80);
    const std::array tests{
        test_gpu_view,
        test_all_primitives_and_parity,
        test_coalesced_shape_dirty_and_same_batch_replace,
        test_owned_batch_memory,
        test_dirty_tiers_and_repaint_isolation,
        test_keyed_hir_reorder_and_removal,
        test_spring_clock,
        test_invalid_operations,
        test_prepared_text,
#if defined(KOVA_HAVE_GTK4)
        test_input_rebinding,
#if defined(KOVA_GTK4_TEST_X11) && defined(GDK_WINDOWING_X11)
        test_input_rebinding_from_cursor_notification,
#endif
        test_native_transfer,
        test_native_text_typography,
        test_native_text_wraps_at_content_width,
        test_native_scroll_composite_updates,
        test_custom_text_input,
#endif
        test_ime_deferral,
        test_scroll_offsets,
        test_portal_backend,
#if defined(KOVA_HAVE_GTK4) && defined(__linux__)
        test_native_file_chooser_teardown,
#if !GTK_CHECK_VERSION(4, 10, 0)
        test_native_file_chooser,
#endif
#endif
#if defined(DMA_HEAP_IOCTL_ALLOC) && defined(KOVA_HAVE_GTK4)
        test_linux_dmabuf_import,
#endif
#if defined(KOVA_HAVE_GTK4) && !defined(_WIN32)
        test_native_portal_settings,
#endif
        test_agent_bridge,
        test_text_spans_sync,
    };
    for (auto test : tests) test();
    std::cout << "100% PASS (" << tests.size() << '/' << tests.size() << " tests)\n";
}
