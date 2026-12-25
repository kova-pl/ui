#include "kova/pal/kova_scene_pal.h"
#include "kova/ui_host/gtk4_host.hpp"
#include "kova/ui_host/win32_host.hpp"
#if defined(KOVA_HAVE_GTK4)
#include <gtk/gtk.h>
#endif
#ifdef __APPLE__
#include "kova/ui_host/apple_common.hpp"
#endif

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>
using namespace kova::ui;
using namespace kova::ui_host;
namespace {
void check(bool cond, const char* msg) { if (!cond) { std::cerr << "FAIL: " << msg << '\n'; std::abort(); } }
struct OwnedBatch { std::vector<std::byte> buf; MountBatch view() const { return MountBatch(buf); } };
OwnedBatch make_batch(const std::vector<KovaMountOp>& ops) {
    const uint32_t total = static_cast<uint32_t>(sizeof(KovaMountBatchHeader) + ops.size() * sizeof(KovaMountOp));
    OwnedBatch out; out.buf.resize(total);
    KovaMountBatchHeader h{KOVA_MOUNT_MAGIC, KOVA_MOUNT_VERSION, 0, total, static_cast<uint32_t>(ops.size())};
    std::memcpy(out.buf.data(), &h, sizeof(h));
    if (!ops.empty()) std::memcpy(out.buf.data() + sizeof(h), ops.data(), ops.size() * sizeof(KovaMountOp));
    return out;
}
KovaMountOp op_create(NodeId id, NodeId parent, PrimitiveKind prim = PrimitiveKind::View) { KovaMountOp op{}; op.opcode = KOVA_MOUNT_CREATE_NODE; op.node_id = id; op.payload.create.primitive = static_cast<uint32_t>(prim); op.payload.create.placement = {parent, kNoNode}; return op; }
KovaMountOp op_bounds(NodeId id, float x, float y, float w, float h, float bw = 0.0f) { KovaMountOp op{}; op.opcode = KOVA_MOUNT_SET_BOUNDS; op.node_id = id; op.payload.bounds = {{x, y, w, h}, bw, 0}; return op; }
KovaMountOp op_move(NodeId id, NodeId parent, NodeId before = kNoNode) { KovaMountOp op{}; op.opcode = KOVA_MOUNT_MOVE_NODE; op.node_id = id; op.payload.move = {parent, before}; return op; }
KovaMountOp op_remove(NodeId id) { KovaMountOp op{}; op.opcode = KOVA_MOUNT_REMOVE_NODE; op.node_id = id; return op; }
KovaMountOp op_paint(NodeId id, uint32_t bg, uint32_t col, uint32_t bcol, float rad = 0.0f) { KovaMountOp op{}; op.opcode = KOVA_MOUNT_SET_PAINT; op.node_id = id; op.payload.paint = {bg, col, bcol, 0, 0, rad}; return op; }
KovaMountOp op_composite(NodeId id, float tx, float ty) { KovaMountOp op{}; op.opcode = KOVA_MOUNT_SET_COMPOSITE; op.node_id = id; op.payload.composite = {1, 0, 0, 1, tx, ty, 1, 0, 0}; return op; }
void test_finding1_same_batch_remove_and_move() {
    // (a) SetBounds(3) + RemoveNode(3) on both GTK4 and Win32
    {
        Gtk4NativeHost gtk; Win32NativeHost win;
        auto init = make_batch({op_create(1, kNoNode), op_create(3, 1)});
        gtk.apply(init.view()); win.apply(init.view());
        auto batch = make_batch({op_bounds(3, 5, 5, 20, 20), op_remove(3)});
        gtk.apply(batch.view()); win.apply(batch.view());
        check(!gtk.contains(3) && !gtk.find_node(3).has_value(), "GTK4 zombie after SetBounds+RemoveNode");
        check(win.node(3) == nullptr, "Win32 zombie after SetBounds+RemoveNode");
    }
    // (b) Same-parent MoveNode(4 before 3 under 2) + RemoveNode(4) + RemoveNode(2)
    {
        Gtk4NativeHost gtk; Win32NativeHost win;
        auto init = make_batch({op_create(1, kNoNode), op_create(2, 1), op_create(3, 2), op_create(4, 2)});
        gtk.apply(init.view()); win.apply(init.view());
        auto batch = make_batch({op_move(4, 2, 3), op_remove(4), op_remove(2)});
        gtk.apply(batch.view()); win.apply(batch.view());
        check(!gtk.contains(2) && !gtk.contains(3) && !gtk.contains(4) && !gtk.find_node(2) && !gtk.find_node(4), "GTK4 zombie/crash");
        check(win.node(2) == nullptr && win.node(3) == nullptr && win.node(4) == nullptr, "Win32 zombie after MoveNode+Remove(4,2)");
    }
    // (c) Same-parent MoveNode(3 before 2) + MoveNode(4 before 3) + RemoveNode(2)
    {
        Gtk4NativeHost gtk; Win32NativeHost win;
        auto init = make_batch({op_create(1, kNoNode), op_create(2, 1), op_create(3, 1), op_create(4, 1)});
        gtk.apply(init.view()); win.apply(init.view());
        auto batch = make_batch({op_move(3, 1, 2), op_move(4, 1, 3), op_remove(2)});
        gtk.apply(batch.view()); win.apply(batch.view());
        const std::vector<NodeId> want{4, 3};
        check(gtk.contains(3) && gtk.contains(4) && !gtk.contains(2) && gtk.children(1) == want, "GTK4 failed Move+Move+Remove");
        check(win.node(3) && win.node(4) && !win.node(2) && win.node(3)->parent == 1 && win.node(4)->parent == 1, "Win32 failed Move+Move+Remove");
    }
}
#if defined(KOVA_HAVE_GTK4)
std::shared_ptr<TextInputClient> make_client(std::function<void()> on_unmark, std::function<void()> on_replace) {
    auto c = std::make_shared<TextInputClient>();
    auto marked = std::make_shared<bool>(true);
    c->replace_text = [fn = std::move(on_replace)](std::optional<Utf16Range>, std::u16string_view) { if (fn) fn(); };
    c->set_marked_text = [marked, fn = std::move(on_unmark)](std::optional<Utf16Range>, std::u16string_view t, Utf16Range) { if (fn) fn(); *marked = !t.empty(); };
    c->unmark_text = [marked]() { *marked = false; };
    c->insert_newline = c->delete_backward = c->delete_forward = []() {};
    c->selection = []() { return TextSelection{0, 0}; };
    c->marked_range = [marked]() -> std::optional<Utf16Range> { return *marked ? std::optional<Utf16Range>(Utf16Range{0, 1}) : std::nullopt; };
    c->text_for_range = [](Utf16Range) { return std::u16string{}; };
    c->bounds_for_range = [](Utf16Range) -> std::optional<Rect> { return Rect{1, 2, 10, 12}; };
    c->character_index_at = [](TextPoint) -> std::optional<uint32_t> { return 0u; };
    return c;
}
void test_finding2_3_6_gtk4_native() {
    Gtk4NativeHost host;
    if (!host.initialize_native()) return;

    // FINDING-2: synchronous unbind + RemoveNode inside leave/cancel_composition (no re-entrant double cancel) and commit
    host.apply(make_batch({
        op_create(1, kNoNode), op_create(2, 1, PrimitiveKind::Canvas), op_create(3, 1, PrimitiveKind::Canvas)}).view());
    int unbind_calls = 0; bool commit_fired = false;
    check(host.bind_text_input(2, make_client([&]() {
        ++unbind_calls; host.bind_text_input(2, nullptr); host.apply(make_batch({op_remove(2)}).view());
    }, nullptr)), "bind_text_input(2) failed");
    GListModel* ctrls = gtk_widget_observe_controllers(host.native_widget(2));
    GtkEventControllerFocus* foc = nullptr;
    for (guint i = 0, n = g_list_model_get_n_items(ctrls); i < n; ++i) {
        GObject* obj = G_OBJECT(g_list_model_get_item(ctrls, i));
        if (GTK_IS_EVENT_CONTROLLER_FOCUS(obj)) foc = GTK_EVENT_CONTROLLER_FOCUS(obj);
        g_object_unref(obj);
    }
    g_object_unref(ctrls);
    check(foc != nullptr, "focus controller missing");
    g_signal_emit_by_name(foc, "enter"); g_signal_emit_by_name(foc, "leave");
    check(unbind_calls == 1 && !host.contains(2), "leave did not trigger single non-reentrant unbind+remove");

    check(host.bind_text_input(3, make_client(nullptr, [&]() {
        commit_fired = true; host.bind_text_input(3, nullptr);
    })), "bind_text_input(3) failed");
    g_signal_emit_by_name(host.native_input_context(3), "commit", "a");
    check(commit_fired, "commit callback did not fire");

    // FINDING-2 (rebind re-entrancy): cancel_composition removing or rebinding node during native_bind_text_input
    host.apply(make_batch({op_create(4, 1, PrimitiveKind::Canvas), op_create(5, 1, PrimitiveKind::Canvas)}).view());
    int rebind_rm = 0;
    check(host.bind_text_input(4, make_client([&]() { ++rebind_rm; host.apply(make_batch({op_remove(4)}).view()); }, nullptr)), "bind_text_input(4) failed");
    host.bind_text_input(4, make_client(nullptr, nullptr));
    check(rebind_rm == 1 && !host.contains(4) && host.native_input_context(4) == nullptr, "rebind cancel+remove UAF/leak");
    bool c2_commit = false, c3_commit = false;
    auto c3 = make_client(nullptr, [&]() { c3_commit = true; });
    check(host.bind_text_input(5, make_client([&]() { host.bind_text_input(5, c3); }, nullptr)), "bind_text_input(5) failed");
    host.bind_text_input(5, make_client(nullptr, [&]() { c2_commit = true; }));
    check(host.native_input_context(5) != nullptr, "rebind cancel->c3 context missing");
    g_signal_emit_by_name(host.native_input_context(5), "commit", "b");
    check(c3_commit && !c2_commit, "rebind cancel->c3 overwritten by outer c2");

    // FINDING-3: same-parent MoveNode reorder + composite transform preservation (non-first & first child)
    host.apply(make_batch({
        op_create(10, 1), op_create(12, 10), op_create(13, 10),
        op_bounds(12, 10, 20, 50, 30), op_composite(12, 17, 29)}).view());
    host.apply(make_batch({op_move(12, 10)}).view());
    GtkWidget* c_mount = gtk_widget_get_parent(host.native_widget(12));
    GtkWidget* s_mount = gtk_widget_get_parent(host.native_widget(13));
    GtkWidget* p_surf = host.native_widget(10);
    check(gtk_widget_get_parent(c_mount) == p_surf && gtk_widget_get_prev_sibling(c_mount) == s_mount, "same-parent move (non-first) failed");
    float dx = 0, dy = 0;
    GskTransform* tf = gtk_fixed_get_child_transform(GTK_FIXED(p_surf), c_mount);
    check(tf != nullptr, "missing child transform after move");
    gsk_transform_to_translate(tf, &dx, &dy);
    check(std::fabs(dx - 27.0f) < 0.5f && std::fabs(dy - 49.0f) < 0.5f, "composite transform lost after move");

    host.apply(make_batch({op_move(12, 10, 13)}).view());
    check(gtk_widget_get_parent(c_mount) == p_surf && gtk_widget_get_prev_sibling(c_mount) == nullptr, "same-parent move (first) failed");
    tf = gtk_fixed_get_child_transform(GTK_FIXED(p_surf), c_mount);
    check(tf != nullptr, "missing child transform after 2nd move");
    gsk_transform_to_translate(tf, &dx, &dy);
    check(std::fabs(dx - 27.0f) < 0.5f && std::fabs(dy - 49.0f) < 0.5f, "composite transform lost after 2nd move");
    // FINDING-3 (descendant of surface-less Canvas parent retains GskTransform across same-parent move)
    host.apply(make_batch({op_create(20, 1), op_create(22, 20, PrimitiveKind::Canvas), op_create(23, 20),
        op_create(25, 22), op_bounds(25, 10, 20, 40, 30), op_composite(25, 17, 29)}).view());
    host.apply(make_batch({op_move(22, 20)}).view());
    GtkWidget* d_mount = gtk_widget_get_parent(host.native_widget(25));
    check(gtk_widget_get_parent(d_mount) == host.native_widget(20), "surface-less descendant parent mismatch");
    tf = gtk_fixed_get_child_transform(GTK_FIXED(host.native_widget(20)), d_mount);
    check(tf != nullptr, "missing descendant transform after move");
    gsk_transform_to_translate(tf, &dx, &dy);
    check(std::fabs(dx - 27.0f) < 0.5f && std::fabs(dy - 49.0f) < 0.5f, "descendant composite transform lost");
    // FINDING-6: border_width CSS sync across same-batch [SetComposite,SetBounds] & [child SetBounds,parent SetBounds]
    int pseq = 0; auto border_px = [&](NodeId id) { GtkWidget* w = host.native_widget(id); std::string c = "kova-p-" + std::to_string(++pseq); gtk_widget_add_css_class(w, c.c_str()); GtkBorder b{}; gtk_style_context_get_border(gtk_widget_get_style_context(w), &b); return b.left; };
    host.apply(make_batch({op_paint(12, 0x112233ffu, 0, 0x445566ffu, 4.0f), op_create(14, 12)}).view());
    host.apply(make_batch({op_composite(12, 17, 29), op_bounds(12, 10, 20, 60, 40, 2.0f)}).view());
    check(border_px(12) == 2, "border_width 0->2 CSS lost after same-batch SetComposite+SetBounds");
    host.apply(make_batch({op_bounds(12, 12, 22, 62, 42, 2.0f)}).view());
    check(border_px(12) == 2, "border_width changed unexpectedly");
    host.apply(make_batch({op_bounds(14, 1, 1, 10, 10), op_bounds(12, 12, 22, 62, 42, 5.0f)}).view());
    check(border_px(12) == 5, "border_width 2->5 CSS lost after same-batch child+parent SetBounds");
    host.apply(make_batch({op_bounds(12, 12, 22, 62, 42, 0.0f), op_paint(12, 0, 0, 0, 0.0f)}).view());
    check(border_px(12) == 0, "border_width 5->0 CSS not cleared");
    host.shutdown_native();
}
#endif
#ifdef __APPLE__
void test_finding5_apple_utf8_mapping() {
    using namespace kova::ui_host::apple_common;
    const std::string s = "hi \xC3\xA9 \xE4\xB8\xAD \xF0\x9F\x98\x80!";
    check(utf16_range_for_utf8_bytes(s, 0, 2).location == 0 && utf16_range_for_utf8_bytes(s, 0, 2).length == 2, "ASCII");
    check(utf16_range_for_utf8_bytes(s, 3, 5).location == 3 && utf16_range_for_utf8_bytes(s, 3, 5).length == 1, "2-byte");
    check(utf16_range_for_utf8_bytes(s, 10, 14).location == 7 && utf16_range_for_utf8_bytes(s, 10, 14).length == 2, "emoji");
    check(utf16_range_for_utf8_bytes(s, 4, 5).location == NSNotFound, "mid-codepoint");
    check(utf16_range_for_utf8_bytes(s, 0, 99).location == NSNotFound, "oob");
    const std::string bad = "a\xF0\x9F";
    check(utf16_range_for_utf8_bytes(bad, 0, 3).location == NSNotFound, "truncated");
    @autoreleasepool {
        NSString* ns = copy_string(s);
        const std::vector<TextSpanRun> spans = {{0, 2, 0x00ff00ffu, 0xff0000ffu, 1u}, {3, 5, 0x0000ffffu, 0x00ff00ffu, 0u},
            {6, 9, 0x112233ffu, 0x0000ffffu, 0u}, {10, 14, 0xffffffffu, 0xff00ffffu, 0u}, {4, 5, 0xff0000ffu, 0xff0000ffu, 0u}, {0, 99, 0xff0000ffu, 0xff0000ffu, 0u}};
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        const CGFloat blk[4] = {0, 0, 0, 1}; CGColorRef fg = CGColorCreate(cs, blk);
        CTFrameRef frame = create_styled_text_frame(ns, 0, 14.0, fg, spans, CGSizeMake(200, 32));
        check(frame != nullptr, "create_styled_text_frame returned null");
        std::vector<uint8_t> px(200 * 32 * 4, 0);
        CGContextRef ctx = CGBitmapContextCreate(px.data(), 200, 32, 8, 200 * 4, cs, kCGImageAlphaPremultipliedLast);
        check(ctx != nullptr, "CGBitmapContextCreate failed");
        draw_styled_text_frame(ctx, frame, ns, spans);
        bool bg_ok = false; for (size_t i = 0; i < px.size(); i += 4) if (px[i] > 200 && px[i + 1] < 50 && px[i + 2] < 50 && px[i + 3] > 200) { bg_ok = true; break; }
        check(bg_ok, "draw_styled_text_frame did not paint span background");
        CGContextRelease(ctx); CFRelease(frame); CGColorRelease(fg); CGColorSpaceRelease(cs);
    }
}
#endif
} // namespace
int main() {
    test_finding1_same_batch_remove_and_move();
#if defined(KOVA_HAVE_GTK4)
    test_finding2_3_6_gtk4_native();
#endif
#ifdef __APPLE__
    test_finding5_apple_utf8_mapping();
#endif
    return 0;
}
